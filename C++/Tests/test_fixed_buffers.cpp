// End-to-end fixed-buffer (DSAnnounceBuffer / DSQueueBuffer / DSRevokeBuffer) tests against SyntheticGenTL.cti.
// Usage: test_fixed_buffers <SyntheticGenTL.cti>
#include "Internal/FixedBufferSink.h"
#include "OneGenLog.h"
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
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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
  bool refuse = false;
  bool hasHeld = false;
  std::size_t heldIndex = 0;
  std::vector<std::uint8_t> heldSnapshot;
  std::set<std::size_t> seenIndices;
  bool released = false;

  onegen::detail::FixedBufferSet acquire(const std::size_t bytes, const std::size_t min_count,
                                         std::function<void(std::size_t)> reuse) override {
    std::lock_guard<std::mutex> lock(mu);
    ++acquireCalls;
    if (refuse) throw std::runtime_error("no memory for the buffers");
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

std::mutex g_log_mutex;
std::string g_log;

/** The records since the last call. */
std::string takeLog() {
  std::lock_guard<std::mutex> lock(g_log_mutex);
  return std::exchange(g_log, {});
}

/** Counts the frames that arrive as a copy. */
struct CopiedFrames {
  explicit CopiedFrames(onegen::producer::Lease& lease) : lease_(lease) {
    lease_.set_frame_callback([this](const onegen::Frame& frame) {
      std::lock_guard<std::mutex> lock(mu);
      if (!frame.payload.empty()) ++count;
      cv.notify_all();
    });
    lease_.set_error_callback([this](const std::string_view message) {
      std::lock_guard<std::mutex> lock(mu);
      if (error.empty()) error = std::string(message);
    });
  }
  ~CopiedFrames() {
    lease_.set_frame_callback({});
    lease_.set_error_callback({});
  }
  void expectFrames() {
    std::unique_lock<std::mutex> lock(mu);
    const bool reached = cv.wait_for(lock, std::chrono::seconds(50), [&] { return count >= 5U; });
    assert(reached);
    assert(error.empty());
  }

  onegen::producer::Lease& lease_;
  std::mutex mu;
  std::condition_variable cv;
  std::size_t count = 0;
  std::string error;
};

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

  // 2. A single frame arrives in the consumer's buffer as well, and stop() waits until it is handed over.
  for (int repeat = 0; repeat < 3; ++repeat) {
    auto sink = std::make_shared<TestFixedSink>();
    lease->attach_fixed_sink(sink);
    lease->live(1);
    {
      std::unique_lock<std::mutex> lock(sink->mu);
      const bool reached = sink->cv.wait_for(lock, std::chrono::seconds(50), [&] {
        return sink->deliveredCount >= 1U;
      });
      assert(reached);
    }
    lease->stop();
    lease->detach_fixed_sink();
    assert(sink->deliveredCount == 1U);
    assert(sink->acquireCalls == 1U && sink->releaseCalls == 1U);
  }

  // 3. Without the consumer's buffers Live runs with those of the producer, and the log says why.
  onegen::set_log_sink([](onegen::LogLevel, const std::string_view message) noexcept {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log.append(message).append("\n");
  });
  for (const bool consumerRefuses : {false, true}) {
    if (!consumerRefuses) setEnvVar("ONEGEN_SYNTHETIC_REFUSE_ANNOUNCE", "1");
    auto sink = std::make_shared<TestFixedSink>();
    sink->refuse = consumerRefuses;
    CopiedFrames copied(*lease);
    lease->attach_fixed_sink(sink);
    lease->live();
    copied.expectFrames();
    lease->stop();
    lease->detach_fixed_sink();
    setEnvVar("ONEGEN_SYNTHETIC_REFUSE_ANNOUNCE", "");

    assert(sink->acquireCalls == 1U);
    assert(sink->releaseCalls == 1U);
    assert(sink->deliveredCount == 0U);
    const auto log = takeLog();
    assert(log.find("so frames are copied") != std::string::npos);
    assert(log.find(consumerRefuses ? "no memory for the buffers" : "DSAnnounceBuffer") != std::string::npos);
  }

  // 4. The producer keeps the buffers after a stop: they stay valid until the stream closes, and the next
  //    start gets a new stream instead of one without a buffer to fill.
  {
    setEnvVar("ONEGEN_SYNTHETIC_REFUSE_REVOKE", "1");
    auto sink = std::make_shared<TestFixedSink>();
    sink->holdFirst = false;
    lease->attach_fixed_sink(sink);
    lease->live();
    {
      std::unique_lock<std::mutex> lock(sink->mu);
      const bool reached = sink->cv.wait_for(lock, std::chrono::seconds(50), [&] {
        return sink->deliveredCount >= 5U;
      });
      assert(reached);
    }
    lease->stop();
    lease->detach_fixed_sink();
    assert(sink->releaseCalls == 0U);
    assert(takeLog().find("DSRevokeBuffer") != std::string::npos);

    CopiedFrames copied(*lease);
    lease->live();
    copied.expectFrames();
    assert(sink->releaseCalls == 1U);
    lease->stop();
    setEnvVar("ONEGEN_SYNTHETIC_REFUSE_REVOKE", "");
  }
  onegen::set_log_sink(nullptr);

  lease->close();
  coordinator.shutdown();
  std::cout << "OneGen fixed-buffer tests passed.\n";
  return 0;
}
