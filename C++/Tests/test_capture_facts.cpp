// What acquisition keeps about the capture of a buffer, against the synthetic GenTL producer.
// Usage: test_capture_facts <SyntheticGenTL.cti> <M8: incomplete | M16: exposure chunk>
#include "ProducerCoordinator.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;
using onegen::producer::Coordinator;

int main(int argc, char** argv) {
  assert(argc == 3);
  const std::string_view scenario = argv[2];
#ifdef _WIN32
  _putenv_s("ONEGEN_SYNTHETIC_SCENARIO", argv[2]);
#else
  setenv("ONEGEN_SYNTHETIC_SCENARIO", argv[2], 1);
#endif

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({std::filesystem::canonical(argv[1])}));
  const auto found = coordinator.discover();
  assert(found.devices.size() == 1);
  auto lease = coordinator.open(found.devices.front());

  // The synthetic device states 1 GHz for its time stamps.
  const auto check = [&](const onegen::Frame& frame) {
    assert(frame.timestamp_present && frame.timestamp_frequency == 1000000000U);
    if (scenario == "M8") {
      assert(frame.buffer_info.incomplete && !frame.exposure_time_us);
      assert(frame.buffer_info.size_filled == 128 && frame.buffer_info.data_size == 256);
      assert(frame.height == 4);
    } else {
      assert(!frame.buffer_info.incomplete && frame.chunks.size() == 1);
      // Each buffer states its own exposure, so none may keep that of an earlier one.
      assert(frame.exposure_time_us == 1000.0 + static_cast<double>(frame.frame_id));
    }
  };

  std::atomic<int> single{0};
  lease->grab_one([&](const onegen::Frame& frame) {
    check(frame);
    ++single;
  });
  assert(single == 1);

  // Live sends such buffers on the owned path.
  std::mutex mutex;
  std::atomic<int> live{0};
  lease->set_frame_callback([&](const onegen::Frame& frame) {
    std::lock_guard lock(mutex);
    check(frame);
    ++live;
  });
  lease->live();
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (live < 3) {
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(2ms);
  }
  lease->stop();
  lease->close();
  std::cout << "Capture facts of scenario " << scenario << " passed.\n";
  return 0;
}
