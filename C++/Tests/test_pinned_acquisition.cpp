#include "Internal/FramePayload.h"
#include "Internal/PinnedAcquisition.h"

#include <GenTL/GenTL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

constexpr std::uint64_t mono8 = 0x01080001;
constexpr std::uint64_t bayer_rg8 = 0x01080009;
constexpr std::uint64_t undefined_pfnc = 0x01100004;
constexpr std::uint64_t planar_abc32f = 0x026000c1;
constexpr std::uint8_t guard_byte = 0xA5;
constexpr std::uint8_t queued_byte = 0xDD;

std::atomic<std::size_t> g_largest_allocation{0};
std::atomic<std::size_t> g_allocation_count{0};
std::atomic<bool> g_track_allocations{false};

void record_allocation(std::size_t size) {
  if (!g_track_allocations.load(std::memory_order_relaxed)) return;
  g_allocation_count.fetch_add(1, std::memory_order_relaxed);
  auto current = g_largest_allocation.load(std::memory_order_relaxed);
  while (size > current
         && !g_largest_allocation.compare_exchange_weak(current, size, std::memory_order_relaxed)) {
  }
}

struct FakeBuffer {
  std::vector<std::uint8_t> transport;
  std::size_t capacity = 0;
  std::size_t size_filled = 0;
  std::size_t data_size = 0;
  std::size_t image_offset = 0;
  std::size_t y_padding = 0;
  std::uint32_t delivered_height = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::size_t xpadding = 0;
  std::uint64_t pixel_format = 0;
  std::uint64_t payload_type = 0;
  std::uint64_t format_namespace = 0;
  std::uint32_t pixel_endianness = 0;
  std::uint64_t frame_id = 0;
  bool frame_id_available = true;
  std::uint64_t timestamp = 0;
  bool timestamp_available = true;
  std::uint64_t timestamp_ns = 0;
  bool timestamp_ns_available = true;
  bool incomplete = false;
  bool image_present = false;
  bool contains_chunk_data = false;
  bool data_larger_than_buffer = false;
  bool null_base = false;
  struct Chunk {
    std::uint64_t id = 0;
    std::size_t offset = 0;
    std::size_t length = 0;
  };
  struct Part {
    std::size_t offset = 0;
    std::optional<std::size_t> size = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t delivered_height = 0;
    std::uint64_t data_type = 0;
    std::uint64_t data_format = 0;
    std::uint64_t format_namespace = 0;
    std::optional<std::uint64_t> source_id = 0;
    std::optional<std::uint64_t> region_id = 0;
    std::optional<std::uint64_t> purpose_id = 0;
    std::size_t xpadding = 0;
    std::optional<std::size_t> x_offset, y_offset;
  };
  std::vector<Chunk> chunks;
  std::vector<Part> parts;
};

struct BufferInfoOverride {
  GenTL::GC_ERROR result = GenTL::GC_ERR_SUCCESS;
  GenTL::INFO_DATATYPE type = GenTL::INFO_DATATYPE_UNKNOWN;
  std::size_t size = 0;
  std::array<unsigned char, 16> bytes{};
};

struct FakeState {
  FakeBuffer buffer;
  GenTL::GC_ERROR queue_result = GenTL::GC_ERR_SUCCESS;
  int queue_count = 0;
  bool timeout = false;
  bool abort = false;
  bool null_handle = false;
  std::map<int, BufferInfoOverride> buffer_info_overrides;
  std::vector<std::string> log;
};

FakeState* g_state = nullptr;

void fill_transport(std::vector<std::uint8_t>& bytes) {
  for (std::size_t index = 0; index < bytes.size(); ++index)
    bytes[index] = static_cast<std::uint8_t>(index % 100U + 1U);
}

FakeBuffer make_buffer(std::uint32_t width, std::uint32_t height, std::size_t xpadding,
                       std::uint64_t pixel_format, std::size_t image_offset = 0) {
  FakeBuffer buffer;
  buffer.width = width;
  buffer.height = height;
  buffer.xpadding = xpadding;
  buffer.pixel_format = pixel_format;
  buffer.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
  buffer.image_offset = image_offset;
  buffer.image_present = true;
  buffer.frame_id = 1234;
  buffer.timestamp = 5678;
  buffer.timestamp_ns = 9012;
  const auto layout = onegen::coordinate_format(pixel_format);
  const auto bits = layout.planar ? layout.sample_bits
      : static_cast<std::size_t>((pixel_format >> 16U) & 0xffU);
  const auto row_bytes = (static_cast<std::size_t>(width) * bits + 7U) / 8U;
  const auto stride = row_bytes + xpadding;
  const auto planes = layout.planar ? layout.components : 1U;
  const auto image_bytes = stride * height * planes;
  buffer.size_filled = image_offset + image_bytes;
  buffer.capacity = buffer.size_filled;
  buffer.data_size = buffer.size_filled;
  buffer.transport.resize(buffer.size_filled);
  fill_transport(buffer.transport);
  return buffer;
}

GenTL::GC_ERROR give_value(GenTL::INFO_DATATYPE* type, void* value, size_t* size,
                           GenTL::INFO_DATATYPE out_type, const void* data, std::size_t bytes) {
  if (type) *type = out_type;
  if (value && size) {
    const auto copied = *size < bytes ? *size : bytes;
    std::memcpy(value, data, copied);
    *size = copied;
  }
  return GenTL::GC_ERR_SUCCESS;
}

GenTL::GC_ERROR GC_CALLTYPE fake_event_get_data(GenTL::EVENT_HANDLE, void* data, size_t* size,
                                                std::uint64_t) {
  auto& state = *g_state;
  state.log.push_back("event");
  (void)size;
  if (state.timeout) return GenTL::GC_ERR_TIMEOUT;
  if (state.abort) return GenTL::GC_ERR_ABORT;
  auto* event = static_cast<GenTL::EVENT_NEW_BUFFER_DATA*>(data);
  event->pUserPointer = nullptr;
  event->BufferHandle = state.null_handle
      ? nullptr : reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
  return GenTL::GC_ERR_SUCCESS;
}

GenTL::GC_ERROR GC_CALLTYPE fake_event_kill(GenTL::EVENT_HANDLE) {
  g_state->abort = true;
  return GenTL::GC_ERR_SUCCESS;
}

GenTL::GC_ERROR GC_CALLTYPE fake_get_buffer_info(GenTL::DS_HANDLE, GenTL::BUFFER_HANDLE,
                                                 GenTL::BUFFER_INFO_CMD command,
                                                 GenTL::INFO_DATATYPE* type, void* value,
                                                 size_t* size) {
  const auto& buffer = g_state->buffer;
  if (const auto found = g_state->buffer_info_overrides.find(static_cast<int>(command));
      found != g_state->buffer_info_overrides.end()) {
    const auto& override = found->second;
    if (type) *type = override.type;
    if (size) {
      if (override.result == GenTL::GC_ERR_SUCCESS) {
        const auto available = std::min(override.size, override.bytes.size());
        const auto copied = std::min(*size, available);
        if (value && copied) std::memcpy(value, override.bytes.data(), copied);
        *size = override.size;
      }
    }
    return override.result;
  }
  const auto put_u64 = [&](std::uint64_t v, GenTL::INFO_DATATYPE out_type) {
    return give_value(type, value, size, out_type, &v, sizeof(v));
  };
  const auto put_size = [&](std::size_t v) {
    return give_value(type, value, size, GenTL::INFO_DATATYPE_SIZET, &v, sizeof(v));
  };
  const auto put_u32 = [&](std::uint32_t v) {
    return give_value(type, value, size, GenTL::INFO_DATATYPE_UINT32, &v, sizeof(v));
  };
  const auto put_bool = [&](bool v) {
    bool8_t raw = v;
    return give_value(type, value, size, GenTL::INFO_DATATYPE_BOOL8, &raw, sizeof(raw));
  };
  switch (command) {
    case GenTL::BUFFER_INFO_BASE: {
      const auto address = buffer.null_base
          ? std::uint64_t{0}
          : reinterpret_cast<std::uint64_t>(buffer.transport.data());
      return put_u64(address, GenTL::INFO_DATATYPE_PTR);
    }
    case GenTL::BUFFER_INFO_SIZE: return put_size(buffer.capacity);
    case GenTL::BUFFER_INFO_SIZE_FILLED: return put_size(buffer.size_filled);
    case GenTL::BUFFER_INFO_DATA_SIZE: return put_size(buffer.data_size);
    case GenTL::BUFFER_INFO_IMAGEOFFSET: return put_size(buffer.image_offset);
    case GenTL::BUFFER_INFO_YPADDING: return put_size(buffer.y_padding);
    case GenTL::BUFFER_INFO_DELIVERED_IMAGEHEIGHT: return put_size(buffer.delivered_height);
    case GenTL::BUFFER_INFO_IS_INCOMPLETE: return put_bool(buffer.incomplete);
    case GenTL::BUFFER_INFO_IMAGEPRESENT: return put_bool(buffer.image_present);
    case GenTL::BUFFER_INFO_CONTAINS_CHUNKDATA: return put_bool(buffer.contains_chunk_data);
    case GenTL::BUFFER_INFO_DATA_LARGER_THAN_BUFFER: return put_bool(buffer.data_larger_than_buffer);
    case GenTL::BUFFER_INFO_WIDTH: return put_u32(buffer.width);
    case GenTL::BUFFER_INFO_HEIGHT: return put_u32(buffer.height);
    case GenTL::BUFFER_INFO_PIXELFORMAT: return put_u64(buffer.pixel_format, GenTL::INFO_DATATYPE_UINT64);
    case GenTL::BUFFER_INFO_PAYLOADTYPE: return put_size(static_cast<std::size_t>(buffer.payload_type));
    case GenTL::BUFFER_INFO_PIXELFORMAT_NAMESPACE: return put_u64(buffer.format_namespace, GenTL::INFO_DATATYPE_UINT64);
    case GenTL::BUFFER_INFO_PIXEL_ENDIANNESS: return put_u32(buffer.pixel_endianness);
    case GenTL::BUFFER_INFO_XPADDING: return put_size(buffer.xpadding);
    case GenTL::BUFFER_INFO_FRAMEID:
      return buffer.frame_id_available
          ? put_u64(buffer.frame_id, GenTL::INFO_DATATYPE_UINT64)
          : GenTL::GC_ERR_NOT_IMPLEMENTED;
    case GenTL::BUFFER_INFO_TIMESTAMP:
      return buffer.timestamp_available
          ? put_u64(buffer.timestamp, GenTL::INFO_DATATYPE_UINT64)
          : GenTL::GC_ERR_NOT_IMPLEMENTED;
    case GenTL::BUFFER_INFO_TIMESTAMP_NS:
      return buffer.timestamp_ns_available
          ? put_u64(buffer.timestamp_ns, GenTL::INFO_DATATYPE_UINT64)
          : GenTL::GC_ERR_NOT_IMPLEMENTED;
    default: return GenTL::GC_ERR_NOT_IMPLEMENTED;
  }
}

GenTL::GC_ERROR GC_CALLTYPE fake_get_stream_info(GenTL::DS_HANDLE, GenTL::STREAM_INFO_CMD,
                                                 GenTL::INFO_DATATYPE*, void*, size_t*) {
  return GenTL::GC_ERR_ERROR;
}

GenTL::GC_ERROR GC_CALLTYPE fake_queue_buffer(GenTL::DS_HANDLE, GenTL::BUFFER_HANDLE) {
  auto& state = *g_state;
  ++state.queue_count;
  state.log.push_back("queue");
  if (!state.buffer.transport.empty())
    std::memset(state.buffer.transport.data(), queued_byte, state.buffer.transport.size());
  return state.queue_result;
}

