// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/logical_canvas.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <sstream>

namespace hibiki {

namespace {

int ClampNonNegative(int v) noexcept {
	return v < 0 ? 0 : v;
}

double TargetAspectRatio(PaddingMode mode) noexcept {
	switch (mode) {
		case PaddingMode::Auto16x9: return 16.0 / 9.0;
		case PaddingMode::Auto4x3:  return 4.0 / 3.0;
		case PaddingMode::Auto239:  return 2.39;
		default: return 0.0;
	}
}

bool ParseInt(std::string_view sv, int &out) noexcept {
	if (sv.empty()) return false;
	auto const* begin = sv.data();
	auto const* end = sv.data() + sv.size();
	auto [ptr, ec] = std::from_chars(begin, end, out);
	return ec == std::errc{} && ptr == end;
}

} // namespace

std::string_view PaddingModeToString(PaddingMode mode) noexcept {
	switch (mode) {
		case PaddingMode::None:     return "none";
		case PaddingMode::Auto16x9: return "auto16x9";
		case PaddingMode::Auto4x3:  return "auto4x3";
		case PaddingMode::Auto239:  return "auto239";
		case PaddingMode::Custom:   return "custom";
	}
	return "none";
}

std::optional<PaddingMode> PaddingModeFromString(std::string_view s) noexcept {
	if (s == "none") return PaddingMode::None;
	if (s == "auto16x9" || s == "auto_16x9") return PaddingMode::Auto16x9;
	if (s == "auto4x3" || s == "auto_4x3") return PaddingMode::Auto4x3;
	if (s == "auto239" || s == "auto_239") return PaddingMode::Auto239;
	if (s == "custom") return PaddingMode::Custom;
	return std::nullopt;
}

std::string_view PaddingCoordModeToString(PaddingCoordMode mode) noexcept {
	switch (mode) {
		case PaddingCoordMode::ExpandedCanvas:   return "expanded";
		case PaddingCoordMode::MarginPreserving: return "margin";
	}
	return "expanded";
}

std::optional<PaddingCoordMode> PaddingCoordModeFromString(std::string_view s) noexcept {
	if (s == "expanded") return PaddingCoordMode::ExpandedCanvas;
	if (s == "margin") return PaddingCoordMode::MarginPreserving;
	return std::nullopt;
}

int NormalizeRotationDegrees(int deg) noexcept {
	int r = deg % 360;
	if (r < 0) r += 360;
	int snapped = ((r + 45) / 90) * 90;
	return snapped % 360;
}

LogicalCanvasMetrics ComputeLogicalCanvas(SourceGeometry const& src, VirtualPaddingSpec const& spec) noexcept {
	LogicalCanvasMetrics m;
	m.source_w = ClampNonNegative(src.width);
	m.source_h = ClampNonNegative(src.height);
	m.coord_mode = spec.coord_mode;

	int const rot = NormalizeRotationDegrees(src.rotation_deg);
	if (rot == 90 || rot == 270) {
		m.oriented_w = m.source_h;
		m.oriented_h = m.source_w;
	} else {
		m.oriented_w = m.source_w;
		m.oriented_h = m.source_h;
	}

	if (m.oriented_w <= 0 || m.oriented_h <= 0) {
		return m;
	}

	switch (spec.mode) {
		case PaddingMode::None:
			break;
		case PaddingMode::Custom:
			m.pad_top = ClampNonNegative(spec.top);
			m.pad_bottom = ClampNonNegative(spec.bottom);
			m.pad_left = ClampNonNegative(spec.left);
			m.pad_right = ClampNonNegative(spec.right);
			break;
		case PaddingMode::Auto16x9:
		case PaddingMode::Auto4x3:
		case PaddingMode::Auto239: {
			double const target_ar = TargetAspectRatio(spec.mode);
			double const current_ar = static_cast<double>(m.oriented_w) / static_cast<double>(m.oriented_h);
			constexpr double kArEpsilon = 1e-4;
			if (current_ar > target_ar + kArEpsilon) {
				// Wider than target: add letterbox (top/bottom)
				int const target_h = static_cast<int>(std::llround(static_cast<double>(m.oriented_w) / target_ar));
				int const delta = ClampNonNegative(target_h - m.oriented_h);
				m.pad_top = delta / 2;
				m.pad_bottom = delta - m.pad_top;
			} else if (current_ar + kArEpsilon < target_ar) {
				// Narrower than target: add pillarbox (left/right)
				int const target_w = static_cast<int>(std::llround(static_cast<double>(m.oriented_h) * target_ar));
				int const delta = ClampNonNegative(target_w - m.oriented_w);
				m.pad_left = delta / 2;
				m.pad_right = delta - m.pad_left;
			}
			break;
		}
	}

	m.canvas_w = m.oriented_w + m.pad_left + m.pad_right;
	m.canvas_h = m.oriented_h + m.pad_top + m.pad_bottom;
	return m;
}

Point2D ClientToCanvas(Point2D client_pt, ViewportRect const& viewport, LogicalCanvasMetrics const& metrics) noexcept {
	if (viewport.width <= 0.0 || viewport.height <= 0.0 || metrics.canvas_w <= 0 || metrics.canvas_h <= 0) {
		return {0.0, 0.0};
	}
	double const nx = (client_pt.x - viewport.x) / viewport.width;
	double const ny = (client_pt.y - viewport.y) / viewport.height;
	return {
		nx * static_cast<double>(metrics.canvas_w),
		ny * static_cast<double>(metrics.canvas_h),
	};
}

Point2D CanvasToClient(Point2D canvas_pt, ViewportRect const& viewport, LogicalCanvasMetrics const& metrics) noexcept {
	if (viewport.width <= 0.0 || viewport.height <= 0.0 || metrics.canvas_w <= 0 || metrics.canvas_h <= 0) {
		return {viewport.x, viewport.y};
	}
	double const nx = canvas_pt.x / static_cast<double>(metrics.canvas_w);
	double const ny = canvas_pt.y / static_cast<double>(metrics.canvas_h);
	return {
		viewport.x + nx * viewport.width,
		viewport.y + ny * viewport.height,
	};
}

Point2D CanvasToOrientedSource(Point2D canvas_pt, LogicalCanvasMetrics const& metrics, bool *in_source_bounds) noexcept {
	Point2D const pt{
		canvas_pt.x - static_cast<double>(metrics.pad_left),
		canvas_pt.y - static_cast<double>(metrics.pad_top),
	};
	if (in_source_bounds) {
		*in_source_bounds =
			pt.x >= 0.0 && pt.x < static_cast<double>(metrics.oriented_w) &&
			pt.y >= 0.0 && pt.y < static_cast<double>(metrics.oriented_h);
	}
	return pt;
}

Point2D OrientedSourceToCanvas(Point2D oriented_pt, LogicalCanvasMetrics const& metrics) noexcept {
	return {
		oriented_pt.x + static_cast<double>(metrics.pad_left),
		oriented_pt.y + static_cast<double>(metrics.pad_top),
	};
}

Point2D OrientedSourceToRawPixel(Point2D oriented_pt, SourceGeometry const& src) noexcept {
	int const rot = NormalizeRotationDegrees(src.rotation_deg);
	double const sw = static_cast<double>(ClampNonNegative(src.width));
	double const sh = static_cast<double>(ClampNonNegative(src.height));
	double const ow = (rot == 90 || rot == 270) ? sh : sw;
	double const oh = (rot == 90 || rot == 270) ? sw : sh;

	// Inverse of post-rotation flip
	double x = src.flip_h ? (ow - oriented_pt.x) : oriented_pt.x;
	double y = src.flip_v ? (oh - oriented_pt.y) : oriented_pt.y;

	// Inverse of clockwise rotation (0/90/180/270)
	switch (rot) {
		case 90:  return {y, sh - x};
		case 180: return {sw - x, sh - y};
		case 270: return {sw - y, x};
		default:  return {x, y};
	}
}

Point2D RawPixelToOrientedSource(Point2D raw_pt, SourceGeometry const& src) noexcept {
	int const rot = NormalizeRotationDegrees(src.rotation_deg);
	double const sw = static_cast<double>(ClampNonNegative(src.width));
	double const sh = static_cast<double>(ClampNonNegative(src.height));
	double const ow = (rot == 90 || rot == 270) ? sh : sw;
	double const oh = (rot == 90 || rot == 270) ? sw : sh;

	double x = raw_pt.x;
	double y = raw_pt.y;
	switch (rot) {
		case 90:  x = sh - raw_pt.y; y = raw_pt.x; break;
		case 180: x = sw - raw_pt.x; y = sh - raw_pt.y; break;
		case 270: x = raw_pt.y;      y = sw - raw_pt.x; break;
		default: break;
	}

	if (src.flip_h) x = ow - x;
	if (src.flip_v) y = oh - y;
	return {x, y};
}

std::string SerializePaddingSpec(VirtualPaddingSpec const& spec) {
	std::ostringstream oss;
	oss << "v1;" << PaddingModeToString(spec.mode) << ';' << PaddingCoordModeToString(spec.coord_mode) << ';'
	    << ClampNonNegative(spec.top) << ','
	    << ClampNonNegative(spec.bottom) << ','
	    << ClampNonNegative(spec.left) << ','
	    << ClampNonNegative(spec.right);
	return oss.str();
}

std::optional<VirtualPaddingSpec> DeserializePaddingSpec(std::string_view text) {
	auto split_next = [](std::string_view &sv, char delim) -> std::string_view {
		auto pos = sv.find(delim);
		if (pos == std::string_view::npos) {
			auto out = sv;
			sv = {};
			return out;
		}
		auto out = sv.substr(0, pos);
		sv.remove_prefix(pos + 1);
		return out;
	};

	std::string_view rest = text;
	auto const version = split_next(rest, ';');
	if (version != "v1") return std::nullopt;

	auto const mode = PaddingModeFromString(split_next(rest, ';'));
	auto const coord = PaddingCoordModeFromString(split_next(rest, ';'));
	if (!mode || !coord) return std::nullopt;

	int t = 0, b = 0, l = 0, r = 0;
	if (!ParseInt(split_next(rest, ','), t)) return std::nullopt;
	if (!ParseInt(split_next(rest, ','), b)) return std::nullopt;
	if (!ParseInt(split_next(rest, ','), l)) return std::nullopt;
	if (!ParseInt(rest, r)) return std::nullopt;

	return VirtualPaddingSpec{
		.mode = *mode,
		.coord_mode = *coord,
		.top = ClampNonNegative(t),
		.bottom = ClampNonNegative(b),
		.left = ClampNonNegative(l),
		.right = ClampNonNegative(r),
	};
}

} // namespace hibiki
