#include "OneGenGraphicsFrameAdapter.h"
#include "Internal/CoordinateFormat.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <cmath>
#include <cctype>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr std::uint64_t kPayloadJpeg = 5;

GraphicsImagePixelFormat pixelFormat(std::uint64_t pfnc) noexcept
{
  switch (static_cast<std::uint32_t>(pfnc)) {
    case 0x01080001: return GraphicsImagePixelFormat::Mono8;
    case 0x01100003:
    case 0x01100005:
    case 0x01100025:
    case 0x01100007: return GraphicsImagePixelFormat::Mono16;
    case 0x010c0004:
    case 0x010a0046: return GraphicsImagePixelFormat::Mono10;
    case 0x010c0006:
    case 0x010c0047: return GraphicsImagePixelFormat::Mono12;
    case 0x010e0104: return GraphicsImagePixelFormat::Mono14;
    case 0x02180014: return GraphicsImagePixelFormat::RGB24;
    case 0x02180015: return GraphicsImagePixelFormat::BGR24;
    case 0x02200016: return GraphicsImagePixelFormat::RGBA32;
    case 0x02200017: return GraphicsImagePixelFormat::BGRA32;
    case 0x02300018: return GraphicsImagePixelFormat::RGB10;
    case 0x02300019: return GraphicsImagePixelFormat::BGR10;
    case 0x0230001a: return GraphicsImagePixelFormat::RGB12;
    case 0x0230001b: return GraphicsImagePixelFormat::BGR12;
    case 0x02300033: return GraphicsImagePixelFormat::RGB48;
    case 0x0210001f: return GraphicsImagePixelFormat::YCbCr422_8_CbYCrY;
    case 0x02100032: return GraphicsImagePixelFormat::YCbCr422_8;
    case 0x01080008: return GraphicsImagePixelFormat::BayerGR8;
    case 0x01080009: return GraphicsImagePixelFormat::BayerRG8;
    case 0x0108000a: return GraphicsImagePixelFormat::BayerGB8;
    case 0x0108000b: return GraphicsImagePixelFormat::BayerBG8;
    case 0x010c0026:
    case 0x0110000c: return GraphicsImagePixelFormat::BayerGR10;
    case 0x010c0027:
    case 0x0110000d: return GraphicsImagePixelFormat::BayerRG10;
    case 0x010c0028:
    case 0x0110000e: return GraphicsImagePixelFormat::BayerGB10;
    case 0x010c0029:
    case 0x0110000f: return GraphicsImagePixelFormat::BayerBG10;
    case 0x010c002a:
    case 0x01100010: return GraphicsImagePixelFormat::BayerGR12;
    case 0x010c002b:
    case 0x01100011: return GraphicsImagePixelFormat::BayerRG12;
    case 0x010c002c:
    case 0x01100012: return GraphicsImagePixelFormat::BayerGB12;
    case 0x010c002d:
    case 0x01100013: return GraphicsImagePixelFormat::BayerBG12;
    case 0x01100109:
    case 0x010e0105: return GraphicsImagePixelFormat::BayerGR14;
    case 0x0110010a:
    case 0x010e0106: return GraphicsImagePixelFormat::BayerRG14;
    case 0x0110010b:
    case 0x010e0107: return GraphicsImagePixelFormat::BayerGB14;
    case 0x0110010c:
    case 0x010e0108: return GraphicsImagePixelFormat::BayerBG14;
    case 0x0110002e: return GraphicsImagePixelFormat::BayerGR16;
    case 0x0110002f: return GraphicsImagePixelFormat::BayerRG16;
    case 0x01100030: return GraphicsImagePixelFormat::BayerGB16;
    case 0x01100031: return GraphicsImagePixelFormat::BayerBG16;
    case 0x010a0056: return GraphicsImagePixelFormat::BayerGR10;
    case 0x010a0058: return GraphicsImagePixelFormat::BayerRG10;
    case 0x010a0054: return GraphicsImagePixelFormat::BayerGB10;
    case 0x010a0052: return GraphicsImagePixelFormat::BayerBG10;
    case 0x010c0057: return GraphicsImagePixelFormat::BayerGR12;
    case 0x010c0059: return GraphicsImagePixelFormat::BayerRG12;
    case 0x010c0055: return GraphicsImagePixelFormat::BayerGB12;
    case 0x010c0053: return GraphicsImagePixelFormat::BayerBG12;
    case 0x021000a5: return GraphicsImagePixelFormat::BiColorRGBG8;
    case 0x021000a6: return GraphicsImagePixelFormat::BiColorBGRG8;
    case 0x022000a7:
    case 0x021400a8: return GraphicsImagePixelFormat::BiColorRGBG10;
    case 0x022000a9:
    case 0x021400aa: return GraphicsImagePixelFormat::BiColorBGRG10;
    case 0x022000ab:
    case 0x021800ac: return GraphicsImagePixelFormat::BiColorRGBG12;
    case 0x022000ad:
    case 0x021800ae: return GraphicsImagePixelFormat::BiColorBGRG12;
    default: return GraphicsImagePixelFormat::Unknown;
  }
}

/** How the samples of the image that @p pfnc names lie in memory. */
GraphicsImagePacking packingOf(const std::uint64_t pfnc) noexcept
{
  const auto code = static_cast<std::uint32_t>(pfnc);
  switch (code) {
    // GigE Vision "Packed": two samples in three bytes.
    case 0x010c0004:
    case 0x010c0006:
    case 0x010c0026:
    case 0x010c0027:
    case 0x010c0028:
    case 0x010c0029:
    case 0x010c002a:
    case 0x010c002b:
    case 0x010c002c:
    case 0x010c002d: return GraphicsImagePacking::PackedPairs;
    default: break;
  }
  // PFNC states the bits that a pixel takes in memory: 16 for each sample of a format without suffix.
  const auto format = pixelFormat(pfnc);
  const auto wordBits = static_cast<unsigned>(
      GraphicsImageValidation::storedBitsPerPixel(format, GraphicsImagePacking::LowBits));
  return wordBits == ((code >> 16U) & 0xffU) ? GraphicsImagePacking::LowBits : GraphicsImagePacking::Packed;
}

/** Bytes of the word that holds one sample; one for samples that share bytes. */
unsigned sampleBytes(const GraphicsImagePixelFormat format, const GraphicsImagePacking packing) noexcept
{
  const auto bits = graphicsImagePixelFormatInfo(format).componentBits;
  return bits >= 32U ? 4U : bits >= 16U || packing == GraphicsImagePacking::LowBits ? 2U : 1U;
}

/** True for samples that follow each other without gaps and share bytes; a byte order does not apply to them. */
bool isBitStream(const GraphicsImagePixelFormat format, const GraphicsImagePacking packing) noexcept
{
  const auto bits = graphicsImagePixelFormatInfo(format).componentBits;
  return packing == GraphicsImagePacking::Packed && bits > 8U && bits < 16U;
}

/** True for samples that share bytes, so that the end of a row may lie inside a byte. */
bool samplesShareBytes(const GraphicsImagePixelFormat format, const GraphicsImagePacking packing) noexcept
{
  return packing == GraphicsImagePacking::PackedPairs || isBitStream(format, packing);
}

/** Where a row of an image starts. */
enum class RowStart
{
  Byte,    ///< At a byte, as the stride says.
  NextBit, ///< At the bit after the last one of the row before.
  Unknown  ///< Both take the delivered number of bytes.
};

/**
 * PFNC (section 6.7) allows both for samples that share bytes, and no GenTL value names the choice. The size of
 * the image does: padding each row up to a byte takes more bytes, except for two or three rows, where the bits that
 * are left over may fit into the last byte.
 */
RowStart rowStart(const GraphicsImagePixelFormat format, const GraphicsImagePacking packing, const std::size_t width,
                  const std::size_t height, const std::size_t stride, const std::size_t available) noexcept
{
  if (!samplesShareBytes(format, packing) || height < 2U) return RowStart::Byte;
  const auto rowBits = std::uint64_t{width}
      * static_cast<unsigned>(GraphicsImageValidation::storedBitsPerPixel(format, packing));
  const auto rowBytes = (rowBits + 7U) / 8U;
  if (rowBits % 8U == 0U || stride != rowBytes || rowBytes > (std::numeric_limits<std::uint64_t>::max)() / 8U / height)
    return RowStart::Byte;
  const auto continuousBytes = (rowBits * height + 7U) / 8U;
  if (available != continuousBytes) return RowStart::Byte;
  return continuousBytes == rowBytes * height ? RowStart::Unknown : RowStart::NextBit;
}

std::uint8_t monoBits(std::uint64_t pfnc) noexcept
{
  switch (static_cast<std::uint32_t>(pfnc)) {
    case 0x01100003:
    case 0x010c0004:
    case 0x010a0046: return 10;
    case 0x01100005:
    case 0x010c0006:
    case 0x010c0047: return 12;
    case 0x01100025:
    case 0x010e0104: return 14;
    case 0x01100007: return 16;
    default: return 0;
  }
}

constexpr std::uint64_t kPart2dImage = 1;
constexpr std::uint64_t kPart3dImage = 5;
constexpr std::uint64_t kPartConfidence = 9;
constexpr std::uint64_t kPartJpeg = 10;
/** @brief Recognizes GenTL 3D images and individual planes of planar 3D images. */
bool is3dPart(std::uint64_t type) noexcept { return type >= kPart3dImage && type <= 8; }
constexpr std::uint64_t kConfidence1 = 0x010800c4;
constexpr std::uint64_t kConfidence1p = 0x010100c5;
constexpr std::uint64_t kConfidence8 = 0x010800c6;
constexpr std::uint64_t kConfidence16 = 0x011000c7;
constexpr std::uint64_t kConfidence32f = 0x012000c8;