GenTL::GC_ERROR GC_CALLTYPE fake_get_chunk_data(GenTL::DS_HANDLE, GenTL::BUFFER_HANDLE,
                                                GenTL::SINGLE_CHUNK_DATA* data, size_t* count) {
  const auto& chunks = g_state->buffer.chunks;
  if (!data) {
    *count = chunks.size();
    return chunks.empty() ? GenTL::GC_ERR_SUCCESS : GenTL::GC_ERR_BUFFER_TOO_SMALL;
  }
  const auto capacity = *count;
  const auto copied = capacity < chunks.size() ? capacity : chunks.size();
  for (std::size_t index = 0; index < copied; ++index) {
    data[index].ChunkID = chunks[index].id;
    data[index].ChunkOffset = static_cast<ptrdiff_t>(chunks[index].offset);
    data[index].ChunkLength = chunks[index].length;
  }
  *count = chunks.size();
  return copied == chunks.size() ? GenTL::GC_ERR_SUCCESS : GenTL::GC_ERR_BUFFER_TOO_SMALL;
}

GenTL::GC_ERROR GC_CALLTYPE fake_get_num_parts(GenTL::DS_HANDLE, GenTL::BUFFER_HANDLE,
                                               std::uint32_t* count) {
  *count = static_cast<std::uint32_t>(g_state->buffer.parts.size());
  return GenTL::GC_ERR_SUCCESS;
}

GenTL::GC_ERROR GC_CALLTYPE fake_get_part_info(GenTL::DS_HANDLE, GenTL::BUFFER_HANDLE,
                                               std::uint32_t index,
                                               GenTL::BUFFER_PART_INFO_CMD command,
                                               GenTL::INFO_DATATYPE* type, void* value,
                                               size_t* size) {
  const auto& parts = g_state->buffer.parts;
  if (index >= parts.size()) return GenTL::GC_ERR_INVALID_ID;
  const auto& part = parts[index];
  const auto put_u64 = [&](std::uint64_t v) {
    return give_value(type, value, size, GenTL::INFO_DATATYPE_UINT64, &v, sizeof(v));
  };
  const auto put_size = [&](std::size_t v) {
    return give_value(type, value, size, GenTL::INFO_DATATYPE_SIZET, &v, sizeof(v));
  };
  switch (command) {
    case GenTL::BUFFER_PART_INFO_BASE: {
      const auto address = reinterpret_cast<std::uint64_t>(
          g_state->buffer.transport.data() + part.offset);
      return give_value(type, value, size, GenTL::INFO_DATATYPE_PTR, &address, sizeof(address));
    }
    case GenTL::BUFFER_PART_INFO_DATA_SIZE: return part.size ? put_size(*part.size) : GenTL::GC_ERR_NOT_AVAILABLE;
    case GenTL::BUFFER_PART_INFO_WIDTH: return put_size(part.width);
    case GenTL::BUFFER_PART_INFO_HEIGHT: return put_size(part.height);
    case GenTL::BUFFER_PART_INFO_DELIVERED_IMAGEHEIGHT: return put_size(part.delivered_height);
    case GenTL::BUFFER_PART_INFO_DATA_TYPE: return put_size(static_cast<std::size_t>(part.data_type));
    case GenTL::BUFFER_PART_INFO_DATA_FORMAT: return put_u64(part.data_format);
    case GenTL::BUFFER_PART_INFO_DATA_FORMAT_NAMESPACE: return put_u64(part.format_namespace);
    case GenTL::BUFFER_PART_INFO_SOURCE_ID: return part.source_id ? put_u64(*part.source_id) : GenTL::GC_ERR_NOT_AVAILABLE;
    case GenTL::BUFFER_PART_INFO_REGION_ID: return part.region_id ? put_u64(*part.region_id) : GenTL::GC_ERR_NOT_AVAILABLE;
    case GenTL::BUFFER_PART_INFO_DATA_PURPOSE_ID: return part.purpose_id ? put_u64(*part.purpose_id) : GenTL::GC_ERR_NOT_AVAILABLE;
    case GenTL::BUFFER_PART_INFO_XPADDING: return put_size(part.xpadding);
    case GenTL::BUFFER_PART_INFO_XOFFSET:
      return part.x_offset ? put_size(*part.x_offset) : GenTL::GC_ERR_NOT_IMPLEMENTED;
    case GenTL::BUFFER_PART_INFO_YOFFSET:
      return part.y_offset ? put_size(*part.y_offset) : GenTL::GC_ERR_NOT_IMPLEMENTED;
    default: return GenTL::GC_ERR_NOT_IMPLEMENTED;
  }
}

onegen::Gentl make_fake_gentl() {
  onegen::Gentl gentl;
  gentl.EventGetData = &fake_event_get_data;
  gentl.EventKill = &fake_event_kill;
  gentl.DSGetBufferInfo = &fake_get_buffer_info;
  gentl.DSGetInfo = &fake_get_stream_info;
  gentl.DSQueueBuffer = &fake_queue_buffer;
  gentl.DSGetBufferChunkData = &fake_get_chunk_data;
  gentl.DSGetNumBufferParts = &fake_get_num_parts;
  gentl.DSGetBufferPartInfo = &fake_get_part_info;
  return gentl;
}

struct Fixture {
  onegen::Gentl gentl = make_fake_gentl();
  onegen::NodeMap features;
  onegen::NodeMap stream_features;
  std::string stream_id = "stream-7";
  std::optional<onegen::Frame::Scan3dGeometry> scan3d_geometry;
  std::vector<onegen::Frame::ComponentIdentity> components;
  onegen::detail::AcquisitionContext context;
  FakeState state;

  Fixture() {
    g_state = &state;
    context.gentl = &gentl;
    context.stream = reinterpret_cast<GenTL::DS_HANDLE>(static_cast<std::uintptr_t>(0x10));
    context.new_buffer_event =
        reinterpret_cast<GenTL::EVENT_HANDLE>(static_cast<std::uintptr_t>(0x20));
    context.features = &features;
    context.stream_features = &stream_features;
    context.stream_index = 7;
    context.stream_id = &stream_id;
    context.scan3d_geometry = &scan3d_geometry;
    context.components = &components;
  }
  ~Fixture() { g_state = nullptr; }
};

void reset_fake(Fixture& fixture, FakeBuffer buffer) {
  fixture.state.buffer = std::move(buffer);
  fixture.state.queue_result = GenTL::GC_ERR_SUCCESS;
  fixture.state.queue_count = 0;
  fixture.state.timeout = false;
  fixture.state.abort = false;
  fixture.state.null_handle = false;
  fixture.state.buffer_info_overrides.clear();
  fixture.state.log.clear();
}

bool same_buffer_info(const onegen::Frame::BufferInfo& left,
                      const onegen::Frame::BufferInfo& right) {
  return left.capacity == right.capacity && left.size_filled == right.size_filled
      && left.data_size == right.data_size && left.image_offset == right.image_offset
      && left.size_filled_present == right.size_filled_present
      && left.data_size_present == right.data_size_present
      && left.image_end == right.image_end
      && left.y_padding == right.y_padding
      && left.delivered_image_height == right.delivered_image_height
      && left.incomplete == right.incomplete && left.image_present == right.image_present
      && left.contains_chunk_data == right.contains_chunk_data
      && left.diagnostic == right.diagnostic;
}

bool same_double(double left, double right) {
  return left == right || (std::isnan(left) && std::isnan(right));
}

bool same_geometry(const std::optional<onegen::Frame::Scan3dGeometry>& left,
                   const std::optional<onegen::Frame::Scan3dGeometry>& right) {
  if (left.has_value() != right.has_value()) return false;
  if (!left) return true;
  const auto& a = *left;
  const auto& b = *right;
  for (std::size_t axis = 0; axis < 2; ++axis) {
    const auto& ar = a.reported_ab[axis];
    const auto& br = b.reported_ab[axis];
    if (ar.scale != br.scale || ar.offset != br.offset || ar.invalid_enabled != br.invalid_enabled
        || ar.invalid_value != br.invalid_value) return false;
  }
  return a.scale == b.scale && a.offset == b.offset && a.invalid_value == b.invalid_value
      && a.invalid_enabled == b.invalid_enabled && a.distance_unit == b.distance_unit
      && a.output_mode == b.output_mode && a.coordinate_system == b.coordinate_system
      && a.baseline_unit == b.baseline_unit
      && a.reported_c_scale == b.reported_c_scale && a.reported_c_offset == b.reported_c_offset
      && a.reported_c_invalid_enabled == b.reported_c_invalid_enabled
      && a.reported_c_invalid_value == b.reported_c_invalid_value
      && a.calibrated_axes == b.calibrated_axes
      && same_double(a.focal_length, b.focal_length) && same_double(a.baseline, b.baseline)
      && same_double(a.principal_u, b.principal_u) && same_double(a.principal_v, b.principal_v);
}

bool same_metadata(const onegen::Frame& left, const onegen::Frame& right) {
  if (left.width != right.width || left.height != right.height || left.stride != right.stride
      || left.payload_type != right.payload_type || left.pixel_format != right.pixel_format
      || left.format_namespace != right.format_namespace
      || left.reported_layout != right.reported_layout
      || left.pixel_endianness != right.pixel_endianness || left.frame_id != right.frame_id
      || left.frame_id_present != right.frame_id_present
      || left.timestamp != right.timestamp || left.timestamp_present != right.timestamp_present
      || left.timestamp_ns != right.timestamp_ns
      || left.timestamp_ns_present != right.timestamp_ns_present
      || left.stream_index != right.stream_index || left.stream_id != right.stream_id
      || !same_buffer_info(left.buffer_info, right.buffer_info)
      || !same_geometry(left.scan3d_geometry, right.scan3d_geometry)
      || left.components.size() != right.components.size())
    return false;
  for (std::size_t index = 0; index < left.components.size(); ++index)
    if (left.components[index].id != right.components[index].id
        || left.components[index].name != right.components[index].name)
      return false;
  return true;
}

bool contains_byte(const std::vector<std::uint8_t>& bytes, std::uint8_t value) {
  return std::any_of(bytes.begin(), bytes.end(), [value](std::uint8_t b) { return b == value; });
}

bool all_guard(const std::vector<std::uint8_t>& bytes, std::size_t begin, std::size_t end) {
  return std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(begin),
                     bytes.begin() + static_cast<std::ptrdiff_t>(end),
                     [](std::uint8_t b) { return b == guard_byte; });
}

// T1
void owned_parity_mono8_bayer_padded() {
  for (const auto format : {mono8, bayer_rg8}) {
    Fixture fixture;
    auto input = make_buffer(4, 3, 2, format, 2);
    const auto transport = input.transport;
    reset_fake(fixture, std::move(input));
    fixture.scan3d_geometry.emplace();
    fixture.scan3d_geometry->scale = {0.5, 1.5, 2.5};
    fixture.scan3d_geometry->distance_unit = "mm";
    fixture.scan3d_geometry->baseline = 0.1;
    fixture.scan3d_geometry->baseline_unit = "m";
    fixture.scan3d_geometry->reported_ab[0] = {1.5, 0.25, false, 0.0};
    fixture.scan3d_geometry->reported_ab[1] = {2.0, std::nullopt, true, 7.0};
    fixture.scan3d_geometry->reported_c_scale = 2.5;
    fixture.scan3d_geometry->reported_c_invalid_enabled = false;
    fixture.scan3d_geometry->reported_c_invalid_value = 0.0;
    fixture.components = {{1, "Intensity"}, {65281, "Phase"}};

    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    const std::vector<std::uint8_t> expected_payload(transport.begin() + 2, transport.end());
    assert(owned.payload == expected_payload);
    assert(owned.parts.empty() && owned.chunks.empty());
    assert(owned.width == 4 && owned.height == 3 && owned.stride == 6);
    assert(owned.pixel_format == format);
    assert(owned.payload_type == GenTL::PAYLOAD_TYPE_IMAGE);
    assert(owned.format_namespace == 0 && owned.pixel_endianness == 0);
    assert(owned.frame_id == 1234 && owned.frame_id_present);
    assert(owned.timestamp == 5678 && owned.timestamp_present);
    assert(owned.timestamp_ns == 9012 && owned.timestamp_ns_present);
    assert(owned.buffer_info.capacity == transport.size());
    assert(owned.buffer_info.size_filled == transport.size());
    assert(owned.buffer_info.data_size == transport.size());
    assert(owned.buffer_info.image_offset == 2);
    assert(owned.buffer_info.y_padding == 0);
    assert(owned.buffer_info.delivered_image_height == 0);
    assert(!owned.buffer_info.incomplete && owned.buffer_info.image_present);
    assert(!owned.buffer_info.contains_chunk_data && owned.buffer_info.diagnostic.empty());
    assert(owned.stream_index == 7 && owned.stream_id == "stream-7");
    assert(owned.scan3d_geometry && owned.scan3d_geometry->distance_unit == "mm");
    assert((owned.scan3d_geometry->scale == std::array<double, 3>{0.5, 1.5, 2.5}));
    assert(owned.components.size() == 2 && owned.components[1].id == 65281);

    onegen::Frame reference = owned;
    reference.payload.clear();
    onegen::copy_single_payload(reference, transport.data(), transport.size());
    assert(reference.payload == owned.payload);
    assert(same_metadata(reference, owned));
  }
}

