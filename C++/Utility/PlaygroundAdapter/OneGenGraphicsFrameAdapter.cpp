#include "OneGenGraphicsFrameAdapter.h"
#include "Internal/CoordinateFormat.h"
#include "Internal/PixelLayout.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <limits>
#include <optional>
#include <sstream>
#include <utility>

namespace {

using Anomaly = OneGenAnomaly;
using Geometry = onegen::Frame::Scan3dGeometry;
using Role = GraphicsChannelRole;

constexpr std::uint64_t kPayloadJpeg = 5;

// GenTL PARTDATATYPE_IDS
constexpr std::uint64_t kPart2dImage = 1;
constexpr std::uint64_t kPart3dImage = 5;
constexpr std::uint64_t kPartConfidence = 9;
constexpr std::uint64_t kPartJpeg = 10;
/** Recognizes 3D images and the individual planes of planar 3D images. */
constexpr bool is3dPart(const std::uint64_t type) noexcept { return type >= kPart3dImage && type <= 8; }

constexpr std::uint64_t kConfidence32f = 0x012000c8;
constexpr std::uint64_t kIntMax = static_cast<std::uint64_t>((std::numeric_limits<int>::max)());

/** One part of a buffer: how the producer describes it, and its bytes, which stay where they are. */
struct PartView
{
  std::span<const std::uint8_t> payload;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::size_t stride = 0;
  std::uint64_t dataType = 0;
  std::uint64_t format = 0;
  std::uint64_t formatNamespace = 0;
  std::uint64_t sourceId = 0;
  std::uint64_t regionId = 0;
  std::uint64_t purposeId = 0;
  onegen::Frame::ReportedLayout reported;
  bool isJpegPayload = false;
};

[[nodiscard]] PartView viewOf(const onegen::Frame::Part& part, const std::span<const std::uint8_t> payload)
{
  return {payload, part.width, part.height, part.stride, part.data_type, part.data_format,
          part.format_namespace, part.source_id, part.region_id, part.purpose_id, part.reported_layout};
}

/** A buffer without parts, seen as its only part. */
[[nodiscard]] PartView viewOf(const onegen::Frame& source, const std::span<const std::uint8_t> payload)
{
  return {payload, source.width, source.height, source.stride, 0U, source.pixel_format, source.format_namespace,
          0U, 0U, 0U, source.reported_layout, source.payload_type == kPayloadJpeg};
}

/** GenTL 1.6 pp.157-158: a reported source ID identifies pixel-mappable data;
 * a reported region ID additionally identifies one offset/size. Without a region,
 * require the actual AOI offset reports as well. Unknown does not stand for zero.
 * Matching known region IDs can qualify absent offsets on both sides, but never
 * mask contradictory or asymmetric offset reports. */
[[nodiscard]] bool hasGridIdentity(const PartView& part) noexcept
{
  const auto& facts = part.reported;
  return facts.source_id.has_value() && (facts.region_id.has_value()
      || (facts.x_offset.has_value() && facts.y_offset.has_value()));
}

[[nodiscard]] bool isSameGrid(const PartView& a, const PartView& b) noexcept
{
  const auto& af = a.reported;
  const auto& bf = b.reported;
  return hasGridIdentity(a) && hasGridIdentity(b)
      && af.source_id == bf.source_id && af.region_id == bf.region_id
      && af.x_offset == bf.x_offset && af.y_offset == bf.y_offset
      && a.width == b.width && a.height == b.height;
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

/** How a part is declared in the frame. */
struct Component
{
  GraphicsSampleComponentLayout layout;
  std::vector<GraphicsSamplePartSource> parts;
  GraphicsChannelLayout channels;
  GraphicsRegisteredFormatKind kind = GraphicsRegisteredFormatKind::Data;
  /** The samples are words, and the producer does not report their byte order. */
  bool isByteOrderAssumed = false;

  [[nodiscard]] bool isReadable() const noexcept { return !channels.channels.empty() && channels.problem == nullptr; }
  [[nodiscard]] bool isEncoded() const noexcept
  {
    return layout.parts.front().kind == GraphicsSampleStorageKind::Encoded;
  }
  [[nodiscard]] std::optional<std::uint32_t> find(const Role role) const noexcept
  {
    const auto index = channels.find(role);
    return index ? std::optional(static_cast<std::uint32_t>(*index)) : std::nullopt;
  }
  [[nodiscard]] bool isImage() const noexcept
  {
    if (!layout.extent || layout.extent->width > kIntMax || *layout.extent->height > kIntMax) return false;
    if (isEncoded()) return true;
    return isReadable() && channels.channels.size() <= 4U
        && (kind == GraphicsRegisteredFormatKind::Image || kind == GraphicsRegisteredFormatKind::Confidence);
  }
};

/** Declares where the rows and the planes of @p part lie. Notes what contradicts its size. */
void describeRaster(const PartView& part, Component& component, OneGenAnomalies& anomalies)
{
  const auto transport = onegen::transport_image_layout(part.format);
  const std::uint64_t rowBits = std::uint64_t{part.width} * transport.row_bits_per_pixel;
  const std::uint64_t rowBytes = (rowBits + 7U) / 8U;
  const std::uint64_t stride = part.stride ? part.stride : rowBytes;
  if (rowBytes == 0U || stride > (std::numeric_limits<std::uint64_t>::max)() / 64U / part.height)
    return anomalies.add(Anomaly::TooLarge);
  const std::uint64_t planeBytes = stride * part.height;
  const std::uint64_t available = part.payload.size();

  auto& layout = component.layout;
  auto& first = layout.parts.front();
  first.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded, stride * 8U};
  // Rows that end inside a byte are padded, or the next one follows immediately. PFNC (section 6.7) allows both, and no
  // GenTL value names the choice. The size of the image does, except for two or three rows, where the bits that are left
  // over may fit into the last byte.
  const std::uint64_t continuousBytes = (rowBits * part.height + 7U) / 8U;
  if (rowBits % 8U != 0U && part.height > 1U && stride == rowBytes && transport.planes == 1U
      && available == continuousBytes) {
    if (continuousBytes != planeBytes)
      first.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::ImageContinuous, std::nullopt};
    else if (!onegen::coordinate_format(part.format).components) {
      // Showing one of the two would shift samples without a word if the producer meant the other.
      first.raster.reset();
      return anomalies.add(Anomaly::AmbiguousRows);
    }
  }
  else if (stride < rowBytes) anomalies.add(Anomaly::ShortRows);
  else if (available < planeBytes * transport.planes) anomalies.add(Anomaly::MissingBytes);