std::string lower(std::string value)
{
  for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

/** One part of a buffer: how the producer describes it, and its bytes, which stay where they are. */
struct PartView
{
  std::span<const std::uint8_t> payload;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::size_t stride = 0;
  std::uint64_t data_type = 0;
  std::uint64_t data_format = 0;
  std::uint64_t format_namespace = 0;
  std::uint64_t source_id = 0;
  std::uint64_t region_id = 0;
  std::uint64_t purpose_id = 0;
  onegen::Frame::ReportedLayout reported_layout;
};

[[nodiscard]] PartView viewOf(const onegen::Frame::Part& part, const std::span<const std::uint8_t> payload) noexcept
{
  return {payload, part.width, part.height, part.stride, part.data_type, part.data_format,
          part.format_namespace, part.source_id, part.region_id, part.purpose_id, part.reported_layout};
}

using PartViews = std::vector<PartView>;

template <typename T>
T readSample(const std::uint8_t* bytes, const std::uint64_t endianness)
{
  std::array<std::uint8_t, sizeof(T)> storage{};
  std::memcpy(storage.data(), bytes, sizeof(T));
  const bool big = endianness == 2;
  if (sizeof(T) > 1 && endianness != 0 && big != (std::endian::native == std::endian::big))
    std::reverse(storage.begin(), storage.end());
  T value{};
  std::memcpy(&value, storage.data(), sizeof(T));
  return value;
}

constexpr std::size_t kIntMax = static_cast<std::size_t>((std::numeric_limits<int>::max)());
constexpr std::size_t kSizeMax = (std::numeric_limits<std::size_t>::max)();
/** Row width of the 2D layout used for bytes that match no image format. */
constexpr std::size_t kRawRowBytes = 4096U;

/** Receives the anomalies of one frame: the full bounded list and the first evidence of each kind. */
struct Report {
  OneGenFrameAnomalies* list = nullptr;
  std::optional<OneGenImageRejection>* firstImage = nullptr;
  std::optional<OneGenPlanarRejection>* firstPlanar = nullptr;
  /** When set, part anomalies describe the A/B/C group anchored here instead of a single part. */
  std::optional<std::size_t> groupAnchor;
  unsigned groupAxes = 0;

  [[nodiscard]] bool enabled() const noexcept { return list || firstImage || firstPlanar; }
  void image(const OneGenImageRejection& evidence) const noexcept {
    if (list) list->add(evidence);
    if (firstImage && !*firstImage) *firstImage = evidence;
  }
  void part(OneGenPlanarRejection evidence) const noexcept {
    if (groupAnchor) {
      evidence.anchorPart = *groupAnchor;
      evidence.affectedPart.reset();
      evidence.matchedAxes = groupAxes;
    }
    if (list) list->add(evidence);
    if (firstPlanar && !*firstPlanar) *firstPlanar = evidence;
  }
};

using PlanarReason = OneGenPlanarRejection::Reason;

void notePart(const Report& report, const PlanarReason reason, const std::optional<std::size_t> part,
              const std::uint64_t reportedStride = 0, const std::uint64_t effectiveStride = 0,
              const std::uint64_t minimum = 0, const std::uint64_t readable = 0,
              const std::uint64_t required = 0) noexcept
{
  if (!report.enabled()) return;
  OneGenPlanarRejection evidence;
  evidence.reason = reason;
  evidence.anchorPart = part.value_or(0);
  evidence.affectedPart = part;
  evidence.reportedStride = static_cast<std::size_t>(reportedStride);
  evidence.effectiveStride = static_cast<std::size_t>(effectiveStride);
  evidence.minimumRowBytes = static_cast<std::size_t>(minimum);
  evidence.readableBytes = static_cast<std::size_t>(readable);
  evidence.requiredBytes = static_cast<std::size_t>(required);
  report.part(evidence);
}

[[nodiscard]] std::optional<PlanarReason> planarReason(const GraphicsImageFailure failure) noexcept
{
  switch (failure) {
    case GraphicsImageFailure::InvalidDimensions: return PlanarReason::InvalidPartDimensions;
    case GraphicsImageFailure::UnsupportedFormat: return PlanarReason::UnsupportedPartFormat;
    case GraphicsImageFailure::InvalidStride:
    case GraphicsImageFailure::StrideBelowMinimum: return PlanarReason::StrideBelowMinimum;
    case GraphicsImageFailure::ExtentOverflow: return PlanarReason::RangeSizeLimitExceeded;
    case GraphicsImageFailure::TruncatedBytes: return PlanarReason::TruncatedPlane;
    case GraphicsImageFailure::OddWidth:
    case GraphicsImageFailure::UnsupportedPacking:
    case GraphicsImageFailure::UnsupportedConversion: return PlanarReason::InvalidLayout;
    case GraphicsImageFailure::StorageRefused: return PlanarReason::RangeStorageRefused;
    case GraphicsImageFailure::None:
    case GraphicsImageFailure::MissingBytes:
    case GraphicsImageFailure::ExcessBytes: return std::nullopt;
  }
  return std::nullopt;
}

/** Records an image anomaly: a part anomaly for a multipart part, otherwise an image anomaly. */
void noteImage(const Report& report, const std::optional<std::size_t> part,
               const std::optional<GraphicsImageFailure> failure,
               const OneGenImageRejection::Conversion conversion, const std::uint64_t reportedStride,
               const std::uint64_t effectiveStride, const std::uint64_t minimum,
               const std::uint64_t readable, const std::uint64_t required) noexcept
{
  if (!report.enabled()) return;
  if (part) {
    if (!failure) return;
    if (const auto reason = planarReason(*failure))
      notePart(report, *reason, part, reportedStride, effectiveStride, minimum, readable, required);
    return;
  }
  report.image(OneGenImageRejection{failure, conversion, effectiveStride, minimum, required});
}

/** Bytes a layout needs at @p stride for @p rows rows, or zero when the product does not fit. */
[[nodiscard]] std::size_t checkedExtent(const std::size_t stride, const std::size_t rows) noexcept
{
  if (!stride || !rows || rows > kSizeMax / stride) return 0U;
  return stride * rows;
}

/**
 * Full GVSP_PIXEL_TYPE values of the legacy GigE Vision formats shared with PFNC.
 * The low 16-bit GVSP IDs 1..0x33 alone are not enough to identify a format, so the
 * full value is matched without truncating a wider reported code. The legacy packed
 * values that only the GigE Vision registry defines are resolved before this fallback.
 */
[[nodiscard]] constexpr bool isSharedLegacyGigEVisionFormat(const std::uint64_t code) noexcept
{
  switch (code) {
    // Mono: GVSP IDs 0x01, 0x02, 0x03, 0x05, 0x07, 0x25.
    case 0x01080001ULL: // Mono8
    case 0x01080002ULL: // Mono8s
    case 0x01100003ULL: // Mono10
    case 0x01100005ULL: // Mono12
    case 0x01100007ULL: // Mono16
    case 0x01100025ULL: // Mono14
    // Bayer 8-bit: GVSP IDs 0x08..0x0B.
    case 0x01080008ULL: // BayerGR8
    case 0x01080009ULL: // BayerRG8
    case 0x0108000AULL: // BayerGB8
    case 0x0108000BULL: // BayerBG8
    // Bayer 10-bit and 12-bit: GVSP IDs 0x0C..0x13.
    case 0x0110000CULL: // BayerGR10
    case 0x0110000DULL: // BayerRG10
    case 0x0110000EULL: // BayerGB10
    case 0x0110000FULL: // BayerBG10
    case 0x01100010ULL: // BayerGR12
    case 0x01100011ULL: // BayerRG12
    case 0x01100012ULL: // BayerGB12
    case 0x01100013ULL: // BayerBG12
    // Bayer 16-bit: GVSP IDs 0x2E..0x31.
    case 0x0110002EULL: // BayerGR16
    case 0x0110002FULL: // BayerRG16
    case 0x01100030ULL: // BayerGB16
    case 0x01100031ULL: // BayerBG16
    // RGB and RGBA: GVSP IDs 0x14..0x1B, 0x1D, 0x33.
    case 0x02180014ULL: // RGB8
    case 0x02180015ULL: // BGR8
    case 0x02200016ULL: // RGBa8
    case 0x02200017ULL: // BGRa8
    case 0x02300018ULL: // RGB10
    case 0x02300019ULL: // BGR10
    case 0x0230001AULL: // RGB12
    case 0x0230001BULL: // BGR12
    case 0x0220001DULL: // RGB10p32
    case 0x02300033ULL: // RGB16
    // YUV: GVSP IDs 0x1E..0x20, 0x32.
    case 0x020C001EULL: // YUV411_8_UYYVYY
    case 0x0210001FULL: // YUV422_8_UYVY
    case 0x02100032ULL: // YUV422_8
    case 0x02180020ULL: // YUV8_UYV
    // Planar RGB: GVSP IDs 0x21..0x24.
    case 0x02180021ULL: // RGB8_Planar
    case 0x02300022ULL: // RGB10_Planar
    case 0x02300023ULL: // RGB12_Planar
    case 0x02300024ULL: // RGB16_Planar
      return true;
    default:
      return false;
  }
}

/** Resolve declared standard domains, never a numeric resemblance or absent report. */
[[nodiscard]] const GraphicsRegisteredFormat* reportedStandard(const onegen::Frame::ReportedLayout& facts)
{
  if (!facts.format) return nullptr;
  if (facts.format_namespace == 4U)
    return GraphicsFormatRegistry::find(GraphicsFormatAuthority::Pfnc, *facts.format);
  if (facts.format_namespace != 1U) return nullptr;
  // Exact GigE Vision entries keep priority; only documented shared legacy GVSP
  // full values may fall back to the PFNC registry.
  if (const auto* exact = GraphicsFormatRegistry::find(GraphicsFormatAuthority::GigEVision, *facts.format))
    return exact;
  if (!isSharedLegacyGigEVisionFormat(*facts.format)) return nullptr;
  return GraphicsFormatRegistry::find(GraphicsFormatAuthority::Pfnc, *facts.format);
}

/** Preserve the transport facts and actual readable source extent; unknown rows remain unknown. */
[[nodiscard]] GraphicsSampleComponentLayout canonicalSourceLayout(
    const PartView& part, const std::optional<std::uint64_t> pixelEndianness,
    const std::optional<std::uint64_t> payloadType = std::nullopt)
{
  const auto& facts = part.reported_layout;
  GraphicsSampleComponentLayout layout;
  if (facts.format)
    layout.format = GraphicsFormatIdentity{GraphicsFormatAuthority::GenTL, *facts.format,
                                            facts.format_namespace, {}};
  layout.source.sourceId = facts.source_id;
  layout.source.regionId = facts.region_id;
  layout.source.purposeId = facts.purpose_id;
  GraphicsSamplePartLayout samplePart;
  samplePart.byteOrder = pixelEndianness == 1U ? GraphicsSampleByteOrder::LittleEndian
      : pixelEndianness == 2U ? GraphicsSampleByteOrder::BigEndian : GraphicsSampleByteOrder::Unspecified;
  samplePart.source.partType = facts.part_type;
  samplePart.source.reportedWidth = facts.width;
  samplePart.source.reportedHeight = facts.height;
  samplePart.source.reportedDeliveredHeight = facts.delivered_height;
  samplePart.source.reportedXOffset = facts.x_offset;
  samplePart.source.reportedYOffset = facts.y_offset;
  samplePart.source.reportedXPadding = facts.x_padding;
  samplePart.source.reportedYPadding = facts.y_padding;
  if (payloadType == kPayloadJpeg || facts.part_type == kPartJpeg || part.data_type == kPartJpeg) {
    // GenTL compressed JPEG payload/part codes are standard transport identities,
    // not PFNC pixel formats. Preserve a separate actually reported logical format.
    samplePart.encoding = payloadType == kPayloadJpeg
        ? GraphicsFormatIdentity{GraphicsFormatAuthority::GenTLPayloadType, kPayloadJpeg, std::nullopt, {}}
        : GraphicsFormatIdentity{GraphicsFormatAuthority::GenTLPartDataType, kPartJpeg, std::nullopt, {}};
    samplePart.kind = GraphicsSampleStorageKind::Encoded;
    // Feature-derived or otherwise fitted Width/Height are not a report about
    // this compressed image. Use only actual per-buffer/part reported geometry.
    if (facts.width && *facts.width && facts.height && *facts.height) {
      layout.extent = GraphicsSampleExtent{*facts.width, *facts.height};
      samplePart.extent = layout.extent;
    }
    samplePart.byteOrder = GraphicsSampleByteOrder::NotApplicable;
    samplePart.bitOrder = GraphicsSampleBitOrder::NotApplicable;
    layout.parts.push_back(std::move(samplePart));
    return layout;
  }
  if (part.width && part.height) {
    layout.extent = GraphicsSampleExtent{part.width, part.height};
    samplePart.extent = layout.extent;
    samplePart.kind = GraphicsSampleStorageKind::Raster;
  }
  const auto* standard = reportedStandard(facts);
  bool candidateEngineRaster = false;
  if (layout.extent && part.width <= kIntMax && part.height <= kIntMax
      && standard && facts.format && *facts.format == part.data_format
      && facts.width == part.width && facts.height && facts.x_padding && part.stride && part.stride <= kIntMax
      && (!facts.delivered_height || facts.delivered_height == part.height)
      && (*facts.height == part.height || facts.delivered_height == part.height)) {
    const auto coordinate = onegen::coordinate_format(part.data_format);
    const auto format = pixelFormat(part.data_format);
    const auto packing = packingOf(part.data_format);
    // The GEV pair sequence is defined by its standard format, not an independent scalar byte order.
    if (standard->authority == GraphicsFormatAuthority::GigEVision && packing == GraphicsImagePacking::PackedPairs) {
      samplePart.byteOrder = GraphicsSampleByteOrder::NotApplicable;
      samplePart.bitOrder = GraphicsSampleBitOrder::NotApplicable;
    }
    const auto row = coordinate.components ? onegen::coordinate_row_bytes(coordinate,part.width)
        : GraphicsImageValidation::minimumRowBytes(format, packing, static_cast<int>(part.width));
    if (row && row <= part.stride && *facts.x_padding == part.stride - row) {
      const auto boundary = coordinate.components ? RowStart::Byte
          : rowStart(format, packing, part.width, part.height, part.stride, part.payload.size());
      if (boundary == RowStart::NextBit)
        samplePart.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::ImageContinuous, std::nullopt};
      else if (boundary == RowStart::Byte && checkedExtent(part.stride, part.height) == part.payload.size())
        samplePart.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded,
                                                 static_cast<std::uint64_t>(part.stride) * 8U};
    } else if (!coordinate.components && format == GraphicsImagePixelFormat::Unknown
               && standard->authority == GraphicsFormatAuthority::Pfnc
               && standard->kind == GraphicsRegisteredFormatKind::Image) {
      // A newer GE interpretation need not exist in the legacy conversion table.
      // PFNC's effective size includes storage padding. Only complete rows
      // ending at a byte, whose reported X padding agrees with the pitch,
      // can make this candidate; GE still decides exact format/packing/order.
      const auto rowBits = std::uint64_t{part.width} * ((standard->code >> 16U) & 0xffU);
      const auto rowBytes = rowBits / 8U;
      if (rowBits != 0U && rowBits % 8U == 0U && rowBytes <= part.stride
          && *facts.x_padding == part.stride - rowBytes
          && checkedExtent(part.stride, part.height) == part.payload.size()) {
        samplePart.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded,
                                                 static_cast<std::uint64_t>(part.stride) * 8U};
        candidateEngineRaster = true;
      }
    }
  }
  layout.parts.push_back(std::move(samplePart));
  if (candidateEngineRaster && !graphicsSourceCanAliasImage(layout, 0U, part.payload.size()))
    layout.parts.front().raster.reset();
  return layout;
}

[[nodiscard]] PartView singlePartView(const onegen::Frame& source,
                                      const std::span<const std::uint8_t> payload)
{
  return {payload, source.width, source.height, source.stride, 0U, source.pixel_format,
          source.format_namespace, 0U, 0U, 0U, source.reported_layout};
}

double readCoordinateUnchecked(const std::uint8_t* bytes, const onegen::CoordinateFormat& layout,
                               const std::uint64_t endianness)
{
  const auto sample_bytes = layout.sample_bits / 8U;
  if (layout.floating)
    return layout.sample_bits == 64 ? readSample<double>(bytes, endianness)
                                    : readSample<float>(bytes, endianness);
  if (sample_bytes == 1) return *bytes;
  return readSample<std::uint16_t>(bytes, endianness);
}

/**
 * Reads one sample of a part. Returns false, leaving @p value zero, when the sample is not backed by
 * bytes the part actually holds: beyond the payload, or beyond the row bytes the stride delivers.
 */
