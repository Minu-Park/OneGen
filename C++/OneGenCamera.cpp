#include "OneGenCamera.h"
#include "OneGenError.h"
#include "OneGen.h"

#include "Internal/Match.h"
#include "Internal/ConnectTiming.h"
#include "Internal/NodeMap.h"
#include "Internal/StageLog.h"
#include "Internal/OneGenImpl.h"
#include "Internal/FramePayload.h"
#include "Internal/FixedBufferSink.h"
#include "Internal/PinnedAcquisition.h"
#include "Internal/CoordinateFormat.h"
#include "Internal/Scan3dGeometry.h"

#include <GenApi/GenApi.h>
#include <GenApi/ChunkAdapterGeneric.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <set>
#include <thread>
#include <utility>

namespace onegen {
namespace {

constexpr std::size_t acquisition_buffer_count = 10;
constexpr std::uint64_t acquisition_timeout_ms = 10000;

class BufferRequeue final {
public:
  BufferRequeue(Gentl* gentl, GenTL::DS_HANDLE stream, GenTL::BUFFER_HANDLE buffer)
      : gentl_(gentl), stream_(stream), buffer_(buffer) {}
  ~BufferRequeue() { if (gentl_ && buffer_) gentl_->DSQueueBuffer(stream_, buffer_); }

  /** Requeues once and disarms the guard; a repeat call is a no-op. */
  GenTL::GC_ERROR requeue() noexcept {
    if (!gentl_ || !buffer_) return GenTL::GC_ERR_SUCCESS;
    auto* const gentl = gentl_;
    const auto stream = stream_;
    const auto buffer = buffer_;
    gentl_ = nullptr;
    buffer_ = nullptr;
    return gentl->DSQueueBuffer(stream, buffer);
  }

private:
  Gentl* gentl_ = nullptr;
  GenTL::DS_HANDLE stream_ = nullptr;
  GenTL::BUFFER_HANDLE buffer_ = nullptr;
};

std::optional<std::uint64_t> generic_optional_buffer_info(Gentl* g, GenTL::DS_HANDLE hds,
                                                         GenTL::BUFFER_HANDLE b,
                                                         GenTL::BUFFER_INFO_CMD cmd) {
  unsigned char raw[16] = {};
  size_t n = sizeof(raw);
  GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
  if (!g || g->DSGetBufferInfo(hds, b, cmd, &t, raw, &n) != GenTL::GC_ERR_SUCCESS)
    return std::nullopt;
  switch (t) {
    case GenTL::INFO_DATATYPE_BOOL8:
      return static_cast<std::uint64_t>(raw[0] != 0);
    case GenTL::INFO_DATATYPE_INT16:
    case GenTL::INFO_DATATYPE_UINT16: {
      std::uint16_t v = 0;
      std::memcpy(&v, raw, sizeof(v));
      return v;
    }
    case GenTL::INFO_DATATYPE_INT32:
    case GenTL::INFO_DATATYPE_UINT32: {
      std::uint32_t v = 0;
      std::memcpy(&v, raw, sizeof(v));
      return v;
    }
    case GenTL::INFO_DATATYPE_INT64:
    case GenTL::INFO_DATATYPE_UINT64:
    case GenTL::INFO_DATATYPE_SIZET:
    case GenTL::INFO_DATATYPE_PTR: {
      std::uint64_t v = 0;
      std::memcpy(&v, raw, n < 8 ? n : 8);
      return v;
    }
    default:
      return std::nullopt;
  }
}

/** @brief Reads one exact GenTL integer metadata fact; pointers, booleans and short/padded results are invalid. */
std::optional<std::uint64_t> optional_numeric_buffer_info(Gentl* g, GenTL::DS_HANDLE hds,
                                                          GenTL::BUFFER_HANDLE b,
                                                          GenTL::BUFFER_INFO_CMD cmd) {
  unsigned char raw[16] = {};
  size_t n = sizeof(raw);
  GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
  if (!g || g->DSGetBufferInfo(hds, b, cmd, &t, raw, &n) != GenTL::GC_ERR_SUCCESS)
    return std::nullopt;
  if (n == 0 || n > sizeof(raw)) return std::nullopt;
  const auto copyUnsigned = [&](const std::size_t expected) -> std::optional<std::uint64_t> {
    if (n != expected) return std::nullopt;
    std::uint64_t value = 0;
    std::memcpy(&value, raw, n);
    return value;
  };
  const auto copySigned = [&](const std::size_t expected) -> std::optional<std::uint64_t> {
    if (n != expected) return std::nullopt;
    std::int64_t value = 0;
    std::memcpy(&value, raw, n);
    if (value < 0) return std::nullopt;
    return static_cast<std::uint64_t>(value);
  };
  switch (t) {
    case GenTL::INFO_DATATYPE_INT16: return copySigned(sizeof(std::int16_t));
    case GenTL::INFO_DATATYPE_UINT16: return copyUnsigned(sizeof(std::uint16_t));
    case GenTL::INFO_DATATYPE_INT32: return copySigned(sizeof(std::int32_t));
    case GenTL::INFO_DATATYPE_UINT32: return copyUnsigned(sizeof(std::uint32_t));
    case GenTL::INFO_DATATYPE_INT64: return copySigned(sizeof(std::int64_t));
    case GenTL::INFO_DATATYPE_UINT64: return copyUnsigned(sizeof(std::uint64_t));
    case GenTL::INFO_DATATYPE_SIZET: return copyUnsigned(sizeof(std::size_t));
    case GenTL::INFO_DATATYPE_PTRDIFF: return copySigned(sizeof(std::ptrdiff_t));
    default: return std::nullopt;
  }
}

std::uint64_t buffer_info(Gentl* g, GenTL::DS_HANDLE hds, GenTL::BUFFER_HANDLE b,
                          GenTL::BUFFER_INFO_CMD cmd) {
  return generic_optional_buffer_info(g, hds, b, cmd).value_or(0);
}

void try_execute(NodeMap& map, const char* name) {
  auto node = map.find(name);
  if (!node.valid() || !node.is_writable()) return;
  try {
    node.execute();
  } catch (...) {
  }
}

void try_set_bool(NodeMap& map, const char* name, bool value) {
  auto node = map.find(name);
  if (!node.valid() || node.kind() != NodeKind::Boolean || !node.is_writable()) return;
  try {
    node.set_bool(value);
  } catch (...) {
  }
}

void try_set_int(NodeMap& map, const char* name, std::int64_t value) {
  auto node = map.find(name);
  if (!node.valid() || node.kind() != NodeKind::Integer || !node.is_writable()) return;
  try {
    const auto lo = node.int_min();
    const auto hi = node.int_max();
    if (hi >= lo) {
      if (value > hi) value = hi;
      if (value < lo) value = lo;
    }
    node.set_int(value);
  } catch (...) {
  }
}

std::uint64_t stream_info_u64(Gentl* g, GenTL::DS_HANDLE hds, GenTL::STREAM_INFO_CMD cmd) {
  unsigned char raw[16] = {};
  size_t n = sizeof(raw);
  GenTL::INFO_DATATYPE type = GenTL::INFO_DATATYPE_UNKNOWN;
  if (!g || g->DSGetInfo(hds, cmd, &type, raw, &n) != GenTL::GC_ERR_SUCCESS) return 0;
  std::uint64_t value = 0;
  std::memcpy(&value, raw, n < sizeof(value) ? n : sizeof(value));
  return value;
}

std::string readable_category(NodeMap& map, const char* name) {
  auto category = map.find(name);
  if (!category.valid() || category.kind() != NodeKind::Category) return {};
  std::string out;
  for (const auto& child : category.children()) {
    if (!child.is_readable()) continue;
    std::string text;
    try {
      text = child.value_text();
    } catch (...) {
      continue;
    }
    if (text.empty()) continue;
    if (!out.empty()) out += ", ";
    out += child.name() + '=' + text;
  }
  return out;
}

std::string incomplete_error(Gentl* g, GenTL::DS_HANDLE hds, const Frame::BufferInfo& info,
                             NodeMap& stream, std::uint64_t width, std::uint64_t height,
                             std::uint64_t pixel_format, std::uint64_t frame_id) {
  std::ostringstream out;
  out << "grab: producer marked buffer incomplete; PFNC 0x" << std::hex << pixel_format
      << std::dec << ", " << width << 'x' << height << ", frame " << frame_id
      << "; buffer{capacity=" << info.capacity << ", filled=" << info.size_filled
      << ", data=" << info.data_size << ", deliveredHeight=" << info.delivered_image_height
      << ", imageOffset=" << info.image_offset << ", yPadding=" << info.y_padding
      << ", imagePresent=" << info.image_present << ", chunk=" << info.contains_chunk_data
      << "}; stream{delivered=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_DELIVERED)
      << ", underrun=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_UNDERRUN)
      << ", announced=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_ANNOUNCED)
      << ", queued=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_QUEUED)
      << ", started=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_STARTED)
      << ", await=" << stream_info_u64(g, hds, GenTL::STREAM_INFO_NUM_AWAIT_DELIVERY) << '}';
  auto stats = readable_category(stream, "Statistic");
  if (stats.empty()) stats = readable_category(stream, "Statistics");
  if (!stats.empty()) out << "; " << stats;
  return out.str();
}

std::uint64_t part_info(Gentl* g, GenTL::DS_HANDLE hds, GenTL::BUFFER_HANDLE b,
                        std::uint32_t part, GenTL::BUFFER_PART_INFO_CMD cmd) {
  unsigned char raw[16] = {};
  size_t n = sizeof(raw);
  GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
  if (!g || !g->DSGetBufferPartInfo ||
      g->DSGetBufferPartInfo(hds, b, part, cmd, &t, raw, &n) != GenTL::GC_ERR_SUCCESS)
    return 0;
  std::uint64_t value = 0;
  std::memcpy(&value, raw, n < sizeof(value) ? n : sizeof(value));
  return value;
}


}  // namespace

struct Camera::Impl {
  OneGen* owner = nullptr;
  DeviceInfo info;
  bool opened = false;
  std::atomic<bool> live{false};
  std::atomic<bool> stop_live{false};
  std::thread live_thread;
  FrameFn on_frame;
  ErrorFn on_error;
  LiveEndedFn on_live_ended;
  std::shared_ptr<detail::DirectFrameSink> direct_sink;
  std::shared_ptr<detail::FixedBufferSink> fixed_sink;
  std::mutex callback_mu;

  struct FixedStreamState {
    Gentl* gentl = nullptr;
    GenTL::DS_HANDLE stream = nullptr;
    std::vector<GenTL::BUFFER_HANDLE> handles;
    std::vector<void*> bases;
    std::size_t buffer_bytes = 0;
    std::mutex mu;
    bool active = true;
    std::shared_ptr<detail::FixedBufferSink> sink;
  };
  std::shared_ptr<FixedStreamState> fixed_state;

