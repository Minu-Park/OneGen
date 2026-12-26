// What acquisition keeps about the capture of a buffer, against the synthetic GenTL producer.
// Usage: test_capture_facts <SyntheticGenTL.cti>
//   <M8: incomplete | M16: exposure chunk | ChunkImageDescriptor: chunk payload, image-present
//    answer missing, bounded descriptor | ChunkImageDeclared: answer missing, declared image |
//    ChunkImageRangeShort: answer missing, descriptors end the image early |
//    ChunkNoImage: chunk payload reported without an image>
#include "Internal/FixedBufferSink.h"
#include "ProducerCoordinator.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using onegen::producer::Coordinator;

namespace {

/** Takes every buffer in place, looks at what it says, and gives it back at once. */
class InPlaceSink final : public onegen::detail::FixedBufferSink {
public:
  explicit InPlaceSink(std::function<void(const onegen::Frame&, std::size_t)> check) : check_(std::move(check)) {}

  onegen::detail::FixedBufferSet acquire(std::size_t bytes, std::size_t min_count,
                                         std::function<void(std::size_t)> reuse) override {
    reuse_ = std::move(reuse);
    onegen::detail::FixedBufferSet set;
    set.bytes = (bytes + kPage - 1U) / kPage * kPage;
    for (std::size_t index = 0; index < min_count; ++index) {
      storage_.emplace_back(static_cast<std::uint8_t*>(::operator new(set.bytes, std::align_val_t{kPage})));
      set.buffers.push_back(storage_.back().get());
    }
    return set;
  }
  bool deliver_fixed(std::size_t index, const onegen::Frame& frame, std::span<const std::uint8_t> payload,
                     std::span<const onegen::detail::FixedBufferPart>) override {
    check_(frame, payload.size());
    ++delivered;
    reuse_(index);
    return true;
  }
  void release() noexcept override { storage_.clear(); }

  std::atomic<int> delivered{0};

private:
  static constexpr std::size_t kPage = 4096;
  struct Free {
    void operator()(std::uint8_t* memory) const noexcept { ::operator delete(memory, std::align_val_t{kPage}); }
  };
  std::function<void(const onegen::Frame&, std::size_t)> check_;
  std::function<void(std::size_t)> reuse_;
  std::vector<std::unique_ptr<std::uint8_t, Free>> storage_;
};

}  // namespace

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
  const auto check = [&](const onegen::Frame& frame, const bool in_place = false) {
    assert(frame.timestamp_present && frame.timestamp_frequency == 1000000000U);
    if (scenario == "M8") {
      assert(frame.buffer_info.incomplete && !frame.exposure_time_us);
      assert(frame.buffer_info.size_filled == 128 && frame.buffer_info.data_size == 256);
      assert(frame.height == 4);
    } else if (scenario == "ChunkNoImage") {
      // A reported absence stays an absence: no image is cut out of the chunk payload.
      assert(frame.payload_type == 4 && !frame.buffer_info.image_present && !frame.buffer_info.incomplete);
      assert(frame.width == 64 && frame.height == 4);
      assert(frame.chunks.size() == (in_place ? 0U : 2U));
      assert(in_place ? frame.payload.empty() : frame.payload.size() == 264U);
    } else if (scenario == "ChunkImageRangeShort") {
      // The filled bytes hold the declared image, but its descriptors end it at byte 128.
      assert(frame.payload_type == 4 && !frame.buffer_info.image_present && !frame.buffer_info.incomplete);
      assert(frame.width == 64 && frame.height == 4 && frame.buffer_info.image_end == 128U);
      assert(frame.chunks.size() == (in_place ? 0U : 2U));
      assert(in_place ? frame.payload.empty() : frame.payload.size() == 264U);
    } else if (scenario == "ChunkImageDescriptor" || scenario == "ChunkImageDeclared") {
      // The producer did not answer whether an image is present; the delivered bytes show one.
      assert(frame.payload_type == 4 && frame.buffer_info.image_present && !frame.buffer_info.incomplete);
      assert(frame.width == 64 && frame.height == 4);
      assert(frame.chunks.size()
          == (in_place ? 0U : scenario == "ChunkImageDescriptor" ? 2U : 0U));
      assert(in_place ? frame.payload.empty() : frame.payload.size() == 256U);
    } else {
      assert(!frame.buffer_info.incomplete && frame.chunks.size() == (in_place ? 0U : 1U));
      // Each buffer states its own exposure, so none may keep that of an earlier one.
      assert(frame.exposure_time_us == 1000.0 + static_cast<double>(frame.frame_id));
    }
  };

  std::atomic<int> single{0};
  std::vector<onegen::Frame::ComponentIdentity> components;
  std::size_t payload_bytes = 0;
  lease->grab_one([&](const onegen::Frame& frame) {
    check(frame);
    components = frame.components;
    payload_bytes = frame.payload.size();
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
  // The CTest timeout ends a run in which no frame arrives.
  while (live < 3) std::this_thread::sleep_for(2ms);
  lease->stop();

  // Live into buffers of the consumer says the same about every buffer as the copied frames do.
  const auto sink = std::make_shared<InPlaceSink>([&](const onegen::Frame& frame, std::size_t payload) {
    check(frame, true);
    assert(payload == payload_bytes && frame.payload.empty());
    assert(frame.components.size() == components.size());
    for (std::size_t index = 0; index < components.size(); ++index)
      assert(frame.components[index].id == components[index].id
             && frame.components[index].name == components[index].name);
  });
  live = 0;
  lease->attach_fixed_sink(sink);
  lease->live();
  // More than one round through the buffers, so buffers that came back were filled again.
  while (sink->delivered < 40) std::this_thread::sleep_for(2ms);
  lease->stop();
  lease->detach_fixed_sink();
  assert(live == 0);
  lease->close();
  std::cout << "Capture facts of scenario " << scenario << " passed.\n";
  return 0;
}