// T1b
void capture_identity_presence_and_zero() {
  Fixture fixture;

  // Zero is a valid producer value when the same buffer reports it.
  auto zero = make_buffer(4, 3, 0, mono8);
  zero.frame_id = 0;
  zero.frame_id_available = true;
  zero.timestamp = 0;
  zero.timestamp_available = true;
  zero.timestamp_ns = 0;
  zero.timestamp_ns_available = true;
  reset_fake(fixture, zero);
  const auto zeroOwned = onegen::detail::grab_owned(fixture.context, 100);
  assert(zeroOwned.frame_id == 0 && zeroOwned.frame_id_present);
  assert(zeroOwned.timestamp == 0 && zeroOwned.timestamp_present);
  assert(zeroOwned.timestamp_ns == 0 && zeroOwned.timestamp_ns_present);

  // Unsupported commands are missing and never inherit another clock's value.
  auto missing = make_buffer(4, 3, 0, mono8);
  missing.frame_id = 111;
  missing.frame_id_available = false;
  missing.timestamp = 222;
  missing.timestamp_available = false;
  missing.timestamp_ns = 333;
  missing.timestamp_ns_available = true;
  reset_fake(fixture, missing);
  const auto missingOwned = onegen::detail::grab_owned(fixture.context, 100);
  assert(missingOwned.frame_id == 0 && !missingOwned.frame_id_present);
  assert(missingOwned.timestamp == 0 && !missingOwned.timestamp_present);
  assert(missingOwned.timestamp_ns == 333 && missingOwned.timestamp_ns_present);

  // Reused frames clear presence before reading the next buffer, and direct copies keep it.
  onegen::Frame reused;
  reused.frame_id = 1;
  reused.frame_id_present = true;
  reused.timestamp = 2;
  reused.timestamp_present = true;
  reused.timestamp_ns = 3;
  reused.timestamp_ns_present = true;
  reused.timestamp_frequency = 4;
  reused.exposure_time_us = 5.0;
  onegen::detail::reset_reusable_frame(reused);
  assert(reused.frame_id == 0 && !reused.frame_id_present);
  assert(reused.timestamp == 0 && !reused.timestamp_present);
  assert(reused.timestamp_ns == 0 && !reused.timestamp_ns_present);
  assert(reused.timestamp_frequency == 0 && !reused.exposure_time_us);

  onegen::Frame directSource;
  directSource.frame_id = 0;
  directSource.frame_id_present = true;
  directSource.timestamp = 555;
  directSource.timestamp_present = true;
  directSource.timestamp_ns = 777;
  directSource.timestamp_ns_present = false;
  directSource.timestamp_frequency = 1000;
  onegen::Frame directCopy;
  onegen::detail::copy_frame_metadata_reusing_capacity(directCopy, directSource);
  assert(directCopy.frame_id == 0 && directCopy.frame_id_present);
  assert(directCopy.timestamp == 555 && directCopy.timestamp_present);
  assert(directCopy.timestamp_ns == 777 && !directCopy.timestamp_ns_present);
  assert(directCopy.timestamp_frequency == 1000 && !directCopy.exposure_time_us);
}

void capture_metadata_requires_exact_numeric_facts() {
  Fixture fixture;
  const auto buffer = make_buffer(4, 3, 0, mono8);
  const auto overrideInfo = [&](GenTL::BUFFER_INFO_CMD command,
                                GenTL::GC_ERROR result, GenTL::INFO_DATATYPE type,
                                std::size_t size, std::uint64_t bytes) {
    BufferInfoOverride value;
    value.result = result;
    value.type = type;
    value.size = size;
    value.bytes[0] = static_cast<unsigned char>(bytes & 0xffU);
    if (size >= 2) {
      for (std::size_t index = 1; index < std::min(size, value.bytes.size()); ++index)
        value.bytes[index] = static_cast<unsigned char>((bytes >> (index * 8U)) & 0xffU);
    }
    fixture.state.buffer_info_overrides[static_cast<int>(command)] = value;
  };
  const auto grab = [&] {
    return onegen::detail::grab_owned(fixture.context, 100);
  };
  const std::array<GenTL::BUFFER_INFO_CMD, 3> commands{
      GenTL::BUFFER_INFO_FRAMEID, GenTL::BUFFER_INFO_TIMESTAMP,
      GenTL::BUFFER_INFO_TIMESTAMP_NS};
  for (const auto command : commands) {
    const auto present = [&](const onegen::Frame& frame) {
      if (command == GenTL::BUFFER_INFO_FRAMEID) return frame.frame_id_present;
      if (command == GenTL::BUFFER_INFO_TIMESTAMP) return frame.timestamp_present;
      return frame.timestamp_ns_present;
    };
    const auto value = [&](const onegen::Frame& frame) {
      if (command == GenTL::BUFFER_INFO_FRAMEID) return frame.frame_id;
      if (command == GenTL::BUFFER_INFO_TIMESTAMP) return frame.timestamp;
      return frame.timestamp_ns;
    };
    const auto checkInvalid = [&](const GenTL::INFO_DATATYPE type, const std::size_t size,
                                  const std::uint64_t bytes) {
      reset_fake(fixture, buffer);
      overrideInfo(command, GenTL::GC_ERR_SUCCESS, type, size, bytes);
      const auto frame = grab();
      assert(!present(frame) && value(frame) == 0);
      // Generic buffer observations stay available even when metadata is malformed.
      assert(frame.width == 4 && frame.height == 3 && frame.payload.size() == 12);
    };
    checkInvalid(GenTL::INFO_DATATYPE_PTR, sizeof(std::uint64_t), 0x1122334455667788ULL);
    checkInvalid(GenTL::INFO_DATATYPE_BOOL8, 1, 1);
    checkInvalid(GenTL::INFO_DATATYPE_FLOAT64, sizeof(double), 0x3ff0000000000000ULL);
    checkInvalid(GenTL::INFO_DATATYPE_UINT64, 0, 0);
    checkInvalid(GenTL::INFO_DATATYPE_UINT64, 4, 99);
    checkInvalid(GenTL::INFO_DATATYPE_UINT64, 16, 99);
    checkInvalid(GenTL::INFO_DATATYPE_INT64, sizeof(std::int64_t), 0xffffffffffffffffULL);

    // Valid GenTL integer types with their exact reported size remain facts.
    reset_fake(fixture, buffer);
    overrideInfo(command, GenTL::GC_ERR_SUCCESS, GenTL::INFO_DATATYPE_UINT32, 4, 42);
    const auto unsigned32 = grab();
    assert(present(unsigned32) && value(unsigned32) == 42);
    reset_fake(fixture, buffer);
    overrideInfo(command, GenTL::GC_ERR_SUCCESS, GenTL::INFO_DATATYPE_INT32, 4, 43);
    const auto signed32 = grab();
    assert(present(signed32) && value(signed32) == 43);
    reset_fake(fixture, buffer);
    overrideInfo(command, GenTL::GC_ERR_SUCCESS, GenTL::INFO_DATATYPE_UINT64, 8, 0);
    const auto zero = grab();
    assert(present(zero) && value(zero) == 0);
  }
}

// Exact reported acquisition facts survive the existing owned transfer, including
// zero-valued fields and a normally unavailable optional metadata query.
void source_layout_facts_retained() {
  Fixture fixture;
  auto input = make_buffer(2, 2, 0, mono8);
  input.format_namespace = GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT;
  input.delivered_height = 2;
  reset_fake(fixture, input);
  const auto single = onegen::detail::grab_owned(fixture.context, 100);
  const auto& root = single.reported_layout;
  assert(root.width == 2 && root.height == 2 && root.delivered_height == 2);
  assert(root.format == mono8 && root.format_namespace == GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT);
  assert(root.pixel_endianness == 0 && root.x_padding == 0);
  assert(!root.x_offset && !root.y_offset);

  input.parts.push_back({0, 4, 2, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8,
                         GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT, 0, 20, 30, 0, 0, 7});
  reset_fake(fixture, input);
  const auto multipart = onegen::detail::grab_owned(fixture.context, 100);
  assert(multipart.parts.size() == 1);
  const auto& part = multipart.parts.front();
  const auto& facts = part.reported_layout;
  assert(part.payload == input.transport);
  assert(facts.width == 2 && facts.height == 2 && facts.delivered_height == 2);
  assert(facts.format == mono8 && facts.format_namespace == GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT);
  assert(facts.part_type == GenTL::PART_DATATYPE_2D_IMAGE && facts.source_id == 0);
  assert(facts.region_id == 20 && facts.purpose_id == 30);
  assert(facts.x_padding == 0 && facts.x_offset == 0 && facts.y_offset == 7);

  onegen::Frame reused;
  onegen::detail::copy_frame_metadata_reusing_capacity(reused, single);
  assert(reused.reported_layout == root);
  onegen::detail::reset_reusable_frame(reused);
  assert(reused.reported_layout == onegen::Frame::ReportedLayout{});
}

void multipart_optional_identity_reports() {
  Fixture fixture;
  auto input = make_buffer(2, 2, 0, mono8);
  input.parts = {{0,2,2,1,1,GenTL::PART_DATATYPE_2D_IMAGE,mono8,4,0,0,0,0,0,0},
                 {2,2,2,1,1,GenTL::PART_DATATYPE_2D_IMAGE,mono8,4,std::nullopt,std::nullopt,std::nullopt,0,2,0}};
  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  assert(owned.parts.size()==2 && fixture.state.queue_count==1);
  assert(owned.parts[0].reported_layout.source_id==0 && owned.parts[0].reported_layout.region_id==0);
  assert(!owned.parts[1].reported_layout.source_id && !owned.parts[1].reported_layout.region_id);
  assert(owned.parts[0].reported_layout.purpose_id==0 && !owned.parts[1].reported_layout.purpose_id);
  assert(owned.parts[0].reported_layout.x_offset==0 && owned.parts[1].reported_layout.x_offset==2);
  assert(owned.parts[0].payload.size()==2 && owned.parts[1].payload.size()==2);
}

