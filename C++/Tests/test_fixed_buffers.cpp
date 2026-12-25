// End-to-end fixed-buffer (DSAnnounceBuffer / DSQueueBuffer / DSRevokeBuffer) tests against SyntheticGenTL.cti.
// Usage: test_fixed_buffers <SyntheticGenTL.cti>
#include "Internal/FixedBufferSink.h"
#include "ProducerCoordinator.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {

struct AlignedDeleter {
  void operator()(std::uint8_t* ptr) const noexcept {
#ifdef _WIN32
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
  }
};

std::unique_ptr<std::uint8_t, AlignedDeleter> allocPageAligned(const std::size_t bytes) {
  const std::size_t aligned = (bytes + 4095U) & ~std::size_t{4095U};
#ifdef _WIN32
  auto* ptr = static_cast<std::uint8_t*>(_aligned_malloc(aligned, 4096U));
#else
  void* raw = nullptr;
  auto* ptr = posix_memalign(&raw, 4096U, aligned) == 0 ? static_cast<std::uint8_t*>(raw) : nullptr;
#endif
  assert(ptr != nullptr);
  return std::unique_ptr<std::uint8_t, AlignedDeleter>(ptr);
}

struct TestFixedSink final : public onegen::detail::FixedBufferSink {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::unique_ptr<std::uint8_t, AlignedDeleter>> storage;
  std::size_t slotBytes = 0;
  std::function<void(std::size_t)> reuseFn;

  std::size_t acquireCalls = 0;
  std::size_t releaseCalls = 0;
  std::size_t deliveredCount = 0;
  bool holdFirst = true;
  bool hasHeld = false;
  std::size_t heldIndex = 0;
  std::vector<std::uint8_t> heldSnapshot;
  std::set<std::size_t> seenIndices;
  bool released = false;

  onegen::detail::FixedBufferSet acquire(const std::size_t bytes, const std::size_t min_count,
                                         std::function<void(std::size_t)> reuse) override {
    std::lock_guard<std::mutex> lock(mu);
    ++acquireCalls;
    released = false;
    slotBytes = (bytes + 4095U) & ~std::size_t{4095U};
    const std::size_t count = min_count + 4U;
    storage.clear();
    storage.reserve(count);
    onegen::detail::FixedBufferSet set;
    set.bytes = slotBytes;
    set.buffers.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      auto buf = allocPageAligned(slotBytes);
      std::memset(buf.get(), 0xAA, slotBytes);
      set.buffers.push_back(buf.get());
      storage.push_back(std::move(buf));
    }
    reuseFn = std::move(reuse);
    return set;
  }

  bool deliver_fixed(const std::size_t buffer_index, const onegen::Frame& metadata,
                     const std::span<const std::uint8_t> payload,
                     std::span<const onegen::detail::FixedBufferPart> /*parts*/) override {
    std::function<void(std::size_t)> toReuse;
    {
      std::lock_guard<std::mutex> lock(mu);
      assert(!released);
      assert(buffer_index < storage.size());
      assert(metadata.width > 0U && metadata.height > 0U);
      const auto* const ptr = storage[buffer_index].get();
      assert(payload.data() == ptr && !payload.empty() && payload.size() <= slotBytes);
      if (holdFirst && !hasHeld) {
        hasHeld = true;
        heldIndex = buffer_index;
        heldSnapshot.assign(ptr, ptr + payload.size());
      } else {
        // While heldIndex is held by a reader, the producer must NEVER overwrite it.
        if (hasHeld) {
          assert(buffer_index != heldIndex);
          assert(std::memcmp(storage[heldIndex].get(), heldSnapshot.data(), heldSnapshot.size()) == 0);
        }
        toReuse = reuseFn;
      }
      seenIndices.insert(buffer_index);
      ++deliveredCount;
    }
    cv.notify_all();
    if (toReuse) toReuse(buffer_index);
    return true;
  }

  void releaseHeld() {
    std::function<void(std::size_t)> fn;
    std::size_t idx = 0;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!hasHeld) return;
      assert(std::memcmp(storage[heldIndex].get(), heldSnapshot.data(), heldSnapshot.size()) == 0);
      idx = heldIndex;
      hasHeld = false;
      fn = reuseFn;
    }
    if (fn) fn(idx);
  }

  void release() noexcept override {
    std::lock_guard<std::mutex> lock(mu);
    ++releaseCalls;
    released = true;
    reuseFn = {};
    storage.clear();
  }
};