  // Each plane is a part of its own. What follows the last one stays with it.
  for (std::uint64_t plane = 1U; plane < transport.planes; ++plane) {
    layout.parts.push_back(layout.parts.front());
    component.parts.back().bytes = (std::min)(component.parts.back().bytes,
                                               static_cast<std::size_t>(planeBytes));
    const auto start = plane * planeBytes;
    // Keep each declared position, even when no byte reached the plane.
    component.parts.push_back(start < available
        ? GraphicsSamplePartSource{part.payload.data() + start, static_cast<std::size_t>(available - start)}
        : GraphicsSamplePartSource{nullptr, 0U});
  }
}

/** Declares the reported facts and the received bytes of a part. What is not known stays unknown. */
[[nodiscard]] Component describe(const PartView& part, const std::uint64_t endianness, OneGenAnomalies& anomalies)
{
  const auto& facts = part.reported;
  Component component;
  component.parts.push_back({part.payload.data(), part.payload.size()});
  auto& layout = component.layout;
  if (facts.format)
    layout.format = GraphicsFormatIdentity{GraphicsFormatAuthority::GenTL, *facts.format, facts.format_namespace, {}};
  layout.source.sourceId = facts.source_id;
  layout.source.regionId = facts.region_id;
  layout.source.purposeId = facts.purpose_id;
  auto& first = layout.parts.emplace_back();
  first.source.partType = facts.part_type;
  first.source.reportedWidth = facts.width;
  first.source.reportedHeight = facts.height;
  first.source.reportedDeliveredHeight = facts.delivered_height;
  first.source.reportedXOffset = facts.x_offset;
  first.source.reportedYOffset = facts.y_offset;
  first.source.reportedXPadding = facts.x_padding;
  first.source.reportedYPadding = facts.y_padding;

  if (part.isJpegPayload || part.dataType == kPartJpeg) {
    // GenTL compressed JPEG payload/part codes are standard transport identities,
    // not PFNC pixel formats. Preserve a separate actually reported logical format.
    first.encoding = part.isJpegPayload
        ? GraphicsFormatIdentity{GraphicsFormatAuthority::GenTLPayloadType, kPayloadJpeg, std::nullopt, {}}
        : GraphicsFormatIdentity{GraphicsFormatAuthority::GenTLPartDataType, kPartJpeg, std::nullopt, {}};
    first.kind = GraphicsSampleStorageKind::Encoded;
    first.byteOrder = GraphicsSampleByteOrder::NotApplicable;
    first.bitOrder = GraphicsSampleBitOrder::NotApplicable;
    // Feature-derived or otherwise fitted Width/Height are not a report about this compressed image.
    if (facts.width && *facts.width && facts.height && *facts.height) {
      layout.extent = GraphicsSampleExtent{*facts.width, *facts.height};
      first.extent = layout.extent;
    }
    return component;
  }

  first.byteOrder = endianness == 1U ? GraphicsSampleByteOrder::LittleEndian
      : endianness == 2U ? GraphicsSampleByteOrder::BigEndian : GraphicsSampleByteOrder::Unspecified;
  if (part.width && part.height) {
    layout.extent = GraphicsSampleExtent{part.width, part.height};
    first.extent = layout.extent;
    first.kind = GraphicsSampleStorageKind::Raster;
  }
  const auto* const standard = reportedStandard(facts);
  if (standard == nullptr) {
    anomalies.add(Anomaly::UnknownFormat);
    return component;
  }
  component.kind = standard->kind;
  // A format that GigE Vision shares with PFNC is described there.
  if (facts.format_namespace == 1U && standard->authority == GraphicsFormatAuthority::Pfnc)
    layout.standardLayoutFormat = GraphicsFormatIdentity{GraphicsFormatAuthority::Pfnc, standard->code, std::nullopt, {}};
  if (!layout.extent || part.width > kIntMax || part.height > kIntMax) {
    anomalies.add(Anomaly::InvalidSize);
    return component;
  }
  const auto noted = anomalies.total();
  const auto reported = first.byteOrder;
  describeRaster(part, component, anomalies); // Adds the planes to layout.parts, which ends the life of `first`.

  // Only words have a byte order. PFNC does not define one, so without a report it is assumed to be the one of this
  // computer, and the frame says so.
  for (auto& plane : layout.parts) plane.byteOrder = GraphicsSampleByteOrder::LittleEndian;
  component.channels = graphicsChannelLayout(layout);
  const auto& channels = component.channels.channels;
  const bool hasWords = !channels.empty() && channels.front().position && channels.front().position->wordBits > 8U;
  const auto order = component.channels.problem != nullptr && !hasWords ? reported
      : !hasWords ? GraphicsSampleByteOrder::NotApplicable
      : reported != GraphicsSampleByteOrder::Unspecified ? reported
      : std::endian::native == std::endian::big ? GraphicsSampleByteOrder::BigEndian
                                                : GraphicsSampleByteOrder::LittleEndian;
  for (auto& plane : layout.parts) plane.byteOrder = order;
  component.isByteOrderAssumed = hasWords && reported == GraphicsSampleByteOrder::Unspecified;
  if (hasWords && endianness > 2U) anomalies.add(Anomaly::ByteOrder);

  if (component.channels.problem != nullptr && anomalies.total() == noted)
    anomalies.add(Anomaly::UnknownFormat);
  return component;
}

/** A coordinate of a Range: a channel of a part. */
struct Axis
{
  std::size_t part = 0;
  std::uint32_t channel = 0;
};

/** A Range and where its samples come from. */
struct RangePlan
{
  /** A, B and C. The scan geometry describes an axis without samples. */
  std::array<std::optional<Axis>, 3> axes;
  const Geometry* geometry = nullptr;
  int width = 0;
  int height = 0;
  /** The scalar values have no calibration. */
  bool isNative = false;
  bool isDisparity = false;
  bool isSpherical = false;
  bool isCylindrical = false;
  /** Columns and rows have a pitch in X and Y. */
  bool isRectified = false;
  GraphicsLengthUnit unit = GraphicsLengthUnit::Millimeter;
  /** From the unit of the geometry to `unit`. */
  double unitScale = 1.0;

  [[nodiscard]] bool isComputed() const noexcept { return isDisparity || isSpherical || isCylindrical; }
  [[nodiscard]] bool hasExplicitXY() const noexcept
  {
    return axes[0] || isSpherical || isCylindrical
        || (isDisparity && std::isfinite(geometry->principal_u) && std::isfinite(geometry->principal_v));
  }
  /** A and C without samples of B: B is a linear function of the row. */
  [[nodiscard]] bool isProfile() const noexcept { return axes[0] && !axes[1]; }
  /** The Range needs a field with the numbers of the rows. Calculated coordinates already contain them. */
  [[nodiscard]] bool hasRowAxis() const noexcept { return isProfile() && !isComputed(); }
};

