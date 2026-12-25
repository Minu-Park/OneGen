#pragma once

/**
 * @file FixedBufferSink.h
 * @brief Module-private hook for announcing consumer-owned fixed buffers via GenTL DSAnnounceBuffer.
 */

#include "OneGenTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace onegen {
class Camera;
}

namespace onegen::detail {

/** @brief Consumer-owned page-aligned buffers announced once before acquisition starts. */
struct FixedBufferSet {
  std::vector<void*> buffers;
  std::size_t bytes = 0;
};

/**
 * @brief Consumer hook for zero-copy GenTL DSAnnounceBuffer reception.
 *
 * The consumer stays decoupled from GenTL handles: OneGen requests buffers before starting
 * acquisition, announces them via DSAnnounceBuffer, delivers completed buffers by index,
 * and queues each buffer back via the reuse callback. All buffers are revoked from the
 * stream before release() is called.
 */
class FixedBufferSink {
public:
  virtual ~FixedBufferSink() = default;

  /**
   * @brief Pre-check whether the camera's current format/chunk configuration should use fixed buffers.
   * @param pixel_format Current PFNC pixel format (0 if unavailable).
   * @param chunk_mode True when ChunkModeActive is enabled on the camera.
   */
  [[nodiscard]] virtual bool eligible_for_fixed(std::uint64_t pixel_format,
                                                bool chunk_mode) const noexcept {
    (void)pixel_format;
    (void)chunk_mode;
    return true;
  }

  /**
   * @brief Requests fixed buffers of at least @p bytes each and at least @p min_count buffers.
   * @param reuse Called by the consumer once per delivered buffer when the stream may fill it again.
   * @return Empty buffers vector when unavailable; OneGen falls back to producer-allocated buffers.
   */
  [[nodiscard]] virtual FixedBufferSet acquire(std::size_t bytes, std::size_t min_count,
                                               std::function<void(std::size_t)> reuse) = 0;

  /**
   * @brief Delivers a complete 2D frame written directly into buffer @p buffer_index.
   * @return True when the consumer accepted the buffer and will invoke @p reuse(buffer_index) once.
   *         False when the buffer was not delivered and OneGen must queue it back immediately.
   */
  [[nodiscard]] virtual bool deliver_fixed(std::size_t buffer_index, const Frame& metadata,
                                           std::size_t filled_bytes) = 0;

  /** @brief Releases the buffer set AFTER OneGen has stopped the stream and revoked every buffer. */
  virtual void release() noexcept = 0;
};

/** @brief Installs or clears the optional fixed-buffer sink; only the live path observes it. */
void set_fixed_buffer_sink(Camera& camera, std::shared_ptr<FixedBufferSink> sink);

}  // namespace onegen::detail