// T2
void owned_parity_parts_and_chunks() {
  {
    Fixture fixture;
    auto input = make_buffer(4, 3, 0, mono8);
    const auto transport = input.transport;
    input.parts.push_back({0, 6, 2, 3, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 10, 20, 30, 0});
    input.parts.push_back({6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    reset_fake(fixture, std::move(input));
    fixture.components = {{9, "Depth"}};

    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.parts.size() == 2 && owned.parts[1].payload.empty());
    assert(owned.payload.empty());
    assert(owned.chunks.empty());
    assert(owned.parts[0].payload
           == std::vector<std::uint8_t>(transport.begin(), transport.begin() + 6));
    assert(owned.parts[0].width == 2 && owned.parts[0].height == 2);
    assert(owned.parts[0].stride == 2);
    assert(owned.parts[0].data_type == GenTL::PART_DATATYPE_2D_IMAGE);
    assert(owned.parts[0].data_format == mono8);
    assert(owned.parts[0].source_id == 10 && owned.parts[0].region_id == 20
           && owned.parts[0].purpose_id == 30);
    assert(owned.components.size() == 1 && owned.components[0].name == "Depth");
  }
  {
    Fixture fixture;
    auto input = make_buffer(4, 3, 0, mono8);
    input.contains_chunk_data = true;
    input.chunks.push_back({17, 12, 2});
    input.chunks.push_back({18, 14, 1});
    input.size_filled = 15;
    input.capacity = 15;
    input.data_size = 15;
    input.transport.resize(15);
    fill_transport(input.transport);
    const auto transport = input.transport;
    reset_fake(fixture, std::move(input));

    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.parts.empty());
    assert(owned.chunks.size() == 2);
    assert(owned.chunks[0].id == 17 && owned.chunks[0].offset == 12);
    assert(owned.chunks[0].payload == std::vector<std::uint8_t>({transport[12], transport[13]}));
    assert(owned.chunks[1].id == 18 && owned.chunks[1].payload
           == std::vector<std::uint8_t>({transport[14]}));
    assert(owned.payload == std::vector<std::uint8_t>(transport.begin(), transport.begin() + 12));
    assert(owned.buffer_info.contains_chunk_data);
  }
}

// Producers divide the bytes of an image by whole bytes for each row. Eight rows of five 12-bit samples that follow
// each other take 60 bytes, so such a producer reports seven rows of eight bytes.
void rows_that_share_bytes_keep_their_height() {
  constexpr std::uint64_t mono12_packed = 0x010c0006;
  const auto grab = [](FakeBuffer input) {
    Fixture fixture;
    reset_fake(fixture, std::move(input));
    return onegen::detail::grab_owned(fixture.context, 100);
  };
  const auto image = [&](const std::size_t filled, const std::uint32_t delivered) {
    auto input = make_buffer(5, 8, 0, mono12_packed);
    input.transport.resize(filled);
    input.capacity = input.size_filled = input.data_size = filled;
    input.delivered_height = delivered;
    return input;
  };
  const auto whole = grab(image(60, 7));
  assert(whole.height == 8 && whole.stride == 8 && whole.payload.size() == 60);
  assert(whole.buffer_info.delivered_image_height == 7);
  const auto padded = grab(image(64, 8));
  assert(padded.height == 8 && padded.payload.size() == 64);
  // A camera that really ends the image early keeps the smaller height.
  const auto partial = grab(image(30, 3));
  assert(partial.height == 3);

  // Chunks behind the image, with and without a descriptor for the image itself.
  for (const bool described : {true, false}) {
    auto input = image(78, 7);
    input.contains_chunk_data = true;
    if (described) input.chunks.push_back({1, 0, 60});
    input.chunks.push_back({17, described ? std::size_t{68} : std::size_t{60}, 2});
    const auto chunked = grab(std::move(input));
    assert(chunked.height == 8 && chunked.payload.size() == 60);
  }

  // Seven rows are seven rows, although the bytes with their padding, or with the chunks behind them, would hold eight.
  auto spaced = image(63, 7);
  spaced.xpadding = 1;
  const auto spaced_rows = grab(std::move(spaced));
  assert(spaced_rows.height == 7 && spaced_rows.stride == 9 && spaced_rows.payload.size() == 63);
  for (const std::size_t bytes : {std::size_t{53}, std::size_t{56}}) { // Without and with whole bytes for each row.
    for (const int descriptors : {0, 1, 2}) {
      auto input = image(60, 7);
      input.contains_chunk_data = true;
      if (descriptors == 2) input.chunks.push_back({1, 0, bytes});
      if (descriptors >= 1) input.chunks.push_back({17, bytes, 60 - bytes});
      const auto shorter = grab(std::move(input));
      assert(shorter.height == 7);
      assert(!descriptors || shorter.payload.size() == bytes);
    }
  }

  const auto part = [&](const std::size_t bytes, const std::size_t xpadding) {
    auto input = image(bytes, 0);
    input.parts.push_back({0, bytes, 5, 8, 7, GenTL::PART_DATATYPE_2D_IMAGE, mono12_packed, 0, 0, 0, 0, xpadding});
    const auto frame = grab(std::move(input));
    assert(frame.parts.size() == 1 && frame.parts[0].payload.size() == bytes);
    return frame.parts[0].height;
  };
  assert(part(60, 0) == 8);
  assert(part(63, 1) == 7 && part(56, 0) == 7 && part(53, 0) == 7);
}

// T3
void borrowed_matches_owned() {
  for (const auto format : {mono8, bayer_rg8}) {
    Fixture fixture;
    auto input = make_buffer(4, 3, 2, format, 2);
    reset_fake(fixture, input);
    fixture.scan3d_geometry.emplace();
    fixture.scan3d_geometry->scale = {1.0, 2.0, 3.0};
    fixture.components = {{7, "Intensity"}};
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);

    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(owned.payload.size() + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, owned.payload.size());
    const auto borrowed =
        onegen::detail::grab_one_into(fixture.context, 100, {destination});
    assert(fixture.state.queue_count == 1);
    assert(borrowed.write.status == onegen::FrameWriteStatus::Written);
    assert(borrowed.write.used_bytes == owned.payload.size());
    assert(borrowed.write.required_bytes == owned.payload.size());
    assert(std::equal(destination.begin(), destination.end(), owned.payload.begin()));
    assert(same_metadata(owned, borrowed.metadata));
    assert(borrowed.metadata.payload.empty());
    assert(borrowed.metadata.parts.empty() && borrowed.metadata.chunks.empty());
    assert(all_guard(backing, 0, 16));
    assert(all_guard(backing, 16 + owned.payload.size(), backing.size()));
  }
}

// T4
void borrowed_copy_happens_while_pinned() {
  Fixture fixture;
  auto input = make_buffer(4, 3, 0, mono8);
  const auto required = input.size_filled;
  reset_fake(fixture, std::move(input));
  std::vector<std::uint8_t> backing(required + 32, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, required);

  onegen::Frame scratch;
  onegen::detail::with_pinned_buffer(
      fixture.context, 100, onegen::detail::PinnedExtraction::BorrowedImageOnly, scratch,
      [&](onegen::detail::PinnedBuffer& buffer) {
        fixture.state.log.push_back("visit-begin");
        const onegen::BorrowedFrameView view(buffer.metadata(), buffer.transport());
        const auto written = onegen::write_frame(view, {destination});
        assert(written.status == onegen::FrameWriteStatus::Written);
        fixture.state.log.push_back("visit-end");
      });

  assert(fixture.state.queue_count == 1);
  const std::vector<std::string> expected{"event", "visit-begin", "visit-end", "queue"};
  assert(fixture.state.log == expected);
  assert(!contains_byte(backing, queued_byte));
  assert(all_guard(backing, 0, 16));
  assert(all_guard(backing, 16 + required, backing.size()));
}

// T5
void view_not_retained() {
  static_assert(!std::is_copy_constructible_v<onegen::BorrowedFrameView>);
  static_assert(!std::is_copy_assignable_v<onegen::BorrowedFrameView>);
  static_assert(!std::is_move_constructible_v<onegen::BorrowedFrameView>);
  static_assert(!std::is_move_assignable_v<onegen::BorrowedFrameView>);
  static_assert(!std::is_copy_constructible_v<onegen::detail::PinnedBuffer>);
  static_assert(!std::is_copy_assignable_v<onegen::detail::PinnedBuffer>);
  static_assert(!std::is_move_constructible_v<onegen::detail::PinnedBuffer>);
  static_assert(!std::is_move_assignable_v<onegen::detail::PinnedBuffer>);

  Fixture fixture;
  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  const std::uint8_t* stashed = nullptr;
  onegen::Frame scratch;
  onegen::detail::with_pinned_buffer(
      fixture.context, 100, onegen::detail::PinnedExtraction::BorrowedImageOnly, scratch,
      [&](onegen::detail::PinnedBuffer& buffer) { stashed = buffer.transport().data(); });
  assert(stashed != nullptr);
  assert(*stashed == queued_byte);
}

// T6
void no_intermediate_image_allocation() {
  Fixture fixture;
  auto input = make_buffer(1024, 1024, 0, mono8);
  const auto image_bytes = input.transport.size();
  assert(image_bytes == 1024U * 1024U);
  reset_fake(fixture, std::move(input));
  std::vector<std::uint8_t> backing(image_bytes + 32, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, image_bytes);

  g_largest_allocation.store(0, std::memory_order_relaxed);
  g_track_allocations.store(true, std::memory_order_relaxed);
  onegen::detail::BorrowedGrabResult result;
  try {
    result = onegen::detail::grab_one_into(fixture.context, 100, {destination});
  } catch (...) {
    g_track_allocations.store(false, std::memory_order_relaxed);
    throw;
  }
  g_track_allocations.store(false, std::memory_order_relaxed);
  assert(result.write.status == onegen::FrameWriteStatus::Written);
  assert(result.write.used_bytes == image_bytes);
  assert(g_largest_allocation.load(std::memory_order_relaxed) < image_bytes);
}

// T7
void capacity_rejections() {
  Fixture fixture;
  auto input = make_buffer(4, 3, 0, mono8);
  const auto transport = input.transport;
  const std::size_t required = input.size_filled;
  const auto rejected = [&](std::size_t capacity, bool empty_span) {
    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    const auto destination = empty_span
        ? std::span<std::uint8_t>{}
        : std::span<std::uint8_t>(backing).subspan(16, capacity);
    const auto result = onegen::detail::grab_one_into(fixture.context, 100, {destination});
    assert(result.write.status == onegen::FrameWriteStatus::InsufficientCapacity);
    assert(result.write.used_bytes == 0);
    assert(result.write.required_bytes == required);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
    assert(fixture.state.queue_count == 1);
    assert(result.metadata.payload.empty());
  };

  rejected(required - 1, false);
  rejected(0, false);
  rejected(0, true);

  reset_fake(fixture, input);
  std::vector<std::uint8_t> backing(required + 32, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, required + 16);
  const auto result = onegen::detail::grab_one_into(fixture.context, 100, {destination});
  assert(result.write.status == onegen::FrameWriteStatus::Written);
  assert(result.write.used_bytes == required && result.write.required_bytes == required);
  assert(std::equal(transport.begin(), transport.end(), destination.begin()));
  assert(all_guard(backing, 0, 16));
  assert(all_guard(backing, 16 + required, backing.size()));
  assert(fixture.state.queue_count == 1);
}

// T8
void malformed_rejections() {
  Fixture fixture;
  const auto rejected = [&](const FakeBuffer& input) {
    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    bool threw = false;
    try {
      onegen::detail::grab_one_into(fixture.context, 100, {destination});
    } catch (const onegen::Error&) {
      threw = true;
    }
    assert(threw);
    assert(fixture.state.queue_count == 1);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };

  rejected(make_buffer(0, 3, 0, mono8));
  rejected(make_buffer(4, 0, 0, mono8));

  {
    FakeBuffer input;
    input.width = 1;
    input.height = 4;
    input.xpadding = (std::numeric_limits<std::size_t>::max)() - 4;
    input.pixel_format = mono8;
    input.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
    input.image_present = true;
    input.size_filled = 16;
    input.capacity = 16;
    input.data_size = 16;
    input.transport.assign(16, 1);
    rejected(input);
  }
  {
    auto input = make_buffer(4, 3, 0, mono8);
    input.image_offset = input.size_filled + 1;
    rejected(input);
  }
  {
    auto input = make_buffer(4, 3, 0, mono8);
    input.size_filled -= 1;
    input.data_size = input.size_filled;
    input.capacity = input.size_filled;
    input.transport.resize(input.size_filled);
    rejected(input);
  }
  {
    auto input = make_buffer(4, 3, 0, mono8);
    input.capacity -= 1;
    rejected(input);
  }
  {
    auto input = make_buffer(4, 3, 0, mono8);
    input.null_base = true;
    rejected(input);
  }
}

