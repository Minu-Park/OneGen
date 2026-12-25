#pragma once

/** @file OneGenGraphicsFrameAdapter.h @brief Converts owned OneGen frames to GraphicsFrame. */

#include <GraphicsEngine/GraphicsFrame.h>
#include "OneGenTypes.h"

#include <array>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>

/** @brief Rule and layout observed for the single 2D image path; the frame is still fitted and published. */
struct OneGenImageRejection {
    enum class Conversion { None, Borrow, Copy, SwapByteOrder, JpegCopy };
    std::optional<GraphicsImageFailure> failure; ///< Empty when a chunk payload lacks an image.
    Conversion conversion;
    std::uint64_t effectiveStride;
    std::uint64_t minimumRowBytes;
    std::uint64_t requiredBytes;
};

/** @brief One anomaly observed while fitting a part, a range or an A/B/C group.
 * Axis masks use bits 0, 1 and 2 for A, B and C. Mismatches describe same-source,
 * same-region candidates excluded by metadata checks. The data is fitted and published;
 * only a part without any bytes or an unrepresentable extent is omitted.
 */
struct OneGenPlanarRejection {
    enum class Reason {
        MissingAxis, DuplicateAxis, InvalidLayout, StrideBelowMinimum,
        TruncatedPlane, JoinedRangeRejected, MissingCalibration, InvalidCalibration,
        UnsupportedGeometry, UnsupportedUnit, AuxiliaryLayoutRejected,
        RangeInvalidDimensions, RangeSizeLimitExceeded, RangeStorageRefused,
        UnsupportedPartFormat, InvalidPartDimensions, BufferRepaired
    };
    static constexpr std::size_t reasonCount = static_cast<std::size_t>(Reason::BufferRepaired) + 1U;
    Reason reason = Reason::MissingAxis;
    std::size_t anchorPart = 0;
    std::optional<std::size_t> affectedPart;
    unsigned matchedAxes = 0;
    unsigned duplicateAxes = 0;
    unsigned namespaceMismatchAxes = 0;
    unsigned shapeMismatchAxes = 0;
    std::size_t reportedStride = 0;
    std::size_t effectiveStride = 0;
    std::size_t minimumRowBytes = 0;
    std::size_t readableBytes = 0;
    std::size_t requiredBytes = 0; ///< Zero when the extent does not fit.
};

/** @brief Bounded, allocation-free anomaly record of one frame.
 * Entries beyond the capacity are counted per reason in the overflow arrays, so every anomaly
 * is accounted for without allocating per frame.
 */
struct OneGenFrameAnomalies {
    static constexpr std::size_t capacity = 8;
    static constexpr std::size_t imageReasonCount = static_cast<std::size_t>(GraphicsImageFailure::StorageRefused) + 2U;
    std::array<OneGenPlanarRejection, capacity> parts{};
    std::size_t partCount = 0;
    std::array<std::size_t, OneGenPlanarRejection::reasonCount> partOverflow{};
    std::array<OneGenImageRejection, capacity> images{};
    std::size_t imageCount = 0;
    std::array<std::size_t, imageReasonCount> imageOverflow{};

    /** @brief Index of an image rule in imageOverflow; zero is an image without a failure rule. */
    [[nodiscard]] static std::size_t imageIndex(const OneGenImageRejection& evidence) noexcept {
        return evidence.failure ? static_cast<std::size_t>(*evidence.failure) + 1U : 0U;
    }
    void add(const OneGenPlanarRejection& evidence) noexcept {
        if (partCount < parts.size()) parts[partCount++] = evidence;
        else ++partOverflow[static_cast<std::size_t>(evidence.reason)];
    }
    void add(const OneGenImageRejection& evidence) noexcept {
        if (imageCount < images.size()) images[imageCount++] = evidence;
        else ++imageOverflow[imageIndex(evidence)];
    }
    /** @brief Number of anomalies recorded, including those counted only in the overflow arrays. */
    [[nodiscard]] std::size_t total() const noexcept {
        std::size_t sum = partCount + imageCount;
        for (const auto count : partOverflow) sum += count;
        for (const auto count : imageOverflow) sum += count;
        return sum;
    }
};

/** @brief Outcome of converting one owned frame into a builder. */
struct OneGenConversion {
    /** Publish result; an error means frame storage or publication failed. */
    GraphicsResult<GraphicsFrame> frame = GraphicsFrameError::InvalidInput;
    /** Why the data itself produced no frame; empty for a storage failure. */
    std::string rejection;
    OneGenFrameAnomalies anomalies;
    std::optional<OneGenImageRejection> imageRejection;
    std::optional<OneGenPlanarRejection> planarRejection;
};

/** @brief Fits owned PFNC data into @p builder, which must be a fresh builder.
 *
 * Data that exists is always published: unknown formats map to the nearest GraphicsEngine format or
 * to raw Mono8 bytes, short buffers are zero-filled at the declared size, and a bad stride is rewritten
 * row by row. Every anomaly goes to the conversion record. Nothing is published only when no part has
 * any bytes, or a storage request is refused in publish().
 *
 * Every resource gets the same capture information: the device time, @p camera, the exposure time when the
 * buffer carries it, and for an incomplete buffer the attributes `incomplete`, `receivedBytes` and
 * `expectedBytes`, the last two as far as the producer reports them.
 */
[[nodiscard]] OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const GraphicsCamera& camera = {});

/** @brief Completes a zero-copy live direct 2D frame from an already-reserved write region.
 *
 * @p reserved is the writable base returned by builder.reserve() for this frame; the producer has
 * already written @p used_bytes transport bytes there. The builder has not added any resource yet.
 */
[[nodiscard]] OneGenConversion oneGenFillDirectFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    std::uint8_t* reserved, std::size_t reserved_bytes, std::size_t used_bytes,
    const GraphicsCamera& camera = {});

/** @brief True when PFNC @p pfnc is a direct, non-packed 2D layout stored unchanged in a fixed buffer. */
[[nodiscard]] bool oneGenSupportsFixedBufferPixelFormat(std::uint64_t pfnc) noexcept;

/** @brief Non-owning view of one multipart buffer part inside an announced fixed buffer. */
struct OneGenFixedPartView
{
    const onegen::Frame::Part* metadata = nullptr;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

/**
 * @brief Completes a frame already written by the producer into a fixed buffer.
 *
 * Unconverted, aligned 2D images (single-payload or multipart image parts) stay in place (zero copy)
 * with short payloads and row padding cleared; converted, packed, big-endian, misaligned, or range
 * parts are built on the same fixed-buffer builder so GraphicsFrameBuilder falls back cleanly with
 * one copy. Incomplete buffers are rejected without publishing older-frame leftovers.
 */
[[nodiscard]] OneGenConversion oneGenFillFixedFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    void* buffer, std::size_t buffer_bytes, std::size_t used_bytes,
    const std::vector<OneGenFixedPartView>& parts,
    const GraphicsCamera& camera = {});

[[nodiscard]] OneGenConversion oneGenFillFixedFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    void* buffer, std::size_t buffer_bytes, std::size_t used_bytes,
    const GraphicsCamera& camera = {});
