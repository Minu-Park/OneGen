#pragma once

/** @file OneGenGraphicsFrameAdapter.h @brief Describes received GenTL buffers as GraphicsFrames. */

#include <GraphicsEngine/GraphicsFrame.h>
#include "OneGenTypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

/** @brief Something in a buffer that contradicts its description, or that this adapter cannot show. */
enum class OneGenAnomaly {
    BufferRepaired,      ///< Acquisition corrected the description of the buffer.
    NoImage,             ///< A chunk payload without an image.
    UnknownPayload,      ///< A payload type that is not an image; it is read as one.
    UnknownFormat,       ///< No standard format, or one whose samples cannot be located.
    InvalidSize,         ///< No width or height, or one that a frame cannot have.
    TooLarge,            ///< A size that a Range cannot have.
    ShortRows,           ///< The rows lie closer together than their samples need.
    AmbiguousRows,       ///< The size of the image does not tell where its rows begin.
    MissingBytes,        ///< Fewer bytes than the size needs; the missing samples are invalid.
    ByteOrder,           ///< A byte order that GenTL does not define.
    MissingAxis,         ///< A coordinate plane without the planes of the other axes.
    DuplicateAxis,       ///< Several planes of one axis.
    MissingCalibration,  ///< Several coordinates without a calibration.
    InvalidCalibration,  ///< The calibration of an axis is absent, not finite or has a scale of 0.
    UnsupportedGeometry, ///< An unknown output mode or coordinate system.
    UnsupportedUnit,     ///< An unknown or missing unit of length; the Range claims none.
    Count
};

/** @brief How often each anomaly occurred in one frame. */
struct OneGenAnomalies {
    std::array<std::size_t, static_cast<std::size_t>(OneGenAnomaly::Count)> counts{};

    void add(const OneGenAnomaly anomaly) noexcept { ++counts[static_cast<std::size_t>(anomaly)]; }
    [[nodiscard]] std::size_t count(const OneGenAnomaly anomaly) const noexcept {
        return counts[static_cast<std::size_t>(anomaly)];
    }
    [[nodiscard]] std::size_t total() const noexcept {
        std::size_t sum = 0;
        for (const auto count : counts) sum += count;
        return sum;
    }
};

/** @brief The frame of one buffer. */
struct OneGenConversion {
    /** Publish result; an error means frame storage or publication failed. */
    GraphicsResult<GraphicsFrame> frame = GraphicsFrameError::InvalidInput;
    /** Why the buffer gave no frame, or which of its parts are missing in it; empty for a storage failure. */
    std::string rejection;
    OneGenAnomalies anomalies;
};

[[nodiscard]] inline bool oneGenHasOnlyOriginals(const GraphicsFrame& frame) noexcept
{
    return frame.hasSourceComponents() && !frame.hasImage() && !frame.hasRangeFrame()
        && !frame.hasPointCloud() && !frame.hasSurfaceMesh();
}

/** Describes a frame whose original samples cannot be shown. Empty for any other frame. */
[[nodiscard]] std::string oneGenRawOnlyNotice(const GraphicsFrame& frame);

/** @brief One part of a multipart buffer whose bytes lie elsewhere. */
struct OneGenPartView
{
    const onegen::Frame::Part* metadata = nullptr;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

/**
 * @brief Builds the frame of one buffer with @p builder, which must be new.
 *
 * Every delivered part becomes a source component with its reported format and exactly its bytes. Images and Ranges
 * refer to these samples: nothing is unpacked, swapped or scaled, and what the buffer lacks is invalid. A part whose
 * format or layout is not known stays available as it is, without an image. Only values that are not a linear
 * function of one stored number are calculated: depth from disparity and points from angles.
 *
 * Every resource gets the same capture information: the device time, @p camera, the exposure time when the
 * buffer carries it, and for an incomplete buffer the attributes `incomplete`, `receivedBytes` and
 * `expectedBytes`, the last two as far as the producer reports them. Samples of several bytes whose byte order the
 * producer does not report are read in the order of this computer and have the attribute `byteOrderAssumed`.
 *
 * @p payload or @p parts are the received bytes and replace those of @p source. Bytes inside the fixed buffer or the
 * reserved memory of @p builder stay where they are; others are copied once.
 */
[[nodiscard]] OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, std::span<const std::uint8_t> payload,
    const std::vector<OneGenPartView>& parts, const GraphicsCamera& camera = {});

/** The same for a frame that owns its bytes. */
[[nodiscard]] OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const GraphicsCamera& camera = {});

/**
 * True if the frame of a buffer without parts needs no memory besides its bytes. Then it can be built with the builder
 * whose reserve() holds them.
 */
[[nodiscard]] bool oneGenNeedsOnlyItsBytes(const onegen::Frame& source, std::span<const std::uint8_t> payload);
