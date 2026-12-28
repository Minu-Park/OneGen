// In-process producer coordination against the synthetic GenTL producer: discovery with a
// failing producer, leases, checked writes, leased Live with held leases, owned Live, Single,
// close/reopen and idle reset. Usage: test_producer <SyntheticGenTL.cti> <FailingInitProducer.cti>
#include "ProducerCoordinator.h"
#include "ProducerMessages.h"
#include "OneGenLog.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;
using onegen::producer::Coordinator;
using onegen::producer::NodeWriteEffect;
using onegen::producer::NodeWriteStatus;
using onegen::producer::SharedFrame;

namespace {

template <class Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 10s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

std::vector<std::pair<onegen::LogLevel, std::string>> capturedLogs;
void captureLog(onegen::LogLevel level, std::string_view message) noexcept {
  try {
    capturedLogs.emplace_back(level, std::string(message));
  } catch (...) {
  }
}

void loadProbe(const std::filesystem::path& probe, std::vector<void*>& loaded) {
#ifdef _WIN32
  const auto module = LoadLibraryW(probe.wstring().c_str());
  assert(module);
  loaded.push_back(module);
#else
  auto module = dlopen(probe.c_str(), RTLD_NOW);
  assert(module);
  loaded.push_back(module);
#endif
}

void unloadProbes(std::vector<void*>& loaded) {
  for (void* module : loaded) {
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(module));
#else
    dlclose(module);
#endif
  }
  loaded.clear();
}

}  // namespace