// T9
void unsupported_layouts() {
  Fixture fixture;
  const auto expect_unsupported = [&](FakeBuffer input, std::size_t owned_payload,
                                      std::size_t owned_parts, std::size_t owned_chunks) {
    const auto original = input;
    reset_fake(fixture, std::move(input));
    std::vector<std::uint8_t> backing(128, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 64);
    const auto borrowed = onegen::detail::grab_one_into(fixture.context, 100, {destination});
    assert(fixture.state.queue_count == 1);
    assert(borrowed.write.status == onegen::FrameWriteStatus::UnsupportedLayout);
    assert(borrowed.write.used_bytes == 0 && borrowed.write.required_bytes == 0);
    assert(borrowed.metadata.payload.empty());
    assert(borrowed.metadata.parts.empty() && borrowed.metadata.chunks.empty());
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));

    reset_fake(fixture, original);
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.payload.size() == owned_payload);
    assert(owned.parts.size() == owned_parts);
    assert(owned.chunks.size() == owned_chunks);
  };

  expect_unsupported(make_buffer(4, 2, 0, undefined_pfnc), 16, 0, 0);
  expect_unsupported(make_buffer(2, 2, 0, planar_abc32f), 48, 0, 0);

  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.payload_type = GenTL::PAYLOAD_TYPE_JPEG;
    expect_unsupported(std::move(input), 8, 0, 0);
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.contains_chunk_data = true;
    input.chunks.push_back({17, 8, 2});
    input.size_filled = 10;
    input.capacity = 10;
    input.data_size = 10;
    input.transport.resize(10);
    fill_transport(input.transport);
    expect_unsupported(std::move(input), 8, 0, 1);
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.parts.push_back({0, 8, 4, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 3, 4, 5, 0});
    expect_unsupported(std::move(input), 0, 1, 0);
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.payload_type = GenTL::PAYLOAD_TYPE_CHUNK_ONLY;
    input.image_present = false;
    expect_unsupported(std::move(input), 8, 0, 0);
  }
}

// T10
void requeue_exactly_once_on_visitor_exception() {
  Fixture fixture;
  onegen::Frame scratch;
  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  onegen::detail::with_pinned_buffer(
      fixture.context, 100, onegen::detail::PinnedExtraction::Owned, scratch,
      [](onegen::detail::PinnedBuffer&) {});
  assert(fixture.state.queue_count == 1);

  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  bool runtime_caught = false;
  try {
    onegen::detail::with_pinned_buffer(
        fixture.context, 100, onegen::detail::PinnedExtraction::Owned, scratch,
        [](onegen::detail::PinnedBuffer&) { throw std::runtime_error("boom"); });
  } catch (const std::runtime_error& error) {
    runtime_caught = std::string(error.what()) == "boom";
  }
  assert(runtime_caught);
  assert(fixture.state.queue_count == 1);

  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  int integer_caught = 0;
  try {
    onegen::detail::with_pinned_buffer(
        fixture.context, 100, onegen::detail::PinnedExtraction::Owned, scratch,
        [](onegen::detail::PinnedBuffer&) { throw 7; });
  } catch (int value) {
    integer_caught = value;
  }
  assert(integer_caught == 7);
  assert(fixture.state.queue_count == 1);
}

// T11
void requeue_failure_not_retried() {
  Fixture fixture;
  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  fixture.state.queue_result = GenTL::GC_ERR_ERROR;
  std::vector<std::uint8_t> backing(64, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
  bool threw = false;
  try {
    onegen::detail::grab_one_into(fixture.context, 100, {destination});
  } catch (const onegen::Error&) {
    threw = true;
  }
  assert(threw);
  assert(fixture.state.queue_count == 1);
}

// T12
void no_buffer_no_requeue() {
  Fixture fixture;
  const auto input = make_buffer(4, 2, 0, mono8);
  const auto expect_error = [&](const char* expected_text) {
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    bool threw = false;
    try {
      onegen::detail::grab_one_into(fixture.context, 100, {destination});
    } catch (const onegen::Error& error) {
      threw = true;
      if (expected_text) assert(std::string(error.what()) == expected_text);
    }
    assert(threw);
    assert(fixture.state.queue_count == 0);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };

  reset_fake(fixture, input);
  fixture.state.timeout = true;
  expect_error("grab timeout");

  reset_fake(fixture, input);
  fixture.state.abort = true;
  expect_error(nullptr);

  reset_fake(fixture, input);
  fixture.state.null_handle = true;
  expect_error(nullptr);
}

// T13
void stop_while_pinned() {
  Fixture fixture;
  reset_fake(fixture, make_buffer(4, 2, 0, mono8));
  bool stopped = false;
  onegen::Frame scratch;
  onegen::detail::with_pinned_buffer(
      fixture.context, 100, onegen::detail::PinnedExtraction::Owned, scratch,
      [&](onegen::detail::PinnedBuffer&) {
        stopped = true;
        fixture.context.gentl->EventKill(fixture.context.new_buffer_event);
      });
  assert(stopped);
  assert(fixture.state.queue_count == 1);

  bool threw = false;
  try {
    onegen::detail::grab_owned(fixture.context, 100);
  } catch (const onegen::Error&) {
    threw = true;
  }
  assert(threw);
  assert(fixture.state.queue_count == 1);
}

// T14
void incomplete_buffer_parity() {
  Fixture fixture;
  auto input = make_buffer(4, 4, 0, mono8);
  input.capacity = 16;
  input.size_filled = 12;
  input.data_size = 12;
  input.transport.resize(12);
  fill_transport(input.transport);
  input.delivered_height = 3;
  input.incomplete = true;
  const auto transport = input.transport;

  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  assert(fixture.state.queue_count == 1);
  // The declared height is kept; the delivered height and the 12 delivered bytes stay in the metadata.
  assert(owned.height == 4 && owned.buffer_info.delivered_image_height == 3);
  assert(owned.buffer_info.incomplete);
  assert(!owned.buffer_info.diagnostic.empty());
  assert(owned.payload == transport);

  // The unused borrowed API keeps its strict contract: the declared layout is larger than the delivered
  // bytes, so it refuses instead of writing, and the buffer is still requeued exactly once.
  reset_fake(fixture, input);
  std::vector<std::uint8_t> backing(16 + 32, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, 16);
  bool threw = false;
  try {
    onegen::detail::grab_one_into(fixture.context, 100, {destination});
  } catch (const onegen::Error&) {
    threw = true;
  }
  assert(threw);
  assert(fixture.state.queue_count == 1);
  assert(std::all_of(backing.begin(), backing.end(), [](std::uint8_t b) { return b == guard_byte; }));
}

void incomplete_multipart_preserves_missing_ordinal() {
  Fixture fixture;
  auto input = make_buffer(2, 2, 0, mono8);
  input.incomplete = true;
  input.capacity = 12;
  input.data_size = 12;
  input.size_filled = 4;
  input.transport.resize(12, 0xcc);
  input.parts = {{4, 4, 2, 2, 0, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 4, 0, 0, 7, 0},
                 {0, 4, 2, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 4, 0, 0, 8, 0},
                 {8, 4, 2, 2, 0, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 4, 0, 0, 9, 0}};
  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  assert(fixture.state.queue_count == 1 && owned.parts.size() == 3);
  assert(owned.parts[0].payload.empty() && owned.parts[2].payload.empty());
  assert(owned.parts[0].reported_layout.purpose_id == 7 && owned.parts[2].reported_layout.purpose_id == 9);
  assert(owned.parts[0].reported_layout.part_data_size == 4 && owned.parts[2].reported_layout.part_data_size == 4);
  assert(owned.parts[1].payload == std::vector<std::uint8_t>(input.transport.begin(), input.transport.begin() + 4));
  reset_fake(fixture, input);
  onegen::Frame scratch;
  onegen::detail::with_pinned_buffer(fixture.context, 100, onegen::detail::PinnedExtraction::InPlace,
      scratch, [&](onegen::detail::PinnedBuffer& buffer) {
        assert(buffer.parts().size() == 3);
        assert(buffer.parts()[0].size == 0 && buffer.parts()[0].base == nullptr);
        assert(buffer.parts()[1].size == 4 && buffer.parts()[2].size == 0);
        assert(buffer.metadata().parts[0].reported_layout.purpose_id == 7);
      });
  assert(fixture.state.queue_count == 1);

  // A reported zero, no report and a positive report clipped to no readable bytes all differ.
  input.parts[0].size = 0;
  input.parts[2].size.reset();
  reset_fake(fixture,input);
  const auto report = onegen::detail::grab_owned(fixture.context,100);
  assert(report.parts[0].reported_layout.part_data_size == 0);
  assert(!report.parts[2].reported_layout.part_data_size);
  assert(report.parts[0].payload.empty() && report.parts[2].payload.empty());
  assert(fixture.state.queue_count == 1);
}

void zero_filled_is_not_expected_size() {
  Fixture fixture;
  auto input = make_buffer(4, 4, 0, mono8);
  input.incomplete = true;
  input.size_filled = 0;
  input.data_size = 16;
  // The backing is still full of old samples. No route may expose those bytes.
  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  assert(owned.payload.empty());
  assert(owned.buffer_info.size_filled_present && owned.buffer_info.size_filled == 0);
  assert(owned.buffer_info.data_size_present && owned.buffer_info.data_size == 16);
  assert(fixture.state.queue_count == 1);

  reset_fake(fixture, input);
  std::vector<std::uint8_t> destination(16, guard_byte);
  const auto direct = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
  assert(direct.status == onegen::detail::DirectStatus::OwnedFallback);
  assert(direct.frame.payload.empty() && direct.frame.buffer_info.size_filled_present);
  assert(fixture.state.queue_count == 1);
  assert(std::all_of(destination.begin(), destination.end(), [](auto b) { return b == guard_byte; }));

  // Fixed acquisition invokes the visitor with an empty span, never its existing full allocation.
  reset_fake(fixture, input);
  onegen::Frame scratch;
  bool visited = false;
  onegen::detail::with_pinned_buffer(fixture.context, 100, onegen::detail::PinnedExtraction::InPlace,
      scratch, [&](onegen::detail::PinnedBuffer& buffer) {
        visited = true;
        assert(buffer.transport().empty());
        assert(onegen::single_payload(buffer.metadata(), buffer.transport()).empty());
        assert(buffer.metadata().buffer_info.size_filled_present);
      });
  assert(visited && fixture.state.queue_count == 1);

  // Missing SIZE_FILLED on an incomplete frame is not a known zero, nor is DATA_SIZE proof.
  reset_fake(fixture, input);
  BufferInfoOverride unavailable;
  unavailable.result = GenTL::GC_ERR_NOT_AVAILABLE;
  fixture.state.buffer_info_overrides[GenTL::BUFFER_INFO_SIZE_FILLED] = unavailable;
  bool threw = false;
  try { (void)onegen::detail::grab_owned(fixture.context, 100); }
  catch (const onegen::Error&) { threw = true; }
  assert(threw && fixture.state.queue_count == 1);

  // The historical fallback on explicitly complete buffers still works without a count report.
  input.incomplete = false;
  reset_fake(fixture, input);
  fixture.state.buffer_info_overrides[GenTL::BUFFER_INFO_SIZE_FILLED] = unavailable;
  const auto complete = onegen::detail::grab_owned(fixture.context, 100);
  assert(!complete.buffer_info.size_filled_present && complete.payload == input.transport);
  assert(fixture.state.queue_count == 1);
}

// T15
onegen::Frame pure_frame(std::uint64_t format, std::uint32_t width, std::uint32_t height,
                         std::size_t stride, std::size_t offset) {
  onegen::Frame frame;
  frame.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
  frame.pixel_format = format;
  frame.width = width;
  frame.height = height;
  frame.stride = stride;
  frame.buffer_info.image_offset = offset;
  return frame;
}

void write_frame_pure() {
  std::vector<std::uint8_t> transport(64);
  fill_transport(transport);

  const auto written = [&](const onegen::Frame& metadata, std::size_t required) {
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required);
    const onegen::BorrowedFrameView view(metadata, transport);
    const auto result = onegen::write_frame(view, {destination});
    assert(result.status == onegen::FrameWriteStatus::Written);
    assert(result.used_bytes == required && result.required_bytes == required);
    assert(all_guard(backing, 0, 16));
    assert(all_guard(backing, 16 + required, backing.size()));
    for (std::size_t index = 0; index < required; ++index)
      assert(destination[index] == transport[metadata.buffer_info.image_offset + index]);
  };

  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 2);
    written(metadata, 8);
  }
  {
    auto metadata = pure_frame(bayer_rg8, 4, 4, 5, 1);
    written(metadata, 20);
  }

  const auto unsupported = [&](onegen::Frame metadata) {
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    const onegen::BorrowedFrameView view(metadata, transport);
    const auto result = onegen::write_frame(view, {destination});
    assert(result.status == onegen::FrameWriteStatus::UnsupportedLayout);
    assert(result.used_bytes == 0 && result.required_bytes == 0);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };
  unsupported(pure_frame(undefined_pfnc, 3, 2, 6, 0));
  unsupported(pure_frame(planar_abc32f, 2, 2, 8, 0));
  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    metadata.payload_type = GenTL::PAYLOAD_TYPE_JPEG;
    unsupported(metadata);
  }
  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    metadata.payload_type = GenTL::PAYLOAD_TYPE_CHUNK_ONLY;
    unsupported(metadata);
  }
  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    metadata.buffer_info.contains_chunk_data = true;
    unsupported(metadata);
  }
  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    metadata.chunks.push_back({1, 0, {}});
    unsupported(metadata);
  }
  {
    auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    metadata.parts.emplace_back();
    unsupported(metadata);
  }
  unsupported(pure_frame(mono8, 8, 1, 4, 0));

  const auto insufficient = [&](std::span<std::uint8_t> destination, std::size_t required,
                                std::vector<std::uint8_t>& backing) {
    const auto metadata = pure_frame(mono8, 3, 2, 4, 0);
    const onegen::BorrowedFrameView view(metadata, transport);
    const auto result = onegen::write_frame(view, {destination});
    assert(result.status == onegen::FrameWriteStatus::InsufficientCapacity);
    assert(result.used_bytes == 0 && result.required_bytes == required);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };
  {
    std::vector<std::uint8_t> backing(40, guard_byte);
    insufficient(std::span<std::uint8_t>(backing).subspan(16, 7), 8, backing);
  }
  {
    std::vector<std::uint8_t> backing(40, guard_byte);
    insufficient(std::span<std::uint8_t>(backing).subspan(16, 0), 8, backing);
  }
  {
    std::vector<std::uint8_t> backing(40, guard_byte);
    insufficient(std::span<std::uint8_t>{}, 8, backing);
  }

  const auto malformed = [&](onegen::Frame metadata) {
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    bool threw = false;
    try {
      const onegen::BorrowedFrameView view(metadata, transport);
      onegen::write_frame(view, {destination});
    } catch (const onegen::Error&) {
      threw = true;
    }
    assert(threw);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };
  malformed(pure_frame(mono8, 4, 0, 4, 0));
  malformed(pure_frame(mono8, 4, 2, 0, 0));
  malformed(pure_frame(mono8, 4, 3, (std::numeric_limits<std::size_t>::max)() / 2, 0));
  malformed(pure_frame(mono8, 4, 2, 4, transport.size() + 1));
  malformed(pure_frame(mono8, 8, 3, 32, 0));
}