  Gentl* g = nullptr;
  GenTL::IF_HANDLE hif = nullptr;
  GenTL::DEV_HANDLE hdev = nullptr;
  GenTL::PORT_HANDLE hport = nullptr;
  GenTL::DS_HANDLE hds = nullptr;
  GenTL::EVENT_HANDLE hev = nullptr;
  size_t nbuf = 0;
  NodeMap features;
  NodeMap stream_features;
  NodeMap interface_features;
  NodeMap device_features;
  NodeMap system_features;
  std::mutex acq_mu;
  std::string open_key;
  std::uint32_t stream_index = 0;
  /** Read at open, because it cannot change; zero when the producer does not report it. */
  std::uint64_t timestamp_frequency = 0;
  std::string stream_id;
  std::optional<Frame::Scan3dGeometry> scan3d_geometry;
  std::vector<Frame::ComponentIdentity> components;
  std::size_t buffer_capacity = 0;
  bool acquiring = false;
  /** Why the last acquisition did not end cleanly. stop() reports it once. */
  std::string stop_error;
  /** The producer did not end the acquisition, so the next one needs a newly opened stream. */
  bool stream_stuck = false;
  struct FeatureEvent {
    GenTL::EVENT_HANDLE event;
    GenTL::PORT_HANDLE module;
    NodeMap* map;
    GenTL::EVENT_TYPE type;
    std::vector<std::uint8_t> bytes;
  };
  std::vector<FeatureEvent> feature_events;
  std::set<std::pair<GenTL::PORT_HANDLE, GenTL::EVENT_TYPE>> attempted_events;
  /** Unregisters feature events before their producer module is closed. */
  void clear_feature_events(GenTL::PORT_HANDLE module = nullptr) {
    for (auto it = feature_events.begin(); it != feature_events.end();) {
      if (!module || it->module == module) {
        g->GCUnregisterEvent(it->module, it->type);
        it = feature_events.erase(it);
      } else ++it;
    }
    for (auto it = attempted_events.begin(); it != attempted_events.end();)
      if (!module || it->first == module) it = attempted_events.erase(it);
      else ++it;
  }