bool readCoordinate(const PartView& part, const onegen::CoordinateFormat& layout,
                    const std::size_t stride, const std::size_t row_bytes, const std::size_t plane_bytes,
                    const std::uint32_t x, const std::uint32_t y, const unsigned component,
                    const std::uint64_t endianness, double& value)
{
  value = 0.0;
  const auto readable_row = (std::min)(stride, row_bytes);
  const auto plane_offset = layout.planar ? static_cast<std::size_t>(component) * plane_bytes : 0U;
  if (plane_offset >= part.payload.size()) return false;
  const auto plane_limit = (std::min)(layout.planar ? plane_bytes : part.payload.size(),
                                      part.payload.size() - plane_offset);
  const auto row_start = static_cast<std::size_t>(y) * stride;
  if (layout.packed) {
    const auto comps = layout.planar ? 1U : layout.components;
    const auto in_row_bit = (static_cast<std::uint64_t>(x) * comps + (layout.planar ? 0U : component))
        * layout.sample_bits;
    if (in_row_bit + layout.sample_bits > static_cast<std::uint64_t>(readable_row) * 8U) return false;
    const auto bit = static_cast<std::uint64_t>(row_start) * 8U + in_row_bit;
    if (bit + layout.sample_bits > static_cast<std::uint64_t>(plane_limit) * 8U) return false;
    value = static_cast<double>(onegen::packed_bits(part.payload.data() + plane_offset, plane_limit,
                                                    bit, layout.sample_bits));
    return true;
  }
  const auto sample_bytes = layout.sample_bits / 8U;
  const auto in_row = (layout.planar ? static_cast<std::size_t>(x)
                                     : static_cast<std::size_t>(x) * layout.components + component)
      * sample_bytes;
  if (in_row + sample_bytes > readable_row) return false;
  const auto address = row_start + in_row;
  if (address + sample_bytes > plane_limit) return false;
  value = readCoordinateUnchecked(part.payload.data() + plane_offset + address, layout, endianness);
  return true;
}

enum class AuxiliaryFormat { Unsupported, Float, MaskBit, PackedBit, Byte, Word };

struct AuxiliaryPart
{
  const PartView* part = nullptr;
  bool confidence = false;
  std::size_t index = 0;
};

struct AuxiliaryPlan
{
  std::vector<AuxiliaryPart> parts;
  std::vector<std::size_t> used_indices;
  bool intensity = false;
  bool confidence = false;
  bool intensity_raw = false;
  bool confidence_raw = false;
  bool intensity_mask = false;
  bool confidence_mask = false;
  std::uint8_t intensity_bits = 0;
  std::uint8_t confidence_bits = 0;
};

[[nodiscard]] AuxiliaryFormat auxiliaryFormat(const PartView& part,
                                              bool& confidence, std::uint8_t& bits)
{
  confidence = part.data_type == kPartConfidence
      || part.data_format == kConfidence1 || part.data_format == kConfidence1p
      || part.data_format == kConfidence8 || part.data_format == kConfidence16
      || part.data_format == kConfidence32f;
  const auto format = pixelFormat(part.data_format);
  if (!confidence && format != GraphicsImagePixelFormat::Mono8
      && format != GraphicsImagePixelFormat::Mono16) return AuxiliaryFormat::Unsupported;
  bits = static_cast<std::uint8_t>((part.data_format >> 16U) & 0xffU);
  if (part.data_format == kConfidence32f) return AuxiliaryFormat::Float;
  if (part.data_format == kConfidence1) return AuxiliaryFormat::MaskBit;
  if (part.data_format == kConfidence1p) return AuxiliaryFormat::PackedBit;
  if (bits == 8) return AuxiliaryFormat::Byte;
  if (bits == 16) return AuxiliaryFormat::Word;
  return AuxiliaryFormat::Unsupported;
}

/** Plans the auxiliary parts that match a range's source, region and extent; unmatched parts stay unused. */
[[nodiscard]] AuxiliaryPlan planAuxiliary(const PartViews& parts,
                                          const PartView& selected,
                                          const std::uint32_t width,
                                          const std::uint32_t height)
{
  AuxiliaryPlan plan;
  for (std::size_t index = 0; index < parts.size(); ++index) {
    const auto& part = parts[index];
    if (part.data_type != kPartConfidence && part.data_type != kPart2dImage) continue;
    if (part.source_id != selected.source_id || part.region_id != selected.region_id
        || part.width != width || part.height != height || part.payload.empty()) continue;
    bool confidence = false;
    std::uint8_t bits = 0;
    const auto format = auxiliaryFormat(part, confidence, bits);
    if (format == AuxiliaryFormat::Unsupported) continue;
    plan.parts.push_back({&part, confidence, index});
    plan.used_indices.push_back(index);
    if (confidence) {
      plan.confidence = true;
      plan.confidence_bits = (part.data_format == kConfidence1
          || part.data_format == kConfidence1p) ? 1 : bits;
      plan.confidence_raw = format == AuxiliaryFormat::Word;
      plan.confidence_mask = format == AuxiliaryFormat::Float;
    } else {
      plan.intensity = true;
      plan.intensity_bits = bits;
      plan.intensity_raw = format == AuxiliaryFormat::Word;
      plan.intensity_mask = false;
    }
  }
  return plan;
}

/** Layout of a scalar plane: bytes per sample, row bytes, and the stride used for reading it. */
struct ScalarLayout
{
  std::size_t rowBytes = 0;
  std::size_t stride = 0;
};

[[nodiscard]] bool scalarLayout(const PartView& part, const std::size_t sampleBytes,
                                ScalarLayout& out) noexcept
{
  if (!part.width || !part.height || part.width > kSizeMax / sampleBytes) return false;
  out.rowBytes = static_cast<std::size_t>(part.width) * sampleBytes;
  out.stride = part.stride ? part.stride : out.rowBytes;
  return true;
}

/**
 * Copies a scalar plane into @p values (and @p raw). Samples the part does not hold stay zero.
 * Returns false when the stride is below the row size or the payload is shorter than its layout.
 */
template <typename T>
bool copyScalarPart(const PartView& part, float* values,
                    std::uint16_t* raw, std::uint64_t endianness)
{
  const auto count = static_cast<std::size_t>(part.width) * part.height;
  for (std::size_t index = 0; index < count; ++index) {
    values[index] = 0.F;
    if (raw) raw[index] = 0;
  }
  ScalarLayout layout;
  if (!scalarLayout(part, sizeof(T), layout)) return false;
  bool complete = layout.stride >= layout.rowBytes
      && checkedExtent(layout.stride, part.height) != 0U
      && part.payload.size() >= layout.stride * part.height;
  const auto readable = (std::min)(layout.stride, layout.rowBytes);
  for (std::uint32_t y = 0; y < part.height; ++y) {
    if (layout.stride && y > kSizeMax / layout.stride) break;
    const auto row_start = static_cast<std::size_t>(y) * layout.stride;
    if (row_start >= part.payload.size()) break;
    const auto row_limit = (std::min)(readable, part.payload.size() - row_start);
    const auto* row = part.payload.data() + row_start;
    for (std::uint32_t x = 0; x < part.width; ++x) {
      if (static_cast<std::size_t>(x + 1U) * sizeof(T) > row_limit) break;
      const auto sample = readSample<T>(row + static_cast<std::size_t>(x) * sizeof(T), endianness);
      const auto index = static_cast<std::size_t>(y) * part.width + x;
      values[index] = static_cast<float>(sample);
      if (raw) raw[index] = static_cast<std::uint16_t>(sample);
    }
  }
  return complete;
}

/** Writable auxiliary channels of one range resource, as returned by the builder. */
struct RangeChannels {
  float* intensity = nullptr;
  std::uint16_t* intensityRaw = nullptr;
  std::uint8_t* intensityMask = nullptr;
  float* confidence = nullptr;
  std::uint16_t* confidenceRaw = nullptr;
  std::uint8_t* confidenceMask = nullptr;
};

/** Copies one auxiliary part; a part the buffer does not fully hold keeps zeros and is counted. */
void writeAuxiliary(const AuxiliaryPart& source, const RangeChannels& channels,
                    const std::uint64_t endianness, const Report& report)
{
  const auto& part = *source.part;
  bool confidence = false;
  std::uint8_t bits = 0;
  const auto format = auxiliaryFormat(part, confidence, bits);
  float* const values = confidence ? channels.confidence : channels.intensity;
  std::uint16_t* const raw = confidence
      ? channels.confidenceRaw : channels.intensityRaw;
  std::uint8_t* const mask = confidence ? channels.confidenceMask : channels.intensityMask;
  if (values == nullptr || format == AuxiliaryFormat::Unsupported) return;
  const auto count = static_cast<std::size_t>(part.width) * part.height;
  bool complete = true;

  if (format == AuxiliaryFormat::Float) {
    complete = copyScalarPart<float>(part, values, nullptr, endianness);
    if (mask != nullptr)
      for (std::size_t index = 0; index < count; ++index)
        mask[index] = std::isfinite(values[index]) ? 1U : 0U;
  } else if (format == AuxiliaryFormat::MaskBit) {
    complete = copyScalarPart<std::uint8_t>(part, values, nullptr, 0);
    for (std::size_t index = 0; index < count; ++index)
      values[index] = (static_cast<std::uint8_t>(values[index]) & 1U) ? 1.F : 0.F;
  } else if (format == AuxiliaryFormat::PackedBit) {
    const auto row_bytes = onegen::coordinate_row_bytes({1, 1, false, false, true}, part.width);
    const auto stride = part.stride ? part.stride : row_bytes;
    complete = row_bytes && stride >= row_bytes && checkedExtent(stride, part.height) != 0U
        && part.payload.size() >= stride * part.height;
    for (std::uint32_t y = 0; y < part.height; ++y) {
      const auto row_start = stride && y <= kSizeMax / stride ? static_cast<std::size_t>(y) * stride : kSizeMax;
      const auto available = row_start < part.payload.size()
          ? (std::min)((std::min)(stride, row_bytes), part.payload.size() - row_start) : 0U;
      for (std::uint32_t x = 0; x < part.width; ++x)
        values[static_cast<std::size_t>(y) * part.width + x] = available
            ? (onegen::packed_bits(part.payload.data() + row_start, available,
                                   static_cast<std::uint64_t>(x), 1) ? 1.F : 0.F)
            : 0.F;
    }
  } else if (format == AuxiliaryFormat::Byte) {
    complete = copyScalarPart<std::uint8_t>(part, values, nullptr, 0);
  } else {
    complete = copyScalarPart<std::uint16_t>(part, values, raw, endianness);
  }
  if (!complete)
    notePart(report, PlanarReason::AuxiliaryLayoutRejected, source.index, part.stride, part.stride, 0,
             part.payload.size());
}

struct PlannedRangeSpec
{
  PartView part;
  /** Holds the bytes of `part` when they were joined from several parts; otherwise they lie in the source. */
  std::shared_ptr<const std::vector<std::uint8_t>> joinedBytes;
  onegen::CoordinateFormat layout;
  onegen::Frame::Scan3dGeometry geometry;
  bool native = false;
  bool disparity = false;
  bool polar = false;
  bool project = false;
  AuxiliaryPlan auxiliary;
  GraphicsRangeChannel channels = GraphicsRangeChannel::None;
  GraphicsLengthUnit lengthUnit = GraphicsLengthUnit::Millimeter;
  double xScale = 1.0;
  double yScale = 1.0;
  double zScale = 1.0;
  double xOffset = 0.0;
  double yOffset = 0.0;
  double zOffset = 0.0;
  /** X/Y scales and offsets count only in UniformPhysical mode. */
  RangeFrameXYCoordinateMode xyCoordinateMode = RangeFrameXYCoordinateMode::PixelGrid;
  double unitScale = 1.0;
  std::uint64_t pixelEndianness = 0;
  std::string frameId;
  std::size_t rowBytes = 0;
  std::string system;
};

/** A RangeFrame counts its samples in an int. The caller has checked that no dimension is zero. */
[[nodiscard]] bool isRangeExtent(const PartView& part) noexcept
{
  return part.height <= kIntMax / part.width;
}

/** Outcome of planning a part as a range. */
enum class RangePlan {
  NotRange,    ///< The part is not a coordinate part.
  Planned,     ///< The range is planned; missing samples are zero-filled and marked invalid.
  Unplannable, ///< No range can be built from the part; its bytes are published as an image.
  TooLarge     ///< The range extent cannot be represented; the part is omitted and counted.
};

/**
 * Plans a coordinate part. A calibration, geometry or unit the range model cannot use never rejects
 * the data: scalar coordinates fall back to an uncalibrated pixel grid, an unknown unit keeps the
 * values as millimeters, and a multi-axis part without usable calibration is published as raw bytes.
 */
