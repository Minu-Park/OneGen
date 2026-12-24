// How a camera that disappears while it is open is noticed, against the synthetic GenTL producer.
// Usage: test_camera_lost <SyntheticGenTL.cti>
#include "ProducerCoordinator.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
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
enum StopFailure : std::uint32_t { None = 0, Lost = 4 };

void (*setStopFailure)(std::uint32_t) = nullptr;
void (*setNoFrames)(int) = nullptr;
void (*setUnplugged)(std::uint32_t, int) = nullptr;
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

template <class Condition>
void waitFor(const Condition& condition) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!condition()) {
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(2ms);
  }
}

/** Asks again and again for this long, and returns whether the camera was reported as lost. */
bool lostWithin(Lease& lease, const std::chrono::milliseconds duration) {
  const auto deadline = std::chrono::steady_clock::now() + duration;
  while (std::chrono::steady_clock::now() < deadline) {
    if (lease.lost()) return true;
    std::this_thread::sleep_for(100ms);
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  assert(argc == 2);
#ifdef _WIN32
  _putenv_s("ONEGEN_SYNTHETIC_DEVICES", "2");
#else
  setenv("ONEGEN_SYNTHETIC_DEVICES", "2", 1);
#endif
  const auto synthetic = std::filesystem::canonical(argv[1]);
  resolve(setStopFailure, synthetic, "onegen_synthetic_test_set_stop_failure");
  resolve(setNoFrames, synthetic, "onegen_synthetic_test_set_no_frames");
  resolve(setUnplugged, synthetic, "onegen_synthetic_test_set_unplugged");
  resolve(isGrabbing, synthetic, "onegen_synthetic_test_is_grabbing");

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({synthetic}));
  const auto found = coordinator.discover();
  assert(found.devices.size() == 2);
  auto lease = coordinator.open(found.devices[0]);
  auto other = coordinator.open(found.devices[1]);
  std::atomic<std::uint64_t> frames{0};
  std::atomic<std::uint64_t> otherFrames{0};
  lease->set_frame_callback([&](const onegen::Frame&) { ++frames; });
  other->set_frame_callback([&](const onegen::Frame&) { ++otherFrames; });
  assert(!lease->lost());
  assert(!other->lost());

  // Silence that is shorter than three seconds is no loss, and it does not add up.
  for (int time = 0; time < 2; ++time) {
    setUnplugged(0, 1);
    assert(!lostWithin(*lease, 2s));
    setUnplugged(0, 0);
    assert(!lease->lost());
  }

  // A camera that waits for a trigger answers.
  setNoFrames(1);
  std::thread waiting([&] {
    try { lease->grab_one({}); } catch (const std::exception&) {}
  });
  waitFor([] { return isGrabbing(0) != 0; });
  assert(!lostWithin(*lease, 4s));

  // Neither the producer nor the waiting Single notices that this camera is gone. The Single can
  // still be stopped, and that the camera could not be told to stop is no failure of the stop.
  setUnplugged(0, 1);
  assert(lostWithin(*lease, 5s));
  assert(!other->lost());
  lease->stop();
  waiting.join();
  setNoFrames(0);
  lease->close();

  // Once it is back it can be opened again.
  setUnplugged(0, 0);
  lease = coordinator.open(found.devices[0]);
  lease->set_frame_callback([&](const onegen::Frame&) { ++frames; });

  // Also a camera that disappears before it is asked for the first time is noticed.
  setUnplugged(0, 1);
  assert(lostWithin(*lease, 5s));
  lease->close();
  setUnplugged(0, 0);
  lease = coordinator.open(found.devices[0]);
  lease->set_frame_callback([&](const onegen::Frame&) { ++frames; });

  // The same during Live. Another camera of the producer goes on.
  lease->live();
  other->live();
  waitFor([&] { return frames >= 3 && otherFrames >= 3; });
  setUnplugged(0, 1);
  assert(lostWithin(*lease, 5s));
  assert(!other->lost());
  const auto before = otherFrames.load();
  waitFor([&] { return otherFrames >= before + 3; });
  lease->stop();
  lease->close();
  other->stop();
  other->close();
  setUnplugged(0, 0);

  // A producer that reports no access is believed at once.
  lease = coordinator.open(found.devices[0]);
  assert(!lease->lost());
  setStopFailure(Lost);
  assert(lease->lost());
  setStopFailure(None);
  assert(lease->lost());
  lease->close();
  assert(coordinator.discover().devices.size() == 2);

  // A closed camera is not lost.
  onegen::OneGen system;
  system.loadCti(synthetic);
  auto& camera = system.addCamera();
  camera.open(found.devices[0]);
  setStopFailure(Lost);
  assert(camera.lost());
  setStopFailure(None);
  camera.close();
  assert(!camera.lost());

  std::cout << "Camera loss passed.\n";
  return 0;
}