void direct_malformed_message_stability() {
  std::vector<std::uint8_t> transport(64);
  fill_transport(transport);
  auto metadata = pure_frame(mono8, 4, 2, 4, transport.size() + 1);
  auto check = onegen::check_direct_image(metadata, transport);
  assert(check.verdict == onegen::LayoutVerdict::Malformed);
  const std::string expected = "grab: image offset exceeds delivered data";
  std::vector<std::string> churn;
  churn.reserve(512);
  for (int index = 0; index < 512; ++index)
    churn.emplace_back(expected.size(), static_cast<char>('A' + index % 26));
  assert(std::string_view(check.malformed_message) == expected);
}

bool same_frame(const onegen::Frame& left, const onegen::Frame& right) {
  if (!same_metadata(left, right) || left.payload != right.payload
      || left.parts.size() != right.parts.size() || left.chunks.size() != right.chunks.size())
    return false;
  for (std::size_t index = 0; index < left.parts.size(); ++index) {
    const auto& a = left.parts[index];
    const auto& b = right.parts[index];
    if (a.payload != b.payload || a.width != b.width || a.height != b.height
        || a.stride != b.stride || a.data_type != b.data_type || a.data_format != b.data_format
        || a.format_namespace != b.format_namespace || a.source_id != b.source_id
        || a.region_id != b.region_id || a.purpose_id != b.purpose_id
        || a.reported_layout != b.reported_layout)
      return false;
  }
  for (std::size_t index = 0; index < left.chunks.size(); ++index)
    if (left.chunks[index].id != right.chunks[index].id
        || left.chunks[index].offset != right.chunks[index].offset
        || left.chunks[index].payload != right.chunks[index].payload)
      return false;
  return true;
}

struct TestSink final : onegen::detail::DirectFrameSink {
  onegen::detail::ReserveStatus reserve_status = onegen::detail::ReserveStatus::Reserved;
  onegen::detail::FallbackReason gate = onegen::detail::FallbackReason::None;
  bool throw_publish = false;
  onegen::detail::DirectReservation reservation;
  std::vector<std::string> log;
  std::vector<std::string>* trace = nullptr;
  onegen::Frame published;
  std::size_t published_used = 0;
  onegen::Frame fallback;
  onegen::detail::FallbackReason fallback_reason = onegen::detail::FallbackReason::None;
  onegen::detail::CancelCause cancel_cause = onegen::detail::CancelCause::Exception;
  std::size_t cancel_count = 0;
  std::size_t slot_exhausted_count = 0;
  std::size_t report_count = 0;
  std::size_t reported_required = 0;
  std::size_t reported_available = 0;

  void mark(const char* value) {
    log.push_back(value);
    if (trace) trace->push_back(value);
  }

  onegen::detail::ReserveStatus reserve(onegen::detail::DirectReservation& out) override {
    mark("reserve");
    if (reserve_status != onegen::detail::ReserveStatus::Reserved) return reserve_status;
    out = reservation;
    return onegen::detail::ReserveStatus::Reserved;
  }
  void publish(const onegen::detail::DirectReservation&, const onegen::Frame& metadata,
               std::size_t used_bytes) override {
    mark("publish");
    published = metadata;
    published_used = used_bytes;
    if (throw_publish) throw std::runtime_error("publish");
  }
  void cancel(const onegen::detail::DirectReservation&,
              onegen::detail::CancelCause cause) noexcept override {
    mark("cancel");
    ++cancel_count;
    cancel_cause = cause;
  }
  void note_slot_exhausted() noexcept override {
    mark("slot_exhausted");
    ++slot_exhausted_count;
  }
  void note_fallback(onegen::detail::FallbackReason reason,
                     const onegen::Frame& frame) noexcept override {
    mark("note");
    fallback_reason = reason;
    fallback = frame;
  }
  onegen::detail::FallbackReason metadata_gate(const onegen::Frame&) const noexcept override {
    return gate;
  }
  void report_capacity_failure(const onegen::Frame&, std::size_t required,
                               std::size_t available) noexcept override {
    mark("capacity");
    ++report_count;
    reported_required = required;
    reported_available = available;
  }
  void wake() noexcept override { mark("wake"); }
};

// T16
void direct_matches_owned() {
  for (const auto format : {mono8, bayer_rg8}) {
    Fixture fixture;
    auto input = make_buffer(4, 3, 3, format, 16);
    const auto transport = input.transport;
    reset_fake(fixture, input);
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    const auto required = owned.payload.size();
    assert(required == 21);

    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required);
    const auto direct =
        onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    assert(fixture.state.queue_count == 1);
    assert(direct.status == onegen::detail::DirectStatus::SharedReady);
    assert(direct.reason == onegen::detail::FallbackReason::None);
    assert(direct.used_bytes == required && direct.required_bytes == required);
    assert(direct.frame.payload.empty());
    assert(same_metadata(owned, direct.frame));
    assert(std::equal(owned.payload.begin(), owned.payload.end(), destination.begin()));
    assert(all_guard(backing, 0, 16));
    assert(all_guard(backing, 16 + required, backing.size()));
    const std::vector<std::string> expected{"event", "queue"};
    assert(fixture.state.log == expected);
    (void)transport;
  }
}

// T17
void direct_fallbacks_match_owned() {
  struct Case {
    FakeBuffer input;
    onegen::detail::FallbackReason reason;
  };
  std::vector<Case> cases;
  cases.push_back({make_buffer(4, 2, 0, undefined_pfnc), onegen::detail::FallbackReason::UnknownLayout});
  cases.push_back(
      {make_buffer(2, 2, 0, planar_abc32f), onegen::detail::FallbackReason::Planar});
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.parts.push_back({0, 8, 4, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 3, 4, 5, 0});
    cases.push_back({std::move(input), onegen::detail::FallbackReason::MultiPart});
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.contains_chunk_data = true;
    input.chunks.push_back({17, 8, 2});
    input.size_filled = 10;
    input.capacity = 10;
    input.data_size = 10;
    input.transport.resize(10);
    fill_transport(input.transport);
    cases.push_back({std::move(input), onegen::detail::FallbackReason::ChunkData});
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.payload_type = GenTL::PAYLOAD_TYPE_CHUNK_ONLY;
    input.image_present = false;
    cases.push_back({std::move(input), onegen::detail::FallbackReason::NonImagePayload});
  }
  {
    auto input = make_buffer(4, 2, 0, mono8);
    input.payload_type = GenTL::PAYLOAD_TYPE_JPEG;
    cases.push_back({std::move(input), onegen::detail::FallbackReason::Jpeg});
  }
  {
    auto input = make_buffer(4, 4, 0, mono8);
    input.capacity = 16;
    input.size_filled = 12;
    input.data_size = 12;
    input.transport.resize(12);
    fill_transport(input.transport);
    input.delivered_height = 3;
    input.incomplete = true;
    cases.push_back({std::move(input), onegen::detail::FallbackReason::Incomplete});
  }

  Fixture fixture;
  for (const auto& test : cases) {
    reset_fake(fixture, test.input);
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);

    reset_fake(fixture, test.input);
    std::vector<std::uint8_t> backing(128, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 64);
    const auto direct =
        onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    assert(fixture.state.queue_count == 1);
    assert(direct.status == onegen::detail::DirectStatus::OwnedFallback);
    assert(direct.reason == test.reason);
    assert(direct.used_bytes == 0 && direct.required_bytes == 0);
    assert(same_frame(owned, direct.frame));
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  }
}

// T18
void direct_capacity_keeps_guard() {
  Fixture fixture;
  auto input = make_buffer(4, 3, 0, mono8);
  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  const auto required = owned.payload.size();
  assert(required == 12);

  reset_fake(fixture, input);
  std::vector<std::uint8_t> backing(64, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, required - 1);
  const auto direct = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
  assert(fixture.state.queue_count == 1);
  assert(direct.status == onegen::detail::DirectStatus::CapacityFailure);
  assert(direct.reason == onegen::detail::FallbackReason::None);
  assert(direct.used_bytes == 0 && direct.required_bytes == required);
  assert(direct.frame.payload.empty());
  assert(std::all_of(backing.begin(), backing.end(),
                     [](std::uint8_t b) { return b == guard_byte; }));
  const std::vector<std::string> expected{"event", "queue"};
  assert(fixture.state.log == expected);
}