  void release_stream();
  /** Ends the acquisition with its whole cleanup. Returns what failed; empty after a clean end. */
  std::string stop_acquisition();
  /** True when the producer reports that it has no access to the opened camera any more. */
  bool no_access();
  /** Reads the register that every camera standard puts at address 0, past the GenApi caches. */
  GenTL::GC_ERROR ask();
  /** The camera answered ask() when it was opened or later, so silence means that it is gone. */
  bool answered = false;
  /** Reads in a row without an answer, and when the first of them ended. */
  int silent_reads = 0;
  std::chrono::steady_clock::time_point silent_since;
  /** Set by Camera::lost(). Atomic because a stop on another thread asks for it. */
  std::atomic<bool> lost{false};
  void open_stream_handle();
  bool try_prepare_fixed_stream(const std::shared_ptr<detail::FixedBufferSink>& sink);
  void revoke_fixed_buffers(bool allow_release_on_close = false);
  void prepare_stream();
  void start_stream(uint64_t n_frames, bool allow_fixed = false);
  std::size_t payload_size();
  Frame grab_one(uint64_t timeout_ms);
  detail::AcquisitionContext context();
  bool try_trigger();
  void set_locked(int64_t v);
  void snapshot_scan3d_geometry();
  /** Loads one module while forwarding diagnostics through the installed error callback. */
  void load_module(NodeMap& map, Gentl& gentl, GenTL::PORT_HANDLE port,
                   std::string_view module) {
    load_remote_nodemap(map, gentl, port, module, [this](std::string_view message) {
      ErrorFn callback;
      { std::lock_guard lock(callback_mu); callback = on_error; }
      if (callback) callback(message);
    });
  }
};

Camera::Camera(OneGen* owner) : impl_(std::make_unique<Impl>()) { impl_->owner = owner; }

Camera::~Camera() {
  try {
    close();
  } catch (...) {
  }
}

bool Camera::is_open() const { return impl_->opened; }
bool Camera::is_live() const { return impl_->live.load(); }
bool Camera::is_acquiring() const {
  std::lock_guard<std::mutex> lock(impl_->acq_mu);
  return impl_->acquiring;
}
std::size_t Camera::payload_size() {
  if (!impl_->opened) throw Error("payload_size: camera not open");
  impl_->prepare_stream();
  return impl_->payload_size();
}
const DeviceInfo& Camera::info() const { return impl_->info; }
NodeMap& Camera::features() {
  return impl_->features.empty() ? impl_->device_features : impl_->features;
}
NodeMap& Camera::features(const Module module) {
  switch (module) {
    case Module::Interface: return impl_->interface_features;
    case Module::Device: return impl_->device_features;
    case Module::DataStream: return impl_->stream_features;
    case Module::RemoteDevice: return impl_->features;
    case Module::System: return impl_->system_features;
  }
  return impl_->features;
}

std::vector<DataStreamInfo> Camera::data_streams() const {
  if (!impl_->opened || !impl_->g) throw Error("data_streams: camera not open");
  std::uint32_t count = 0;
  impl_->g->check(impl_->g->DevGetNumDataStreams(impl_->hdev, &count), "DevGetNumDataStreams");
  std::vector<DataStreamInfo> streams;
  streams.reserve(count);
  for (std::uint32_t index = 0; index < count; ++index) {
    char id[256] = {};
    size_t size = sizeof(id);
    impl_->g->check(impl_->g->DevGetDataStreamID(impl_->hdev, index, id, &size),
                    "DevGetDataStreamID");
    streams.push_back({index, id});
  }
  return streams;
}

void Camera::select_data_stream(const std::uint32_t index) {
  std::lock_guard<std::mutex> lock(impl_->acq_mu);
  if (impl_->live || impl_->acquiring) throw Error("select_data_stream: acquisition is active");
  const auto streams = data_streams();
  if (index >= streams.size()) throw Error("select_data_stream: index out of range");
  if (index == impl_->stream_index) return;
  impl_->release_stream();
  impl_->stream_index = index;
  impl_->stream_id = streams[index].id;
}

std::uint32_t Camera::selected_data_stream() const {
  std::lock_guard<std::mutex> lock(impl_->acq_mu);
  return impl_->stream_index;
}

void Camera::set_frame_callback(FrameFn cb) {
  std::lock_guard<std::mutex> lk(impl_->callback_mu);
  impl_->on_frame = std::move(cb);
}

void Camera::poll_features(std::int64_t elapsed_ms) {
  if (!impl_->opened) return;
  for (auto* map : {&impl_->features, &impl_->stream_features, &impl_->device_features,
                   &impl_->interface_features, &impl_->system_features}) map->poll(elapsed_ms);
  auto& g = *impl_->g;
  if (!g.EventGetInfo || !g.EventGetDataInfo) return;
  const auto register_event = [&](GenTL::PORT_HANDLE module, NodeMap& map, GenTL::EVENT_TYPE type) {
    if (!module || map.empty() || !impl_->attempted_events.emplace(module, type).second) return;
    GenTL::EVENT_HANDLE event = nullptr;
    if (g.GCRegisterEvent(module, type, &event) != GenTL::GC_ERR_SUCCESS) return;
    std::size_t maximum = 0, size = sizeof(maximum);
    GenTL::INFO_DATATYPE datatype = GenTL::INFO_DATATYPE_UNKNOWN;
    if (g.EventGetInfo(event, GenTL::EVENT_SIZE_MAX, &datatype, &maximum, &size) != GenTL::GC_ERR_SUCCESS
        || !maximum || maximum > 1024U * 1024U) {
      g.GCUnregisterEvent(module, type);
      return;
    }
    impl_->feature_events.push_back({event, module, &map, type, std::vector<std::uint8_t>(maximum)});
  };
  for (const auto& entry : {std::pair{g.tl, &impl_->system_features},
                           std::pair{impl_->hif, &impl_->interface_features},
                           std::pair{impl_->hdev, &impl_->device_features},
                           std::pair{impl_->hds, &impl_->stream_features}}) {
    register_event(entry.first, *entry.second, GenTL::EVENT_FEATURE_INVALIDATE);
    register_event(entry.first, *entry.second, GenTL::EVENT_MODULE);
  }
  register_event(impl_->hdev, impl_->features, GenTL::EVENT_REMOTE_DEVICE);
  for (auto& event : impl_->feature_events) {
    // Bound each drain so producer event floods cannot starve acquisition commands.
    for (int count = 0; count < 32; ++count) {
      std::size_t size = event.bytes.size();
      const auto received = g.EventGetData(event.event, event.bytes.data(), &size, 0);
      if (received == GenTL::GC_ERR_TIMEOUT) break;
      g.check(received, "EventGetData(feature)");
      if (size > event.bytes.size()) throw Error("Feature event exceeds registered size");
      GenTL::INFO_DATATYPE datatype = GenTL::INFO_DATATYPE_UNKNOWN;
      if (event.type == GenTL::EVENT_FEATURE_INVALIDATE) {
        std::vector<char> name(65537, 0);
        std::size_t name_size = name.size() - 1;
        g.check(g.EventGetDataInfo(event.event, event.bytes.data(), size, GenTL::EVENT_DATA_ID,
                                  &datatype, name.data(), &name_size), "EventGetDataInfo(feature name)");
        if (datatype != GenTL::INFO_DATATYPE_STRING || name_size > 65536)
          throw Error("Feature invalidation event has an invalid identifier");
        // A single dead-channel node must not abort the whole drain or unwind
        // through the producer event frame; skip it and keep draining.
        try { event.map->invalidate(name.data()); } catch (...) {}
      } else {
        std::uint64_t id = 0;
        std::size_t id_size = sizeof(id);
        const auto id_result = g.EventGetDataInfo(event.event, event.bytes.data(), size, GenTL::EVENT_DATA_NUMID,
                                                &datatype, &id, &id_size);
        const bool numeric_id = id_result == GenTL::GC_ERR_SUCCESS
            && datatype == GenTL::INFO_DATATYPE_UINT64 && id_size == sizeof(id);
        std::string string_id;
        if (!numeric_id) {
          std::vector<char> name(65537, 0);
          std::size_t name_size = name.size() - 1;
          g.check(g.EventGetDataInfo(event.event, event.bytes.data(), size, GenTL::EVENT_DATA_ID,
                                    &datatype, name.data(), &name_size), "EventGetDataInfo(event string ID)");
          if (datatype != GenTL::INFO_DATATYPE_STRING || name_size > 65536)
            throw Error("Generic feature event has an invalid identifier");
          string_id = name.data();
        }
        std::size_t payload_size = 0;
        const auto payload_query = g.EventGetDataInfo(event.event, event.bytes.data(), size, GenTL::EVENT_DATA_VALUE,
                                                     &datatype, nullptr, &payload_size);
        if (payload_query != GenTL::GC_ERR_SUCCESS && payload_query != GenTL::GC_ERR_BUFFER_TOO_SMALL)
          g.check(payload_query, "EventGetDataInfo(event payload size)");
        if (payload_size > 1024U * 1024U) throw Error("Generic feature event payload exceeds 1 MiB");
        std::vector<std::uint8_t> payload(payload_size + 1);
        const auto capacity = payload_size;
        g.check(g.EventGetDataInfo(event.event, event.bytes.data(), size, GenTL::EVENT_DATA_VALUE,
                                  &datatype, payload.data(), &payload_size), "EventGetDataInfo(event payload)");
        if (payload_size > capacity) throw Error("Generic feature event payload is too large");
        payload.resize(payload_size);
        try {
          if (numeric_id) event.map->deliver_event(payload, id);
          else event.map->deliver_event(payload, string_id);
        } catch (...) {}
      }
    }
  }
}
void Camera::set_error_callback(ErrorFn cb) {
  std::lock_guard<std::mutex> lk(impl_->callback_mu);
  impl_->on_error = std::move(cb);
}

void Camera::set_live_ended_callback(LiveEndedFn cb) {
  std::lock_guard<std::mutex> lk(impl_->callback_mu);
  impl_->on_live_ended = std::move(cb);
}

void Camera::open(std::string_view query) {
  open_impl(query, {}, {});
}

void Camera::open(const DeviceInfo& device) {
  open_impl(device.id, device.cti_path, device.interface_id);
}

void Camera::open_impl(std::string_view query, std::string_view producer, std::string_view interface_id) {
  ConnectTiming timing("device-open");
  if (impl_->opened) throw Error("open: camera already open");
  auto* og = impl_->owner->impl_.get();
  std::lock_guard<std::recursive_mutex> lk(og->mu);
  if (og->producers.empty()) throw Error("open: no CTI loaded");

  // Open an enumerated ID directly; zero-timeout refresh can discard producer results.
  auto found = og->discovered;
  const auto in_scope = [&](const auto& device) {
    return (producer.empty() || device.info.cti_path == producer)
        && (interface_id.empty() || device.if_id == interface_id);
  };
  std::erase_if(found, [&](const auto& device) { return !in_scope(device); });
  if (std::none_of(found.begin(), found.end(), [&](const auto& device) { return device.info.id == query; })) {
    found = scan_devices(og->producers, 10000, interface_id, producer);
    std::erase_if(og->discovered, in_scope);
    og->discovered.insert(og->discovered.end(), found.begin(), found.end());
  }
  timing.mark("discovery-result-resolution");
  std::vector<DeviceInfo> infos;
  infos.reserve(found.size());
  for (auto& f : found) infos.push_back(f.info);
  const DeviceInfo& match = match_device(infos, query);

  FoundDevice* hit = nullptr;
  for (auto& f : found)
    if (f.info.id == match.id && f.info.cti_path == match.cti_path && f.if_id == match.interface_id) hit = &f;
  if (!hit) throw Error("open: match lost");

  const std::string key = hit->info.cti_path + '\0' + hit->if_id + '\0' + hit->info.id;
  if (og->open_keys.count(key)) throw Error("open: device already open: " + hit->info.id);

  auto& g = hit->producer->api;
  GenTL::IF_HANDLE hif = ensure_interface(*hit->producer, hit->if_id);
  // Network and USB Interfaces claim per camera before the Device opens.
  std::shared_ptr<void> camera_claim;
  const auto interfaceFacts = interface_info(*hit->producer, hit->if_id);
  if (interfaceClaimScope(interfaceFacts.tl_type) == InterfaceClaimScope::Camera && og->device_claim)
    camera_claim = og->device_claim(interfaceFacts, hit->info);

  GenTL::DEVICE_ACCESS_FLAGS modes[] = {GenTL::DEVICE_ACCESS_EXCLUSIVE,
                                        GenTL::DEVICE_ACCESS_CONTROL};
  GenTL::DEV_HANDLE hdev = nullptr;
  GenTL::GC_ERROR err = GenTL::GC_ERR_ERROR;
  for (auto m : modes) {
    err = g.IFOpenDevice(hif, hit->info.id.c_str(), m, &hdev);
    if (err == GenTL::GC_ERR_SUCCESS) break;
  }
  if (err != GenTL::GC_ERR_SUCCESS) {
    bool8_t ch = 0;
    g.check(g.IFUpdateDeviceList(hif, &ch, 10000), "IFUpdateDeviceList");
    for (auto m : modes) {
      err = g.IFOpenDevice(hif, hit->info.id.c_str(), m, &hdev);
      if (err == GenTL::GC_ERR_SUCCESS) break;
    }
  }
  if (err != GenTL::GC_ERR_SUCCESS) g.fail("IFOpenDevice", err);
  timing.mark("IFOpenDevice");

  try {
    try { impl_->load_module(impl_->system_features, g, g.tl, "System/TL"); } catch (...) {}
    timing.mark("System/TL-XML");
    try {
      GenTL::PORT_HANDLE interface_port = nullptr;
      const auto port = g.IFGetPort && g.IFGetPort(hif, &interface_port) == GenTL::GC_ERR_SUCCESS
              && interface_port
          ? interface_port : hif;
      impl_->load_module(impl_->interface_features, g, port, "Interface");
    } catch (...) {}
    timing.mark("Interface-XML");
    try { impl_->load_module(impl_->device_features, g, hdev, "Device"); } catch (...) {}
    timing.mark("Device-XML");
    GenTL::PORT_HANDLE hport = nullptr;
    if (g.DevGetPort(hdev, &hport) == GenTL::GC_ERR_SUCCESS) {
      try {
        impl_->load_module(impl_->features, g, hport, "Remote Device");
        impl_->hport = hport;
      } catch (...) {
        if (impl_->device_features.empty()) throw;
      }
    } else if (impl_->device_features.empty()) {
      throw Error("open: neither device nor remote-device node map is available");
    }
  } catch (...) {
    impl_->features.detach();
    impl_->device_features.detach();
    impl_->interface_features.detach();
    impl_->system_features.detach();
    g.DevClose(hdev);
    throw;
  }

  impl_->g = &g;
  timing.mark("Remote-Device-XML");
  impl_->hif = hif;
  impl_->hdev = hdev;
  impl_->info = hit->info;
  impl_->open_key = key;
  {
    GenTL::INFO_DATATYPE type = GenTL::INFO_DATATYPE_UNKNOWN;
    std::uint64_t frequency = 0;
    std::size_t size = sizeof(frequency);
    const bool reported = g.IFGetDeviceInfo(hif, impl_->info.id.c_str(), GenTL::DEVICE_INFO_TIMESTAMP_FREQUENCY,
                                            &type, &frequency, &size) == GenTL::GC_ERR_SUCCESS
        && type == GenTL::INFO_DATATYPE_UINT64 && size == sizeof(frequency);
    impl_->timestamp_frequency = reported ? frequency : 0;
  }
  // Now, or a camera that disappears right after this would look like one without the register.
  impl_->answered = impl_->ask() == GenTL::GC_ERR_SUCCESS;
  impl_->silent_reads = 0;
  impl_->lost = false;
  impl_->opened = true;
  og->open_keys.insert(key);
  if (camera_claim) hit->producer->camera_claims[key] = std::move(camera_claim);
  ++hit->producer->active_devices[hit->if_id];
  stage_log_debug(
      "device lifecycle: event=DeviceOpen device=%s interface=%s cti=%s interfaceDevices=%u",
      hit->info.id.c_str(), hit->if_id.c_str(), hit->info.cti_path.c_str(),
      hit->producer->active_devices[hit->if_id]);
}

bool Camera::Impl::try_trigger() {
  auto trigger = features.find("TriggerSoftware");
  if (!trigger.valid() || !trigger.is_writable()) return false;
  trigger.execute();
  return true;
}

void Camera::Impl::set_locked(int64_t v) {
  auto n = features.find("TLParamsLocked");
  if (n.valid() && n.is_writable()) n.set_int(v);
}

void Camera::Impl::snapshot_scan3d_geometry() {
  scan3d_geometry = read_scan3d_geometry(features, "");
  components.clear();
  auto selector = features.find("ComponentSelector");
  auto componentId = features.find("ComponentIDValue");
  if (!selector.is_readable() || !selector.is_writable()) return;
  const auto previous = selector.get_enum();
  try {
    for (const auto& name : selector.enum_entries()) {
      try {
        selector.set_enum(name);
        if (componentId.is_readable()) {
          const auto id = componentId.get_int();
          if (id >= 0) components.push_back({static_cast<std::uint64_t>(id), name});
        }
      } catch (...) { /* Unsupported entries do not identify a component. */ }
    }
  } catch (...) { components.clear(); }
  try {
    selector.set_enum(previous);
    if (selector.get_enum() != previous) throw Error("ComponentSelector restore mismatch");
  }
  catch (...) { throw Error("ComponentSelector could not be restored"); }
}

bool Camera::Impl::no_access() {
  GenTL::INFO_DATATYPE type = GenTL::INFO_DATATYPE_UNKNOWN;
  std::int32_t status = GenTL::DEVICE_ACCESS_STATUS_UNKNOWN;
  std::size_t size = sizeof(status);
  return g && hif
      && g->IFGetDeviceInfo(hif, info.id.c_str(), GenTL::DEVICE_INFO_ACCESS_STATUS, &type, &status,
                            &size) == GenTL::GC_ERR_SUCCESS
      && type == GenTL::INFO_DATATYPE_INT32 && size == sizeof(status)
      && status == GenTL::DEVICE_ACCESS_STATUS_NOACCESS;
}

GenTL::GC_ERROR Camera::Impl::ask() {
  std::uint32_t value = 0;
  std::size_t size = sizeof(value);
  return hport ? g->GCReadPort(hport, 0, &value, &size) : GenTL::GC_ERR_NOT_AVAILABLE;
}

bool Camera::lost() {
  auto& camera = *impl_;
  if (!camera.opened || camera.lost) return camera.lost;
  if (camera.no_access()) {
    camera.lost = true;
    return true;
  }
  // Producers may keep listing a camera that is gone and report it as open, so the camera itself
  // has to answer.
  const auto result = camera.ask();
  if (result == GenTL::GC_ERR_SUCCESS) camera.answered = true;
  if (result == GenTL::GC_ERR_SUCCESS || result == GenTL::GC_ERR_BUSY) {
    camera.silent_reads = 0;
    return false;
  }
  if (!camera.answered) return false;
  // One failed read may concern one transfer to a connected camera.
  const auto now = std::chrono::steady_clock::now();
  if (camera.silent_reads++ == 0) camera.silent_since = now;
  if (camera.silent_reads < 3 || now - camera.silent_since < std::chrono::seconds(3)) return false;
  stage_log_warning("camera lost: device=%s does not answer: error=%d", camera.info.id.c_str(),
                    static_cast<int>(result));
  camera.lost = true;
  return true;
}

std::string Camera::Impl::stop_acquisition() {
  ConnectTiming timing("acquisition-stop");
  stop_live = true;
  if (direct_sink) direct_sink->wake();
  if (g && hev) g->EventKill(hev);
  if (live_thread.joinable() && live_thread.get_id() != std::this_thread::get_id())
    live_thread.join();
  live = false;

  if (!g || !hds || !acquiring) return {};
  // Every step runs, whatever the ones before it did.
  std::string failures;
  const auto attempt = [&failures](const char* step, const auto& work) {
    std::string failure;
    try {
      work();
      return true;
    } catch (const std::exception& error) {
      failure = error.what();
    } catch (...) {
      failure = "unknown error";
    }
    if (!failures.empty()) failures += "; ";
    if (failure.find(step) == std::string::npos) failures += std::string(step) + ": ";
    failures += failure;
    return false;
  };
  attempt("AcquisitionStop", [this] {
    // A camera that ended a Single by itself may refuse the command.
    auto command = features.find("AcquisitionStop");
    if (command.valid() && command.is_writable()) command.execute();
  });
  const bool stopped = attempt("DSStopAcquisition", [this] {
    const auto result = g->DSStopAcquisition(hds, GenTL::ACQ_STOP_FLAGS_DEFAULT);
    // Producers answer RESOURCE_IN_USE when a counted acquisition has already ended.
    if (result != GenTL::GC_ERR_RESOURCE_IN_USE) g->check(result, "DSStopAcquisition");
  });
  timing.mark("AcquisitionStop-and-DSStopAcquisition");
  const bool flushed = attempt("DSFlushQueue", [this] {
    const auto mode = fixed_state ? GenTL::ACQ_QUEUE_ALL_DISCARD : GenTL::ACQ_QUEUE_ALL_TO_INPUT;
    g->check(g->DSFlushQueue(hds, mode), "DSFlushQueue");
  });
  timing.mark("DSFlushQueue");
  const bool unregistered = !hev || attempt("GCUnregisterEvent", [this] {
    g->check(g->GCUnregisterEvent(hds, GenTL::EVENT_NEW_BUFFER), "GCUnregisterEvent");
  });
  hev = nullptr;
  acquiring = false;
  stream_stuck = !stopped || !flushed || !unregistered;
  if (fixed_state) revoke_fixed_buffers(false);
  timing.mark("event-unregister");
  attempt("TLParamsLocked", [this] { set_locked(0); });
  timing.mark("unlock-parameters");
  if (failures.empty()) return failures;
  if (lost || no_access()) {
    stage_log_warning("acquisition stop: device=%s is not accessible any more: %s", info.id.c_str(),
                      failures.c_str());
    return {};
  }
  stage_log_warning("acquisition stop: device=%s: %s", info.id.c_str(), failures.c_str());
  return failures;
}

void Camera::Impl::release_stream() {
  (void)stop_acquisition();
  if (!g || !hds) return;
  clear_feature_events(hds);
  stream_features.detach();
  if (hev) {
    g->GCUnregisterEvent(hds, GenTL::EVENT_NEW_BUFFER);
    hev = nullptr;
  }
  g->DSFlushQueue(hds, GenTL::ACQ_QUEUE_ALL_DISCARD);
  if (fixed_state) {
    revoke_fixed_buffers(true);
  } else {
    for (size_t i = 0; i < nbuf; ++i) {
      GenTL::BUFFER_HANDLE b = nullptr;
      if (g->DSGetBufferID(hds, 0, &b) == GenTL::GC_ERR_SUCCESS)
        g->DSRevokeBuffer(hds, b, nullptr, nullptr);
    }
    nbuf = 0;
    buffer_capacity = 0;
  }
  g->DSClose(hds);
  hds = nullptr;
  if (fixed_state) {
    // Stream is now closed; release any retained consumer buffers safely.
    auto sink = std::move(fixed_state->sink);
    fixed_state.reset();
    if (sink) sink->release();
  }
  stream_stuck = false;
}

void Camera::Impl::revoke_fixed_buffers(const bool allow_release_on_close) {
  if (!fixed_state) return;
  {
    std::lock_guard<std::mutex> lock(fixed_state->mu);
    fixed_state->active = false;
  }
  bool all_revoked = true;
  if (g && hds) {
    g->DSFlushQueue(hds, GenTL::ACQ_QUEUE_ALL_DISCARD);
    for (auto& handle : fixed_state->handles) {
      if (!handle) continue;
      if (g->DSRevokeBuffer(hds, handle, nullptr, nullptr) == GenTL::GC_ERR_SUCCESS) {
        handle = nullptr;
      } else {
        all_revoked = false;
      }
    }
  }
  if (all_revoked || allow_release_on_close) {
    nbuf = 0;
    buffer_capacity = 0;
    auto sink = std::move(fixed_state->sink);
    fixed_state.reset();
    if (all_revoked && sink) sink->release();
    else if (!all_revoked && sink) {
      // Keep sink until DSClose in release_stream().
      fixed_state = std::make_shared<FixedStreamState>();
      fixed_state->active = false;
      fixed_state->sink = std::move(sink);
    }
  }
}

void Camera::close() {
  try {
    stop();
  } catch (const Error&) {
    // stop() finished its cleanup and logged the reason; closing ends the stream in any case.
  }
  if (!impl_->opened) return;
  auto* og = impl_->owner->impl_.get();
  std::lock_guard<std::recursive_mutex> lk(og->mu);
  impl_->release_stream();
  impl_->clear_feature_events();
  impl_->features.detach();
  impl_->stream_features.detach();
  impl_->device_features.detach();
  impl_->interface_features.detach();
  impl_->system_features.detach();
  if (impl_->g && impl_->hdev) impl_->g->DevClose(impl_->hdev);
  og->open_keys.erase(impl_->open_key);
  for (auto& producer : og->producers) if (producer->path.string() == impl_->info.cti_path) {
    producer->camera_claims.erase(impl_->open_key);
    auto& count = producer->active_devices[impl_->info.interface_id];
    if (count) --count;
    stage_log_debug(
        "device lifecycle: event=DeviceClose device=%s interface=%s cti=%s interfaceDevices=%u",
        impl_->info.id.c_str(), impl_->info.interface_id.c_str(), impl_->info.cti_path.c_str(), count);
  }
  impl_->hdev = nullptr;
  impl_->hif = nullptr;
  impl_->hport = nullptr;
  impl_->g = nullptr;
  impl_->opened = false;
  impl_->lost = false;
  impl_->info = {};
  impl_->stream_index = 0;
  impl_->stream_id.clear();
  impl_->open_key.clear();
}

void Camera::Impl::open_stream_handle() {
  if (hds) return;
  uint32_t ns = 0;
  g->check(g->DevGetNumDataStreams(hdev, &ns), "DevGetNumDataStreams");
  if (ns == 0) throw Error("no data streams");
  char dsid[256] = {};
  size_t dsn = sizeof(dsid);
  if (stream_index >= ns) throw Error("selected data stream is unavailable");
  g->check(g->DevGetDataStreamID(hdev, stream_index, dsid, &dsn), "DevGetDataStreamID");
  stream_id = dsid;
  g->check(g->DevOpenDataStream(hdev, dsid, &hds), "DevOpenDataStream");
  try { load_module(stream_features, *g, hds, "Data Stream"); } catch (...) {}
  try_set_bool(stream_features, "AutoPacketSize", true);
  try_execute(stream_features, "ProbePacketSize");
  try_set_bool(stream_features, "EnableResend", true);
  snapshot_scan3d_geometry();
}

bool Camera::Impl::try_prepare_fixed_stream(const std::shared_ptr<detail::FixedBufferSink>& sink) {
  if (!sink || !opened || !g || !g->DSAnnounceBuffer) return false;

  // Point C: announce consumer fixed buffers for every format (2D, packed, chunk, multipart).
  // Only GenTL producers lacking DSAnnounceBuffer, requiring alignment > 4096, or refusing
  // DSAnnounceBuffer/DSQueueBuffer fall back to producer-allocated buffers.
  // Always start from a clean stream when announcing consumer fixed buffers so no old
  // producer-allocated buffers remain mixed into the queue.
  if (hds && (nbuf > 0 || stream_stuck)) release_stream();
  open_stream_handle();

  std::size_t alignment = 1;
  {
    GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
    std::size_t sz = sizeof(alignment);
    if (g->DSGetInfo(hds, GenTL::STREAM_INFO_BUF_ALIGNMENT, &t, &alignment, &sz) != GenTL::GC_ERR_SUCCESS
        || alignment == 0) {
      alignment = 1;
    }
  }
  if (alignment > 4096U) return false;

  const std::size_t payload = payload_size();
  std::size_t min_buf = acquisition_buffer_count;
  {
    GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
    std::size_t sz = sizeof(min_buf);
    if (g->DSGetInfo(hds, GenTL::STREAM_INFO_BUF_ANNOUNCE_MIN, &t, &min_buf, &sz)
        != GenTL::GC_ERR_SUCCESS) {
      min_buf = acquisition_buffer_count;
    }
    if (min_buf < acquisition_buffer_count) min_buf = acquisition_buffer_count;
  }

  auto state = std::make_shared<FixedStreamState>();
  state->gentl = g;
  state->stream = hds;
  state->sink = sink;

  std::weak_ptr<FixedStreamState> weak_state(state);
  auto acquired = sink->acquire(payload, min_buf, [weak_state](const std::size_t index) {
    const auto live = weak_state.lock();
    if (!live) return;
    std::lock_guard<std::mutex> lock(live->mu);
    if (!live->active || !live->gentl || !live->stream || index >= live->handles.size()) return;
    if (!live->handles[index]) return;
    (void)live->gentl->DSQueueBuffer(live->stream, live->handles[index]);
  });

  if (acquired.buffers.empty() || acquired.buffers.size() < min_buf || acquired.bytes < payload) {
    if (!acquired.buffers.empty()) sink->release();
    return false;
  }

  // Verify alignment of every fixed buffer before announcing any to the producer.
  for (void* const ptr : acquired.buffers) {
    if (!ptr || (reinterpret_cast<std::uintptr_t>(ptr) % alignment) != 0U) {
      sink->release();
      return false;
    }
  }

  try_set_int(stream_features, "MaxNumBuffer", static_cast<std::int64_t>(acquired.buffers.size()));
  state->buffer_bytes = acquired.bytes;
  state->bases = acquired.buffers;
  state->handles.assign(acquired.buffers.size(), nullptr);

  bool ok = true;
  for (std::size_t i = 0; i < acquired.buffers.size(); ++i) {
    GenTL::BUFFER_HANDLE handle = nullptr;
    void* const user_tag = reinterpret_cast<void*>(static_cast<std::uintptr_t>(i) + 1U);
    if (g->DSAnnounceBuffer(hds, acquired.buffers[i], acquired.bytes, user_tag, &handle)
            != GenTL::GC_ERR_SUCCESS
        || !handle) {
      ok = false;
      break;
    }
    state->handles[i] = handle;
    if (g->DSQueueBuffer(hds, handle) != GenTL::GC_ERR_SUCCESS) {
      ok = false;
      break;
    }
  }

  if (!ok) {
    {
      std::lock_guard<std::mutex> lock(state->mu);
      state->active = false;
    }
    g->DSFlushQueue(hds, GenTL::ACQ_QUEUE_ALL_DISCARD);
    for (auto& handle : state->handles) {
      if (handle) g->DSRevokeBuffer(hds, handle, nullptr, nullptr);
      handle = nullptr;
    }
    state->sink.reset();
    sink->release();
    // Producer refused external buffers: fall back silently to producer-allocated buffers.
    return false;
  }

  fixed_state = std::move(state);
  nbuf = fixed_state->handles.size();
  buffer_capacity = acquired.bytes;
  return true;
}

void Camera::Impl::prepare_stream() {
  ConnectTiming timing("stream-prepare");
  if (!opened || !g) throw Error("stream: camera not open");
  if (stream_stuck && !acquiring) release_stream();
  if (hds && nbuf > 0) return;

  open_stream_handle();
  timing.mark("DevOpenDataStream-and-settings");
  try_set_int(stream_features, "MaxNumBuffer",
              static_cast<std::int64_t>(acquisition_buffer_count));

  const auto payload = payload_size();
  buffer_capacity = payload;
  timing.mark("stream-settings-geometry-payload");

  size_t min_buf = acquisition_buffer_count;
  GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
  size_t sz = sizeof(min_buf);
  if (g->DSGetInfo(hds, GenTL::STREAM_INFO_BUF_ANNOUNCE_MIN, &t, &min_buf, &sz) !=
      GenTL::GC_ERR_SUCCESS)
    min_buf = acquisition_buffer_count;
  if (min_buf < acquisition_buffer_count) min_buf = acquisition_buffer_count;
  auto max_buf = stream_features.find("MaxNumBuffer");
  if (max_buf.valid() && max_buf.is_readable()) {
    try {
      const auto cap = static_cast<std::size_t>(max_buf.get_int());
      if (cap && cap < min_buf) min_buf = cap;
    } catch (...) {
    }
  }

  nbuf = min_buf;
  for (size_t i = 0; i < nbuf; ++i) {
    GenTL::BUFFER_HANDLE b = nullptr;
    g->check(g->DSAllocAndAnnounceBuffer(hds, payload, nullptr, &b), "DSAllocAndAnnounceBuffer");
    try { g->check(g->DSQueueBuffer(hds, b), "DSQueueBuffer"); }
    catch (const Error& error) {
      // Preserve the producer error before any diagnostic query replaces its last-error slot.
      const auto observed_mode = [this](const char* name) {
        try {
          const auto mode = features.find(name);
          if (mode.valid() && mode.kind() == NodeKind::Enumeration && mode.is_readable())
            return mode.get_enum();
        } catch (...) { /* Observation must not replace the queue failure. */ }
        return std::string("unknown");
      };
      throw Error(std::string(error.what()) + " payload=" + std::to_string(payload) + " index=" + std::to_string(i)
                  + " count=" + std::to_string(nbuf) + " announced=" + std::to_string(buffer_info(g, hds, b, GenTL::BUFFER_INFO_SIZE))
                  + " stream=" + stream_id + " streamingMode=" + observed_mode("GevStreamingMode")
                  + " genDC=" + observed_mode("GenDCStreamingStatus"));
    }
  }
  timing.mark("buffer-allocation-and-queue");

}

std::size_t Camera::Impl::payload_size() {
  size_t payload = 0;
  GenTL::INFO_DATATYPE t = GenTL::INFO_DATATYPE_UNKNOWN;
  size_t sz = sizeof(payload);
  bool8_t defines = 0;
  size_t bsz = sizeof(defines);
  if (g->DSGetInfo(hds, GenTL::STREAM_INFO_DEFINES_PAYLOADSIZE, &t, &defines, &bsz) ==
          GenTL::GC_ERR_SUCCESS &&
      defines) {
    g->DSGetInfo(hds, GenTL::STREAM_INFO_PAYLOAD_SIZE, &t, &payload, &sz);
  }
  if (payload == 0) {
    auto p = features.find("PayloadSize");
    if (p.valid() && p.is_readable()) payload = static_cast<size_t>(p.get_int());
  }
  if (payload == 0) throw Error("stream payload size is unavailable");
  return payload;
}

void Camera::Impl::start_stream(uint64_t n_frames, const bool allow_fixed) {
  stop_error.clear();
  bool announced_fixed = false;
  if (allow_fixed && fixed_sink) {
    announced_fixed = try_prepare_fixed_stream(fixed_sink);
  }
  if (!announced_fixed) {
    if (fixed_state) revoke_fixed_buffers(false);
    prepare_stream();
    if (payload_size() > buffer_capacity) {
      release_stream();
      prepare_stream();
    }
  }
  snapshot_scan3d_geometry();
  set_locked(1);
  try {
    g->check(g->GCRegisterEvent(hds, GenTL::EVENT_NEW_BUFFER, &hev), "GCRegisterEvent");
    g->check(g->DSStartAcquisition(hds, GenTL::ACQ_START_FLAGS_DEFAULT, n_frames),
             "DSStartAcquisition");
    acquiring = true;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(acquisition_timeout_ms);
    while (true) {
      bool8_t grabbing = 0;
      GenTL::INFO_DATATYPE type = GenTL::INFO_DATATYPE_UNKNOWN;
      size_t size = sizeof(grabbing);
      if (g->DSGetInfo(hds, GenTL::STREAM_INFO_IS_GRABBING, &type, &grabbing, &size)
          != GenTL::GC_ERR_SUCCESS || grabbing)
        break;
      if (std::chrono::steady_clock::now() >= deadline)
        throw Error("DSStartAcquisition: stream did not enter grabbing state");
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto acquisition_start = features.find("AcquisitionStart");
    if (acquisition_start.valid()) acquisition_start.execute();
  } catch (...) {
    // The reason of the failed start is the one to report.
    (void)stop_acquisition();
    if (hev) {
      g->GCUnregisterEvent(hds, GenTL::EVENT_NEW_BUFFER);
      hev = nullptr;
    }
    try {
      set_locked(0);
    } catch (...) {
    }
    throw;
  }
}

detail::AcquisitionContext Camera::Impl::context() {
  detail::AcquisitionContext out;
  out.gentl = g;
  out.stream = hds;
  out.new_buffer_event = hev;
  out.features = &features;
  out.stream_features = &stream_features;
  out.stream_index = stream_index;
  out.stream_id = &stream_id;
  out.scan3d_geometry = &scan3d_geometry;
  out.components = &components;
  out.timestamp_frequency = timestamp_frequency;
  return out;
}

namespace detail {
void set_direct_frame_sink(Camera& camera, std::shared_ptr<DirectFrameSink> sink) {
  std::lock_guard<std::mutex> lock(camera.impl_->acq_mu);
  camera.impl_->direct_sink = std::move(sink);
}
void set_fixed_buffer_sink(Camera& camera, std::shared_ptr<FixedBufferSink> sink) {
  std::lock_guard<std::mutex> lock(camera.impl_->acq_mu);
  camera.impl_->fixed_sink = std::move(sink);
}
}  // namespace detail

Frame Camera::Impl::grab_one(uint64_t timeout_ms) {
  return detail::grab_owned(context(), timeout_ms);
}

namespace detail {
namespace {

void grab_owned_visit(void* user, PinnedBuffer& buffer) {
  auto& metadata = buffer.metadata();
  if (!metadata.parts.empty()) {
    const auto parts = buffer.parts();
    for (std::size_t index = 0; index < parts.size() && index < metadata.parts.size(); ++index)
      metadata.parts[index].payload.assign(parts[index].base,
                                           parts[index].base + parts[index].size);
  } else {
    const auto transport = buffer.transport();
    copy_single_payload(metadata, transport.data(), transport.size());
  }
  *static_cast<Frame*>(user) = std::move(metadata);
}

struct BorrowedState {
  FrameDestination destination;
  BorrowedGrabResult result;
};

void grab_borrowed_visit(void* user, PinnedBuffer& buffer) {
  auto& state = *static_cast<BorrowedState*>(user);
  if (buffer.borrowable()) {
    const BorrowedFrameView view(buffer.metadata(), buffer.transport());
    state.result.write = write_frame(view, state.destination);
  }
  state.result.metadata = std::move(buffer.metadata());
}

void convert_owned(PinnedBuffer& buffer, Frame& frame) {
  auto& metadata = buffer.metadata();
  if (!metadata.parts.empty()) {
    const auto parts = buffer.parts();
    for (std::size_t index = 0; index < parts.size() && index < metadata.parts.size(); ++index)
      metadata.parts[index].payload.assign(parts[index].base,
                                           parts[index].base + parts[index].size);
  } else {
    const auto transport = buffer.transport();
    copy_single_payload(metadata, transport.data(), transport.size());
  }
  frame = std::move(metadata);
}

FallbackReason non_borrowable_reason(const PinnedBuffer& buffer) {
  const auto& metadata = buffer.metadata();
  if (metadata.payload_type == GenTL::PAYLOAD_TYPE_JPEG) return FallbackReason::Jpeg;
  if (metadata.payload_type != GenTL::PAYLOAD_TYPE_IMAGE)
    return FallbackReason::NonImagePayload;
  if (metadata.buffer_info.contains_chunk_data || !metadata.chunks.empty())
    return FallbackReason::ChunkData;
  if (!metadata.parts.empty()) return FallbackReason::MultiPart;
  return FallbackReason::NonImagePayload;
}

struct DirectState {
  DirectFrameSink* sink = nullptr;
  FrameDestination destination;
  DirectAcquisition result;
};

void direct_or_owned_visit(void* user, PinnedBuffer& buffer) {
  auto& state = *static_cast<DirectState*>(user);
  auto& metadata = buffer.metadata();
  const auto fallback = [&](FallbackReason reason) {
    convert_owned(buffer, state.result.frame);
    state.result.status = DirectStatus::OwnedFallback;
    state.result.reason = reason;
  };

  if (!buffer.borrowable()) {
    fallback(non_borrowable_reason(buffer));
    return;
  }
  if (metadata.buffer_info.incomplete) {
    fallback(FallbackReason::Incomplete);
    return;
  }
  const auto transport = buffer.transport();
  const auto check = check_direct_image(metadata, transport);
  // A transport extent that disagrees with the declared layout is fitted on the owned path.
  if (check.verdict == LayoutVerdict::Malformed) {
    fallback(FallbackReason::Malformed);
    return;
  }
  if (check.verdict == LayoutVerdict::Fallback) {
    fallback(check.reason);
    return;
  }
  if (state.sink) {
    const auto gate = state.sink->metadata_gate(metadata);
    if (gate != FallbackReason::None) {
      fallback(gate);
      return;
    }
  }
  if (check.span.bytes() > state.destination.bytes.size()) {
    state.result.status = DirectStatus::CapacityFailure;
    state.result.required_bytes = check.span.bytes();
    state.result.frame = std::move(metadata);
    return;
  }

  const auto write = write_checked(check.span, transport, state.destination);
  if (write.status == FrameWriteStatus::Written) {
    state.result.status = DirectStatus::SharedReady;
    state.result.used_bytes = write.used_bytes;
    state.result.required_bytes = write.required_bytes;
    state.result.frame = std::move(metadata);
    return;
  }
  state.result.status = DirectStatus::CapacityFailure;
  state.result.required_bytes = write.required_bytes;
  state.result.frame = std::move(metadata);
}

class ReservationGuard {
public:
  ReservationGuard(DirectFrameSink& sink, const DirectReservation& reservation) noexcept
      : sink_(&sink), reservation_(reservation) {}
  ~ReservationGuard() {
    if (armed_) sink_->cancel(reservation_, cause_);
  }
  ReservationGuard(const ReservationGuard&) = delete;
  ReservationGuard& operator=(const ReservationGuard&) = delete;

  void set_cause(CancelCause cause) noexcept { cause_ = cause; }
  void cancel_now(CancelCause cause) noexcept {
    cause_ = cause;
    if (armed_) {
      armed_ = false;
      sink_->cancel(reservation_, cause);
    }
  }
  void disarm() noexcept { armed_ = false; }

private:
  DirectFrameSink* sink_ = nullptr;
  DirectReservation reservation_;
  CancelCause cause_ = CancelCause::Exception;
  bool armed_ = true;
};

}  // namespace

DirectAcquisition acquire_into_or_owned(const AcquisitionContext& context, std::uint64_t timeout_ms,
                                        FrameDestination destination) {
  DirectState state;
  state.destination = destination;
  Frame scratch;
  with_pinned_buffer(context, timeout_ms, PinnedExtraction::DirectOrOwned, scratch,
                     [&](PinnedBuffer& buffer) { direct_or_owned_visit(&state, buffer); });
  return std::move(state.result);
}

void visit_pinned_buffer(const AcquisitionContext& context, std::uint64_t timeout_ms,
                         PinnedExtraction extraction, Frame& f, PinnedVisitFn visit,
                         void* user) {
  GenTL::EVENT_NEW_BUFFER_DATA data{};
  size_t size = sizeof(data);
  auto err = context.gentl->EventGetData(context.new_buffer_event, &data, &size, timeout_ms);
  if (err == GenTL::GC_ERR_TIMEOUT) throw Error("grab timeout");
  if (err != GenTL::GC_ERR_SUCCESS) context.gentl->fail("EventGetData", err);
  if (!data.BufferHandle) throw Error("grab: null buffer handle");
  BufferRequeue requeue(context.gentl, context.stream, data.BufferHandle);

  reset_reusable_frame(f);
  auto u64 = [&](GenTL::BUFFER_INFO_CMD cmd) {
    return buffer_info(context.gentl, context.stream, data.BufferHandle, cmd);
  };
  f.buffer_info.capacity = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_SIZE));
  f.buffer_info.size_filled = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_SIZE_FILLED));
  f.buffer_info.data_size = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_DATA_SIZE));
  f.buffer_info.image_offset = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_IMAGEOFFSET));
  f.buffer_info.y_padding = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_YPADDING));
  f.buffer_info.delivered_image_height = static_cast<std::uint32_t>(
      u64(GenTL::BUFFER_INFO_DELIVERED_IMAGEHEIGHT));
  f.buffer_info.incomplete = u64(GenTL::BUFFER_INFO_IS_INCOMPLETE) != 0;
  f.buffer_info.image_present = u64(GenTL::BUFFER_INFO_IMAGEPRESENT) != 0;
  f.buffer_info.contains_chunk_data = u64(GenTL::BUFFER_INFO_CONTAINS_CHUNKDATA) != 0;

  auto* base = reinterpret_cast<const std::uint8_t*>(static_cast<uintptr_t>(u64(GenTL::BUFFER_INFO_BASE)));
  const auto capacity = f.buffer_info.capacity;
  size_t filled = f.buffer_info.size_filled;
  if (filled == 0) filled = f.buffer_info.data_size;
  if (filled == 0 && (f.buffer_info.contains_chunk_data || f.buffer_info.incomplete))
    throw Error("grab: delivered byte count is unavailable for chunk or incomplete data");
  if (filled == 0) filled = capacity;
  if (!base && filled) throw Error("grab: buffer payload exceeds announced storage");
  // Announced data beyond the buffer is cut at the buffer end; the bytes that exist are kept.
  if (filled > capacity || u64(GenTL::BUFFER_INFO_DATA_LARGER_THAN_BUFFER)) {
    filled = (std::min)(filled, capacity);
    f.buffer_info.repaired |= Frame::BufferInfo::DataLargerThanBuffer;
  }
  f.width = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_WIDTH));
  f.height = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_HEIGHT));
  const auto delivered_height = f.buffer_info.delivered_image_height;
  // An incomplete buffer keeps its declared height: the adapter copies the bytes that exist and zero-fills
  // the missing tail, so the lost part is visible. The delivered height stays in buffer_info.
  if (delivered_height && !f.buffer_info.incomplete) f.height = delivered_height;
  f.pixel_format = u64(GenTL::BUFFER_INFO_PIXELFORMAT);
  f.payload_type = u64(GenTL::BUFFER_INFO_PAYLOADTYPE);
  f.format_namespace = u64(GenTL::BUFFER_INFO_PIXELFORMAT_NAMESPACE);
  f.pixel_endianness = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_PIXEL_ENDIANNESS));
  const auto integer_feature = [&](const char* name) -> std::uint64_t {
    if (!context.features) return 0;
    auto node = context.features->find(name);
    if (!node.valid() || !node.is_readable()) return 0;
    try {
      return static_cast<std::uint64_t>(node.get_int());
    } catch (...) {
      return 0;
    }
  };
  if (!f.width) f.width = static_cast<std::uint32_t>(integer_feature("Width"));
  if (!f.height) f.height = static_cast<std::uint32_t>(integer_feature("Height"));
  if (!f.pixel_format && context.features) {
    auto node = context.features->find("PixelFormat");
    if (node.valid() && node.is_readable()) {
      try {
        f.pixel_format = static_cast<std::uint64_t>(node.get_enum_value());
      } catch (...) {
      }
    }
  }
  const auto layout = coordinate_format(f.pixel_format);
  const auto bits_per_pixel = layout.planar ? layout.sample_bits
      : static_cast<std::size_t>((f.pixel_format >> 16U) & 0xffU);
  const auto padding = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_XPADDING));
  if (bits_per_pixel
      && static_cast<std::size_t>(f.width)
          <= ((std::numeric_limits<std::size_t>::max)() - 7U) / bits_per_pixel) {
    const auto row_bytes = (static_cast<std::size_t>(f.width) * bits_per_pixel + 7U) / 8U;
    if (padding <= (std::numeric_limits<std::size_t>::max)() - row_bytes)
      f.stride = row_bytes + padding;
  }
  if (f.payload_type == GenTL::PAYLOAD_TYPE_JPEG && !f.stride) f.stride = filled;
  if (f.buffer_info.incomplete && context.stream_features) {
    f.buffer_info.diagnostic = incomplete_error(context.gentl, context.stream, f.buffer_info,
                                                *context.stream_features, f.width,
                                                f.height, f.pixel_format,
                                                u64(GenTL::BUFFER_INFO_FRAMEID));
  }
  if (const auto frameId = optional_numeric_buffer_info(context.gentl, context.stream,
                                                       data.BufferHandle, GenTL::BUFFER_INFO_FRAMEID)) {
    f.frame_id = *frameId;
    f.frame_id_present = true;
  }
  if (const auto timestamp = optional_numeric_buffer_info(context.gentl, context.stream,
                                                         data.BufferHandle, GenTL::BUFFER_INFO_TIMESTAMP)) {
    f.timestamp = *timestamp;
    f.timestamp_present = true;
  }
  if (const auto timestampNs = optional_numeric_buffer_info(context.gentl, context.stream,
                                                           data.BufferHandle,
                                                           GenTL::BUFFER_INFO_TIMESTAMP_NS)) {
    f.timestamp_ns = *timestampNs;
    f.timestamp_ns_present = true;
  }
  f.timestamp_frequency = context.timestamp_frequency;
  f.stream_index = context.stream_index;
  if (!context.stream_id) {
    f.stream_id.clear();
  } else if (f.stream_id != *context.stream_id) {
    f.stream_id = *context.stream_id;
  }
  if (context.scan3d_geometry) {
    copy_scan3d_geometry(f.scan3d_geometry, *context.scan3d_geometry);
  } else {
    f.scan3d_geometry.reset();
  }
  if (!context.components) {
    f.components.clear();
  } else {
    copy_components(f.components, *context.components);
  }

  std::vector<PinnedPart> part_spans;
  bool borrowable = false;
  if (extraction == PinnedExtraction::BorrowedImageOnly
      || extraction == PinnedExtraction::DirectOrOwned) {
    borrowable = f.payload_type == GenTL::PAYLOAD_TYPE_IMAGE
        && !f.buffer_info.contains_chunk_data;
    if (borrowable && context.gentl->DSGetBufferChunkData) {
      size_t chunk_count = 0;
      const auto chunk_error = context.gentl->DSGetBufferChunkData(
          context.stream, data.BufferHandle, nullptr, &chunk_count);
      if ((chunk_error == GenTL::GC_ERR_SUCCESS || chunk_error == GenTL::GC_ERR_BUFFER_TOO_SMALL)
          && chunk_count)
        borrowable = false;
    }
    if (borrowable && context.gentl->DSGetNumBufferParts && context.gentl->DSGetBufferPartInfo) {
      std::uint32_t part_count = 0;
      if (context.gentl->DSGetNumBufferParts(context.stream, data.BufferHandle, &part_count)
              == GenTL::GC_ERR_SUCCESS
          && part_count)
        borrowable = false;
    }
  }
  if (extraction == PinnedExtraction::Owned
      || (extraction == PinnedExtraction::DirectOrOwned && !borrowable)) {
    if (base && filled && context.gentl->DSGetBufferChunkData) {
      size_t chunk_count = 0;
      auto chunk_error = context.gentl->DSGetBufferChunkData(context.stream, data.BufferHandle,
                                                             nullptr, &chunk_count);
      if ((chunk_error == GenTL::GC_ERR_SUCCESS || chunk_error == GenTL::GC_ERR_BUFFER_TOO_SMALL)
          && chunk_count) {
        if (chunk_count > filled) {
          // Chunk metadata cannot describe more entries than bytes; the image is kept without it.
          f.buffer_info.repaired |= Frame::BufferInfo::ChunkSkipped;
          chunk_count = 0;
        }
        std::vector<GenTL::SINGLE_CHUNK_DATA> chunks(chunk_count);
        const auto chunk_capacity = chunk_count;
        if (chunk_count && context.gentl->DSGetBufferChunkData(context.stream, data.BufferHandle, chunks.data(),
                                                &chunk_count) == GenTL::GC_ERR_SUCCESS) {
          if (chunk_count > chunk_capacity) {
            f.buffer_info.repaired |= Frame::BufferInfo::ChunkSkipped;
            chunk_count = chunk_capacity;
          }
          // A descriptor outside the delivered data is skipped; valid chunks keep their order.
          std::size_t kept = 0;
          for (std::size_t index = 0; index < chunk_count; ++index) {
            if (chunks[index].ChunkOffset > filled || chunks[index].ChunkLength > filled - chunks[index].ChunkOffset) {
              f.buffer_info.repaired |= Frame::BufferInfo::ChunkSkipped;
              continue;
            }
            chunks[kept++] = chunks[index];
          }
          chunk_count = kept;
          for (std::size_t index = 0; index < chunk_count; ++index) {
            const auto& chunk = chunks[index];
            Frame::Chunk owned;
            owned.id = chunk.ChunkID;
            owned.offset = chunk.ChunkOffset;
            owned.payload.assign(base + chunk.ChunkOffset,
                                 base + chunk.ChunkOffset + chunk.ChunkLength);
            f.chunks.push_back(std::move(owned));
          }
          auto* map = context.features
              ? static_cast<GenApi::CNodeMapRef*>(context.features->raw_nodemap()) : nullptr;
          if (map && map->_Ptr) {
            std::vector<GenApi::SingleChunkData_t> generic_chunks;
            generic_chunks.reserve(chunk_count);
            for (std::size_t index = 0; index < chunk_count; ++index)
              generic_chunks.push_back({chunks[index].ChunkID, chunks[index].ChunkOffset,
                                        chunks[index].ChunkLength});
            try {
              GenApi::CChunkAdapterGeneric adapter(map->_Ptr);
              adapter.AttachBuffer(const_cast<std::uint8_t*>(base), generic_chunks.data(),
                                   static_cast<std::int64_t>(generic_chunks.size()));
              if (auto geometry = read_scan3d_geometry(*context.features, "Chunk",
                      f.scan3d_geometry ? &*f.scan3d_geometry : nullptr)) {
                if (f.scan3d_geometry
                    && geometry->distance_unit == f.scan3d_geometry->distance_unit
                    && geometry->output_mode == f.scan3d_geometry->output_mode
                    && geometry->coordinate_system == f.scan3d_geometry->coordinate_system) {
                  for (std::size_t axis = 0; axis < 3; ++axis) {
                    if (!geometry->calibrated_axes[axis] && f.scan3d_geometry->calibrated_axes[axis]) {
                      geometry->scale[axis] = f.scan3d_geometry->scale[axis];
                      geometry->offset[axis] = f.scan3d_geometry->offset[axis];
                      geometry->invalid_enabled[axis] = f.scan3d_geometry->invalid_enabled[axis];
                      geometry->invalid_value[axis] = f.scan3d_geometry->invalid_value[axis];
                      geometry->calibrated_axes[axis] = true;
                    }
                  }
                }
                f.scan3d_geometry = std::move(geometry);
              }
              // Readable only when this buffer carries the chunk, and only while it is attached.
              if (auto exposure = context.features->find("ChunkExposureTime");
                  exposure.is_readable() && exposure.kind() == NodeKind::Float) {
                if (const auto value = exposure.get_float(); std::isfinite(value)) f.exposure_time_us = value;
              }
              adapter.DetachBuffer();
            } catch (...) {
            }
          }
        }
      }
    }
    std::uint32_t part_count = 0;
    if (context.gentl->DSGetNumBufferParts && context.gentl->DSGetBufferPartInfo
        && context.gentl->DSGetNumBufferParts(context.stream, data.BufferHandle, &part_count)
            == GenTL::GC_ERR_SUCCESS) {
      if (part_count > filled) {
        part_count = static_cast<std::uint32_t>((std::min<std::size_t>)(filled, (std::numeric_limits<std::uint32_t>::max)()));
        f.buffer_info.repaired |= Frame::BufferInfo::PartsLimited;
      }
      f.parts.reserve(part_count);
      part_spans.reserve(part_count);
      for (std::uint32_t index = 0; index < part_count; ++index) {
        Frame::Part part;
        auto info = [&](GenTL::BUFFER_PART_INFO_CMD cmd) {
          return part_info(context.gentl, context.stream, data.BufferHandle, index, cmd);
        };
        const auto* part_base = reinterpret_cast<const std::uint8_t*>(
            static_cast<uintptr_t>(info(GenTL::BUFFER_PART_INFO_BASE)));
        const auto part_size = static_cast<std::size_t>(info(GenTL::BUFFER_PART_INFO_DATA_SIZE));
        part.width = static_cast<std::uint32_t>(info(GenTL::BUFFER_PART_INFO_WIDTH));
        part.height = static_cast<std::uint32_t>(info(GenTL::BUFFER_PART_INFO_DELIVERED_IMAGEHEIGHT));
        if (!part.height)
          part.height = static_cast<std::uint32_t>(info(GenTL::BUFFER_PART_INFO_HEIGHT));
        part.data_type = info(GenTL::BUFFER_PART_INFO_DATA_TYPE);
        part.data_format = info(GenTL::BUFFER_PART_INFO_DATA_FORMAT);
        part.format_namespace = info(GenTL::BUFFER_PART_INFO_DATA_FORMAT_NAMESPACE);
        part.source_id = info(GenTL::BUFFER_PART_INFO_SOURCE_ID);
        part.region_id = info(GenTL::BUFFER_PART_INFO_REGION_ID);
        part.purpose_id = info(GenTL::BUFFER_PART_INFO_DATA_PURPOSE_ID);
        const auto layout = coordinate_format(part.data_format);
        const auto bits = layout.planar ? layout.sample_bits
            : static_cast<std::size_t>((part.data_format >> 16U) & 0xffU);
        const auto padding = static_cast<std::size_t>(info(GenTL::BUFFER_PART_INFO_XPADDING));
        if (bits && part.width <= ((std::numeric_limits<std::size_t>::max)() - 7U) / bits) {
          const auto packed = (static_cast<std::size_t>(part.width) * bits + 7U) / 8U;
          if (padding <= (std::numeric_limits<std::size_t>::max)() - packed)
            part.stride = packed + padding;
        }
        const auto base_address = reinterpret_cast<std::uintptr_t>(base);
        const auto part_address = reinterpret_cast<std::uintptr_t>(part_base);
        const bool contained = base && part_base && part_address >= base_address
            && part_address - base_address <= filled
            && part_size <= filled - (part_address - base_address);
        // A part that reaches past the delivered data is cut to the bytes that exist.
        auto readable_size = part_size;
        if (!contained && part_size) {
          const bool starts_inside = base && part_base && part_address >= base_address
              && part_address - base_address <= filled;
          readable_size = starts_inside ? filled - (part_address - base_address) : 0U;
          f.buffer_info.repaired |= Frame::BufferInfo::PartClamped;
        }
        if (readable_size) {
          f.parts.push_back(std::move(part));
          part_spans.push_back({part_base, readable_size});
        }
      }
    }
  }

  const std::span<const std::uint8_t> transport_span(base, filled);
  const std::span<const PinnedPart> parts_span(part_spans);
  PinnedBuffer buffer(f, transport_span, parts_span, borrowable);
  visit(user, buffer);
  const auto queue_error = requeue.requeue();
  if (queue_error != GenTL::GC_ERR_SUCCESS) context.gentl->fail("DSQueueBuffer", queue_error);
}

