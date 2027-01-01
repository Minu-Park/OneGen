#pragma once

#include "OneGenNode.h"
#include "OneGenTypes.h"
#include "OneGenError.h"
#include <cmath>

namespace onegen {

/** Fill a chunk's missing calibration axes from a compatible acquisition snapshot. */
inline void merge_scan3d_baseline_axes(Frame::Scan3dGeometry& geometry, const Frame::Scan3dGeometry& baseline)
{
  if (geometry.distance_unit != baseline.distance_unit || geometry.output_mode != baseline.output_mode
      || geometry.coordinate_system != baseline.coordinate_system) return;
  for (std::size_t axis = 0; axis < 3; ++axis) {
    if (!geometry.calibrated_axes[axis] && baseline.calibrated_axes[axis]) {
      // A partial capture report must never be hidden behind an old compatible-mode
      // snapshot. Fill a missing axis only when all observed values agree.
      const auto report = geometry.axis_report(axis);
      const auto agrees = [](double left, double right) {
        return left == right || (std::isnan(left) && std::isnan(right));
      };
      if ((report.scale && !agrees(*report.scale, baseline.scale[axis]))
          || (report.offset && !agrees(*report.offset, baseline.offset[axis]))
          || (report.invalid_enabled && *report.invalid_enabled != baseline.invalid_enabled[axis])
          || (report.invalid_enabled.value_or(false) && !report.invalid_value)
          || (baseline.invalid_enabled[axis] && report.invalid_value
              && !agrees(*report.invalid_value, baseline.invalid_value[axis]))) continue;
      geometry.scale[axis] = baseline.scale[axis];
      geometry.offset[axis] = baseline.offset[axis];
      geometry.invalid_enabled[axis] = baseline.invalid_enabled[axis];
      geometry.invalid_value[axis] = baseline.invalid_value[axis];
      geometry.calibrated_axes[axis] = true;
    }
  }
}

/** Read SFNC calibration without inventing axes; restore a writable coordinate selector. */
inline std::optional<Frame::Scan3dGeometry> read_scan3d_geometry(
    NodeMap& features, std::string_view prefix,
    const Frame::Scan3dGeometry* baseline = nullptr)
{
  const auto named = [prefix](const char* suffix) { return std::string(prefix) + suffix; };
  auto selector = features.find(named("Scan3dCoordinateSelector"));
  auto scale = features.find(named("Scan3dCoordinateScale"));
  auto offset = features.find(named("Scan3dCoordinateOffset"));
  auto flag = features.find(named("Scan3dInvalidDataFlag"));
  auto invalid = features.find(named("Scan3dInvalidDataValue"));
  const auto text = [&](const char* suffix) {
    auto node = features.find(named(suffix));
    if (!node.is_readable()) return std::string{};
    try { return node.kind() == NodeKind::Enumeration ? node.get_enum() : node.get_string(); }
    catch (...) { return std::string{}; }
  };
  Frame::Scan3dGeometry geometry;
  geometry.calibrated_axes.fill(false);
  geometry.output_mode = text("Scan3dOutputMode");
  geometry.coordinate_system = text("Scan3dCoordinateSystem");
  geometry.distance_unit = text("Scan3dDistanceUnit");
  const bool reportedText = !geometry.output_mode.empty() || !geometry.coordinate_system.empty()
      || !geometry.distance_unit.empty();
  if (baseline) {
    if (geometry.output_mode.empty()) geometry.output_mode = baseline->output_mode;
    if (geometry.coordinate_system.empty()) geometry.coordinate_system = baseline->coordinate_system;
    if (geometry.distance_unit.empty()) geometry.distance_unit = baseline->distance_unit;
  }
  const auto optional_float = [&](const char* suffix, double& destination) {
    auto node = features.find(named(suffix));
    if (!node.is_readable()) return;
    try { destination = node.get_float(); } catch (...) {}
  };
  optional_float("Scan3dFocalLength", geometry.focal_length);
  optional_float("Scan3dBaseline", geometry.baseline);
  if (std::isfinite(geometry.baseline)) {
    try { geometry.baseline_unit = features.find(named("Scan3dBaseline")).unit(); } catch (...) {}
  }
  optional_float("Scan3dPrincipalPointU", geometry.principal_u);
  optional_float("Scan3dPrincipalPointV", geometry.principal_v);
  const bool reportedFacts = reportedText || std::isfinite(geometry.focal_length)
      || std::isfinite(geometry.baseline) || std::isfinite(geometry.principal_u)
      || std::isfinite(geometry.principal_v);
  if (baseline) {
    if (!std::isfinite(geometry.focal_length)) geometry.focal_length = baseline->focal_length;
    if (!std::isfinite(geometry.baseline)) {
      geometry.baseline = baseline->baseline;
      geometry.baseline_unit = baseline->baseline_unit;
    }
    if (!std::isfinite(geometry.principal_u)) geometry.principal_u = baseline->principal_u;
    if (!std::isfinite(geometry.principal_v)) geometry.principal_v = baseline->principal_v;
  }
  // A capture can report useful interpretation/stereo facts without the complete
  // calibration required to build a metric Range. Keep those facts independently;
  // no calibrated_axes bit is set for a failed read. A chunk with no new facts
  // still returns absent, leaving the caller's baseline snapshot unchanged.
  const auto partial = [&]() -> std::optional<Frame::Scan3dGeometry> {
    if (!reportedFacts && !geometry.axis_report(0).present() && !geometry.axis_report(1).present()
        && !geometry.axis_report(2).present()
        && !geometry.calibrated_axes[0] && !geometry.calibrated_axes[1]
        && !geometry.calibrated_axes[2]) return std::nullopt;
    return std::move(geometry);
  };
  const bool uncalibrated = geometry.output_mode == "UncalibratedC";
  if (!uncalibrated && !scale.valid() && !offset.valid() && !flag.valid() && !invalid.valid()) return partial();
  const bool c_only = geometry.output_mode == "CalibratedC" || uncalibrated
      || geometry.output_mode == "DisparityC";
  std::string previous;
  if (selector.valid()) {
    if (!selector.is_readable()) return partial();
    try { previous = selector.get_enum(); } catch (...) { return partial(); }
  } else if (!c_only) {
    // CalibratedC and DisparityC identify unselected scalar calibration as coordinate C.
    return partial();
  }
  bool changed = false;
  bool c_read = false;
  const char* axes[] = {"CoordinateA", "CoordinateB", "CoordinateC"};
  for (std::size_t axis = c_only ? 2 : 0; axis < 3; ++axis) {
    try {
      if (selector.valid() && previous != axes[axis]) {
        if (!selector.is_writable()) continue;
        changed = true;
        selector.set_enum(axes[axis]);
      } else if (selector.valid() && changed) {
        selector.set_enum(axes[axis]);
      }
      bool haveTransform = uncalibrated;
      if (!uncalibrated) {
        const auto readValue = [](const Node& node) -> std::optional<double> {
          if (!node.is_readable()) return std::nullopt;
          try {
            const double value = node.get_float();
            if (std::isfinite(value)) return value;
          } catch (...) {}
          return std::nullopt;
        };
        const auto reportedScale = readValue(scale);
        const auto reportedOffset = readValue(offset);
        if (axis == 2) {
          geometry.reported_c_scale = reportedScale;
          geometry.reported_c_offset = reportedOffset;
        } else {
          geometry.reported_ab[axis].scale = reportedScale;
          geometry.reported_ab[axis].offset = reportedOffset;
        }
        if (reportedScale && reportedOffset && !geometry.distance_unit.empty()) {
          geometry.scale[axis] = *reportedScale;
          geometry.offset[axis] = *reportedOffset;
          haveTransform = true;
        }
      }
      // Validity is independent of the physical transform. Capture each report
      // even when the other is missing, but only apply an enabled known marker.
      std::optional<bool> reportedFlag;
      std::optional<double> reportedMarker;
      if (flag.is_readable()) {
        try {
          reportedFlag = flag.kind() == NodeKind::Boolean ? flag.get_bool() : flag.get_int() != 0;
        } catch (...) {}
      }
      if (invalid.is_readable()) {
        try {
          reportedMarker = invalid.kind() == NodeKind::Float
              ? invalid.get_float() : static_cast<double>(invalid.get_int());
        } catch (...) {}
      }
      if (axis == 2) {
        geometry.reported_c_invalid_enabled = reportedFlag;
        geometry.reported_c_invalid_value = reportedMarker;
      } else {
        geometry.reported_ab[axis].invalid_enabled = reportedFlag;
        geometry.reported_ab[axis].invalid_value = reportedMarker;
      }
      const bool haveFlag = reportedFlag.has_value() || !flag.valid();
      const bool invalidEnabled = reportedFlag.value_or(!flag.valid() && baseline
                                                          && baseline->invalid_enabled[axis]);
      const auto marker = reportedMarker ? reportedMarker
          : (!flag.valid() && baseline && baseline->invalid_enabled[axis]
                 ? std::optional<double>(baseline->invalid_value[axis]) : std::nullopt);
      const bool haveInvalidRule = haveFlag && (!invalidEnabled || marker.has_value());
      if (haveInvalidRule && invalidEnabled) {
        geometry.invalid_enabled[axis] = true;
        geometry.invalid_value[axis] = *marker;
      }
      geometry.calibrated_axes[axis] = haveTransform && haveInvalidRule && !uncalibrated;
      if (axis == 2) c_read = haveTransform && haveInvalidRule;
    } catch (...) { /* Other axes can remain independently usable. */ }
  }
  if (changed) {
    try { selector.set_enum(previous); }
    catch (...) { throw Error(named("Scan3dCoordinateSelector") + " could not be restored"); }
  }
  return c_read ? std::optional<Frame::Scan3dGeometry>(std::move(geometry))
                : partial();
}

} // namespace onegen