[[nodiscard]] RangePlan prepareRangeSpec(const PartView& part,
                                         const onegen::Frame& source,
                                         const AuxiliaryPlan& auxiliary,
                                         PlannedRangeSpec& out,
                                         const Report& report,
                                         const std::optional<std::size_t> partIndex)
{
  const auto note = [&](PlanarReason reason, std::uint64_t reported = 0, std::uint64_t effective = 0,
                        std::uint64_t minimum = 0, std::uint64_t required = 0) {
    notePart(report, reason, partIndex, reported, effective, minimum, part.payload.size(), required);
  };
  const auto layout = onegen::coordinate_format(part.data_format);
  // Coord3D is a range whether the producer labels the part 3D, 2D, or unknown.
  const bool rangePartType = is3dPart(part.data_type)
      || part.data_type == kPart2dImage || part.data_type == 0;
  if (!layout.components || !rangePartType) return RangePlan::NotRange;
  if (!part.width || !part.height || part.width > kIntMax || part.height > kIntMax
      || part.width > kSizeMax / part.height) {
    note(PlanarReason::RangeInvalidDimensions);
    return RangePlan::Unplannable;
  }
  std::uint64_t endianness = source.pixel_endianness;
  if (endianness > 2) {
    note(PlanarReason::InvalidLayout);
    endianness = 0;
  }
  // Scalar C without calibration is still an organized height map. A multi-axis part without
  // calibration cannot be placed in space, so its bytes are published as raw data instead.
  onegen::Frame::Scan3dGeometry pixelGridPreview;
  const bool pixelGridPreviewActive = !source.scan3d_geometry && layout.components == 1;
  if (pixelGridPreviewActive) pixelGridPreview.output_mode = "UncalibratedC";
  if (!source.scan3d_geometry && !pixelGridPreviewActive) {
    note(PlanarReason::MissingCalibration);
    return RangePlan::Unplannable;
  }
  const auto& geometry = pixelGridPreviewActive ? pixelGridPreview : *source.scan3d_geometry;
  auto mode = geometry.output_mode;
  auto system = geometry.coordinate_system;
  bool native = mode == "UncalibratedC";
  if (layout.components == 1) {
    if (!mode.empty() && mode != "CalibratedC" && mode != "RectifiedC"
        && mode != "DisparityC" && !native) {
      note(PlanarReason::UnsupportedGeometry);
      mode = "CalibratedC";
    }
  } else if (layout.components == 2) {
    if (mode != "CalibratedAC" && mode != "RectifiedAC") note(PlanarReason::UnsupportedGeometry);
  } else if (!mode.empty() && mode != "CalibratedABC_Grid" && mode != "CalibratedABC_PointCloud") {
    note(PlanarReason::UnsupportedGeometry);
  }
  if (!native && !system.empty() && system != "Cartesian" && system != "Spherical"
      && system != "Cylindrical") {
    note(PlanarReason::UnsupportedGeometry);
    system = "Cartesian";
  }
  if ((system == "Spherical" || system == "Cylindrical") && layout.components == 1
      && mode != "RectifiedC") {
    note(PlanarReason::UnsupportedGeometry);
    system = "Cartesian";
  }
  if (mode == "DisparityC" && (!std::isfinite(geometry.focal_length)
      || !std::isfinite(geometry.baseline) || geometry.focal_length == 0 || geometry.baseline == 0)) {
    note(PlanarReason::InvalidCalibration);
    mode = "CalibratedC";
  }
  const bool full_axes = layout.components > 1 || mode == "RectifiedC";
  bool calibrationUsable = true;
  for (std::size_t axis = full_axes ? 0 : 2; axis < 3; ++axis)
    if (!native && (!geometry.calibrated_axes[axis] || !std::isfinite(geometry.scale[axis])
        || !std::isfinite(geometry.offset[axis])))
      calibrationUsable = false;
  if (!calibrationUsable) {
    note(PlanarReason::InvalidCalibration);
    if (layout.components != 1) return RangePlan::Unplannable;
    native = true;
    mode = "UncalibratedC";
    system.clear();
  }

  GraphicsLengthUnit lengthUnit = GraphicsLengthUnit::Millimeter;
  const auto unit = lower(geometry.distance_unit);
  double unitScale = 1.0;
  if (!native) {
    if (unit == "millimeter" || unit == "mm") lengthUnit = GraphicsLengthUnit::Millimeter;
    else if (unit == "micrometer" || unit == "um") lengthUnit = GraphicsLengthUnit::Micrometer;
    else if (unit == "nanometer" || unit == "nm") lengthUnit = GraphicsLengthUnit::Nanometer;
    else if (unit == "meter" || unit == "m") { lengthUnit = GraphicsLengthUnit::Millimeter; unitScale = 1000.0; }
    else if (unit == "inch" || unit == "in") { lengthUnit = GraphicsLengthUnit::Millimeter; unitScale = 25.4; }
    else note(PlanarReason::UnsupportedUnit); // The values stay as delivered, labeled millimeters.
  }

  const bool disparity = mode == "DisparityC";
  const bool polar = system == "Spherical" || system == "Cylindrical";
  const bool project = disparity && std::isfinite(geometry.principal_u)
      && std::isfinite(geometry.principal_v);
  const bool explicitXY = layout.components > 1 || (disparity && project) || polar;
  const bool hasRangeRaw = layout.components == 1 && !layout.floating
      && layout.sample_bits <= 16 && !disparity && !polar;

  const auto row_bytes = onegen::coordinate_row_bytes(layout, part.width);
  if (!row_bytes) {
    note(PlanarReason::InvalidLayout);
    return RangePlan::Unplannable;
  }
  const auto stride = part.stride ? part.stride : row_bytes;
  const auto planes = layout.planar ? layout.components : 1U;
  if (part.stride && part.stride < row_bytes)
    note(PlanarReason::StrideBelowMinimum, part.stride, stride, row_bytes);
  const auto plane_bytes = checkedExtent(stride, part.height);
  if (!plane_bytes || plane_bytes > kSizeMax / planes) {
    note(PlanarReason::RangeSizeLimitExceeded, part.stride, stride, row_bytes);
    return RangePlan::TooLarge;
  }
  const auto required = plane_bytes * planes;
  if (part.payload.size() < required)
    note(PlanarReason::TruncatedPlane, part.stride, stride, row_bytes, required);

  if (!isRangeExtent(part)) {
    note(PlanarReason::RangeSizeLimitExceeded);
    return RangePlan::TooLarge;
  }
  GraphicsRangeChannel channels = GraphicsRangeChannel::ValidMask;
  const auto add = [&channels](bool present, GraphicsRangeChannel channel) { if (present) channels |= channel; };
  add(explicitXY, GraphicsRangeChannel::XY);
  add(hasRangeRaw, GraphicsRangeChannel::RangeRaw);
  add(auxiliary.intensity, GraphicsRangeChannel::Intensity);
  add(auxiliary.intensity_raw, GraphicsRangeChannel::IntensityRaw);
  add(auxiliary.intensity_mask, GraphicsRangeChannel::IntensityValidMask);
  add(auxiliary.confidence, GraphicsRangeChannel::Confidence);
  add(auxiliary.confidence_raw, GraphicsRangeChannel::ConfidenceRaw);
  add(auxiliary.confidence_mask, GraphicsRangeChannel::ConfidenceValidMask);

  out = PlannedRangeSpec{};
  out.part = part;
  out.part.stride = stride;
  out.layout = layout;
  out.geometry = geometry;
  out.native = native;
  out.disparity = disparity;
  out.polar = polar;
  out.project = project;
  out.system = system;
  out.auxiliary = auxiliary;
  out.channels = channels;
  out.lengthUnit = lengthUnit;
  out.unitScale = unitScale;
  out.pixelEndianness = endianness;
  if (source.frame_id_present) out.frameId = std::to_string(source.frame_id);
  out.rowBytes = row_bytes;
  if (layout.components == 1) {
    out.zScale = native ? 1.0 : geometry.scale[2];
    out.zOffset = native ? 0.0 : geometry.offset[2];
  }
  // SFNC CalibratedC guarantees calibrated C only, even if A/B nodes exist. Pixel coordinates
  // are not physical XY, so the mode stays PixelGrid; display fitting belongs to the consumer.
  if (explicitXY) {
    out.xyCoordinateMode = RangeFrameXYCoordinateMode::ExplicitXY;
  } else if (mode == "RectifiedC") {
    out.xyCoordinateMode = RangeFrameXYCoordinateMode::UniformPhysical;
    out.xScale = geometry.scale[0]; out.xOffset = geometry.offset[0];
    out.yScale = geometry.scale[1]; out.yOffset = geometry.offset[1];
  }
  return RangePlan::Planned;
}

/** Outcome of writing a planned range. */
enum class RangeWrite {
  Written,
  NoMemory, ///< The frame got no memory; publish() returns the reason.
  Invalid   ///< The converted values do not describe a valid range.
};

[[nodiscard]] RangeWrite writeRangeSpec(const PlannedRangeSpec& spec, GraphicsFrameBuilder::Range& range,
                          const Report& report, const bool sourceZAlias = false)
{
  float* const zProbe = range.z();
  if (!sourceZAlias && !zProbe) return RangeWrite::NoMemory;

  const auto& part = spec.part;
  const auto& layout = spec.layout;
  const auto& geometry = spec.geometry;
  const auto stride = part.stride;
  const auto plane_bytes = stride * part.height;
  const auto count = static_cast<std::size_t>(part.width) * part.height;

  float* const zValues = zProbe;
  float* const xValues = range.x();
  float* const yValues = range.y();
  std::uint8_t* const validMask = range.validMask();
  if (!validMask) return RangeWrite::NoMemory;
  std::uint16_t* const rangeRaw = range.rangeRaw();

  double zScale = spec.zScale;
  double zOffset = spec.zOffset;
  const auto& system = spec.system;

  for (std::uint32_t y = 0; y < part.height; ++y) {
    for (std::uint32_t x = 0; x < part.width; ++x) {
      const auto index = static_cast<std::size_t>(y) * part.width + x;
      bool valid = true;
      for (unsigned component = 0; component < layout.components; ++component) {
        const auto axis = layout.components == 3 ? component
            : (component == layout.components - 1 ? 2U : 0U);
        double sample = 0.0;
        // A sample the buffer does not hold is zero and invalid; it never reads past the payload.
        const bool backed = readCoordinate(part, layout, stride, spec.rowBytes, plane_bytes, x, y,
                                           component, spec.pixelEndianness, sample);
        const double world = spec.native ? sample : sample * geometry.scale[axis] + geometry.offset[axis];
        const auto stored = static_cast<float>(layout.components == 1 ? sample : world);
        valid = valid && backed && std::isfinite(sample) && std::isfinite(world)
            && std::isfinite(static_cast<float>(world)) && std::isfinite(stored)
            && !(geometry.invalid_enabled[axis] && sample == geometry.invalid_value[axis]);
        if (axis == 0) { if (xValues) xValues[index] = backed ? stored : 0.F; }
        else if (axis == 1) { if (yValues) yValues[index] = backed ? stored : 0.F; }
        else {
          if (zValues) zValues[index] = backed ? stored : 0.F;
          if (rangeRaw) rangeRaw[index] = backed ? static_cast<std::uint16_t>(sample) : 0U;
        }
      }
      if (layout.components == 2) {
        if (yValues) yValues[index] = static_cast<float>(y * geometry.scale[1] + geometry.offset[1]);
        valid = valid && (!yValues || std::isfinite(yValues[index]));
      }
      validMask[index] = valid ? 1U : 0U;
    }
  }
  const auto finite_store = [](double value, float& stored) {
    if (!std::isfinite(value) || !std::isfinite(static_cast<float>(value))) return false;
    stored = static_cast<float>(value);
    return true;
  };
  if (spec.disparity) {
    const auto scale = zScale;
    const auto offset = zOffset;
    zScale = 1;
    zOffset = 0;
    for (std::uint32_t y = 0; y < part.height; ++y) {
      for (std::uint32_t x = 0; x < part.width; ++x) {
        const auto index = static_cast<std::size_t>(y) * part.width + x;
        if (!validMask[index]) continue;
        const double disparityValue = offset + static_cast<double>(zValues[index]) * scale;
        if (disparityValue == 0 || !std::isfinite(disparityValue)) { validMask[index] = 0; continue; }
        const double z = geometry.baseline * geometry.focal_length / disparityValue;
        if (!finite_store(z, zValues[index])) { validMask[index] = 0; continue; }
        if (spec.project) {
          if (!xValues || !yValues
              || !finite_store((static_cast<double>(x) - geometry.principal_u) * z / geometry.focal_length,
                               xValues[index])
              || !finite_store((static_cast<double>(y) - geometry.principal_v) * z / geometry.focal_length,
                               yValues[index]))
            validMask[index] = 0;
        }
      }
    }
  } else if (spec.polar) {
    zScale = 1;
    zOffset = 0;
    for (std::uint32_t y = 0; y < part.height; ++y) {
      for (std::uint32_t x = 0; x < part.width; ++x) {
        const auto index = static_cast<std::size_t>(y) * part.width + x;
        if (!validMask[index]) continue;
        double theta = 0, second = 0, rho = 0;
        if (layout.components >= 2) {
          theta = xValues[index]; second = yValues[index]; rho = zValues[index];
        } else {
          theta = x * geometry.scale[0] + geometry.offset[0];
          second = y * geometry.scale[1] + geometry.offset[1];
          rho = geometry.offset[2] + static_cast<double>(zValues[index]) * geometry.scale[2];
        }
        double wx = 0, wy = 0, wz = 0;
        if (system == "Spherical") {
          wx = rho * std::sin(second) * std::cos(theta);
          wy = rho * std::sin(second) * std::sin(theta);
          wz = rho * std::cos(second);
        } else {
          wx = rho * std::cos(theta);
          wy = second;
          wz = rho * std::sin(theta);
        }
        float stored_x = 0, stored_y = 0, stored_z = 0;
        if (!finite_store(wx, stored_x) || !finite_store(wy, stored_y) || !finite_store(wz, stored_z))
          validMask[index] = 0;
        else {
          xValues[index] = stored_x;
          yValues[index] = stored_y;
          zValues[index] = stored_z;
        }
      }
    }
  }
  if (spec.unitScale != 1.0) {
    zScale *= spec.unitScale;
    zOffset *= spec.unitScale;
    if (spec.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY) {
      if (xValues)
        for (std::size_t index = 0; index < count; ++index)
          xValues[index] = static_cast<float>(xValues[index] * spec.unitScale);
      if (yValues)
        for (std::size_t index = 0; index < count; ++index)
          yValues[index] = static_cast<float>(yValues[index] * spec.unitScale);
      for (std::size_t index = 0; index < count; ++index) {
        if (!validMask[index]) continue;
        if ((xValues && !std::isfinite(xValues[index]))
            || (yValues && !std::isfinite(yValues[index])))
          validMask[index] = 0;
      }
    }
  }
  // An auxiliary channel never removes the range: what its part lacks stays zero and is counted.
  const RangeChannels channels{range.intensity(), range.intensityRaw(), range.intensityValidMask(),
                               range.confidence(), range.confidenceRaw(), range.confidenceValidMask()};
  for (const auto& auxiliaryPart : spec.auxiliary.parts)
    writeAuxiliary(auxiliaryPart, channels, spec.pixelEndianness, report);

  RangeFrame& payload = *range;
  payload.lengthUnit = spec.lengthUnit;
  payload.xyCoordinateMode = spec.xyCoordinateMode;
  // In the other modes X/Y have no pitch, and their scales and offsets stay at the defaults.
  if (spec.xyCoordinateMode == RangeFrameXYCoordinateMode::UniformPhysical) {
    payload.xScale = spec.xScale * spec.unitScale;
    payload.yScale = spec.yScale * spec.unitScale;
    payload.xOffset = spec.xOffset * spec.unitScale;
    payload.yOffset = spec.yOffset * spec.unitScale;
  }
  payload.zScale = zScale;
  payload.zOffset = zOffset;
  payload.sensorType = spec.native ? "GenTL 3D (native scalar preview)" : "GenTL 3D";
  payload.frameId = spec.frameId;
  payload.rangeBits = static_cast<std::uint8_t>(layout.sample_bits);
  payload.rangeField = {"gentl.coord3d-c", spec.native ? "Coordinate C (uncalibrated)" : "Coordinate C", "",
      spec.native ? MeasurementValueDomain::Native : MeasurementValueDomain::Calibrated,
      MeasurementSampleKind::GridSample, payload.rangeBits};
  if (spec.auxiliary.intensity) {
    payload.intensityBits = spec.auxiliary.intensity_bits;
    payload.intensityField.bitsPerSample = spec.auxiliary.intensity_bits;
  }
  if (spec.auxiliary.confidence) {
    payload.confidenceBits = spec.auxiliary.confidence_bits;
    payload.confidenceField.bitsPerSample = spec.auxiliary.confidence_bits;
  }
  // GE binds and validates the immutable source alias at publish, after all channels are ready.
  return (sourceZAlias || payload.isValid()) ? RangeWrite::Written : RangeWrite::Invalid;
}