Frame grab_owned(const AcquisitionContext& context, std::uint64_t timeout_ms) {
  Frame frame;
  Frame scratch;
  visit_pinned_buffer(context, timeout_ms, PinnedExtraction::Owned, scratch, &grab_owned_visit,
                      &frame);
  return frame;
}

BorrowedGrabResult grab_one_into(const AcquisitionContext& context, std::uint64_t timeout_ms,
                                 FrameDestination destination) {
  BorrowedState state{destination, {}};
  Frame scratch;
  visit_pinned_buffer(context, timeout_ms, PinnedExtraction::BorrowedImageOnly, scratch,
                      &grab_borrowed_visit, &state);
  return std::move(state.result);
}

DirectStep run_direct_step(const AcquisitionContext& context, std::uint64_t timeout_ms,
                           DirectFrameSink& sink, Frame& fallback_out, Frame& pinned_scratch) {
  DirectReservation reservation;
  const auto reserved = sink.reserve(reservation);
  if (reserved == ReserveStatus::NoPool) return DirectStep::NoPool;
  if (reserved == ReserveStatus::Stopped) return DirectStep::Stopped;
  if (reserved == ReserveStatus::Refused) return DirectStep::Refused;
  if (reserved == ReserveStatus::Busy) {
    // Consume and requeue one acquired frame without a direct-slot copy; chunk
    // and multipart layouts still extract their metadata and payload. The
    // caller counts that frame as the slot-exhaustion drop; reserve retries
    // themselves are not drops.
    try {
      bool dequeued = false;
      with_pinned_buffer(context, timeout_ms, PinnedExtraction::DirectOrOwned, pinned_scratch,
                         [&](PinnedBuffer&) { dequeued = true; });
      if (dequeued) sink.note_slot_exhausted();
    } catch (const Error& error) {
      if (std::string_view(error.what()) != "grab timeout") throw;
    }
    return DirectStep::Busy;
  }

  ReservationGuard guard(sink, reservation);
  DirectState state;
  state.sink = &sink;
  state.destination = FrameDestination{reservation.destination};
  try {
    with_pinned_buffer(context, timeout_ms, PinnedExtraction::DirectOrOwned, pinned_scratch,
                       [&](PinnedBuffer& buffer) { direct_or_owned_visit(&state, buffer); });
  } catch (const Error& error) {
    if (std::string_view(error.what()) == "grab timeout") guard.set_cause(CancelCause::Timeout);
    throw;
  }

  switch (state.result.status) {
    case DirectStatus::SharedReady:
      guard.disarm();
      sink.publish(reservation, state.result.frame, state.result.used_bytes);
      // Reclaim stream_id/components/geometry allocations into pinned_scratch for the next frame.
      pinned_scratch = std::move(state.result.frame);
      return DirectStep::Published;
    case DirectStatus::OwnedFallback:
      guard.cancel_now(CancelCause::Fallback);
      sink.note_fallback(state.result.reason, state.result.frame);
      fallback_out = std::move(state.result.frame);
      return DirectStep::Fallback;
    case DirectStatus::CapacityFailure:
      guard.cancel_now(CancelCause::Capacity);
      sink.report_capacity_failure(state.result.frame, state.result.required_bytes,
                                   reservation.destination.size());
      pinned_scratch = std::move(state.result.frame);
      return DirectStep::CapacityFailed;
  }
  return DirectStep::Stopped;
}

}  // namespace detail