// T19
// A transport extent that disagrees with the declared layout is no longer rejected: the direct path
// hands the bytes that exist to the owned path, which keeps them for the adapter to fit.
void direct_malformed_falls_back_to_owned() {
  Fixture fixture;
  const auto fitted = [&](const FakeBuffer& input, std::size_t expected_payload, std::uint32_t repaired) {
    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    const auto result = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    assert(result.status == onegen::detail::DirectStatus::OwnedFallback);
    assert(result.reason == onegen::detail::FallbackReason::Malformed);
    assert(result.frame.payload.size() == expected_payload);
    assert(result.frame.buffer_info.repaired == repaired);
    assert(fixture.state.queue_count == 1);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };

  fitted(make_buffer(0, 3, 0, mono8), 0, 0);
  fitted(make_buffer(4, 0, 0, mono8), 0, 0);
  {
    auto input = make_buffer(4, 3, 0, mono8);
    input.image_offset = input.size_filled + 1;
    fitted(input, 0, 0);
  }
  {
    // Fewer bytes than the declared layout: the delivered bytes are kept, nothing is read past them.
    auto input = make_buffer(4, 3, 0, mono8);
    input.size_filled -= 1;
    input.data_size = input.size_filled;
    input.capacity = input.size_filled;
    input.transport.resize(input.size_filled);
    fitted(input, 11, 0);
  }
  {
    // Announced data larger than the buffer is cut at the buffer end and recorded.
    auto input = make_buffer(4, 3, 0, mono8);
    input.capacity -= 1;
    fitted(input, 11, onegen::Frame::BufferInfo::DataLargerThanBuffer);
  }
  {
    // The producer's larger-than-buffer flag is recorded; a layout that still fits stays on the direct path.
    auto input = make_buffer(4, 3, 0, mono8);
    input.data_larger_than_buffer = true;
    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    const auto result = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    assert(result.status == onegen::detail::DirectStatus::SharedReady);
    assert(result.frame.buffer_info.repaired == onegen::Frame::BufferInfo::DataLargerThanBuffer);
  }
  {
    // A missing storage pointer is an SDK failure, not frame data, and still throws.
    auto input = make_buffer(4, 3, 0, mono8);
    input.null_base = true;
    reset_fake(fixture, input);
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    bool threw = false;
    try {
      onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    } catch (const onegen::Error&) {
      threw = true;
    }
    assert(threw);
    assert(fixture.state.queue_count == 1);
  }
}

// A transport descriptor outside the delivered data is repaired, not fatal: a part is cut to the bytes
// that exist, an absent part is skipped, an invalid chunk is skipped, and each repair is recorded.
void owned_repairs_descriptors() {
  {
    Fixture fixture;
    auto input = make_buffer(4, 3, 0, mono8);
    input.parts.push_back({0, 6, 2, 3, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 10, 20, 30, 0});
    input.parts.push_back({8, 8, 2, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 10, 20, 31, 0});
    input.parts.push_back({40, 4, 2, 2, 2, GenTL::PART_DATATYPE_2D_IMAGE, mono8, 0, 10, 20, 32, 0});
    const auto transport = input.transport;
    reset_fake(fixture, std::move(input));
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.parts.size() == 3);
    assert(owned.parts[1].payload == std::vector<std::uint8_t>(transport.begin() + 8, transport.end()));
    assert(owned.parts[2].payload.empty() && owned.parts[2].reported_layout.purpose_id == 32);
    assert(owned.buffer_info.repaired == onegen::Frame::BufferInfo::PartClamped);
  }
  {
    Fixture fixture;
    auto input = make_buffer(4, 3, 0, mono8);
    input.contains_chunk_data = true;
    input.chunks.push_back({17, 12, 2});
    input.chunks.push_back({19, 20, 4});
    input.size_filled = 15;
    input.capacity = 15;
    input.data_size = 15;
    input.transport.resize(15);
    fill_transport(input.transport);
    reset_fake(fixture, std::move(input));
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.chunks.size() == 1 && owned.chunks[0].id == 17);
    assert(owned.buffer_info.repaired == onegen::Frame::BufferInfo::ChunkSkipped);
  }
}

// A producer that cannot answer BUFFER_INFO_IMAGEPRESENT has not reported an absent image.
// Acquisition resolves the missing answer only from a bounded descriptor at the image offset
// or from the complete declared image inside the delivered bytes and inside the earliest valid
// image end; a reported absence, an incomplete buffer, a capacity-only count, an offset or a
// declared size that the delivered bytes (or an overflowing layout) do not hold never resolve
// it. The owned and direct routes keep the same metadata and payload, and the in-place route
// cuts out the same image.
void missing_image_present_resolution() {
  Fixture fixture;
  const auto refuse_image_present = [&] {
    BufferInfoOverride value;
    value.result = GenTL::GC_ERR_NOT_IMPLEMENTED;
    value.type = GenTL::INFO_DATATYPE_UNKNOWN;
    value.size = 0;
    fixture.state.buffer_info_overrides[static_cast<int>(GenTL::BUFFER_INFO_IMAGEPRESENT)] = value;
  };
  const auto chunk_input = [] {
    auto input = make_buffer(4, 2, 0, mono8);
    input.payload_type = GenTL::PAYLOAD_TYPE_CHUNK_DATA;
    input.transport.resize(10);
    fill_transport(input.transport);
    input.size_filled = 10;
    input.data_size = 10;
    input.capacity = 10;
    return input;
  };
  const auto with_descriptor = [&](FakeBuffer input) {
    input.contains_chunk_data = true;
    input.chunks.push_back({0, 0, 8});
    input.chunks.push_back({17, 8, 2});
    return input;
  };
  const auto check = [&](const FakeBuffer& input, const bool missing,
                         const bool present, const std::size_t payload) {
    reset_fake(fixture, input);
    if (missing) refuse_image_present();
    const auto owned = onegen::detail::grab_owned(fixture.context, 100);
    assert(fixture.state.queue_count == 1);
    assert(owned.buffer_info.image_present == present);
    assert(owned.payload.size() == payload);

    reset_fake(fixture, input);
    if (missing) refuse_image_present();
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    const auto direct = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
    assert(fixture.state.queue_count == 1);
    assert(direct.status == onegen::detail::DirectStatus::OwnedFallback);
    assert(direct.reason == onegen::detail::FallbackReason::NonImagePayload);
    assert(same_frame(owned, direct.frame));
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  };

  check(with_descriptor(chunk_input()), true, true, 8);
  check(chunk_input(), true, true, 8);
  {
    auto input = with_descriptor(chunk_input());
    input.image_present = false;
    check(input, false, false, 10);
  }
  {
    auto input = with_descriptor(chunk_input());
    input.incomplete = true;
    check(input, true, false, 10);
  }
  {
    auto input = chunk_input();
    input.size_filled = 0;
    input.data_size = 0;
    check(input, true, false, 0);
  }
  {
    auto input = chunk_input();
    input.image_offset = 11;
    check(input, true, false, 10);
  }
  {
    FakeBuffer input;
    input.width = 4;
    input.height = 2;
    input.xpadding = (std::numeric_limits<std::size_t>::max)() - 4;
    input.pixel_format = mono8;
    input.payload_type = GenTL::PAYLOAD_TYPE_CHUNK_DATA;
    input.image_present = true;
    input.size_filled = 10;
    input.capacity = 10;
    input.data_size = 10;
    input.transport.assign(10, 1);
    fill_transport(input.transport);
    check(input, true, false, 10);
  }
  {
    auto input = with_descriptor(chunk_input());
    input.chunks[0].length = 4;
    input.chunks[1] = {17, 4, 1};
    input.size_filled = 5;
    input.data_size = 5;
    input.capacity = 5;
    input.transport.resize(5);
    check(input, true, false, 5);
  }
  {
    auto input = with_descriptor(chunk_input());
    input.chunks[0].length = 99;
    input.size_filled = 5;
    input.data_size = 5;
    input.capacity = 5;
    input.transport.resize(5);
    check(input, true, false, 5);
  }
  {
    // The filled bytes hold the declared 8-byte image, but a 4-byte descriptor and metadata
    // at byte 4 end the image range there: the filled count alone must not resolve it.
    auto input = chunk_input();
    input.contains_chunk_data = true;
    input.chunks.push_back({0, 0, 4});
    input.chunks.push_back({17, 4, 6});
    check(input, true, false, 10);
    input.incomplete = true;
    input.image_present = true;
    check(input, false, true, 4);
    // Fixed-buffer extraction does not copy the chunk list, but still knows the image boundary.
    reset_fake(fixture, input);
    onegen::Frame scratch;
    onegen::detail::with_pinned_buffer(fixture.context, 100, onegen::detail::PinnedExtraction::InPlace,
        scratch, [&](onegen::detail::PinnedBuffer& buffer) {
          assert(onegen::single_payload(buffer.metadata(), buffer.transport()).size() == 4U);
        });
    assert(fixture.state.queue_count == 1);
  }
  {
    // A zero-length image descriptor at transport offset zero remains a real boundary
    // even when a following chunk starts at that same offset.
    auto input = chunk_input();
    input.incomplete = true; input.image_present = true; input.contains_chunk_data = true;
    input.chunks = {{0,0,0},{17,0,10}};
    check(input,false,true,0);
    reset_fake(fixture,input);
    onegen::Frame scratch;
    onegen::detail::with_pinned_buffer(fixture.context,100,onegen::detail::PinnedExtraction::InPlace,
        scratch, [&](onegen::detail::PinnedBuffer& buffer) {
          assert(buffer.metadata().buffer_info.image_end.has_value() && *buffer.metadata().buffer_info.image_end == 0);
          assert(buffer.metadata().chunks.empty() && buffer.transport().size()==10);
          assert(onegen::single_payload(buffer.metadata(), buffer.transport()).empty());
        });
    assert(fixture.state.queue_count == 1);
  }
  {
    auto input = chunk_input();
    input.contains_chunk_data = true;
    input.chunks.push_back({0, 0, 4});
    check(input, true, false, 10);
  }
  {
    // A full descriptor overlapped by metadata starting inside the image conflicts with it.
    auto input = with_descriptor(chunk_input());
    input.chunks[1] = {17, 4, 6};
    check(input, true, false, 10);
  }
  {
    // Padding that leaves no representable stride is an overflowing layout, not an unknown
    // one: a bounded descriptor alone must not resolve it.
    auto input = with_descriptor(chunk_input());
    input.xpadding = (std::numeric_limits<std::size_t>::max)() - 3;
    check(input, true, false, 10);
  }
  {
    // Without format bits there is no declared layout to overflow; the bounded descriptor
    // inside its image end still resolves the missing answer.
    auto input = with_descriptor(chunk_input());
    input.pixel_format = 0;
    check(input, true, true, 8);
  }

  {
    reset_fake(fixture, with_descriptor(chunk_input()));
    refuse_image_present();
    onegen::Frame scratch;
    onegen::detail::with_pinned_buffer(
        fixture.context, 100, onegen::detail::PinnedExtraction::InPlace, scratch,
        [](onegen::detail::PinnedBuffer& buffer) {
          assert(buffer.metadata().buffer_info.image_present);
          assert(buffer.metadata().chunks.empty());
          const auto payload = onegen::single_payload(buffer.metadata(), buffer.transport());
          assert(payload.size() == 8);
        });
    assert(fixture.state.queue_count == 1);
  }
  {
    // The in-place route extracts no chunk copies, but the same earliest image end bounds it.
    auto input = chunk_input();
    input.contains_chunk_data = true;
    input.chunks.push_back({0, 0, 4});
    input.chunks.push_back({17, 4, 6});
    reset_fake(fixture, input);
    refuse_image_present();
    onegen::Frame scratch;
    onegen::detail::with_pinned_buffer(
        fixture.context, 100, onegen::detail::PinnedExtraction::InPlace, scratch,
        [](onegen::detail::PinnedBuffer& buffer) {
          assert(!buffer.metadata().buffer_info.image_present);
          assert(buffer.metadata().buffer_info.image_end == 4U);
          assert(buffer.metadata().chunks.empty());
          const auto payload = onegen::single_payload(buffer.metadata(), buffer.transport());
          assert(payload.size() == 10);
        });
    assert(fixture.state.queue_count == 1);
  }
}