constexpr std::array<std::array<std::uint64_t, 4>, 6> planarFormats{{
    {0x010800af, 0x010800b0, 0x010800b1, 0x021800b3},
    {0x011000b6, 0x011000b7, 0x011000b8, 0x023000ba},
    {0x012000bd, 0x012000be, 0x012000bf, 0x026000c1},
    {0x01400126, 0x01400127, 0x01400128, 0x02c0012a},
    {0x010a00d5, 0x010a00d6, 0x010a00d7, 0x021e00dc},
    {0x010c00d8, 0x010c00d9, 0x010c00da, 0x022400df},
}};

const std::array<std::uint64_t, 4>* planarFamily(std::uint64_t format)
{
  for (const auto& family : planarFormats)
    if (std::find(family.begin(), family.begin() + 3, format) != family.begin() + 3)
      return &family;
  return nullptr;
}

bool samePlanarSource(const PartView& first, const PartView& second)
{
  return is3dPart(second.data_type) && first.source_id == second.source_id
      && first.region_id == second.region_id;
}

struct PlannedPlanarRange
{
  PlannedRangeSpec range;
  std::size_t selected_index = 0;
  std::array<std::size_t, 3> consumed_indices{};
  std::vector<std::size_t> used_auxiliary_indices;
  std::size_t anchor_part = 0;
};

/**
 * Joins matching A/B/C planes into one planar range. Planes of a group that cannot be joined
 * (missing or duplicated axis, unusable layout) stay unconsumed and are published on their own.
 * A plane with a short buffer or a small stride is copied row by row into the joined payload,
 * which keeps zeros where the plane has no bytes.
 */
[[nodiscard]] std::vector<PlannedPlanarRange> preparePlanarRangeSpecs(
    const onegen::Frame& source, const PartViews& parts, const Report& report)
{
  std::vector<PlannedPlanarRange> assemblies;
  bool groupAnomalyReported = false;
  for (std::size_t base_index = 0; base_index < parts.size(); ++base_index) {
    const auto& a = parts[base_index];
    if (!is3dPart(a.data_type)) continue;
    const auto* family = planarFamily(a.data_format);
    if (!family) continue;
    const auto& formats = *family;
    const bool primaryAxis = a.data_format == formats[0];
    if (!primaryAxis && (!report.enabled() || groupAnomalyReported)) continue;
    std::array<const PartView*, 3> planes{};
    std::array<std::size_t, 3> plane_indices{};
    const auto axisFor = [&](const PartView& part) {
      if (part.data_format == formats[0]) return 0;
      if (part.data_format == formats[1]) return 1;
      if (part.data_format == formats[2]) return 2;
      return -1;
    };
    const auto sameGroup = [&](const PartView& part) {
      return samePlanarSource(a, part);
    };
    const auto sameShape = [&](const PartView& part) {
      return part.width == a.width && part.height == a.height;
    };
    const auto record = [&](PlanarReason reason, std::optional<std::size_t> affectedAxis = std::nullopt,
                            std::size_t minimum = 0) {
      if (!report.enabled()) return;
      OneGenPlanarRejection evidence;
      evidence.reason = reason;
      evidence.anchorPart = base_index;
      for (std::size_t axis = 0; axis < planes.size(); ++axis)
        if (planes[axis]) evidence.matchedAxes |= 1U << axis;
      if (reason == PlanarReason::MissingAxis || reason == PlanarReason::DuplicateAxis) {
        unsigned seenAxes = 0;
        for (std::size_t i = 0; i < parts.size(); ++i) {
          const auto& part = parts[i];
          if (!sameGroup(part)) continue;
          const auto axis = axisFor(part);
          if (axis < 0) continue;
          const unsigned bit = 1U << axis;
          const bool namespaceMatches = part.format_namespace == a.format_namespace;
          const bool shapeMatches = sameShape(part);
          if (!namespaceMatches) evidence.namespaceMismatchAxes |= bit;
          if (!shapeMatches) evidence.shapeMismatchAxes |= bit;
          if (!namespaceMatches || !shapeMatches) continue;
          if (seenAxes & bit) {
            if (!evidence.affectedPart) evidence.affectedPart = i;
            evidence.duplicateAxes |= bit;
          }
          seenAxes |= bit;
        }
      }
      if (affectedAxis) {
        const auto& plane = *planes[*affectedAxis];
        evidence.affectedPart = plane_indices[*affectedAxis];
        evidence.reportedStride = plane.stride;
        evidence.effectiveStride = plane.stride ? plane.stride : minimum;
        evidence.minimumRowBytes = minimum;
        evidence.readableBytes = plane.payload.size();
        const auto requiredStride = std::max(evidence.effectiveStride, minimum);
        if (requiredStride && plane.height <= kSizeMax / requiredStride)
          evidence.requiredBytes = requiredStride * plane.height;
      }
      report.part(evidence);
    };
    bool ambiguous = false;
    for (std::size_t part_index = 0; part_index < parts.size(); ++part_index) {
      const auto& part = parts[part_index];
      if (!sameGroup(part) || part.format_namespace != a.format_namespace || !sameShape(part)) continue;
      const auto axis = axisFor(part);
      if (axis < 0) continue;
      if (planes[axis]) ambiguous = true;
      planes[axis] = &part;
      plane_indices[axis] = part_index;
    }
    // Without an A anchor, only matching B and C imply a planar group.
    if (!primaryAxis && (planes[0] || !planes[1] || !planes[2])) continue;
    if (ambiguous || !planes[0] || !planes[1] || !planes[2]) {
      record(!planes[0] || !ambiguous ? PlanarReason::MissingAxis : PlanarReason::DuplicateAxis);
      groupAnomalyReported = true;
      continue;
    }
    const auto layout = onegen::coordinate_format(formats[3]);
    const auto row_bytes = onegen::coordinate_row_bytes(
        {1, layout.sample_bits, false, layout.floating, layout.packed}, a.width);
    if (!row_bytes || !a.height || a.height > kSizeMax / row_bytes / 3U) {
      record(PlanarReason::InvalidLayout);
      continue;
    }
    PartView joined;
    joined.width = a.width;
    joined.height = a.height;
    joined.data_type = kPart3dImage;
    joined.stride = row_bytes;
    joined.data_format = formats[3];
    joined.format_namespace = a.format_namespace;
    joined.source_id = a.source_id;
    joined.region_id = a.region_id;
    const auto joinedBytes = std::make_shared<std::vector<std::uint8_t>>(row_bytes * a.height * planes.size());
    joined.payload = *joinedBytes;
    for (std::size_t axis = 0; axis < planes.size(); ++axis) {
      const auto* plane = planes[axis];
      const auto stride = plane->stride ? plane->stride : row_bytes;
      const auto required = checkedExtent(stride, plane->height);
      if (stride < row_bytes) record(PlanarReason::StrideBelowMinimum, axis, row_bytes);
      if (!required || plane->payload.size() < required) record(PlanarReason::TruncatedPlane, axis, row_bytes);
      auto* target = joinedBytes->data() + axis * row_bytes * a.height;
      for (std::uint32_t row = 0; row < plane->height; ++row) {
        if (stride && row > kSizeMax / stride) break;
        const auto offset = static_cast<std::size_t>(row) * stride;
        if (offset >= plane->payload.size()) break;
        std::memcpy(target + static_cast<std::size_t>(row) * row_bytes, plane->payload.data() + offset,
                    (std::min)({row_bytes, stride, plane->payload.size() - offset}));
      }
    }
    const auto auxiliary = planAuxiliary(parts, a, a.width, a.height);
    PlannedRangeSpec rangeSpec;
    Report groupReport = report;
    groupReport.groupAnchor = base_index;
    groupReport.groupAxes = 0b111U;
    if (prepareRangeSpec(joined, source, auxiliary, rangeSpec, groupReport, base_index)
        == RangePlan::Planned) {
      rangeSpec.joinedBytes = joinedBytes;
      assemblies.push_back({std::move(rangeSpec), base_index, plane_indices,
                            auxiliary.used_indices, base_index});
    }
  }
  return assemblies;
}

/** One planned 2D image: the layout it is published with and how its bytes are copied. */
struct PlannedImageSpec
{
  bool isJpeg = false;
  /** True when the source rows are copied as delivered; otherwise the rows are fitted. */
  bool clean = false;
  std::uint64_t pfnc = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::size_t stride = 0;       ///< Destination stride, valid for GraphicsEngine.
  std::size_t minimum = 0;      ///< Bytes of one row of pixels.
  std::size_t bytes = 0;        ///< Destination bytes, including zero fill.
  std::size_t alignment = 1;
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;         ///< Source bytes that exist.
  std::size_t sourceStride = 0; ///< Row pitch of the source bytes.
  unsigned swapWord = 0;        ///< Bytes per word to byte-swap after the copy, or zero.
  bool sourceFormatKept = true; ///< False when the bytes are published as a substitute format.
  OneGenImageRejection::Conversion conversion = OneGenImageRejection::Conversion::Copy;
  GraphicsImagePixelFormat format = GraphicsImagePixelFormat::Unknown;
  GraphicsImagePacking packing = GraphicsImagePacking::Packed;
  bool continuousRows = false;  ///< True when a source row starts at the bit after the previous one.
};

/** Source of one 2D image: a single payload, a multipart part or a part published as raw bytes. */
struct ImageInput
{
  std::uint64_t payloadType = 0;
  bool imagePresent = false;
  std::uint64_t pfnc = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint64_t stride = 0;
  std::uint64_t endianness = 0;
  std::span<const std::uint8_t> payload;
};

/** Sets the 1-D raw layout used for bytes that cannot be given an image layout of their own. */
void planRawBytes(PlannedImageSpec& out, const std::size_t available)
{
  const auto width = (std::min)(available, kRawRowBytes);
  const auto rows = (available + width - 1U) / width;
  out.isJpeg = false;
  out.clean = false;
  out.format = GraphicsImagePixelFormat::Mono8;
  out.packing = GraphicsImagePacking::Packed;
  out.continuousRows = false;
  out.width = static_cast<std::uint32_t>(width);
  out.height = static_cast<std::uint32_t>(rows);
  out.stride = width;
  out.minimum = width;
  out.sourceStride = width;
  out.bytes = width * rows;
  out.alignment = 1U;
  out.swapWord = 0;
  out.sourceFormatKept = false;
  out.conversion = OneGenImageRejection::Conversion::Copy;
}

/**
 * Fits an image into a GraphicsEngine layout. Only an image without bytes is reported absent.
 * An unknown pixel format maps to the format with the same bytes per element, else to raw Mono8;
 * invalid dimensions publish the bytes in the 1-D raw layout; a short buffer is planned at its
 * declared size and zero-filled; a stride below the row size or beyond the integer range is rewritten
 * to a valid stride. Each of these is recorded in @p report.
 */