std::vector<Frame> Camera::single(std::size_t n) {
  ConnectTiming timing("single");
  if (!impl_->opened) throw Error("single: not open");
  if (impl_->live.load()) throw Error("single: live in progress");
  if (n == 0) throw Error("single: n == 0");
  {
    std::lock_guard<std::mutex> lk(impl_->acq_mu);
    if (impl_->acquiring) throw Error("single: acquisition is active");
    impl_->start_stream(n);
  }
  timing.mark("stream-start");
  std::vector<Frame> out;
  out.reserve(n);
  std::exception_ptr error;
  try {
    for (std::size_t i = 0; i < n; ++i) {
      out.push_back(impl_->grab_one(acquisition_timeout_ms));
      timing.mark("frame-received-and-copied");
    }
  } catch (...) {
    error = std::current_exception();
  }
  {
    std::lock_guard<std::mutex> lk(impl_->acq_mu);
    auto failure = impl_->stop_acquisition();
    if (!failure.empty()) impl_->stop_error = std::move(failure);
  }
  timing.mark("stop-before-return");
  if (error) std::rethrow_exception(error);
  return out;
}

void Camera::prepare() {
  if (!impl_->opened) throw Error("prepare: not open");
  std::lock_guard<std::mutex> lk(impl_->acq_mu);
  if (impl_->live || impl_->acquiring) throw Error("prepare: acquisition is active");
  try {
    impl_->release_stream();
    impl_->prepare_stream();
  } catch (...) {
    impl_->release_stream();
    throw;
  }
}