void setEnvVar(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value && *value) setenv(name, value, 1);
  else unsetenv(name);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  assert(argc == 2);
  const std::filesystem::path cti = std::filesystem::canonical(argv[1]);

  onegen::producer::Coordinator coordinator({}, std::chrono::seconds(2));
  assert(coordinator.set_producer_files({cti}));
  const auto discovery = coordinator.discover();
  assert(!discovery.devices.empty());
  auto lease = coordinator.open(discovery.devices.front());
  assert(lease && lease->alive());

  // 1. Fixed-buffer acquisition: zero-copy direct writes, held buffer never overwritten, clean revoke/release.
  {
    auto sink = std::make_shared<TestFixedSink>();
    lease->attach_fixed_sink(sink);
    lease->live();
    {
      std::unique_lock<std::mutex> lock(sink->mu);
      const bool reached = sink->cv.wait_for(lock, std::chrono::seconds(50), [&] {
        return sink->deliveredCount >= 20U;
      });
      assert(reached);
      assert(sink->hasHeld);
      assert(sink->seenIndices.size() >= 2U);
    }
    // Release the held buffer and confirm more frames arrive cleanly.
    sink->releaseHeld();
    std::size_t afterHeld = 0;
    {
      std::unique_lock<std::mutex> lock(sink->mu);
      afterHeld = sink->deliveredCount + 10U;
      const bool reached = sink->cv.wait_for(lock, std::chrono::seconds(50), [&] {
        return sink->deliveredCount >= afterHeld;
      });
      assert(reached);
    }
    lease->stop();
    lease->detach_fixed_sink();
    assert(sink->acquireCalls == 1U);
    assert(sink->releaseCalls == 1U);
    assert(sink->released);
  }

  // 2. Producer refuses DSAnnounceBuffer: silent fallback to producer-allocated buffers, no error.
  {
    setEnvVar("ONEGEN_SYNTHETIC_REFUSE_ANNOUNCE", "1");
    auto sink = std::make_shared<TestFixedSink>();
    std::mutex mu;
    std::condition_variable cv;
    std::size_t ownedFrames = 0;
    std::string liveError;
    lease->set_frame_callback([&](const onegen::Frame& frame) {
      std::lock_guard<std::mutex> lock(mu);
      if (!frame.payload.empty()) ++ownedFrames;
      cv.notify_all();
    });
    lease->set_error_callback([&](const std::string_view message) {
      std::lock_guard<std::mutex> lock(mu);
      if (liveError.empty()) liveError = std::string(message);
    });
    lease->attach_fixed_sink(sink);
    lease->live();
    {
      std::unique_lock<std::mutex> lock(mu);
      const bool reached = cv.wait_for(lock, std::chrono::seconds(50), [&] {
        return ownedFrames >= 5U;
      });
      assert(reached);
      assert(liveError.empty());
    }
    lease->stop();
    lease->detach_fixed_sink();
    lease->set_frame_callback({});
    lease->set_error_callback({});
    setEnvVar("ONEGEN_SYNTHETIC_REFUSE_ANNOUNCE", "");

    assert(sink->acquireCalls == 1U);
    assert(sink->releaseCalls == 1U);
    assert(sink->deliveredCount == 0U);
  }

  lease->close();
  coordinator.shutdown();
  std::cout << "OneGen fixed-buffer tests passed.\n";
  return 0;
}