[[nodiscard]] bool planImage(const ImageInput& in, PlannedImageSpec& out, std::string* rejection_reason,
                             const Report& report, const std::optional<std::size_t> part)
{
  using Conversion = OneGenImageRejection::Conversion;
  const auto available = in.payload.size();
  const auto note = [&](std::optional<GraphicsImageFailure> failure, Conversion conversion,
                        std::uint64_t effective, std::uint64_t minimum, std::uint64_t required) {
    noteImage(report, part, failure, conversion, in.stride, effective, minimum, available, required);
  };
  const auto absent = [&](const char* reason, std::optional<GraphicsImageFailure> failure) {
    if (rejection_reason) *rejection_reason = reason;
    note(failure, Conversion::None, 0, 0, 0);
    return false;
  };
  if (in.payloadType == 4 && !in.imagePresent) return absent("chunk payload contains no image", std::nullopt);
  if (!available) return absent("empty payload", GraphicsImageFailure::MissingBytes);

  out = PlannedImageSpec{};
  out.pfnc = in.pfnc;
  out.data = in.payload.data();
  out.size = available;
  if (in.payloadType != 0 && in.payloadType != 1 && in.payloadType != 4 && in.payloadType != kPayloadJpeg)
    note(GraphicsImageFailure::UnsupportedFormat, Conversion::Copy, 0, 0, 0);

  if (in.payloadType == kPayloadJpeg) {
    // A compressed stream is copied as delivered; missing dimensions are reported, not rejected.
    out.isJpeg = true;
    out.clean = true;
    out.format = GraphicsImagePixelFormat::Jpeg;
    out.conversion = Conversion::JpegCopy;
    out.width = in.width && in.width <= kIntMax ? in.width : 1U;
    out.height = in.height && in.height <= kIntMax ? in.height : 1U;
    if (!in.width || !in.height || in.width > kIntMax || in.height > kIntMax)
      note(GraphicsImageFailure::InvalidDimensions, Conversion::JpegCopy, 0, 0, 0);
    out.stride = in.stride && in.stride <= kIntMax ? static_cast<std::size_t>(in.stride)
                                                   : (std::min)(available, kIntMax);
    out.bytes = available;
    out.alignment = 1U;
    return true;
  }

  auto format = pixelFormat(in.pfnc);
  auto packing = packingOf(in.pfnc);
  bool substituted = false;
  unsigned swapWord = 0;
  std::size_t imageWidth = in.width;
  bool dimensionsValid = in.width && in.height && in.width <= kIntMax && in.height <= kIntMax;
  if (!dimensionsValid) note(GraphicsImageFailure::InvalidDimensions, Conversion::Copy, 0, 0, 0);
  const auto sizeBits = static_cast<unsigned>((in.pfnc >> 16U) & 0xffU);
  if (format == GraphicsImagePixelFormat::Unknown) {
    note(GraphicsImageFailure::UnsupportedFormat, Conversion::Copy, 0, 0, 0);
    substituted = true;
    const unsigned elementBytes = sizeBits && sizeBits % 8U == 0U ? sizeBits / 8U : 0U;
    switch (elementBytes) {
      case 1U: format = GraphicsImagePixelFormat::Mono8; break;
      case 2U: format = GraphicsImagePixelFormat::Mono16; break;
      case 3U: format = GraphicsImagePixelFormat::RGB24; break;
      case 4U: format = GraphicsImagePixelFormat::Mono32; break;
      default: format = GraphicsImagePixelFormat::Mono8; break;
    }
    if (elementBytes == 2U || elementBytes == 4U) swapWord = in.endianness == 2 ? elementBytes : 0U;
    if (dimensionsValid && (elementBytes == 0U || elementBytes > 4U)) {
      // Raw bytes of an unknown element: one image row per source row.
      if (sizeBits && in.width <= kSizeMax / sizeBits) imageWidth = (static_cast<std::size_t>(in.width) * sizeBits + 7U) / 8U;
      else if (in.stride && in.stride <= kIntMax) imageWidth = static_cast<std::size_t>(in.stride);
      else dimensionsValid = false;
    }
  } else if (in.endianness == 2) {
    if (isBitStream(format, packing))
      note(GraphicsImageFailure::UnsupportedConversion, Conversion::None, 0, 0, 0); // Kept as delivered.
    else if (const auto word = sampleBytes(format, packing); word > 1U) swapWord = word;
  }
  if (!dimensionsValid || imageWidth > kIntMax) { planRawBytes(out, available); return true; }

  const auto conversion = swapWord ? Conversion::SwapByteOrder : Conversion::Copy;
  auto minimum = GraphicsImageValidation::minimumRowBytes(format, packing, static_cast<int>(imageWidth));
  if (GraphicsImageValidation::requiresEvenWidth(format) && (imageWidth & 1U) != 0U && minimum) {
    // An odd subsampled width cannot be addressed as pixels; its bytes are published as raw rows.
    note(GraphicsImageFailure::OddWidth, conversion, 0, minimum, 0);
    format = GraphicsImagePixelFormat::Mono8;
    packing = GraphicsImagePacking::Packed;
    imageWidth = minimum;
    substituted = true;
    swapWord = 0;
    if (imageWidth > kIntMax) { planRawBytes(out, available); return true; }
    minimum = GraphicsImageValidation::minimumRowBytes(format, packing, static_cast<int>(imageWidth));
  }
  if (!minimum) {
    note(GraphicsImageFailure::ExtentOverflow, conversion, 0, 0, 0);
    planRawBytes(out, available);
    return true;
  }
  const std::size_t sourceStride = in.stride ? static_cast<std::size_t>(in.stride) : minimum;
  const auto height = in.height;
  const auto requiredStride = (std::max)(sourceStride, minimum);
  const auto requiredBytes = checkedExtent(requiredStride, height);
  if (!requiredBytes) {
    note(GraphicsImageFailure::ExtentOverflow, conversion, sourceStride, minimum, 0);
    planRawBytes(out, available);
    return true;
  }
  const auto rows = rowStart(format, packing, imageWidth, height, sourceStride, available);
  if (rows == RowStart::Unknown) {
    // Showing one of the two would shift samples without a word if the producer meant the other.
    note(GraphicsImageFailure::InvalidStride, Conversion::None, 0, minimum, requiredBytes);
    planRawBytes(out, available);
    return true;
  }
  const bool continuousRows = rows == RowStart::NextBit;
  bool clean = !continuousRows;
  if (sourceStride > kIntMax) {
    note(GraphicsImageFailure::InvalidStride, Conversion::None, sourceStride, minimum, requiredBytes);
    clean = false;
  } else if (sourceStride < minimum) {
    note(GraphicsImageFailure::StrideBelowMinimum, conversion, sourceStride, minimum, requiredBytes);
    clean = false;
  }
  if (available < requiredBytes && !continuousRows) {
    note(GraphicsImageFailure::TruncatedBytes, conversion, sourceStride, minimum, requiredBytes);
    clean = false;
  }

  out.format = format;
  out.packing = packing;
  out.continuousRows = continuousRows;
  out.width = static_cast<std::uint32_t>(imageWidth);
  out.height = height;
  out.minimum = minimum;
  out.sourceStride = sourceStride;
  out.sourceFormatKept = !substituted;
  out.conversion = conversion;
  out.swapWord = swapWord;
  out.alignment = sampleBytes(format, packing);
  if (clean) {
    if (GraphicsImageValidation::layoutFailure(format, packing, static_cast<int>(imageWidth),
                                               static_cast<int>(height),
                                               static_cast<int>(sourceStride), requiredBytes)
        == GraphicsImageFailure::None) {
      out.clean = true;
      out.stride = sourceStride;
      out.bytes = requiredBytes;
      return true;
    }
  }
  // The rows are rewritten into a valid stride at the declared size; missing bytes stay zero.
  out.clean = false;
  out.stride = sourceStride >= minimum && sourceStride <= kIntMax ? sourceStride : minimum;
  out.bytes = checkedExtent(out.stride, height);
  if (!out.bytes || out.stride > kIntMax
      || GraphicsImageValidation::layoutFailure(format, packing, static_cast<int>(imageWidth), static_cast<int>(height),
                                                static_cast<int>(out.stride), out.bytes)
          != GraphicsImageFailure::None) {
    planRawBytes(out, available);
  }
  return true;
}

/** Fills the producer metadata of one placed image payload. */
void finishImagePayload(GraphicsImage& image, const PlannedImageSpec& spec)
{
  image.bitsPerPixel = GraphicsImageValidation::storedBitsPerPixel(spec.format, spec.packing);
  image.sourceFormat = static_cast<int>(spec.pfnc);
  if (spec.sourceFormatKept) image.declaredMonoSourceBits = monoBits(spec.pfnc);
}

/** Device-clock capture time of one transport buffer, when the producer reported one. */
[[nodiscard]] GraphicsCaptureTime captureTimeOf(const onegen::Frame& source) noexcept
{
  GraphicsCaptureTime time;
  if (source.timestamp_ns_present) {
    time.ticks = source.timestamp_ns;
    time.ticksPerSecond = 1000000000ULL;
    time.clock = GraphicsClock::Device;
  } else if (source.timestamp_present) {
    time.ticks = source.timestamp;
    time.ticksPerSecond = source.timestamp_frequency;
    time.clock = GraphicsClock::Device;
  }
  return time;
}

/** The number the device gave the frame; zero is a number like any other. */
void numberFrame(GraphicsFrameMetadata& metadata, const onegen::Frame& source)
{
  if (!source.frame_id_present) return;
  metadata.frameIndex = source.frame_id;
  metadata.frameId = std::to_string(source.frame_id);
}

/** What is known about the capture of one buffer; every resource of its frame gets the same. */
void describeCapture(GraphicsCaptureInfo& capture, const onegen::Frame& source, const GraphicsCamera& camera)
{
  capture.time = captureTimeOf(source);
  capture.camera = camera;
  if (source.exposure_time_us)
    capture.attributes.setReal(GraphicsAttributeName::ExposureTime, *source.exposure_time_us, "us");
  if (source.reported_layout.pixel_endianness)
    capture.attributes.setInteger("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS",
                                  static_cast<std::int64_t>(*source.reported_layout.pixel_endianness));
  const auto& buffer = source.buffer_info;
  if (!buffer.incomplete) return;
  capture.attributes.setBoolean("incomplete", true);
  if (buffer.size_filled)
    capture.attributes.setInteger("receivedBytes", static_cast<std::int64_t>(buffer.size_filled), "B");
  if (buffer.data_size)
    capture.attributes.setInteger("expectedBytes", static_cast<std::int64_t>(buffer.data_size), "B");
}

/**
 * Writes rows of GigE Vision "Packed" samples that follow each other as rows that start with a new pair. The outer
 * bytes of a pair hold the high bits of its two samples, the halves of the middle one their low bits. The width is
 * odd, since other rows end with a whole pair.
 */
void writeContinuousPairs(std::uint8_t* target, const PlannedImageSpec& spec) noexcept
{
  const std::size_t pairs = spec.width / 2U;
  for (std::size_t row = 0; row < spec.height; ++row) {
    auto* bytes = target + row * spec.stride;
    const auto first = row * spec.width;
    const auto* pair = spec.data + first / 2U * 3U;
    if (first % 2U == 0U) {
      std::memcpy(bytes, pair, pairs * 3U + 1U);
      bytes[pairs * 3U + 1U] = pair[pairs * 3U + 1U] & 0x0FU;
    } else {
      // The row starts with the second sample of a pair, so each pair of it takes a half of two others.
      for (std::size_t index = 0; index < pairs; ++index, bytes += 3, pair += 3) {
        bytes[0] = pair[2];
        bytes[1] = static_cast<std::uint8_t>(pair[1] >> 4U | (pair[4] & 0x0FU) << 4U);
        bytes[2] = pair[3];
      }
      bytes[0] = pair[2];
      bytes[1] = pair[1] >> 4U;
    }
    std::memset(target + row * spec.stride + spec.minimum, 0, spec.stride - spec.minimum);
  }
}

/** Writes rows whose first bit follows the last bit of the row before as rows that start at a byte. */
void writeContinuousRows(std::uint8_t* target, const PlannedImageSpec& spec) noexcept
{
  if (spec.packing == GraphicsImagePacking::PackedPairs) return writeContinuousPairs(target, spec);
  const std::uint64_t rowBits = std::uint64_t{spec.width}
      * static_cast<unsigned>(GraphicsImageValidation::storedBitsPerPixel(spec.format, spec.packing));
  for (std::uint64_t row = 0; row < spec.height; ++row) {
    auto* const bytes = target + row * spec.stride;
    const auto firstByte = static_cast<std::size_t>(row * rowBits / 8U);
    const auto shift = static_cast<unsigned>(row * rowBits % 8U);
    for (std::size_t index = 0; index < spec.minimum; ++index) {
      unsigned value = spec.data[firstByte + index] >> shift;
      if (shift != 0U && firstByte + index + 1U < spec.size) value |= spec.data[firstByte + index + 1U] << (8U - shift);
      bytes[index] = static_cast<std::uint8_t>(value);
    }
    bytes[spec.minimum - 1U] &= static_cast<std::uint8_t>((1U << (rowBits % 8U)) - 1U);
    std::memset(bytes + spec.minimum, 0, spec.stride - spec.minimum);
  }
}

/**
 * Writes one planned image to @p target. Bytes that the source does not have become zero, and only those are
 * cleared: clearing the whole image first would write every byte twice.
 */
void writeImageRows(std::uint8_t* target, const PlannedImageSpec& spec) noexcept
{
  if (spec.isJpeg) {
    std::memcpy(target, spec.data, spec.bytes);
    return;
  }
  if (spec.continuousRows) return writeContinuousRows(target, spec);
  // A clean image keeps its delivered rows whole, with their padding; a fitted one keeps its pixels only.
  const auto delivered = spec.clean ? spec.stride : (std::min)(spec.minimum, spec.sourceStride);
  const auto swapped = spec.clean ? spec.stride : spec.minimum;
  std::size_t offset = 0;
  for (std::size_t row = 0; row < spec.height; ++row) {
    auto* const bytes = target + row * spec.stride;
    const auto left = spec.size - offset;
    const auto copied = (std::min)(delivered, left);
    if (copied) std::memcpy(bytes, spec.data + offset, copied);
    if (copied < spec.stride) std::memset(bytes + copied, 0, spec.stride - copied);
    // Byte order swaps whole words of the destination row, including a substituted wider word format.
    if (spec.swapWord) {
      for (std::size_t word = 0; word + spec.swapWord <= swapped; word += spec.swapWord)
        std::reverse(bytes + word, bytes + word + spec.swapWord);
    }
    offset += (std::min)(spec.sourceStride, left);
  }
}

/** One image of a frame and where it comes from. */
struct PlannedImage
{
  PlannedImageSpec spec;
  std::string id;
  std::string displayName;
  std::string group;
  std::size_t partIndex = 0;
};

/**
 * Plans a scalar float confidence part as a native preview range. Missing samples stay zero and the
 * shortfall is counted. Returns false only when the extent cannot be a range, so the bytes are
 * published as an image instead.
 */