// T20
void direct_run_step_order_and_cancel() {
  Fixture fixture;
  const auto input = make_buffer(4, 3, 0, mono8);
  reset_fake(fixture, input);
  const auto owned = onegen::detail::grab_owned(fixture.context, 100);
  const auto required = owned.payload.size();

  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required);
    sink.reservation.destination = destination;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Published);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log == std::vector<std::string>{"reserve", "event", "queue", "publish"}));
    assert(sink.cancel_count == 0);
    assert(sink.published_used == required);
    assert(same_metadata(owned, sink.published));
    assert(std::equal(owned.payload.begin(), owned.payload.end(), destination.begin()));
    assert(all_guard(backing, 0, 16));
    assert(all_guard(backing, 16 + required, backing.size()));
  }

  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    sink.gate = onegen::detail::FallbackReason::MetadataTooLarge;
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required);
    sink.reservation.destination = destination;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Fallback);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log
            == std::vector<std::string>{"reserve", "event", "queue", "cancel", "note"}));
    assert(sink.cancel_count == 1
           && sink.cancel_cause == onegen::detail::CancelCause::Fallback);
    assert(sink.fallback_reason == onegen::detail::FallbackReason::MetadataTooLarge);
    assert(same_frame(owned, fallback));
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  }

  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    std::vector<std::uint8_t> backing(64, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required - 1);
    sink.reservation.destination = destination;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::CapacityFailed);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log
            == std::vector<std::string>{"reserve", "event", "queue", "cancel", "capacity"}));
    assert(sink.cancel_count == 1
           && sink.cancel_cause == onegen::detail::CancelCause::Capacity);
    assert(sink.report_count == 1 && sink.reported_required == required
           && sink.reported_available == required - 1);
    assert(std::all_of(backing.begin(), backing.end(),
                       [](std::uint8_t b) { return b == guard_byte; }));
  }

  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    sink.reserve_status = onegen::detail::ReserveStatus::NoPool;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::NoPool);
    assert((fixture.state.log == std::vector<std::string>{"reserve"}));
    assert(fixture.state.queue_count == 0);
  }
  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    sink.reserve_status = onegen::detail::ReserveStatus::Stopped;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Stopped);
    assert((fixture.state.log == std::vector<std::string>{"reserve"}));
    assert(fixture.state.queue_count == 0);
  }
  {
    // Busy consumes and requeues exactly one frame and counts only that drop.
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    sink.reserve_status = onegen::detail::ReserveStatus::Busy;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Dropped);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log
            == std::vector<std::string>{"reserve", "event", "queue", "slot_exhausted"}));
    assert(sink.slot_exhausted_count == 1);
    assert(sink.cancel_count == 0 && sink.published_used == 0);
    assert(std::all_of(fixture.state.buffer.transport.begin(),
                       fixture.state.buffer.transport.end(),
                       [](std::uint8_t b) { return b == queued_byte; }));
  }
  {
    // A Busy reserve with no frame available is a retry, not a drop.
    reset_fake(fixture, input);
    fixture.state.timeout = true;
    TestSink sink;
    sink.trace = &fixture.state.log;
    sink.reserve_status = onegen::detail::ReserveStatus::Busy;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Waiting);
    assert(fixture.state.queue_count == 0);
    assert((fixture.state.log == std::vector<std::string>{"reserve", "event"}));
    assert(sink.slot_exhausted_count == 0);
  }

  {
    reset_fake(fixture, input);
    TestSink sink;
    sink.trace = &fixture.state.log;
    std::vector<std::uint8_t> backing(required + 32, guard_byte);
    auto destination = std::span<std::uint8_t>(backing).subspan(16, required);
    sink.reservation.destination = destination;
    sink.throw_publish = true;
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    bool threw = false;
    try {
      onegen::detail::run_direct_step(fixture.context, 100, sink, fallback, pinned_scratch);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    assert(threw);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log == std::vector<std::string>{"reserve", "event", "queue", "publish"}));
    assert(sink.cancel_count == 0);
  }

  {
    // A buffer whose layout is malformed is not an error: the reservation is cancelled for the owned
    // fallback, which carries the delivered bytes to the adapter.
    reset_fake(fixture, make_buffer(4, 0, 0, mono8));
    TestSink sink;
    sink.trace = &fixture.state.log;
    std::vector<std::uint8_t> backing(64, guard_byte);
    sink.reservation.destination = std::span<std::uint8_t>(backing).subspan(16, 32);
    onegen::Frame fallback;
    onegen::Frame pinned_scratch;
    const auto step = onegen::detail::run_direct_step(
        fixture.context, 100, sink, fallback, pinned_scratch);
    assert(step == onegen::detail::DirectStep::Fallback);
    assert(fixture.state.queue_count == 1);
    assert((fixture.state.log == std::vector<std::string>{"reserve", "event", "queue", "cancel", "note"}));
    assert(sink.cancel_count == 1
           && sink.cancel_cause == onegen::detail::CancelCause::Fallback);
    assert(sink.fallback_reason == onegen::detail::FallbackReason::Malformed);
  }
}

// T21
void direct_no_intermediate_allocation() {
  Fixture fixture;
  auto input = make_buffer(1024, 1024, 0, mono8);
  const auto image_bytes = input.transport.size();
  reset_fake(fixture, std::move(input));
  std::vector<std::uint8_t> backing(image_bytes + 32, guard_byte);
  auto destination = std::span<std::uint8_t>(backing).subspan(16, image_bytes);

  g_largest_allocation.store(0, std::memory_order_relaxed);
  g_track_allocations.store(true, std::memory_order_relaxed);
  onegen::detail::DirectAcquisition result;
  try {
    result = onegen::detail::acquire_into_or_owned(fixture.context, 100, {destination});
  } catch (...) {
    g_track_allocations.store(false, std::memory_order_relaxed);
    throw;
  }
  g_track_allocations.store(false, std::memory_order_relaxed);
  assert(result.status == onegen::detail::DirectStatus::SharedReady);
  assert(result.used_bytes == image_bytes && result.required_bytes == image_bytes);
  assert(g_largest_allocation.load(std::memory_order_relaxed) < image_bytes);
  assert(fixture.state.queue_count == 1);
}

// T22
void direct_timeout_cancels_once() {
  Fixture fixture;
  reset_fake(fixture, make_buffer(4, 3, 0, mono8));
  fixture.state.timeout = true;
  TestSink sink;
  std::vector<std::uint8_t> backing(64, guard_byte);
  sink.reservation.destination = std::span<std::uint8_t>(backing).subspan(16, 32);
  onegen::Frame fallback;
  onegen::Frame pinned_scratch;
  bool threw = false;
  try {
    onegen::detail::run_direct_step(fixture.context, 100, sink, fallback, pinned_scratch);
  } catch (const onegen::Error& error) {
    threw = std::string(error.what()) == "grab timeout";
  }
  assert(threw);
  assert(fixture.state.queue_count == 0);
  assert(sink.cancel_count == 1
         && sink.cancel_cause == onegen::detail::CancelCause::Timeout);
}

// T23
void direct_steady_state_reuses_metadata_capacity() {
  Fixture fixture;
  fixture.stream_id = "stream-with-long-non-sso-identifier-0123456789abcdef";
  fixture.scan3d_geometry.emplace();
  fixture.scan3d_geometry->distance_unit = "millimeters-long-non-sso-unit-name";
  fixture.components = {{1, "IntensityLongComponentNameExceedingSSO"},
                        {65281, "PhaseLongComponentNameExceedingSSO"}};
  auto input = make_buffer(4, 3, 0, mono8);
  const auto image_bytes = input.transport.size();

  struct NoopSink final : onegen::detail::DirectFrameSink {
    std::vector<std::uint8_t> backing;
    onegen::Frame published;
    onegen::detail::ReserveStatus reserve(onegen::detail::DirectReservation& r) override {
      r.destination = std::span<std::uint8_t>(backing);
      r.ticket = 1;
      return onegen::detail::ReserveStatus::Reserved;
    }
    void publish(const onegen::detail::DirectReservation&, const onegen::Frame& metadata,
                 std::size_t) override {
      onegen::detail::copy_frame_metadata_reusing_capacity(published, metadata);
    }
    void cancel(const onegen::detail::DirectReservation&, onegen::detail::CancelCause) noexcept override {}
    void note_fallback(onegen::detail::FallbackReason, const onegen::Frame&) noexcept override {}
    onegen::detail::FallbackReason metadata_gate(const onegen::Frame&) const noexcept override {
      return onegen::detail::FallbackReason::None;
    }
    void report_capacity_failure(const onegen::Frame&, std::size_t, std::size_t) noexcept override {}
    void wake() noexcept override {}
  } sink;
  sink.backing.resize(image_bytes);

  onegen::Frame fallback;
  onegen::Frame pinned_scratch;

  // First frame warms capacities of pinned_scratch and sink.published.
  reset_fake(fixture, input);
  assert(onegen::detail::run_direct_step(fixture.context, 100, sink, fallback, pinned_scratch)
         == onegen::detail::DirectStep::Published);
  assert(sink.published.stream_id == fixture.stream_id);
  assert(sink.published.frame_id == 1234 && sink.published.frame_id_present);
  assert(sink.published.timestamp == 5678 && sink.published.timestamp_present);
  assert(sink.published.timestamp_ns == 9012 && sink.published.timestamp_ns_present);
  assert(sink.published.components.size() == 2);

  // Subsequent frames reuse the same Frame buffers with zero heap allocations.
  g_allocation_count.store(0, std::memory_order_relaxed);
  try {
    for (int iteration = 0; iteration < 4; ++iteration) {
      g_track_allocations.store(false, std::memory_order_relaxed);
      reset_fake(fixture, input);
      fixture.state.log.reserve(8);
      g_track_allocations.store(true, std::memory_order_relaxed);
      assert(onegen::detail::run_direct_step(fixture.context, 100, sink, fallback, pinned_scratch)
             == onegen::detail::DirectStep::Published);
    }
  } catch (...) {
    g_track_allocations.store(false, std::memory_order_relaxed);
    throw;
  }
  g_track_allocations.store(false, std::memory_order_relaxed);
  assert(g_allocation_count.load(std::memory_order_relaxed) == 0);
  assert(sink.published.stream_id == fixture.stream_id);
  assert(sink.published.components.size() == 2 && sink.published.components[1].id == 65281);
}

}  // namespace


void* operator new(std::size_t size) {
  record_allocation(size);
  if (void* memory = std::malloc(size ? size : 1)) return memory;
  throw std::bad_alloc();
}

void* operator new[](std::size_t size) {
  record_allocation(size);
  if (void* memory = std::malloc(size ? size : 1)) return memory;
  throw std::bad_alloc();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  record_allocation(size);
  return std::malloc(size ? size : 1);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  record_allocation(size);
  return std::malloc(size ? size : 1);
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--source-layout") {
    source_layout_facts_retained();
    return 0;
  }
  source_layout_facts_retained();
  requeue_exactly_once_on_visitor_exception();
  borrowed_copy_happens_while_pinned();
  owned_parity_mono8_bayer_padded();
  capture_identity_presence_and_zero();
  capture_metadata_requires_exact_numeric_facts();
  owned_parity_parts_and_chunks();
  multipart_optional_identity_reports();
  rows_that_share_bytes_keep_their_height();
  borrowed_matches_owned();
  view_not_retained();
  no_intermediate_image_allocation();
  capacity_rejections();
  malformed_rejections();
  direct_malformed_message_stability();
  unsupported_layouts();
  requeue_failure_not_retried();
  no_buffer_no_requeue();
  stop_while_pinned();
  incomplete_buffer_parity();
  zero_filled_is_not_expected_size();
  incomplete_multipart_preserves_missing_ordinal();
  write_frame_pure();
  direct_matches_owned();
  direct_fallbacks_match_owned();
  direct_capacity_keeps_guard();
  direct_malformed_falls_back_to_owned();
  owned_repairs_descriptors();
  missing_image_present_resolution();
  direct_run_step_order_and_cancel();
  direct_no_intermediate_allocation();
  direct_timeout_cancels_once();
  direct_steady_state_reuses_metadata_capacity();
  return 0;
}