[[nodiscard]] std::string lower(std::string value)
{
  for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

/** SFNC Scan3dBaseline uses metres unless the producer explicitly declares another length unit. */
[[nodiscard]] std::optional<double> baselineMillimeters(const Geometry& geometry)
{
  const auto unit = lower(geometry.baseline_unit);
  if (unit.empty() || unit == "meter" || unit == "metre" || unit == "m") return 1000.0;
  if (unit == "millimeter" || unit == "millimetre" || unit == "mm") return 1.0;
  if (unit == "micrometer" || unit == "micrometre" || unit == "um" || unit == "µm") return 0.001;
  if (unit == "nanometer" || unit == "nanometre" || unit == "nm") return 0.000001;
  if (unit == "inch" || unit == "in") return 25.4;
  return std::nullopt;
}

/** Preserve the reported interpretation separately from any derived physical Range. */
void stampScan3dFacts(GraphicsCaptureInfo& capture, const Geometry& geometry)
{
  auto& attrs = capture.attributes;
  if (!geometry.output_mode.empty()) attrs.setText("GenICam.Scan3dOutputMode", geometry.output_mode);
  if (!geometry.coordinate_system.empty()) attrs.setText("GenICam.Scan3dCoordinateSystem", geometry.coordinate_system);
  if (!geometry.distance_unit.empty()) attrs.setText("GenICam.Scan3dDistanceUnit", geometry.distance_unit);
  // A/B keys describe only independent observed facts, even when a physical
  // transform could not be completed. Do not report fitted defaults as facts.
  for (std::size_t axis = 0; axis < 2; ++axis) {
    const auto& report = geometry.reported_ab[axis];
    const std::string prefix = axis == 0 ? "GenICam.Scan3dCoordinateA." : "GenICam.Scan3dCoordinateB.";
    if (report.scale && std::isfinite(*report.scale)) attrs.setReal(prefix + "Scale", *report.scale);
    if (report.offset && std::isfinite(*report.offset)) attrs.setReal(prefix + "Offset", *report.offset);
    if (report.invalid_enabled) attrs.setBoolean(prefix + "InvalidFlag", *report.invalid_enabled);
    if (report.invalid_value && std::isfinite(*report.invalid_value)) attrs.setReal(prefix + "InvalidValue", *report.invalid_value);
  }
  // Actual independent C reports win even when the complete transform is unusable.
  // Caller-supplied usable calibration still describes its known C values.
  if (geometry.reported_c_scale && std::isfinite(*geometry.reported_c_scale))
    attrs.setReal("GenICam.Scan3dCoordinateC.Scale", *geometry.reported_c_scale);
  else if (geometry.calibrated_axes[2] && std::isfinite(geometry.scale[2]))
    attrs.setReal("GenICam.Scan3dCoordinateC.Scale", geometry.scale[2]);
  if (geometry.reported_c_offset && std::isfinite(*geometry.reported_c_offset))
    attrs.setReal("GenICam.Scan3dCoordinateC.Offset", *geometry.reported_c_offset);
  else if (geometry.calibrated_axes[2] && std::isfinite(geometry.offset[2]))
    attrs.setReal("GenICam.Scan3dCoordinateC.Offset", geometry.offset[2]);
  if (geometry.reported_c_invalid_enabled)
    attrs.setBoolean("GenICam.Scan3dCoordinateC.InvalidFlag", *geometry.reported_c_invalid_enabled);
  if (geometry.reported_c_invalid_value && std::isfinite(*geometry.reported_c_invalid_value))
    attrs.setReal("GenICam.Scan3dCoordinateC.InvalidValue", *geometry.reported_c_invalid_value);
  else if (geometry.invalid_enabled[2] && std::isfinite(geometry.invalid_value[2]))
    attrs.setReal("GenICam.Scan3dCoordinateC.InvalidValue", geometry.invalid_value[2]);
  if (std::isfinite(geometry.focal_length)) attrs.setReal("GenICam.Scan3dFocalLength", geometry.focal_length, "Pixel");
  if (std::isfinite(geometry.baseline)) {
    attrs.setReal("GenICam.Scan3dBaseline", geometry.baseline, geometry.baseline_unit);
    if (!geometry.baseline_unit.empty()) attrs.setText("GenICam.Scan3dBaselineUnit", geometry.baseline_unit);
  }
  if (std::isfinite(geometry.principal_u)) attrs.setReal("GenICam.Scan3dPrincipalPointU", geometry.principal_u, "Pixel");
  if (std::isfinite(geometry.principal_v)) attrs.setReal("GenICam.Scan3dPrincipalPointV", geometry.principal_v, "Pixel");
}

/**
 * Interprets the scan geometry for the given axes. Scalar values without a usable calibration remain a height map on
 * the pixel grid. Several coordinates without one cannot be placed in space, so they give no Range.
 */
[[nodiscard]] std::optional<RangePlan> planRange(const onegen::Frame& source, const PartView& part,
                                                 const std::array<std::optional<Axis>, 3>& axes,
                                                 OneGenAnomalies& anomalies)
{
  static const Geometry kUncalibrated = [] {
    Geometry geometry;
    geometry.output_mode = "UncalibratedC";
    return geometry;
  }();
  if (part.height > kIntMax / part.width) {
    anomalies.add(Anomaly::TooLarge);
    return std::nullopt;
  }
  const bool isScalar = !axes[0];
  if (!source.scan3d_geometry && !isScalar) {
    anomalies.add(Anomaly::MissingCalibration);
    return std::nullopt;
  }
  RangePlan plan;
  plan.axes = axes;
  plan.width = static_cast<int>(part.width);
  plan.height = static_cast<int>(part.height);
  plan.geometry = source.scan3d_geometry ? &*source.scan3d_geometry : &kUncalibrated;
  const auto& geometry = *plan.geometry;
  const auto& mode = geometry.output_mode;
  plan.isNative = mode == "UncalibratedC";
  const bool isKnownMode = isScalar
      ? mode.empty() || mode == "CalibratedC" || mode == "RectifiedC" || mode == "DisparityC" || plan.isNative
      : axes[1] ? mode.empty() || mode == "CalibratedABC_Grid" || mode == "CalibratedABC_PointCloud"
                : mode == "CalibratedAC" || mode == "RectifiedAC";
  if (!isKnownMode) {
    anomalies.add(Anomaly::UnsupportedGeometry);
    // In particular, Linescan modes need capture-specific encoder positions.
    // Preserve an original scalar view, or only the original multiaxis part.
    if (!isScalar) return std::nullopt;
    plan.isNative = true;
  }
  plan.isRectified = isScalar && mode == "RectifiedC";

  const auto& system = geometry.coordinate_system;
  if (!plan.isNative && !system.empty() && system != "Cartesian") {
    const bool isPolar = system == "Spherical" || system == "Cylindrical";
    if (isPolar && (!isScalar || plan.isRectified)) {
      plan.isSpherical = system == "Spherical";
      plan.isCylindrical = !plan.isSpherical;
    }
    else {
      anomalies.add(Anomaly::UnsupportedGeometry);
      if (!isScalar) return std::nullopt;
      plan.isNative = true;
      plan.isRectified = false;
    }
  }
  if (isScalar && mode == "DisparityC" && !plan.isNative) {
    if (!std::isfinite(geometry.focal_length) || geometry.focal_length <= 0.0
        || !std::isfinite(geometry.baseline) || geometry.baseline <= 0.0) {
      anomalies.add(Anomaly::InvalidCalibration);
      plan.isNative = true;
    } else {
      const auto unit = baselineMillimeters(geometry);
      if (lower(geometry.distance_unit) != "pixel" || !unit) {
        anomalies.add(Anomaly::UnsupportedUnit);
        plan.isNative = true;
      } else {
        plan.isDisparity = true;
        plan.unit = GraphicsLengthUnit::Millimeter;
        plan.unitScale = *unit;
      }
    }
  }

  bool isCalibrated = true;
  // SFNC CalibratedC guarantees calibrated C only, even if A/B nodes exist.
  // A scale of 0 would give every sample the same value, so it is no calibration. Only the rows of a profile can have it,
  // because the device can stand still between them.
  for (std::size_t axis = isScalar && !plan.isRectified ? 2U : 0U; axis < 3U; ++axis)
    isCalibrated = isCalibrated && geometry.calibrated_axes[axis] && std::isfinite(geometry.scale[axis])
        && (geometry.scale[axis] != 0.0 || (axis == 1U && plan.isProfile())) && std::isfinite(geometry.offset[axis]);
  if (!plan.isNative && !isCalibrated) {
    anomalies.add(Anomaly::InvalidCalibration);
    if (!isScalar) return std::nullopt;
    plan.isNative = true;
    plan.isDisparity = plan.isSpherical = plan.isCylindrical = plan.isRectified = false;
  }

  if (plan.isNative) {
    plan.unit = GraphicsLengthUnit::Unspecified;
    plan.unitScale = 1.0; // Do not retain a candidate depth conversion after fallback.
    return plan;
  }
  if (plan.isDisparity) return plan; // Depth has baseline length units, not the disparity pixel unit.
  const auto unit = lower(geometry.distance_unit);
  if (unit == "micrometer" || unit == "um") plan.unit = GraphicsLengthUnit::Micrometer;
  else if (unit == "nanometer" || unit == "nm") plan.unit = GraphicsLengthUnit::Nanometer;
  else if (unit == "meter" || unit == "m") plan.unitScale = 1000.0;
  else if (unit == "inch" || unit == "in") plan.unitScale = 25.4;
  else if (unit != "millimeter" && unit != "mm") {
    plan.unit = GraphicsLengthUnit::Unspecified;
    anomalies.add(Anomaly::UnsupportedUnit);
  }
  return plan;
}

/** The axes of a part that holds one or several coordinates of each point. */
[[nodiscard]] std::array<std::optional<Axis>, 3> axesOf(const Component& component, const std::size_t part)
{
  std::array<std::optional<Axis>, 3> axes;
  const std::array<Role, 3> roles{Role::CoordinateA, Role::CoordinateB, Role::CoordinateC};
  for (std::size_t axis = 0; axis < axes.size(); ++axis)
    if (const auto channel = component.find(roles[axis])) axes[axis] = Axis{part, *channel};
  return axes;
}

/** The Range of a part whose format has coordinates, whether the producer labels the part 3D, 2D, or unknown. */
[[nodiscard]] std::optional<RangePlan> planRange(const onegen::Frame& source, const PartView& part,
                                                 const Component& component, const std::size_t index,
                                                 OneGenAnomalies& anomalies)
{
  const bool canBeRange = is3dPart(part.dataType) || part.dataType == kPart2dImage || part.dataType == 0U;
  if (!canBeRange || !component.isReadable()) return std::nullopt;
  const auto axes = axesOf(component, index);
  if (!axes[2]) return std::nullopt;
  return planRange(source, part, axes, anomalies);
}

/** Coord3D formats of the separate planes of one image: A, B and C. */
constexpr std::array<std::array<std::uint64_t, 3>, 6> kPlaneFormats{{
    {0x010800af, 0x010800b0, 0x010800b1},
    {0x011000b6, 0x011000b7, 0x011000b8},
    {0x012000bd, 0x012000be, 0x012000bf},
    {0x01400126, 0x01400127, 0x01400128},
    {0x010a00d5, 0x010a00d6, 0x010a00d7},
    {0x010c00d8, 0x010c00d9, 0x010c00da},
}};

/** Finds the A, B and C planes that belong together, each a part of its own. Other planes stay on their own. */
[[nodiscard]] std::vector<std::array<std::size_t, 3>> findPlaneGroups(
    const std::vector<PartView>& parts, const std::vector<Component>& components, OneGenAnomalies& anomalies)
{
  std::vector<std::array<std::size_t, 3>> groups;
  bool isMissingFirstAxis = false;
  for (const auto& formats : kPlaneFormats) {
    for (std::size_t base = 0; base < parts.size(); ++base) {
      if (!is3dPart(parts[base].dataType) || components[base].parts.empty()) continue;
      const auto baseFormat = std::find(formats.begin(), formats.end(), parts[base].format);
      if (baseFormat == formats.end()) continue;
      std::array<std::size_t, 3> planes{};
      std::array<std::size_t, 3> found{};
      bool isFirstOfGroup = true;
      for (std::size_t index = 0; index < parts.size(); ++index) {
        const auto format = std::find(formats.begin(), formats.end(), parts[index].format);
        if (format == formats.end() || !is3dPart(parts[index].dataType) || !isSameGrid(parts[base], parts[index])
            || parts[index].formatNamespace != parts[base].formatNamespace || components[index].parts.empty()) continue;
        const auto axis = static_cast<std::size_t>(format - formats.begin());
        if (axis == 0U && index < base) isFirstOfGroup = false;
        planes[axis] = index;
        ++found[axis];
      }
      if (baseFormat != formats.begin()) {
        // Without A, only matching B and C imply a group.
        if (!found[0] && found[1] && found[2]) isMissingFirstAxis = true;
      }
      else if (found == std::array<std::size_t, 3>{1U, 1U, 1U}) groups.push_back(planes);
      else if ((std::max)({found[0], found[1], found[2]}) > 1U) {
        if (isFirstOfGroup) anomalies.add(Anomaly::DuplicateAxis);
      }
      else anomalies.add(Anomaly::MissingAxis);
    }
  }
  if (isMissingFirstAxis) anomalies.add(Anomaly::MissingAxis);
  std::sort(groups.begin(), groups.end());
  return groups;
}

/** The calibrated values of an axis, without the conversion to the unit of the Range. */
[[nodiscard]] GraphicsField fieldOf(const RangePlan& plan, const std::size_t axis, GraphicsChannelRef samples)
{
  GraphicsField field;
  field.samples = std::move(samples);
  if (!plan.isNative) {
    field.scale = plan.geometry->scale[axis];
    field.offset = plan.geometry->offset[axis];
  }
  if (plan.geometry->invalid_enabled[axis]) field.invalidValue = plan.geometry->invalid_value[axis];
  return field;
}

/** Reads the coordinates of a Range that has to be calculated, from the received bytes. */
class AxisReader
{
public:
  AxisReader(const RangePlan& plan, const std::vector<Component>& components) : m_plan(plan)
  {
    for (std::size_t axis = 0; axis < 3U; ++axis) {
      if (!plan.axes[axis]) continue;
      const auto& [part, channel] = *plan.axes[axis];
      m_readers[axis] = readGraphicsSamples(components[part].layout, components[part].parts, channel);
      m_rows[axis].resize(static_cast<std::size_t>(plan.width));
    }
  }

  void beginRow(const int row)
  {
    m_row = row;
    for (std::size_t axis = 0; axis < 3U; ++axis)
      if (m_plan.axes[axis]
          && !(m_readers[axis] && m_readers[axis].readRow(row, 0, m_rows[axis].data(), m_plan.width)))
        std::fill(m_rows[axis].begin(), m_rows[axis].end(), std::numeric_limits<double>::quiet_NaN());
  }

  /** The calibrated value, or NaN. An axis without samples counts columns or rows. */
  [[nodiscard]] double operator()(const std::size_t axis, const int column) const noexcept
  {
    const auto& geometry = *m_plan.geometry;
    double stored = axis == 0U ? column : m_row;
    if (m_plan.axes[axis]) {
      stored = m_rows[axis].empty() ? std::numeric_limits<double>::quiet_NaN()
                                    : m_rows[axis][static_cast<std::size_t>(column)];
      if (geometry.invalid_enabled[axis] && stored == geometry.invalid_value[axis])
        return std::numeric_limits<double>::quiet_NaN();
    }
    return stored * geometry.scale[axis] + geometry.offset[axis];
  }

private:
  const RangePlan& m_plan;
  std::array<GraphicsChannelReader, 3> m_readers;
  std::array<std::vector<double>, 3> m_rows;
  int m_row = 0;
};

using FloatSamples = GraphicsFrameBuilder::Samples<float>;

/** Calculates depth from disparity, or points from angles and a distance. An invalid point is NaN. */
void compute(const RangePlan& plan, const std::vector<Component>& components, const std::optional<FloatSamples>& xs,
             const std::optional<FloatSamples>& ys, const FloatSamples& zs)
{
  if (zs.data() == nullptr) return; // No memory; publish() returns the reason.
  const auto& geometry = *plan.geometry;
  AxisReader read(plan, components);
  for (int row = 0; row < plan.height; ++row) {
    read.beginRow(row);
    float* const x = xs ? xs->row(row) : nullptr;
    float* const y = ys ? ys->row(row) : nullptr;
    float* const z = zs.row(row);
    for (int column = 0; column < plan.width; ++column) {
      std::array<double, 3> point{};
      if (plan.isDisparity) {
        const double disparity = read(2U, column);
        point[2] = disparity == 0.0 ? std::numeric_limits<double>::quiet_NaN()
                                    : geometry.baseline * geometry.focal_length / disparity;
        if (x != nullptr) {
          point[0] = (column - geometry.principal_u) * point[2] / geometry.focal_length;
          point[1] = (row - geometry.principal_v) * point[2] / geometry.focal_length;
        }
      } else {
        const double theta = read(0U, column);
        const double second = read(1U, column);
        const double rho = read(2U, column);
        if (plan.isSpherical)
          point = {rho * std::sin(second) * std::cos(theta), rho * std::sin(second) * std::sin(theta),
                   rho * std::cos(second)};
        else point = {rho * std::cos(theta), second, rho * std::sin(theta)};
      }
      bool isValid = true;
      std::array<float, 3> stored{};
      for (std::size_t axis = 0; axis < 3U; ++axis) {
        stored[axis] = static_cast<float>(point[axis] * plan.unitScale);
        isValid = isValid && std::isfinite(stored[axis]);
      }
      if (!isValid) stored.fill(std::numeric_limits<float>::quiet_NaN());
      if (x != nullptr) x[column] = stored[0];
      if (y != nullptr) y[column] = stored[1];
      z[column] = stored[2];
    }
  }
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
[[nodiscard]] GraphicsCaptureInfo captureOf(const onegen::Frame& source, const GraphicsCamera& camera)
{
  GraphicsCaptureInfo capture;
  capture.time = captureTimeOf(source);
  capture.camera = camera;
  if (source.exposure_time_us)
    capture.attributes.setReal(GraphicsAttributeName::ExposureTime, *source.exposure_time_us, "us");
  if (source.reported_layout.pixel_endianness)
    capture.attributes.setInteger("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS",
                                  static_cast<std::int64_t>(*source.reported_layout.pixel_endianness));
  const auto& buffer = source.buffer_info;
  if (!buffer.incomplete) return capture;
  capture.attributes.setBoolean("incomplete", true);
  if (buffer.size_filled_present || buffer.size_filled)
    capture.attributes.setInteger("receivedBytes", static_cast<std::int64_t>(buffer.size_filled), "B");
  if (buffer.data_size_present || buffer.data_size)
    capture.attributes.setInteger("expectedBytes", static_cast<std::int64_t>(buffer.data_size), "B");
  return capture;
}

/** Builds the frame of one buffer. The builder decides where samples lie; this only declares them. */
class FrameWriter
{
public:
  /** Without @p isMultipart the only part is the whole buffer, whose resources have no group. */
  FrameWriter(GraphicsFrameBuilder& builder, const onegen::Frame& source, std::vector<PartView> parts,
              const bool isMultipart, const GraphicsCamera& camera)
      : m_builder(builder), m_source(source), m_parts(std::move(parts)), m_isMultipart(isMultipart),
        m_capture(captureOf(source, camera)), m_isShown(m_parts.size(), false)
  {
    if (source.scan3d_geometry) stampScan3dFacts(m_capture, *source.scan3d_geometry);
  }

  [[nodiscard]] OneGenConversion write()
  {
    noteBuffer();
    if (!addComponents()) return std::move(m_result);
    for (const auto& planes : findPlaneGroups(m_parts, m_components, m_result.anomalies)) addPlanarRange(planes);
    for (std::size_t index = 0; index < m_parts.size(); ++index)
      if (!m_isShown[index] && m_sources[index])
        if (const auto plan = planRange(m_source, m_parts[index], m_components[index], index, m_result.anomalies))
          addRange(*plan, index);
    addImages();
    fillCalculated();

    numberFrame(m_builder.metadata(), m_source);
    m_result.frame = m_builder.publish();
    if (!m_result.frame) m_result.rejection.clear();
    return std::move(m_result);
  }

private:
  void noteBuffer()
  {
    for (auto repaired = m_source.buffer_info.repaired; repaired != 0U; repaired &= repaired - 1U)
      m_result.anomalies.add(Anomaly::BufferRepaired);
    const auto type = m_source.payload_type;
    if (!m_isMultipart && type != 0U && type != 1U && type != 4U && type != kPayloadJpeg)
      m_result.anomalies.add(Anomaly::UnknownPayload);
  }

  /** Adds the received bytes of every part. False if there are none. */
  bool addComponents()
  {
    bool hasBytes = false;
    m_components.resize(m_parts.size());
    m_sources.resize(m_parts.size());
    for (std::size_t index = 0; index < m_parts.size(); ++index) {
      const auto& part = m_parts[index];
      if (part.payload.empty()) {
        noteMissingPart(index);
        if (m_isMultipart) retainMissingPartFacts(index);
        continue;
      }
      hasBytes = true;
      auto& component = m_components[index];
      component = describe(part, m_source.pixel_endianness, m_result.anomalies);
      m_sources[index] = m_builder.addSourceComponent(
          "source." + std::to_string(index), component.layout, component.parts,
          m_isMultipart ? "Original Part " + std::to_string(index + 1U) : "Original Source", groupOf(index));
      m_sources[index]->capture() = captureFor(index);
    }
    if (!hasBytes) m_result.rejection = m_isMultipart ? "multipart payload has no part with data" : "empty payload";
    return hasBytes;
  }

  /** What is known about the capture, and what the samples of this part had to be assumed to be. */
  [[nodiscard]] GraphicsCaptureInfo captureFor(const std::size_t index) const
  {
    GraphicsCaptureInfo capture = m_capture;
    noteAssumptions(capture, index);
    return capture;
  }

  void noteAssumptions(GraphicsCaptureInfo& capture, const std::size_t part) const
  {
    if (m_components[part].isByteOrderAssumed) capture.attributes.setBoolean("byteOrderAssumed", true);
  }

  /** The SDK cannot publish a separate entirely empty source component. Keep its actual
   * reported GenTL descriptor on the frame instead; the ordinal is the producer's
   * part index, not the index of a surviving image or resource. No sample is invented. */
  void retainMissingPartFacts(const std::size_t index)
  {
    auto& attributes = m_builder.metadata().attributes;
    constexpr auto countName = "GenTL.missingPartDescriptorsOmitted";
    if (attributes.size() >= GraphicsAttributeList::kMaximumCount - 1U) {
      const auto* previous = attributes.find(countName);
      attributes.setInteger(countName, previous ? previous->integer + 1 : 1);
      return;
    }
    const auto& facts = m_parts[index].reported;
    std::ostringstream descriptor;
    descriptor << "retainedBytes=0";
    const auto append = [&](const char* name, const std::optional<std::uint64_t>& value) {
      if (value) descriptor << ';' << name << '=' << *value;
    };
    append("DATA_SIZE", facts.part_data_size);
    append("DATA_TYPE", facts.part_type);
    append("DATA_FORMAT", facts.format);
    append("DATA_FORMAT_NAMESPACE", facts.format_namespace);
    append("WIDTH", facts.width);
    append("HEIGHT", facts.height);
    append("DELIVERED_IMAGEHEIGHT", facts.delivered_height);
    append("XOFFSET", facts.x_offset);
    append("YOFFSET", facts.y_offset);
    append("XPADDING", facts.x_padding);
    append("SOURCE_ID", facts.source_id);
    append("REGION_ID", facts.region_id);
    append("DATA_PURPOSE_ID", facts.purpose_id);
    attributes.setText("GenTL.BUFFER_PART_INFO.missing." + std::to_string(index), descriptor.str());
  }

  void noteMissingPart(const std::size_t index)
  {
    const auto& part = m_parts[index];
    std::ostringstream detail;
    detail << "part=" << index << " type=" << part.dataType << " PFNC=0x" << std::hex << part.format << std::dec
           << " namespace=" << part.formatNamespace << " shape=" << part.width << 'x' << part.height
           << " stride=" << part.stride << " source=" << part.sourceId << " region=" << part.regionId
           << " cause=part has no data";
    if (!m_result.rejection.empty()) m_result.rejection += "; ";
    m_result.rejection += detail.str();
  }

  // Resource identity does not depend on a frame's changing AOI geometry. The
  // viewer group, in contrast, means the same grid and therefore includes it.
  [[nodiscard]] std::string identityOf(const std::size_t index) const
  {
    const auto& facts = m_parts[index].reported;
    if (!facts.source_id) return "part." + std::to_string(index);
    return std::to_string(*facts.source_id) + ":"
        + (facts.region_id ? std::to_string(*facts.region_id) : "unreported");
  }
  [[nodiscard]] std::string groupOf(const std::size_t index) const
  {
    if (!m_isMultipart) return {};
    const auto& part = m_parts[index];
    // An isolated part still has a stable local resource identity, not a claimed shared grid.
    if (!hasGridIdentity(part)) return "part." + std::to_string(index);
    const auto& facts = part.reported;
    std::string group = identityOf(index);
    if (facts.x_offset || facts.y_offset)
      group += ":x" + (facts.x_offset ? std::to_string(*facts.x_offset) : "unreported")
          + ":y" + (facts.y_offset ? std::to_string(*facts.y_offset) : "unreported");
    return group + ":w" + std::to_string(part.width) + ":h" + std::to_string(part.height);
  }
  [[nodiscard]] std::string idOf(const char* const kind, const std::size_t index) const
  {
    return m_isMultipart ? std::string(kind) + "." + identityOf(index) + "." + std::to_string(index) : std::string(kind);
  }
  [[nodiscard]] GraphicsChannelRef channelOf(const Axis& axis) const { return m_sources[axis.part]->channel(axis.channel); }

  void addPlanarRange(const std::array<std::size_t, 3>& planes)
  {
    std::array<std::optional<Axis>, 3> axes;
    for (std::size_t axis = 0; axis < 3U; ++axis) {
      if (!m_components[planes[axis]].isReadable()) return;
      axes[axis] = Axis{planes[axis], 0U};
    }
    for (const auto part : planes) m_isShown[part] = true;
    if (const auto plan = planRange(m_source, m_parts[planes[0]], axes, m_result.anomalies)) addRange(*plan, planes[0]);
  }

  void addRange(const RangePlan& plan, const std::size_t index)
  {
    const auto range = m_builder.addRange(idOf("range", index), plan.width, plan.height, "Range", groupOf(index));
    range.capture() = captureFor(index);
    range->lengthUnit = plan.unit;
    range->sensorType = plan.isNative ? "GenTL 3D (native scalar preview)" : "GenTL 3D";
    if (m_source.frame_id_present) range->frameId = std::to_string(m_source.frame_id);
    const auto& distance = m_components[plan.axes[2]->part].channels.channels[plan.axes[2]->channel];
    const bool disparityInput = plan.geometry->output_mode == "DisparityC"
        || plan.geometry->output_mode == "DisparityC_Linescan";
    range->rangeField = {plan.isDisparity ? "gentl.depth" : disparityInput ? "gentl.disparity" : "gentl.coord3d-c",
        plan.isDisparity ? "Depth" : disparityInput ? "Disparity (native)" :
        plan.isNative ? "Coordinate C (uncalibrated)" : "Coordinate C", "",
        plan.isNative ? MeasurementValueDomain::Native : MeasurementValueDomain::Calibrated,
        MeasurementSampleKind::GridSample, distance.bits};

    const auto& geometry = *plan.geometry;
    if (plan.isComputed()) {
      auto& calculated = m_calculated.emplace_back(CalculatedRange{plan, {}, {}, range.addZ<float>()});
      if (plan.hasExplicitXY()) {
        calculated.x = range.addX<float>();
        calculated.y = range.addY<float>();
      }
      for (const auto& axis : plan.axes) if (axis) addOrigin(range.descriptor(), axis->part);
    } else {
      if (plan.hasExplicitXY()) range->xyCoordinateMode = RangeFrameXYCoordinateMode::ExplicitXY;
      const std::array<GraphicsField*, 3> fields{&range->x, &range->y, &range->z};
      // Rows at the same place have the number 0, because a field cannot have a scale of 0.
      const bool isMoving = geometry.scale[1] != 0.0;
      if (plan.hasRowAxis()) m_rowNumbers.push_back({range.addY<std::uint32_t>(), plan.width, plan.height, isMoving});
      for (std::size_t axis = 0; axis < 3U; ++axis) {
        const bool isRowAxis = axis == 1U && plan.hasRowAxis();
        if (!plan.axes[axis] && !isRowAxis) continue;
        auto& field = *fields[axis];
        field = fieldOf(plan, axis, isRowAxis ? field.samples : channelOf(*plan.axes[axis]));
        if (isRowAxis && !isMoving) field.scale = 1.0;
        field.scale *= plan.unitScale;
        field.offset *= plan.unitScale;
        if (isRowAxis) field.invalidValue.reset();
      }
      if (plan.isRectified) {
        range->xyCoordinateMode = RangeFrameXYCoordinateMode::UniformPhysical;
        range->xScale = geometry.scale[0] * plan.unitScale;
        range->yScale = geometry.scale[1] * plan.unitScale;
        range->xOffset = geometry.offset[0] * plan.unitScale;
        range->yOffset = geometry.offset[1] * plan.unitScale;
      }
    }
    for (const auto& axis : plan.axes) if (axis) noteAssumptions(range.capture(), axis->part);
    m_isShown[index] = true;
    addAuxiliary(range, index);
  }

  static void addOrigin(GraphicsResourceDescriptor& descriptor, const std::size_t part)
  {
    const auto id = "source." + std::to_string(part);
    for (const auto& origin : descriptor.derivedFromSources)
      if (origin.sourceComponentId == id) return;
    descriptor.derivedFromSources.push_back({id, 0U});
  }

  enum class AuxiliaryPurpose { Unspecified, Intensity, Reflectance, Confidence, Other };

  AuxiliaryPurpose auxiliaryPurpose(const PartView& part) const
  {
    if (!part.reported.purpose_id) return AuxiliaryPurpose::Unspecified;
    const auto id = *part.reported.purpose_id;
    // The producer's ComponentSelector/ComponentIDValue snapshot identifies even
    // nonstandard producers. Do not fall back to numeric meanings on an ambiguous map.
    const onegen::Frame::ComponentIdentity* match = nullptr;
    for (const auto& component : m_source.components) {
      if (component.id != id) continue;
      if (match) return AuxiliaryPurpose::Other;
      match = &component;
    }
    if (match) {
      if (match->name == "Intensity") return AuxiliaryPurpose::Intensity;
      if (match->name == "Reflectance") return AuxiliaryPurpose::Reflectance;
      if (match->name == "Confidence") return AuxiliaryPurpose::Confidence;
      return AuxiliaryPurpose::Other;
    }
    // SFNC 2.8 section 4.18 defines fixed ComponentIDValue IDs. Zero is reserved
    // Undefined, not Intensity. The compatibility fallback below is only for a
    // single unambiguous scalar auxiliary on an independently proven grid.
    switch (id) {
    case 0: return AuxiliaryPurpose::Unspecified;
    case 1: return AuxiliaryPurpose::Intensity;
    case 5: return AuxiliaryPurpose::Reflectance;
    case 6: return AuxiliaryPurpose::Confidence;
    default: return AuxiliaryPurpose::Other;
    }
  }

  /** Select a unique auxiliary, not the last scalar encountered in transport order. */
  void addAuxiliary(const GraphicsFrameBuilder::Range& range, const std::size_t rangePart)
  {
    if (!m_isMultipart) return;
    std::optional<std::size_t> intensity, confidence, fallback;
    std::size_t intensityCount = 0, confidenceCount = 0, scalarCount = 0;
    for (std::size_t index = 0; index < m_parts.size(); ++index) {
      const auto& part = m_parts[index];
      const auto& component = m_components[index];
      if ((part.dataType != kPartConfidence && part.dataType != kPart2dImage)
          || !isSameGrid(part, m_parts[rangePart])) continue;
      const auto purpose = auxiliaryPurpose(part);
      const bool singleChannel = component.channels.channels.size() == 1U;
      const bool readable = component.isReadable() && singleChannel && m_sources[index].has_value();
      const auto role = singleChannel ? std::optional<Role>{component.channels.channels.front().role} : std::nullopt;
      const bool confidenceStorage = part.dataType == kPartConfidence || role == Role::Confidence;
      // Even a declared but unreceived or contradictory Intensity part prevents
      // a different purpose from masquerading as that field.
      if (purpose == AuxiliaryPurpose::Intensity) {
        ++intensityCount;
        if (!confidenceStorage && readable && role == Role::Mono) intensity = index;
      }
      if (confidenceStorage || purpose == AuxiliaryPurpose::Confidence) {
        if (purpose == AuxiliaryPurpose::Confidence || purpose == AuxiliaryPurpose::Unspecified) {
          ++confidenceCount;
          if (readable && (role == Role::Mono || role == Role::Confidence)) confidence = index;
        }
        continue;
      }
      // A known multichannel image cannot be a scalar auxiliary. An unknown
      // or unreceived layout, however, does not establish that exclusion.
      if (component.channels.channels.empty() || role == Role::Mono) {
        ++scalarCount;
        if (readable && role == Role::Mono
            && (purpose == AuxiliaryPurpose::Reflectance || purpose == AuxiliaryPurpose::Unspecified))
          fallback = index;
      }
    }
    // SFNC 2.8 section 4.16 explicitly illustrates Range+Confidence+Reflectance.
    // Retain the existing scalar display compatibility for that single auxiliary
    // or a lone unspecified Mono part, but never displace explicit Intensity.
    if (intensityCount == 0 && scalarCount == 1 && fallback) intensity = fallback;
    if (intensity && intensityCount <= 1) {
      range->intensity.samples = m_sources[*intensity]->channel(0U);
      range->intensityField.bitsPerSample = m_components[*intensity].channels.channels.front().bits;
      noteAssumptions(range.capture(), *intensity);
    }
    if (confidence && confidenceCount == 1) {
      range->confidence.samples = m_sources[*confidence]->channel(0U);
      range->confidenceField.bitsPerSample = m_components[*confidence].channels.channels.front().bits;
      noteAssumptions(range.capture(), *confidence);
      m_isShown[*confidence] = true;
    }
  }

  void addImages()
  {
    std::vector<GraphicsFrameBuilder::Image> images;
    for (std::size_t index = 0; index < m_parts.size(); ++index)
      if (m_parts[index].dataType == kPart2dImage)
        if (const auto image = addImage(index)) images.push_back(*image);
    for (std::size_t index = 0; images.size() > 1U && index < images.size(); ++index)
      if (auto& name = images[index].descriptor().displayName; name == "Image")
        name += " " + std::to_string(index + 1U);
    for (std::size_t index = 0; index < m_parts.size(); ++index)
      if (m_parts[index].dataType != kPart2dImage) (void)addImage(index);
  }

  /** Shows a part that no Range uses, if it has samples that make up an image. */
  std::optional<GraphicsFrameBuilder::Image> addImage(const std::size_t index)
  {
    const auto& part = m_parts[index];
    const auto& component = m_components[index];
    if (m_isShown[index] || !m_sources[index]) return std::nullopt;
    if (part.format == kConfidence32f && !component.isEncoded()) {
      addConfidence(index);
      return std::nullopt;
    }
    if (!component.isImage()) return std::nullopt;

    std::string name = component.kind == GraphicsRegisteredFormatKind::Confidence ? "Confidence" : "Image";
    if (m_isMultipart && part.reported.purpose_id) {
      const auto isNamed = [&part](const auto& known) { return known.id == *part.reported.purpose_id && !known.name.empty(); };
      const auto& names = m_source.components;
      if (std::count_if(names.begin(), names.end(), isNamed) == 1)
        name = std::find_if(names.begin(), names.end(), isNamed)->name;
    }
    const auto id = idOf("image", index);
    const auto group = groupOf(index);
    const auto image = m_builder.addImage(id, *m_sources[index], name, group);
    image.capture() = captureFor(index);
    return image;
  }

  /** Confidence without a Range is a preview of its numbers. */
  void addConfidence(const std::size_t index)
  {
    const auto& part = m_parts[index];
    if (!m_components[index].isReadable()) return;
    if (part.height > kIntMax / part.width) return m_result.anomalies.add(Anomaly::TooLarge);
    const auto range = m_builder.addRange(idOf("confidence", index), static_cast<int>(part.width),
                                          static_cast<int>(part.height), "Confidence", groupOf(index));
    range.capture() = captureFor(index);
    range->z.samples = m_sources[index]->channel(0U);
    range->rangeField = {"gentl.confidence", "Confidence", "",
        MeasurementValueDomain::Native, MeasurementSampleKind::GridSample, 32};
    range->sensorType = "GenTL confidence (native scalar preview)";
  }

  /** Writes what the buffer does not contain. All resources are added before. */
  void fillCalculated() const
  {
    for (const auto& range : m_calculated) compute(range.plan, m_components, range.x, range.y, range.z);
    for (const auto& numbers : m_rowNumbers)
      if (numbers.samples.data() != nullptr)
        for (int row = 0; row < numbers.height; ++row)
          std::fill_n(numbers.samples.row(row), numbers.width, numbers.isMoving ? static_cast<std::uint32_t>(row) : 0U);
  }

  struct CalculatedRange
  {
    RangePlan plan;
    std::optional<FloatSamples> x;
    std::optional<FloatSamples> y;
    FloatSamples z;
  };
  /** The number of its row for each sample, or 0 if the device did not move. */
  struct RowNumbers
  {
    GraphicsFrameBuilder::Samples<std::uint32_t> samples;
    int width = 0;
    int height = 0;
    bool isMoving = true;
  };

  GraphicsFrameBuilder& m_builder;
  const onegen::Frame& m_source;
  std::vector<PartView> m_parts;
  bool m_isMultipart = false;
  GraphicsCaptureInfo m_capture;
  OneGenConversion m_result;
  /** One for each part. A part without bytes has none. */
  std::vector<Component> m_components;
  std::vector<std::optional<GraphicsFrameBuilder::SourceComponent>> m_sources;
  /** Parts that a Range already shows. */
  std::vector<bool> m_isShown;
  std::vector<CalculatedRange> m_calculated;
  std::vector<RowNumbers> m_rowNumbers;
};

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
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const std::span<const std::uint8_t> payload,
    const std::vector<OneGenPartView>& parts, const GraphicsCamera& camera)
{
  if (parts.empty() && source.payload_type == 4U && !source.buffer_info.image_present) {
    OneGenConversion conversion;
    conversion.anomalies.add(Anomaly::NoImage);
    conversion.rejection = "chunk payload contains no image";
    return conversion;
  }
  std::vector<PartView> views;
  if (parts.empty()) views.push_back(viewOf(source, payload));
  for (const auto& part : parts) views.push_back(viewOf(*part.metadata, {part.data, part.data ? part.size : 0U}));
  return FrameWriter(builder, source, std::move(views), !parts.empty(), camera).write();
}

OneGenConversion oneGenFillFrame(
    GraphicsFrameBuilder& builder, const onegen::Frame& source, const GraphicsCamera& camera)
{
  std::vector<OneGenPartView> parts;
  parts.reserve(source.parts.size());
  for (const auto& part : source.parts) parts.push_back({&part, part.payload.data(), part.payload.size()});
  return oneGenFillFrame(builder, source, source.payload, parts, camera);
}

bool oneGenNeedsOnlyItsBytes(const onegen::Frame& source, const std::span<const std::uint8_t> payload)
{
  if (payload.empty()) return true;
  OneGenAnomalies ignored;
  const auto part = viewOf(source, payload);
  const auto component = describe(part, source.pixel_endianness, ignored);
  const auto range = planRange(source, part, component, 0U, ignored);
  return !range || (!range->isComputed() && !range->hasRowAxis());
}