[[nodiscard]] bool prepareConfidencePreviewSpec(const PartView& part,
                                                std::uint64_t pixel_endianness,
                                                const Report& report,
                                                const std::optional<std::size_t> partIndex)
{
  if (!part.width || !part.height || part.width > kIntMax || part.height > kIntMax
      || static_cast<std::uint64_t>(part.width) * 4U > static_cast<std::uint64_t>(kSizeMax)) return false;
  if (pixel_endianness > 2) notePart(report, PlanarReason::InvalidLayout, partIndex);
  ScalarLayout layout;
  if (!scalarLayout(part, sizeof(float), layout) || !isRangeExtent(part)) return false;
  if (layout.stride < layout.rowBytes)
    notePart(report, PlanarReason::StrideBelowMinimum, partIndex, part.stride, layout.stride, layout.rowBytes,
             part.payload.size());
  const auto required = checkedExtent(layout.stride, part.height);
  if (!required) return false;
  if (part.payload.size() < required)
    notePart(report, PlanarReason::TruncatedPlane, partIndex, part.stride, layout.stride, layout.rowBytes,
             part.payload.size(), required);
  return true;
}

/** False when the frame got no memory. */
[[nodiscard]] bool writeConfidencePreview(
    const PartView& part, std::uint64_t pixel_endianness, GraphicsFrameBuilder::Range& range)
{
  float* const values = range.z();
  std::uint8_t* const mask = range.validMask();
  if (!values || !mask) return false;
  copyScalarPart<float>(part, values, nullptr, pixel_endianness > 2 ? 0 : pixel_endianness);
  const std::size_t count = static_cast<std::size_t>(part.width) * part.height;
  for (std::size_t i = 0; i < count; ++i)
    mask[i] = std::isfinite(values[i]) ? 1U : 0U;
  RangeFrame& preview = *range;
  preview.xyCoordinateMode = RangeFrameXYCoordinateMode::PixelGrid;
  preview.rangeBits = 32;
  preview.rangeField = {"gentl.confidence", "Confidence", "",
      MeasurementValueDomain::Native, MeasurementSampleKind::GridSample, 32};
  preview.sensorType = "GenTL confidence (native scalar preview)";
  return true;
}

/** Records the transport repairs acquisition made, so a repaired buffer is counted with the frame. */
void noteRepairs(const Report& report, const onegen::Frame& source) noexcept
{
  const auto repaired = source.buffer_info.repaired;
  if (!repaired) return;
  for (std::uint32_t bit = 1U; bit != 0U && bit <= repaired; bit <<= 1U)
    if (repaired & bit) notePart(report, PlanarReason::BufferRepaired, std::nullopt);
}

} // namespace

namespace {

/**
 * Builds the frame of one buffer. @p payload or @p parts hold its bytes, and @p source describes them. Every way
 * a buffer arrives ends here, so its frame does not depend on that way. The builder owns placement;
 * source bytes that already lie in its fixed buffer or reservation are retained in place where possible.
 */
[[nodiscard]] OneGenConversion fillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const std::span<const std::uint8_t> payload,
    const PartViews& originalParts, const GraphicsCamera& camera)
{
  // Interpretation only consumes declared standard IDs; the original parts retain every byte and fact.
  PartViews parts = originalParts;
  for (auto& part : parts) {
    if (!reportedStandard(part.reported_layout)) part.data_format = 0U;
  }
  OneGenConversion conversion;
  const Report report{&conversion.anomalies, &conversion.imageRejection, &conversion.planarRejection};
  noteRepairs(report, source);
  const auto describe = [&](const auto& resource) { describeCapture(resource.capture(), source, camera); };

  const auto reject = [&conversion](const std::string& reason) {
    conversion.rejection = reason;
    conversion.frame = GraphicsFrameError::InvalidInput;
    return conversion;
  };

  enum class ImageWrite { Written, NoMemory, TooLarge };
  std::vector<std::optional<GraphicsSampleComponentLayout>> originalLayouts(parts.size());
  const auto originalIdFor = [](const std::size_t index) { return "source." + std::to_string(index); };
  const auto addImages = [&](const std::vector<PlannedImage>& images) {
    std::vector<ImageWrite> results(images.size(), ImageWrite::Written);
    std::vector<std::optional<GraphicsFrameBuilder::Image>> converted(images.size());
    for (std::size_t index = 0; index < images.size(); ++index) {
      const auto& [spec, id, displayName, group, partIndex] = images[index];
      const auto sourceId = originalIdFor(partIndex);
      if (originalLayouts[partIndex] && graphicsSourceCanAliasImage(*originalLayouts[partIndex], 0U,
                                                                  parts[partIndex].payload.size())) {
        auto image = builder.addSourceImageView(id, sourceId, 0U, displayName, group);
        image->bitsPerPixel = GraphicsImageValidation::storedBitsPerPixel(image->pixelFormat, image->packing);
        image->sourceFormat = static_cast<int>(spec.pfnc);
        image->declaredMonoSourceBits = monoBits(spec.pfnc);
        describe(image);
        continue;
      }
      converted[index] = builder.addImage(id, static_cast<int>(spec.width), static_cast<int>(spec.height),
                                          spec.format, displayName, group, static_cast<int>(spec.stride), spec.packing);
      finishImagePayload(**converted[index], spec);
      converted[index]->descriptor().derivedFromSources.push_back({sourceId, 0U});
      describe(*converted[index]);
    }
    for (std::size_t index = 0; index < images.size(); ++index) {
      if (!converted[index]) continue;
      if (auto* const target = converted[index]->data()) writeImageRows(target, images[index].spec);
      else results[index] = ImageWrite::NoMemory;
    }
    return results;
  };

  if (!parts.empty()) {
    // Only a part without bytes, or one whose extent cannot be represented, is omitted and described.
    std::string droppedParts;
    const auto dropped = [&](std::size_t index, const std::string& reason) {
      const auto& part = parts[index];
      std::ostringstream detail;
      detail << "part=" << index << " type=" << part.data_type << " PFNC=0x" << std::hex
          << part.data_format << std::dec << " namespace=" << part.format_namespace
          << " shape=" << part.width << 'x' << part.height << " stride=" << part.stride
          << " bytes=" << part.payload.size() << " source=" << part.source_id << " region=" << part.region_id
          << " cause=" << reason;
      if (!droppedParts.empty()) droppedParts += "; ";
      droppedParts += detail.str();
    };

    struct MultipartRangeItem
    {
      PlannedRangeSpec spec;
      std::string id;
      std::string displayName;
      std::string group;
      bool planar = false;
      std::size_t anchorPart = 0;
      std::vector<std::size_t> sourceParts;
    };
    struct MultipartConfidenceItem
    {
      std::size_t partIndex = 0;
      std::string id;
      std::string group;
    };

    std::vector<MultipartRangeItem> plannedRanges;
    std::vector<PlannedImage> plannedImages;
    std::vector<MultipartConfidenceItem> plannedConfidences;
    std::vector<bool> consumed_parts(parts.size(), false);
    std::vector<bool> confidence_used(parts.size(), false);
    std::vector<bool> represented(parts.size(), false);

    const auto groupOf = [&](const PartView& part) {
      return std::to_string(part.source_id) + ":" + std::to_string(part.region_id);
    };
    const auto addImage = [&](std::size_t index, PlannedImageSpec&& imageSpec) {
      const auto& part = parts[index];
      const auto group = groupOf(part);
      std::string displayName = "Image";
      const onegen::Frame::ComponentIdentity* matched = nullptr;
      std::size_t matches = 0;
      for (const auto& component : source.components) {
        if (component.id == part.purpose_id && !component.name.empty()) {
          matched = &component;
          ++matches;
        }
      }
      if (matches == 1) displayName = matched->name;
      plannedImages.push_back({std::move(imageSpec),
          "image." + group + "." + std::to_string(index), std::move(displayName), group, index});
    };
    // Plans a part as an image; an extent the allocation bounds cannot hold is the only omission.
    const auto planPartImage = [&](std::size_t index) {
      const auto& part = parts[index];
      ImageInput input;
      if (!reportedStandard(part.reported_layout) && part.data_type != kPartJpeg) {
        notePart(report, PlanarReason::UnsupportedPartFormat, index, part.stride, part.stride, 0U, part.payload.size());
        represented[index] = true;
        return;
      }
      if (part.data_type == kPart2dImage && pixelFormat(part.data_format) == GraphicsImagePixelFormat::Unknown) {
        const auto layout = canonicalSourceLayout(part, source.reported_layout.pixel_endianness);
        if (graphicsSourceCanAliasImage(layout, 0U, part.payload.size())) {
          // No conversion plan is necessary for a GE-owned exact interpretation.
          PlannedImageSpec aliasSpec;
          aliasSpec.pfnc = part.data_format;
          represented[index] = true;
          addImage(index, std::move(aliasSpec));
          return;
        }
      }
      if (part.data_type == kPartJpeg) {
        const auto layout = canonicalSourceLayout(part, source.reported_layout.pixel_endianness);
        if (!graphicsSourceCanAliasImage(layout, 0U, part.payload.size())) {
          represented[index] = true;
          return; // Encoded bytes with unknown geometry stay raw-only.
        }
        input.payloadType = kPayloadJpeg;
      }
      input.pfnc = part.data_format;
      input.width = part.width;
      input.height = part.height;
      input.stride = part.stride;
      input.endianness = source.pixel_endianness;
      input.payload = part.payload;
      std::string imageDiagnostic;
      PlannedImageSpec imageSpec;
      represented[index] = true;
      if (!planImage(input, imageSpec, &imageDiagnostic, report, index)) {
        dropped(index, imageDiagnostic);
        return;
      }
      if (imageSpec.sourceFormatKept) addImage(index, std::move(imageSpec));
    };

    for (auto& assembly : preparePlanarRangeSpecs(source, parts, report)) {
      for (const std::size_t index : assembly.consumed_indices) { consumed_parts[index] = true; represented[index] = true; }
      const auto& selected = parts[assembly.selected_index];
      const auto group = groupOf(selected);
      const auto id = "range." + group + "." + std::to_string(assembly.selected_index);
      for (const std::size_t index : assembly.used_auxiliary_indices) confidence_used[index] = true;
      std::vector<std::size_t> sources(assembly.consumed_indices.begin(), assembly.consumed_indices.end());
      sources.insert(sources.end(), assembly.used_auxiliary_indices.begin(), assembly.used_auxiliary_indices.end());
      plannedRanges.push_back({std::move(assembly.range), id, "Range", group, true, assembly.anchor_part,
                               std::move(sources)});
    }

    for (std::size_t index = 0; index < parts.size(); ++index) {
      const auto& part = parts[index];
      if (!consumed_parts[index]) {
        const auto auxiliary = planAuxiliary(parts, part, part.width, part.height);
        PlannedRangeSpec spec;
        const auto rangePlan = prepareRangeSpec(part, source, auxiliary, spec, report, index);
        if (rangePlan == RangePlan::Planned) {
          const auto group = groupOf(part);
          const auto id = "range." + group + "." + std::to_string(index);
          for (const std::size_t auxiliaryIndex : auxiliary.used_indices)
            confidence_used[auxiliaryIndex] = true;
          auto sources = auxiliary.used_indices;
          sources.insert(sources.begin(), index);
          plannedRanges.push_back({std::move(spec), id, "Range", group, false, index, std::move(sources)});
          represented[index] = true;
        } else if (rangePlan == RangePlan::TooLarge) {
          dropped(index, "range size exceeds supported allocation bounds");
          represented[index] = true;
        }
      }
      if (part.data_type == kPart2dImage && !represented[index]
          && !onegen::coordinate_format(part.data_format).components)
        planPartImage(index);
    }
    for (std::size_t imageIndex = 0; imageIndex < plannedImages.size() && plannedImages.size() > 1; ++imageIndex)
      if (plannedImages[imageIndex].displayName == "Image")
        plannedImages[imageIndex].displayName = "Image " + std::to_string(imageIndex + 1);

    // A separate Float32 confidence part remains visible as a scalar preview.
    // Associated confidence is already presented by its range; never substitute Mono32.
    for (std::size_t index = 0; index < parts.size(); ++index) {
      const auto& part = parts[index];
      if (part.data_format != kConfidence32f || represented[index] || confidence_used[index]
          || part.payload.empty()) continue;
      if (prepareConfidencePreviewSpec(part, source.pixel_endianness, report, index)) {
        confidence_used[index] = true;
        represented[index] = true;
        const auto group = groupOf(part);
        plannedConfidences.push_back({index, "confidence." + group + "." + std::to_string(index), group});
      }
    }
    // Remaining supported image parts retain a typed presentation; all others keep their raw bytes.
    for (std::size_t index = 0; index < parts.size(); ++index) {
      if (represented[index] || confidence_used[index]) continue;
      if (parts[index].payload.empty()) {
        dropped(index, "part has no data");
        continue;
      }
      planPartImage(index);
    }

    // The ordered original transport parts are retained independently of typed presentation support.
    std::size_t originalCount = 0U;
    for (std::size_t index = 0; index < parts.size(); ++index) {
      const auto& part = parts[index];
      if (part.payload.empty()) continue;
      originalLayouts[index] = canonicalSourceLayout(originalParts[index], source.reported_layout.pixel_endianness);
      auto original = builder.addSourceComponent(originalIdFor(index), *originalLayouts[index],
          std::vector<GraphicsSamplePartSource>{{part.payload.data(), part.payload.size()}},
          "Original Part " + std::to_string(index + 1U), groupOf(part));
      describe(original);
      ++originalCount;
    }
    if (originalCount == 0U) return reject("multipart payload has no part with data");

    // Declare all source and presentation resources before any writable samples are requested.
    std::vector<GraphicsFrameBuilder::Range> rangeHandles;
    std::vector<bool> rangeAliases;
    rangeHandles.reserve(plannedRanges.size());
    for (const auto& item : plannedRanges) {
      const auto index = item.anchorPart;
      const bool alias = !item.planar && !item.spec.disparity && !item.spec.polar
          && item.spec.layout.components == 1U && originalLayouts[index]
          && graphicsSourceCanAliasRangeZ(*originalLayouts[index], 0U, parts[index].payload.size());
      auto range = alias ? builder.addSourceRangeView(item.id, originalIdFor(index), 0U,
                                        item.spec.channels, item.displayName, item.group)
                         : builder.addRange(item.id, item.spec.part.width, item.spec.part.height,
                                        item.spec.channels, item.displayName, item.group);
      for (const auto origin : item.sourceParts) {
        if ((!alias || origin != index) && originalLayouts[origin])
          range.descriptor().derivedFromSources.push_back({originalIdFor(origin), 0U});
      }
      describe(range);
      rangeAliases.push_back(alias);
      rangeHandles.push_back(range);
    }
    std::vector<GraphicsFrameBuilder::Range> confidenceHandles;
    confidenceHandles.reserve(plannedConfidences.size());
    for (const auto& item : plannedConfidences) {
      const auto& part = parts[item.partIndex];
      auto range = builder.addRange(item.id, part.width, part.height,
                                    GraphicsRangeChannel::ValidMask, "Confidence", item.group);
      range.descriptor().derivedFromSources.push_back({originalIdFor(item.partIndex), 0U});
      describe(range);
      confidenceHandles.push_back(range);
    }

    std::size_t written = 0;
    const auto imageResults = addImages(plannedImages);
    for (std::size_t index = 0; index < plannedImages.size(); ++index) {
      const auto& [spec, id, displayName, group, partIndex] = plannedImages[index];
      switch (imageResults[index]) {
        case ImageWrite::Written:
          ++written;
          break;
        case ImageWrite::TooLarge:
          notePart(report, PlanarReason::RangeSizeLimitExceeded, partIndex);
          dropped(partIndex, "image size exceeds supported allocation bounds");
          break;
        case ImageWrite::NoMemory:
          noteImage(report, partIndex, GraphicsImageFailure::StorageRefused, spec.conversion,
                    spec.sourceStride, spec.stride, spec.minimum, spec.size, spec.bytes);
          dropped(partIndex, "image storage refused");
          break;
      }
    }
    for (std::size_t index = 0; index < plannedRanges.size(); ++index) {
      const auto& item = plannedRanges[index];
      switch (writeRangeSpec(item.spec, rangeHandles[index], report, rangeAliases[index])) {
        case RangeWrite::Written:
          ++written;
          break;
        case RangeWrite::NoMemory:
          notePart(report, PlanarReason::RangeStorageRefused, item.anchorPart);
          dropped(item.anchorPart, "range storage refused");
          break;
        case RangeWrite::Invalid:
          notePart(report, PlanarReason::JoinedRangeRejected, item.anchorPart);
          dropped(item.anchorPart, "converted range layout is invalid");
          break;
      }
    }
    for (std::size_t index = 0; index < plannedConfidences.size(); ++index) {
      const auto& item = plannedConfidences[index];
      if (writeConfidencePreview(parts[item.partIndex], source.pixel_endianness, confidenceHandles[index]))
        ++written;
      else
        dropped(item.partIndex, "confidence storage refused");
    }
    // Raw-only components remain a valid frame even when no typed derived view exists.
    (void)written;
    conversion.rejection = droppedParts;
    numberFrame(builder.metadata(), source);
    conversion.frame = builder.publish();
    if (!conversion.frame) conversion.rejection.clear();
    return conversion;
  }

  // Single-payload frame.
  const auto coordinateLayout = onegen::coordinate_format(source.pixel_format);
  if (source.payload_type == 4 && !source.buffer_info.image_present) {
    report.image(OneGenImageRejection{std::nullopt, OneGenImageRejection::Conversion::None, 0, 0, 0});
    return reject("chunk payload contains no image");
  }

  const auto finishFrame = [&]() {
    numberFrame(builder.metadata(), source);
    conversion.frame = builder.publish();
    if (!conversion.frame) {
      conversion.rejection.clear();
      const auto error = conversion.frame.error();
      if (error == GraphicsFrameError::Capacity || error == GraphicsFrameError::Allocation ||
          error == GraphicsFrameError::ClassNotPrepared || error == GraphicsFrameError::NoReadyCredit ||
          error == GraphicsFrameError::ClassRefused) {
        noteImage(report, std::nullopt, GraphicsImageFailure::StorageRefused,
                  OneGenImageRejection::Conversion::None, source.stride, source.stride, 0U, payload.size(), 0U);
      }
    }
    return conversion;
  };

  if (payload.empty()) return reject("empty payload");
  const auto originalPart = singlePartView(source, payload);
  const auto originalLayout = canonicalSourceLayout(originalPart, source.reported_layout.pixel_endianness,
                                                   source.payload_type);
  const std::string originalId = "source.0";
  auto original = builder.addSourceComponent(originalId, originalLayout,
      std::vector<GraphicsSamplePartSource>{{payload.data(), payload.size()}}, "Original Source");
  describe(original);

  if (graphicsSourceCanAliasImage(originalLayout, 0U, payload.size())) {
    auto image = builder.addSourceImageView("image", originalId, 0U, "Image");
    image->bitsPerPixel = GraphicsImageValidation::storedBitsPerPixel(image->pixelFormat, image->packing);
    image->sourceFormat = static_cast<int>(source.pixel_format);
    image->declaredMonoSourceBits = monoBits(source.pixel_format);
    describe(image);
    return finishFrame();
  }

  if (source.payload_type == kPayloadJpeg) return finishFrame(); // No known original extent.
  if (!reportedStandard(source.reported_layout)) {
    noteImage(report, std::nullopt, GraphicsImageFailure::UnsupportedFormat,
              OneGenImageRejection::Conversion::None, source.stride, source.stride, 0U, payload.size(), 0U);
    return finishFrame();
  }

  if (coordinateLayout.components || source.pixel_format == kConfidence32f) {
    const auto row_bytes = coordinateLayout.components
        ? onegen::coordinate_row_bytes(coordinateLayout, source.width)
        : (static_cast<std::uint64_t>(source.width)
               > static_cast<std::uint64_t>(kSizeMax / 4U)
            ? 0 : static_cast<std::size_t>(source.width) * 4U);
    PartView part;
    part.payload = payload;
    part.width = source.width;
    part.height = source.height;
    part.stride = source.stride ? source.stride : row_bytes;
    part.data_format = source.pixel_format;
    part.data_type = kPart3dImage;
    part.reported_layout = source.reported_layout;

    if (source.pixel_format == kConfidence32f) {
      if (!part.payload.empty() && prepareConfidencePreviewSpec(part, source.pixel_endianness, report, std::nullopt)) {
        auto range = builder.addRange("confidence", part.width, part.height,
                                      GraphicsRangeChannel::ValidMask, "Confidence");
        describe(range);
        range.descriptor().derivedFromSources.push_back({originalId, 0U});
        // Without memory nothing is written, and publish() returns the reason.
        (void)writeConfidencePreview(part, source.pixel_endianness, range);
        return finishFrame();
      }
    } else {
      PlannedRangeSpec rangeSpec;
      const auto rangePlan = part.payload.empty() ? RangePlan::Unplannable
          : prepareRangeSpec(part, source, {}, rangeSpec, report, std::nullopt);
      if (rangePlan == RangePlan::TooLarge) return reject("range size exceeds supported allocation bounds");
      if (rangePlan == RangePlan::Planned) {
        const bool alias = !rangeSpec.disparity && !rangeSpec.polar && rangeSpec.layout.components == 1U
            && graphicsSourceCanAliasRangeZ(originalLayout, 0U, payload.size());
        auto range = alias ? builder.addSourceRangeView("range", originalId, 0U,
                                      rangeSpec.channels, "Range")
                            : builder.addRange("range", part.width, part.height, rangeSpec.channels, "Range");
        if (!alias) range.descriptor().derivedFromSources.push_back({originalId, 0U});
        describe(range);
        if (writeRangeSpec(rangeSpec, range, report, alias) == RangeWrite::Invalid)
          return reject("converted range layout is invalid");
        return finishFrame();
      }
    }
    // The bytes cannot be a range: they fall through and are published as an image.
  }

  ImageInput input;
  input.payloadType = source.payload_type;
  input.imagePresent = source.buffer_info.image_present;
  input.pfnc = source.pixel_format;
  input.width = source.width;
  input.height = source.height;
  input.stride = source.stride;
  input.endianness = source.pixel_endianness;
  input.payload = payload;
  std::vector<PlannedImage> images(1);
  auto& spec = images.front().spec;
  images.front().id = "image";
  images.front().displayName = "Image";
  if (!planImage(input, spec, &conversion.rejection, report, std::nullopt) || !spec.sourceFormatKept)
    return finishFrame(); // Unknown or ambiguous bytes are retained, not a fabricated Mono image.
  auto image = builder.addImage("image", static_cast<int>(spec.width), static_cast<int>(spec.height),
      spec.format, "Image", "", static_cast<int>(spec.stride), spec.packing);
  finishImagePayload(*image, spec);
  image.descriptor().derivedFromSources.push_back({originalId, 0U});
  describe(image);
  if (auto* target = image.data()) writeImageRows(target, spec);
  return finishFrame();
}

} // namespace

