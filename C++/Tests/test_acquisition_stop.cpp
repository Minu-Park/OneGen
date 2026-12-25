// How an acquisition that does not end cleanly is reported, against the synthetic GenTL producer.
// Usage: test_acquisition_stop <SyntheticGenTL.cti>
#include "ProducerCoordinator.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#include <Windows.h>
#else
#include <dlfcn.h>
#endif

using namespace std::chrono_literals;
using onegen::producer::Coordinator;
using onegen::producer::Lease;

namespace {

/** Values of StopFailure in SyntheticGenTL.cpp. */
enum StopFailure : std::uint32_t { None, Stream, Command, AlreadyEnded, Lost, Io };

void (*setStopFailure)(std::uint32_t) = nullptr;
void (*setNoFrames)(int) = nullptr;
int (*isGrabbing)(std::uint32_t) = nullptr;

template <class Function>
void resolve(Function& function, const std::filesystem::path& producer, const char* name) {
#ifdef _WIN32
  static const HMODULE module = LoadLibraryW(producer.c_str());
  assert(module);
  function = reinterpret_cast<Function>(GetProcAddress(module, name));
#else
  static void* const module = dlopen(producer.c_str(), RTLD_NOW);
  assert(module);
  function = reinterpret_cast<Function>(dlsym(module, name));
#endif
  assert(function);
}

/** What stop() throws, or nothing. */
std::string stopFailureOf(Lease& lease) {
  try {
    lease.stop();
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

bool contains(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

struct Fixture {
  explicit Fixture(Lease& lease) : lease(lease) {
    lease.set_frame_callback([this](const onegen::Frame&) { ++frames; });
    lease.set_error_callback([](const std::string_view error) { std::cerr << error << '\n'; });
  }
  void live() {
    const auto before = frames.load();
    lease.live();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (frames.load() < before + 3) {
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(2ms);
    }
  }
  void single() {
    std::size_t delivered = 0;
    lease.grab_one([&](const onegen::Frame&) { ++delivered; });
    assert(delivered == 1);
  }
  /** Live and Single work and end without an error. */
  void worksAgain() {
    setStopFailure(None);
    live();
    assert(stopFailureOf(lease).empty());
    single();
    assert(stopFailureOf(lease).empty());
  }
  Lease& lease;
  std::atomic<std::uint64_t> frames{0};
};

}  // namespace

int main(int argc, char** argv) {
  assert(argc == 2);
  const auto synthetic = std::filesystem::canonical(argv[1]);
  resolve(setStopFailure, synthetic, "onegen_synthetic_test_set_stop_failure");
  resolve(setNoFrames, synthetic, "onegen_synthetic_test_set_no_frames");
  resolve(isGrabbing, synthetic, "onegen_synthetic_test_is_grabbing");

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({synthetic}));
  const auto found = coordinator.discover();
  assert(found.devices.size() == 1);
  auto lease = coordinator.open(found.devices.front());
  Fixture camera(*lease);
  camera.worksAgain();

  // A Live that the producer does not end says so once, and the next start gets a new stream.
  camera.live();
  setStopFailure(Stream);
  const auto live = stopFailureOf(*lease);
  assert(contains(live, "did not stop cleanly") && contains(live, "DSStopAcquisition")
         && contains(live, "The stream did not stop."));
  assert(stopFailureOf(*lease).empty());
  camera.worksAgain();

  // A Single delivers its frame although it did not end cleanly; the stop after it says so.
  setStopFailure(Stream);
  camera.single();
  assert(contains(stopFailureOf(*lease), "DSStopAcquisition"));
  assert(stopFailureOf(*lease).empty());
  camera.worksAgain();

  // The same for a Single that is stopped while it waits for its frame.
  for (const auto failure : {None, Stream}) {
    setNoFrames(1);
    setStopFailure(failure);
    std::atomic<bool> refused{false};
    std::thread waiting([&] {
      try { lease->grab_one({}); } catch (const std::exception&) { refused = true; }
    });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!isGrabbing(0)) {
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(50ms);
    const auto stopped = stopFailureOf(*lease);
    waiting.join();
    assert(refused);
    assert(failure == None ? stopped.empty() : contains(stopped, "DSStopAcquisition"));
    assert(stopFailureOf(*lease).empty());
    setNoFrames(0);
    camera.worksAgain();
  }

  // An acquisition of one frame can be stopped while it waits, and ends by itself when the frame does not come.
  std::atomic<bool> ended{false};
  lease->set_live_ended_callback([&](const std::string_view reason) {
    assert(reason == "grab timeout");
    ended = true;
  });
  setNoFrames(1);
  lease->live(1);
  assert(stopFailureOf(*lease).empty());
  ended = false;
  lease->live(1);
  while (!ended) std::this_thread::sleep_for(2ms);  // CTest ends a hang.
  assert(stopFailureOf(*lease).empty());
  setNoFrames(0);

  // It delivers its frame, and a frame that the consumer cannot take ends it with the reason.
  const auto before = camera.frames.load();
  lease->live(1);
  while (camera.frames.load() == before) std::this_thread::sleep_for(2ms);
  assert(stopFailureOf(*lease).empty());
  assert(camera.frames.load() == before + 1);
  std::atomic<bool> failed{false};
  lease->set_live_ended_callback([&](const std::string_view reason) {
    assert(reason == "no place for the frame");
    failed = true;
  });
  lease->set_frame_callback([](const onegen::Frame&) { throw std::runtime_error("no place for the frame"); });
  lease->live(1);
  while (!failed) std::this_thread::sleep_for(2ms);
  assert(stopFailureOf(*lease).empty());
  lease->set_live_ended_callback({});
  lease->set_frame_callback([&](const onegen::Frame&) { ++camera.frames; });
  camera.worksAgain();

  // A camera that refuses the command is reported although the stream stopped.
  camera.live();
  setStopFailure(Command);
  assert(contains(stopFailureOf(*lease), "AcquisitionStop"));
  camera.worksAgain();

  // A Single that the producer has already ended is a normal end.
  setStopFailure(AlreadyEnded);
  camera.single();
  assert(stopFailureOf(*lease).empty());
  camera.worksAgain();

  // Transfers that fail on a camera that is still connected are failures of the stop.
  camera.live();
  setStopFailure(Io);
  const auto io = stopFailureOf(*lease);
  assert(contains(io, "AcquisitionStop") && contains(io, "DSStopAcquisition"));
  setStopFailure(None);
  camera.worksAgain();

  // A camera whose loss the producer confirms cannot stop; that is no failure of the stop.
  camera.live();
  setStopFailure(Lost);
  assert(stopFailureOf(*lease).empty());
  setStopFailure(None);
  camera.worksAgain();

  // Closing during a Live that does not stop still closes the camera for the next one.
  camera.live();
  setStopFailure(Stream);
  try { lease->close(); } catch (const std::exception&) {}
  setStopFailure(None);
  lease = coordinator.open(found.devices.front());
  Fixture reopened(*lease);
  reopened.worksAgain();
  lease->close();

  std::cout << "Acquisition stop passed.\n";
  return 0;
}
