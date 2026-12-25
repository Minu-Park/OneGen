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
#include <span>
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

/** @brief Non-owning view of one multipart buffer part inside an announced fixed buffer. */
struct FixedBufferPart {
  Frame::Part metadata;                ///< Part geometry/format/ids (payload left empty).
  const std::uint8_t* data = nullptr;  ///< Direct pointer into the announced fixed buffer.
  std::size_t size = 0;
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
   * @brief Requests fixed buffers of at least @p bytes each and at least @p min_count buffers.
   * @param reuse Called by the consumer once per delivered buffer when the stream may fill it again.
   * @return Empty buffers vector when unavailable; OneGen then logs why and uses producer-allocated buffers,
   *         as it does when this throws.
   */
  [[nodiscard]] virtual FixedBufferSet acquire(std::size_t bytes, std::size_t min_count,
                                               std::function<void(std::size_t)> reuse) = 0;

  /**
   * @brief Delivers a frame that the producer wrote directly into buffer @p buffer_index.
   *
   * @p metadata says everything that a copied frame says, `incomplete` included; only the payload,
   * the part payloads and the raw chunks are empty.
   * @param payload The bytes a copied frame would hold as its payload; empty for a multipart buffer.
   * @param parts Non-empty for multipart GenTL buffers; each part points inside buffer @p buffer_index.
   * @return True when the consumer accepted the buffer and will invoke @p reuse(buffer_index) once.
   *         False when the buffer was not delivered and OneGen must queue it back immediately.
   */
  [[nodiscard]] virtual bool deliver_fixed(std::size_t buffer_index, const Frame& metadata,
                                           std::span<const std::uint8_t> payload,
                                           std::span<const FixedBufferPart> parts = {}) = 0;

  /** @brief Releases the buffer set AFTER OneGen has stopped the stream and revoked every buffer. */
  virtual void release() noexcept = 0;
};

/** @brief Installs or clears the optional fixed-buffer sink; Camera::live() uses it, Camera::single() does not. */
void set_fixed_buffer_sink(Camera& camera, std::shared_ptr<FixedBufferSink> sink);

}  // namespace onegen::detail