int main(int argc, char** argv) {
  assert(argc == 4);
  const auto synthetic = std::filesystem::canonical(argv[1]);
  const auto failing = std::filesystem::canonical(argv[2]);
  const auto guardProbe = std::filesystem::canonical(argv[3]);

  // Producer refusals already end with a sentence; the inactive wrapper owns the separator.
  {
    const auto refusal = onegen::producer::inactiveProducerMessage(
        "loadCti: refused C:\\vendor\\Producer.cti: the process already loaded different "
        "libraries with the same names (fglib5.dll loaded from C:\\other\\fglib5.dll). "
        "Restart without the plugin or producer that owns them to use this producer.");
    assert(refusal.find("..") == std::string::npos);
    assert(refusal.find("producer. Retry discovery explicitly") != std::string::npos);
    assert(refusal.ends_with("configuration."));
    const auto bare = onegen::producer::inactiveProducerMessage("GCInitLib failed (-1001)");
    assert(bare == "Producer inactive: GCInitLib failed (-1001). Retry discovery explicitly "
                   "after correcting the producer configuration.");
  }

  // Consumer claims remain effective after integration with the in-process coordinator.
  {
    std::atomic<int> claims{0};
    Coordinator denied({}, 2s, [&](const onegen::InterfaceInfo&) -> std::shared_ptr<void> {
      ++claims;
      throw std::runtime_error("Synthetic board is owned by another package.");
    });
    assert(denied.set_producer_files({synthetic}));
    const auto blocked = denied.discover();
    assert(claims > 0 && blocked.devices.empty());
    assert(blocked.failures.size() == 1);
    assert(blocked.failures.front().find("Synthetic board is owned by another package.")
           != std::string::npos);
  }

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({synthetic, failing}));

  std::size_t progress_calls = 0;
  auto found = coordinator.discover([&](const auto&) { ++progress_calls; });
  assert(found.completed && found.total_producers == 2 && found.finished_producers == 2);
  assert(progress_calls >= 3);
  assert(found.devices.size() == 1);
  assert(found.devices.front().id == "SyntheticCam0");
  assert(found.failures.size() == 1);
  assert(found.refused_failures == 0);
  assert(found.failures.front().find("Producer inactive") != std::string::npos);
  assert(coordinator.interfaces().size() == 1);
  // A loaded producer refuses a new file list until it is reset.
  assert(!coordinator.set_producer_files({synthetic}));

  const auto& device = found.devices.front();
  auto lease = coordinator.open(device);
  assert(lease && lease->alive());
  bool refused = false;
  try { (void)coordinator.open(device); } catch (const std::runtime_error&) { refused = true; }
  assert(refused);

  const auto modules = lease->describe_features();
  assert(modules.size() == 5 && modules.front().first == "Remote Device");
  assert(lease->read_node(0, "Width").int_value > 0);
  assert(lease->payload_size() > 0);

  // A readable node whose register the producer rejects reports the producer detail
  // without emitting a warning-level stage record.
  capturedLogs.clear();
  onegen::set_log_sink(&captureLog);
  const auto unreadable = lease->read_node(0, "UnimplementedRead");
  onegen::set_log_sink(nullptr);
  assert(unreadable.readable);
  assert(unreadable.observation_error.find("IPort::Read failed") != std::string::npos);
  assert(unreadable.observation_error.find("addr=4884") != std::string::npos);
  assert(unreadable.observation_error.find("requested=4 returned=4") != std::string::npos);
  assert(unreadable.observation_error.find("producer_error_code=-1001") != std::string::npos);
  assert(unreadable.observation_error.find(
      "producer_error=\"Register at Address 4884 is not implemented or has no read permission.\"")
      != std::string::npos);
  bool debugRecord = false;
  for (const auto& [level, message] : capturedLogs) {
    assert(level != onegen::LogLevel::Warning);
    if (message.find("CPort::Read failed") != std::string::npos) {
      assert(level == onegen::LogLevel::Debug);
      debugRecord = true;
      assert(message.find("addr=4884") != std::string::npos);
      assert(message.find("elapsed_ms=") != std::string::npos);
      assert(message.find("producer_error_code=-1001") != std::string::npos);
      assert(message.find(
          "producer_error=\"Register at Address 4884 is not implemented or has no read permission.\"")
          != std::string::npos);
    }
  }
  assert(debugRecord);

  // Checked writes refuse a stale observation before the SDK setter.
  auto observed = lease->observe_node(0, "Width");
  auto stale = observed;
  stale.node.int_value += 1;
  const auto conflict = lease->write_node_checked(0, "Width", "int",
      std::to_string(observed.node.int_value), stale, true);
  assert(conflict.status == NodeWriteStatus::Conflict && conflict.effect == NodeWriteEffect::None);
  const auto written = lease->write_node_checked(0, "Width", "int",
      std::to_string(observed.node.int_value), observed, true);
  if (written.status != NodeWriteStatus::Success) std::cerr << "checked write: " << written.message << '\n';
  assert(written.status == NodeWriteStatus::Success && written.effect == NodeWriteEffect::Applied);
  assert(lease->write_node_checked(3, "Width", "int", "1", observed, false).status
         == NodeWriteStatus::Unavailable);

  // Leased Live over consumer storage: the consumer holds up to four leases; the producer
  // never waits for it and allocates no frame memory itself.
  std::string error;
  const auto payload = lease->payload_size();
  auto storage = [](std::size_t bytes) -> std::shared_ptr<std::uint8_t> {
    return std::shared_ptr<std::uint8_t>(new std::uint8_t[bytes],
        std::default_delete<std::uint8_t[]>());
  };
  assert(lease->attach_lease_sink(6, payload, error, storage) && error.empty());
  assert(!lease->attach_lease_sink(6, payload, error, storage));
  std::mutex held_mutex;
  std::deque<std::shared_ptr<const onegen::producer::FrameLease>> held;
  std::atomic<std::uint64_t> shared_frames{0}, owned_frames{0}, last_id{0};
  std::atomic<bool> ordered{true};
  lease->set_shared_frame_callback([&](const SharedFrame& frame) {
    assert(frame.lease && frame.lease->bytes().size() <= payload);
    const auto id = frame.lease->metadata().frame_id;
    if (id <= last_id.exchange(id)) ordered = false;
    std::lock_guard lock(held_mutex);
    held.push_back(frame.lease);
    if (held.size() > 4) held.pop_front();
    ++shared_frames;
  });
  lease->set_frame_callback([&](const onegen::Frame&) { ++owned_frames; });
  lease->live();
  assert(waitFor([&] { return shared_frames.load() >= 50; }));
  lease->stop();
  assert(ordered);
  assert(owned_frames == 0);
  const auto sink = lease->lease_sink();
  assert(sink);
  const auto counters = sink->counters();
  assert(counters.published == shared_frames.load());
  assert(counters.max_held <= 6);
  // Leases still held by the consumer stay valid and readable after stop.
  {
    std::lock_guard lock(held_mutex);
    assert(!held.empty() && !held.back()->bytes().empty());
    held.clear();
  }
  assert(sink->counters().held == 0);

  // Holding every slot makes acquisition drop and count frames instead of blocking, and
  // every drop is reported through the slot-exhausted callback.
  std::deque<std::shared_ptr<const onegen::producer::FrameLease>> all;
  lease->set_shared_frame_callback([&](const SharedFrame& frame) {
    std::lock_guard lock(held_mutex);
    all.push_back(frame.lease);
  });
  std::atomic<std::uint64_t> slot_drops{0};
  lease->set_slot_exhausted_callback([&] { ++slot_drops; });
  const auto exhausted_before = sink->exhausted();
  lease->live();
  assert(waitFor([&] { return sink->exhausted() > exhausted_before + 20; }));
  lease->stop();
  assert(slot_drops.load() >= 20);
  // One frame that finds no free slot is the whole acquisition: it ends with that reason.
  {
    const auto drops_before = slot_drops.load();
    std::atomic<bool> ended{false};
    lease->set_live_ended_callback([&](const std::string_view reason) {
      assert(reason == "No storage was free for the frame.");
      ended = true;
    });
    lease->live(1);
    assert(waitFor([&] { return ended.load(); }));
    lease->stop();
    lease->set_live_ended_callback({});
    assert(slot_drops.load() == drops_before + 1);
  }
  {
    std::lock_guard lock(held_mutex);
    assert(all.size() == 6);
    all.clear();
  }

  // Without a lease sink, Live delivers owned frames.
  lease->detach_lease_sink();
  assert(!lease->lease_sink());
  lease->live();
  assert(waitFor([&] { return owned_frames.load() >= 10; }));
  lease->stop();

  // A refused direct destination ends Live by itself, exactly once and with a reason;
  // a requested stop reports nothing, before or after.
  {
    std::atomic<int> live_ended{0};
    std::string live_ended_reason;
    std::mutex live_ended_mutex;
    lease->set_live_ended_callback([&](std::string_view reason) {
      {
        std::lock_guard lock(live_ended_mutex);
        live_ended_reason = reason;
      }
      ++live_ended;
    });
    std::string refused_error;
    assert(lease->attach_lease_sink(2, payload, refused_error,
        [](std::size_t) -> onegen::producer::DirectLeaseSink::DestinationReservation {
          return {onegen::producer::DirectLeaseSink::DestinationStatus::Refused, {}, {}};
        }));
    lease->live();
    assert(waitFor([&] { return live_ended.load() == 1; }));
    {
      std::lock_guard lock(live_ended_mutex);
      assert(live_ended_reason.find("refused") != std::string::npos);
    }
    lease->stop();
    assert(live_ended.load() == 1);
    lease->detach_lease_sink();
    const auto owned_before = owned_frames.load();
    lease->live();
    assert(waitFor([&] { return owned_frames.load() >= owned_before + 5; }));
    lease->stop();
    assert(live_ended.load() == 1);
  }

  // Single delivers exactly one owned frame and refuses while Live is active.
  std::size_t singles = 0;
  lease->grab_one([&](const onegen::Frame& frame) {
    assert(!frame.payload.empty());
    ++singles;
  });
  assert(singles == 1);
  lease->live();
  refused = false;
  try { lease->grab_one({}); } catch (const std::runtime_error&) { refused = true; }
  assert(refused);
  lease->stop();

  // Idle reset is refused while a lease exists; close frees the identity for reopen.
  assert(!coordinator.reset_idle_search());
  lease->close();
  assert(!lease->alive());
  refused = false;
  try { (void)lease->read_node(0, "Width"); } catch (const std::runtime_error&) { refused = true; }
  assert(refused);
  auto reopened = coordinator.open(device);
  assert(reopened->read_node(0, "Width").int_value > 0);
  reopened.reset();
  lease.reset();

  assert(coordinator.reset_idle_search());
  assert(coordinator.interfaces().empty());
  assert(coordinator.set_producer_files({synthetic}));
  found = coordinator.discover();
  assert(found.devices.size() == 1 && found.failures.empty());

  // A ModuleGuard refusal is classified structurally, while the healthy sibling and a real
  // initialization failure keep their separate outcomes.
  {
#ifdef _WIN32
    const auto root = std::filesystem::temp_directory_path()
        / ("onegen-producer-guard-" + std::to_string(GetCurrentProcessId()));
#else
    const auto root = std::filesystem::temp_directory_path()
        / ("onegen-producer-guard-" + std::to_string(getpid()));
#endif
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto refusedCti = root / "Refused.cti";
    {
      std::ofstream(refusedCti, std::ios::binary) << "not a library";
      std::ofstream(root / guardProbe.filename(), std::ios::binary) << "different build";
    }
    std::vector<void*> probes;
    loadProbe(guardProbe, probes);

    Coordinator guardOnly({}, 2s);
    assert(guardOnly.set_producer_files({refusedCti}));
    const auto refused = guardOnly.discover();
    assert(refused.completed && refused.finished_producers == 1);
    assert(refused.devices.empty() && refused.failures.size() == 1);
    assert(refused.refused_failures == 1);
    assert(refused.failures.front().find("refused") != std::string::npos);

    Coordinator mixed({}, 2s);
    assert(mixed.set_producer_files({synthetic, refusedCti, failing}));
    const auto classified = mixed.discover();
    assert(classified.devices.size() == 1);
    assert(classified.failures.size() == 2);
    assert(classified.refused_failures == 1);

    unloadProbes(probes);
    std::filesystem::remove_all(root);
  }

  std::cout << "In-process producer coordination passed.\n";
  return 0;
}