std::string oneGenRawOnlyNotice(const GraphicsFrame& frame)
{
  if (!oneGenHasOnlyOriginals(frame)) return {};
  const auto& layout = frame.sourceComponents().front().payload.layout;
  std::ostringstream message;
  message << "No supported typed presentation for this frame; original source bytes retained (first component: ";
  if (layout.format) {
    message << layout.format->authority << " code=0x" << std::hex << layout.format->code << std::dec;
    if (layout.format->namespaceCode) message << " namespace=" << *layout.format->namespaceCode;
    else message << " namespace not reported";
  } else {
    message << "format not reported";
  }
  message << ").";
  return message.str();
}

OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const GraphicsCamera& camera)
{
  PartViews parts;
  parts.reserve(source.parts.size());
  for (const auto& part : source.parts) parts.push_back(viewOf(part, part.payload));
  return fillFrame(builder, source, source.payload, parts, camera);
}

bool oneGenCanFillDirectFrame(const onegen::Frame& source, const std::span<const std::uint8_t> payload)
{
  return graphicsSourceCanAliasImage(canonicalSourceLayout(singlePartView(source, payload),
      source.reported_layout.pixel_endianness, source.payload_type), 0U, payload.size());
}

OneGenConversion oneGenFillBorrowedFrame(GraphicsFrameBuilder& builder, const onegen::Frame& source,
                                        const std::span<const std::uint8_t> payload, const GraphicsCamera& camera)
{
  return fillFrame(builder, source, payload, {}, camera);
}

OneGenConversion oneGenFillDirectFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    std::uint8_t* reserved, std::size_t reserved_bytes, std::size_t used_bytes, const GraphicsCamera& camera)
{
  OneGenConversion conversion;
  const Report report{&conversion.anomalies, &conversion.imageRejection, nullptr};
  noteRepairs(report, source);

  using Conversion = OneGenImageRejection::Conversion;
  const auto reject = [&conversion](const std::string& reason) {
    conversion.rejection = reason;
    conversion.frame = GraphicsFrameError::InvalidInput;
    return conversion;
  };
  const auto note = [&](GraphicsImageFailure failure, Conversion conversion = Conversion::None,
                        std::uint64_t stride = 0, std::uint64_t minimum = 0) {
    const auto requiredStride = (std::max)(stride, minimum);
    const auto required = requiredStride && source.height <= (std::numeric_limits<std::uint64_t>::max)() / requiredStride
        ? requiredStride * source.height : 0;
    noteImage(report, std::nullopt, failure, conversion, source.stride, stride, minimum, used_bytes, required);
  };

  if (source.payload_type == 4 && !source.buffer_info.image_present) {
    report.image(OneGenImageRejection{std::nullopt, Conversion::None, 0, 0, 0});
    return reject("chunk payload contains no image");
  }
  if (used_bytes == 0U) {
    note(GraphicsImageFailure::MissingBytes);
    return reject("empty direct payload");
  }
  if (used_bytes > reserved_bytes) {
    note(GraphicsImageFailure::TruncatedBytes);
    used_bytes = reserved_bytes;
  }

  if (!oneGenCanFillDirectFrame(source, {reserved, used_bytes}))
    return reject("the received source requires a new frame plan");
  return oneGenFillBorrowedFrame(builder, source, {reserved, used_bytes}, camera);
}

bool oneGenRowsStartAtBytes(const onegen::Frame& source, const std::size_t bytes) noexcept
{
  if (source.payload_type == kPayloadJpeg) return true;
  const auto format = pixelFormat(source.pixel_format);
  const auto packing = packingOf(source.pixel_format);
  if (source.width > kIntMax || !samplesShareBytes(format, packing)) return true;
  const auto stride = source.stride ? static_cast<std::size_t>(source.stride)
      : GraphicsImageValidation::minimumRowBytes(format, packing, static_cast<int>(source.width));
  return rowStart(format, packing, source.width, source.height, stride, bytes) == RowStart::Byte;
}

OneGenConversion oneGenFillFixedFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source,
    void* const buffer, const std::size_t buffer_bytes, const std::span<const std::uint8_t> payload,
    const std::vector<OneGenFixedPartView>& parts,
    const GraphicsCamera& camera)
{
  PartViews views;
  views.reserve(parts.size());
  for (const auto& part : parts)
    views.push_back(viewOf(*part.metadata, {part.data, part.data ? part.size : 0U}));
  // Actual ownership and placement are already bound to builder's fixed context.
  (void)buffer;
  (void)buffer_bytes;
  return fillFrame(builder, source, payload, views, camera);
}
