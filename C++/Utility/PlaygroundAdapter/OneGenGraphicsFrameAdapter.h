#pragma once

/** @file OneGenGraphicsFrameAdapter.h @brief Converts owned OneGen frames to GraphicsFrame. */

#include <GraphicsEngine/GraphicsFrame.h>
#include "OneGenTypes.h"

#include <array>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <span>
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

[[nodiscard]] inline bool oneGenHasOnlyOriginals(const GraphicsFrame& frame) noexcept
{
    return frame.hasSourceComponents() && !frame.hasImage() && !frame.hasRangeFrame()
        && !frame.hasPointCloud() && !frame.hasSurfaceMesh();
}

/** Describes an original-only frame without claiming that a fitted image was produced.
 * Empty if a typed presentation exists or there are no original components. */
[[nodiscard]] std::string oneGenRawOnlyNotice(const GraphicsFrame& frame);

/** @brief Fits owned PFNC data into @p builder, which must be a fresh builder.
 *
 * Readable original bytes retain their reported source identity and layout. A supported typed view
 * aliases the original when compatible; conversions produce a distinct derived resource. Unknown
 * source formats remain original-only. Presentation repair does not modify source bytes. The
 * conversion record retains observations about the typed presentation and publication.
 *
 * Every resource gets the same capture information: the device time, @p camera, the exposure time when the
 * buffer carries it, and for an incomplete buffer the attributes `incomplete`, `receivedBytes` and
 * `expectedBytes`, the last two as far as the producer reports them.
 */
[[nodiscard]] OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const GraphicsCamera& camera = {});

/**
 * @brief False when the rows of the received image may start inside a byte.
 *
 * Such an image cannot stay where the producer wrote it: oneGenFillFrame() rewrites its rows.
 */
[[nodiscard]] bool oneGenRowsStartAtBytes(const onegen::Frame& source, std::size_t bytes) noexcept;

/** True only for a byte-compatible presentation in an already reserved elastic frame. */
[[nodiscard]] bool oneGenCanFillDirectFrame(const onegen::Frame& source,
                                            std::span<const std::uint8_t> payload);
/** Plans a new frame while the caller still owns the immutable producer payload. */
[[nodiscard]] OneGenConversion oneGenFillBorrowedFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    std::span<const std::uint8_t> payload, const GraphicsCamera& camera = {});

/** @brief Completes a zero-copy live direct 2D frame from an already-reserved write region.
 *
 * @p reserved is the writable base returned by builder.reserve() for this frame; the producer has
 * already written @p used_bytes transport bytes there. The builder has not added any resource yet, and
 * oneGenCanFillDirectFrame() holds for the image.
 */
[[nodiscard]] OneGenConversion oneGenFillDirectFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    std::uint8_t* reserved, std::size_t reserved_bytes, std::size_t used_bytes,
    const GraphicsCamera& camera = {});

/** @brief Non-owning view of one multipart buffer part inside an announced fixed buffer. */
struct OneGenFixedPartView
{
    const onegen::Frame::Part* metadata = nullptr;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

/**
 * @brief Builds the frame of a buffer that the producer wrote into the memory of the frame itself.
 *
 * The frame says the same as oneGenFillFrame() does for a copy of the buffer. An image that needs no conversion
 * stays where it is, with row padding and missing bytes cleared, as long as everything that has to be converted
 * fits next to it; otherwise the builder moves the whole frame into other memory.
 *
 * @param payload The image bytes inside @p buffer; empty when @p parts are given.
 */
[[nodiscard]] OneGenConversion oneGenFillFixedFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    void* buffer, std::size_t buffer_bytes, std::span<const std::uint8_t> payload,
    const std::vector<OneGenFixedPartView>& parts = {},
    const GraphicsCamera& camera = {});