void Camera::live() {
  if (!impl_->opened) throw Error("live: not open");
  if (impl_->live.load()) return;
  std::lock_guard<std::mutex> lk(impl_->acq_mu);
  if (impl_->acquiring) throw Error("live: acquisition is active");
  try {
    impl_->start_stream(GENTL_INFINITE, /*allow_fixed=*/true);
  } catch (...) {
    impl_->release_stream();
    throw;
  }
  // Only now: opening the stream anew ends what ran on the old one, which asks a Live to stop.
  impl_->stop_live = false;
  impl_->live = true;
  try {
    auto direct_sink = impl_->direct_sink;
    auto active_fixed = impl_->fixed_state;
    impl_->live_thread = std::thread([this, direct_sink, active_fixed] {
      bool error_reported = false;
      const auto report_error = [&](const std::string_view message) {
        if (error_reported) return;
        error_reported = true;
        try {
          ErrorFn callback;
          {
            std::lock_guard<std::mutex> lk(impl_->callback_mu);
            callback = impl_->on_error;
          }
          if (callback) callback(message);
        } catch (...) {
        }
      };
      const auto report_live_ended = [&](const std::string_view message) {
        try {
          LiveEndedFn callback;
          {
            std::lock_guard<std::mutex> lk(impl_->callback_mu);
            callback = impl_->on_live_ended;
          }
          if (callback) callback(message);
        } catch (...) {
        }
      };
      const auto requeue_fixed = [&](const std::size_t index) {
        if (!active_fixed) return;
        std::lock_guard<std::mutex> lock(active_fixed->mu);
        if (!active_fixed->active || !active_fixed->gentl || !active_fixed->stream
            || index >= active_fixed->handles.size() || !active_fixed->handles[index])
          return;
        const auto err = active_fixed->gentl->DSQueueBuffer(
            active_fixed->stream, active_fixed->handles[index]);
        if (err != GenTL::GC_ERR_SUCCESS && !impl_->stop_live.load())
          active_fixed->gentl->fail("DSQueueBuffer", err);
      };
      Frame direct_scratch;
      Frame fallback;
      while (!impl_->stop_live.load()) {
        try {
          Frame f;
          if (active_fixed && active_fixed->sink) {
            const auto ctx = impl_->context();
            GenTL::EVENT_NEW_BUFFER_DATA data{};
            std::size_t size = sizeof(data);
            const auto err = ctx.gentl->EventGetData(ctx.new_buffer_event, &data, &size, 500);
            if (err == GenTL::GC_ERR_TIMEOUT) continue;
            if (err != GenTL::GC_ERR_SUCCESS) ctx.gentl->fail("EventGetData", err);
            if (!data.BufferHandle) throw Error("grab: null buffer handle");

            // Resolve announced buffer index via USER_PTR fast path, with handle lookup fallback.
            std::size_t buffer_index = active_fixed->handles.size();
            const auto user_tag = static_cast<std::uintptr_t>(
                buffer_info(ctx.gentl, ctx.stream, data.BufferHandle, GenTL::BUFFER_INFO_USER_PTR));
            if (user_tag >= 1U && user_tag <= active_fixed->handles.size()
                && active_fixed->handles[user_tag - 1U] == data.BufferHandle) {
              buffer_index = user_tag - 1U;
            } else {
              for (std::size_t i = 0; i < active_fixed->handles.size(); ++i) {
                if (active_fixed->handles[i] == data.BufferHandle) {
                  buffer_index = i;
                  break;
                }
              }
            }
            if (buffer_index >= active_fixed->handles.size()) {
              (void)ctx.gentl->DSQueueBuffer(ctx.stream, data.BufferHandle);
              continue;
            }

            // Requeue on any exception before deliver_fixed() takes ownership.
            struct FixedRequeueGuard {
              std::function<void()> fn;
              bool armed = true;
              ~FixedRequeueGuard() { if (armed && fn) { try { fn(); } catch (...) {} } }
            } guard{[&] { requeue_fixed(buffer_index); }};

            detail::reset_reusable_frame(direct_scratch);
            auto u64 = [&](GenTL::BUFFER_INFO_CMD cmd) {
              return buffer_info(ctx.gentl, ctx.stream, data.BufferHandle, cmd);
            };
            direct_scratch.buffer_info.capacity = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_SIZE));
            direct_scratch.buffer_info.size_filled = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_SIZE_FILLED));
            direct_scratch.buffer_info.data_size = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_DATA_SIZE));
            direct_scratch.buffer_info.image_offset = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_IMAGEOFFSET));
            direct_scratch.buffer_info.y_padding = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_YPADDING));
            direct_scratch.buffer_info.delivered_image_height = static_cast<std::uint32_t>(
                u64(GenTL::BUFFER_INFO_DELIVERED_IMAGEHEIGHT));
            direct_scratch.buffer_info.incomplete = u64(GenTL::BUFFER_INFO_IS_INCOMPLETE) != 0;
            direct_scratch.buffer_info.image_present = u64(GenTL::BUFFER_INFO_IMAGEPRESENT) != 0;
            direct_scratch.buffer_info.contains_chunk_data = u64(GenTL::BUFFER_INFO_CONTAINS_CHUNKDATA) != 0;

            auto* const base = reinterpret_cast<const std::uint8_t*>(
                static_cast<std::uintptr_t>(u64(GenTL::BUFFER_INFO_BASE)));
            const std::size_t capacity = direct_scratch.buffer_info.capacity;
            std::size_t filled = direct_scratch.buffer_info.size_filled;
            if (filled == 0) filled = direct_scratch.buffer_info.data_size;
            if (filled == 0 && !direct_scratch.buffer_info.incomplete
                && !direct_scratch.buffer_info.contains_chunk_data) {
              filled = capacity;
            }
            if (filled > capacity || u64(GenTL::BUFFER_INFO_DATA_LARGER_THAN_BUFFER)) {
              filled = (std::min)(filled, capacity);
              direct_scratch.buffer_info.repaired |= Frame::BufferInfo::DataLargerThanBuffer;
            }
            direct_scratch.width = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_WIDTH));
            direct_scratch.height = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_HEIGHT));
            if (direct_scratch.buffer_info.delivered_image_height && !direct_scratch.buffer_info.incomplete)
              direct_scratch.height = direct_scratch.buffer_info.delivered_image_height;
            direct_scratch.pixel_format = u64(GenTL::BUFFER_INFO_PIXELFORMAT);
            direct_scratch.payload_type = u64(GenTL::BUFFER_INFO_PAYLOADTYPE);
            direct_scratch.format_namespace = u64(GenTL::BUFFER_INFO_PIXELFORMAT_NAMESPACE);
            direct_scratch.pixel_endianness = static_cast<std::uint32_t>(u64(GenTL::BUFFER_INFO_PIXEL_ENDIANNESS));
            if (!direct_scratch.width && ctx.features) {
              auto node = ctx.features->find("Width");
              if (node.valid() && node.is_readable()) try { direct_scratch.width = static_cast<std::uint32_t>(node.get_int()); } catch (...) {}
            }
            if (!direct_scratch.height && ctx.features) {
              auto node = ctx.features->find("Height");
              if (node.valid() && node.is_readable()) try { direct_scratch.height = static_cast<std::uint32_t>(node.get_int()); } catch (...) {}
            }
            if (!direct_scratch.pixel_format && ctx.features) {
              auto node = ctx.features->find("PixelFormat");
              if (node.valid() && node.is_readable()) try { direct_scratch.pixel_format = static_cast<std::uint64_t>(node.get_enum_value()); } catch (...) {}
            }
            const auto layout = coordinate_format(direct_scratch.pixel_format);
            const auto bpp = layout.planar ? layout.sample_bits
                : static_cast<std::size_t>((direct_scratch.pixel_format >> 16U) & 0xffU);
            const auto xpad = static_cast<std::size_t>(u64(GenTL::BUFFER_INFO_XPADDING));
            if (bpp && static_cast<std::size_t>(direct_scratch.width)
                           <= ((std::numeric_limits<std::size_t>::max)() - 7U) / bpp) {
              const auto row_bytes = (static_cast<std::size_t>(direct_scratch.width) * bpp + 7U) / 8U;
              if (xpad <= (std::numeric_limits<std::size_t>::max)() - row_bytes)
                direct_scratch.stride = row_bytes + xpad;
            }
            if (const auto frameId = optional_numeric_buffer_info(ctx.gentl, ctx.stream,
                                                                  data.BufferHandle, GenTL::BUFFER_INFO_FRAMEID)) {
              direct_scratch.frame_id = *frameId;
              direct_scratch.frame_id_present = true;
            }
            if (const auto timestamp = optional_numeric_buffer_info(ctx.gentl, ctx.stream,
                                                                    data.BufferHandle, GenTL::BUFFER_INFO_TIMESTAMP)) {
              direct_scratch.timestamp = *timestamp;
              direct_scratch.timestamp_present = true;
            }
            if (const auto timestampNs = optional_numeric_buffer_info(ctx.gentl, ctx.stream,
                                                                      data.BufferHandle, GenTL::BUFFER_INFO_TIMESTAMP_NS)) {
              direct_scratch.timestamp_ns = *timestampNs;
              direct_scratch.timestamp_ns_present = true;
            }
            direct_scratch.timestamp_frequency = ctx.timestamp_frequency;
            direct_scratch.stream_index = ctx.stream_index;
            if (ctx.stream_id && direct_scratch.stream_id != *ctx.stream_id)
              direct_scratch.stream_id = *ctx.stream_id;

            // Incomplete grabs are never delivered from a fixed buffer (no older-frame leftovers);
            // the guard queues the buffer back immediately.
            if (direct_scratch.buffer_info.incomplete) {
              continue;
            }

            // Note 3 / Point C: deliver BOTH single-payload (any format/offset/chunk) and multipart
            // buffers through the single fixed-buffer sink without pre-copying part payloads.
            std::vector<detail::FixedBufferPart> fixed_parts;
            std::uint32_t part_count = 0;
            if (ctx.gentl->DSGetNumBufferParts && ctx.gentl->DSGetBufferPartInfo
                && ctx.gentl->DSGetNumBufferParts(ctx.stream, data.BufferHandle, &part_count)
                       == GenTL::GC_ERR_SUCCESS
                && part_count > 0) {
              if (part_count > filled) {
                part_count = static_cast<std::uint32_t>(
                    (std::min<std::size_t>)(filled, (std::numeric_limits<std::uint32_t>::max)()));
                direct_scratch.buffer_info.repaired |= Frame::BufferInfo::PartsLimited;
              }
              fixed_parts.reserve(part_count);
              const auto base_address = reinterpret_cast<std::uintptr_t>(base);
              for (std::uint32_t pIdx = 0; pIdx < part_count; ++pIdx) {
                detail::FixedBufferPart entry;
                auto pinfo = [&](GenTL::BUFFER_PART_INFO_CMD cmd) {
                  return part_info(ctx.gentl, ctx.stream, data.BufferHandle, pIdx, cmd);
                };
                const auto* part_base = reinterpret_cast<const std::uint8_t*>(
                    static_cast<uintptr_t>(pinfo(GenTL::BUFFER_PART_INFO_BASE)));
                const auto part_size = static_cast<std::size_t>(pinfo(GenTL::BUFFER_PART_INFO_DATA_SIZE));
                entry.metadata.width = static_cast<std::uint32_t>(pinfo(GenTL::BUFFER_PART_INFO_WIDTH));
                entry.metadata.height = static_cast<std::uint32_t>(pinfo(GenTL::BUFFER_PART_INFO_DELIVERED_IMAGEHEIGHT));
                if (!entry.metadata.height)
                  entry.metadata.height = static_cast<std::uint32_t>(pinfo(GenTL::BUFFER_PART_INFO_HEIGHT));
                entry.metadata.data_type = pinfo(GenTL::BUFFER_PART_INFO_DATA_TYPE);
                entry.metadata.data_format = pinfo(GenTL::BUFFER_PART_INFO_DATA_FORMAT);
                entry.metadata.format_namespace = pinfo(GenTL::BUFFER_PART_INFO_DATA_FORMAT_NAMESPACE);
                entry.metadata.source_id = pinfo(GenTL::BUFFER_PART_INFO_SOURCE_ID);
                entry.metadata.region_id = pinfo(GenTL::BUFFER_PART_INFO_REGION_ID);
                entry.metadata.purpose_id = pinfo(GenTL::BUFFER_PART_INFO_DATA_PURPOSE_ID);
                const auto playout = coordinate_format(entry.metadata.data_format);
                const auto pbits = playout.planar ? playout.sample_bits
                    : static_cast<std::size_t>((entry.metadata.data_format >> 16U) & 0xffU);
                const auto ppad = static_cast<std::size_t>(pinfo(GenTL::BUFFER_PART_INFO_XPADDING));
                if (pbits && entry.metadata.width <= ((std::numeric_limits<std::size_t>::max)() - 7U) / pbits) {
                  const auto packed = (static_cast<std::size_t>(entry.metadata.width) * pbits + 7U) / 8U;
                  if (ppad <= (std::numeric_limits<std::size_t>::max)() - packed)
                    entry.metadata.stride = packed + ppad;
                }
                const auto part_address = reinterpret_cast<std::uintptr_t>(part_base);
                const bool contained = base && part_base && part_address >= base_address
                    && part_address - base_address <= filled
                    && part_size <= filled - (part_address - base_address);
                std::size_t readable_size = part_size;
                if (!contained && part_size) {
                  const bool starts_inside = base && part_base && part_address >= base_address
                      && part_address - base_address <= filled;
                  readable_size = starts_inside ? filled - (part_address - base_address) : 0U;
                  direct_scratch.buffer_info.repaired |= Frame::BufferInfo::PartClamped;
                }
                if (readable_size) {
                  entry.data = part_base;
                  entry.size = readable_size;
                  fixed_parts.push_back(std::move(entry));
                }
              }
            }

            if (base == active_fixed->bases[buffer_index] && (filled > 0 || !fixed_parts.empty())
                && active_fixed->sink->deliver_fixed(buffer_index, direct_scratch, filled, fixed_parts)) {
              // Consumer owns the buffer until its reuse(buffer_index) callback queues it back.
              guard.armed = false;
              error_reported = false;
              continue;
            }

            // Consumer did not take the buffer (e.g. empty/unusable payload): requeue immediately.
            continue;
          } else if (direct_sink) {
            const auto step = detail::run_direct_step(impl_->context(), 500, *direct_sink,
                                                      fallback, direct_scratch);
            if (step == detail::DirectStep::NoPool) {
              f = impl_->grab_one(500);
            } else if (step == detail::DirectStep::CapacityFailed) {
              continue;
            } else if (step == detail::DirectStep::Busy) {
              // run_direct_step already dequeued and requeued one frame for the
              // drop count, so retry the acquisition loop without a sleep.
              continue;
            } else if (step == detail::DirectStep::Stopped) {
              continue;
            } else if (step == detail::DirectStep::Refused) {
              // The frame destination refused a frame and latched the sink stopped, so no
              // further frame can arrive. A requested stop is the only other way out.
              if (!impl_->stop_live.load())
                report_live_ended("Live acquisition ended because the frame storage refused a frame.");
              break;
            } else if (step == detail::DirectStep::Fallback) {
              f = std::move(fallback);
            } else {
              error_reported = false;
              continue;
            }
          } else {
            f = impl_->grab_one(500);
          }
          FrameFn callback;
          {
            std::lock_guard<std::mutex> lk(impl_->callback_mu);
            callback = impl_->on_frame;
          }
          if (callback) callback(f);
          error_reported = false;
        } catch (const Error& error) {
          if (impl_->stop_live.load()) break;
          if (std::string_view(error.what()) != "grab timeout") report_error(error.what());
        } catch (const std::exception& error) {
          report_error(error.what());
        } catch (...) {
          report_error("live frame callback failed");
        }
      }
      impl_->live = false;
    });
  } catch (...) {
    impl_->live = false;
    (void)impl_->stop_acquisition();
    throw;
  }
}

void Camera::trigger() {
  if (!impl_->opened) throw Error("trigger: camera not open");
  if (!impl_->hds) throw Error("trigger: acquisition is not active");
  if (!impl_->try_trigger()) throw Error("trigger: TriggerSoftware is unavailable");
}

void Camera::stop() {
  std::lock_guard<std::mutex> lk(impl_->acq_mu);
  if (impl_->live_thread.joinable()
      && impl_->live_thread.get_id() == std::this_thread::get_id()) {
    impl_->stop_live = true;
    if (impl_->direct_sink) impl_->direct_sink->wake();
    if (impl_->g && impl_->hev) impl_->g->EventKill(impl_->hev);
    return;
  }
  auto failure = impl_->stop_acquisition();
  if (failure.empty()) failure = std::move(impl_->stop_error);
  impl_->stop_error.clear();
  if (!failure.empty()) throw Error("The camera did not stop cleanly: " + failure);
}

}  // namespace onegen
