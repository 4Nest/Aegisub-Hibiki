// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file logical_canvas.h
/// @brief Unified virtual letterbox/padding geometry & coordinate mapping contract.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hibiki {

enum class PaddingMode : int {
	None = 0,
	Auto16x9 = 1,
	Auto4x3 = 2,
	Auto239 = 3,
	Custom = 4,
};

enum class PaddingCoordMode : int {
	/// Subtitle rendering canvas expands to (oriented_w + left + right, oriented_h + top + bottom).
	/// Coordinates map directly to full virtual canvas (aligned with 1920x1080 PGS / letterbox mux).
	ExpandedCanvas = 0,
	/// Origin (0,0) remains anchored to the source video's top-left; margins extend into padding.
	MarginPreserving = 1,
};

struct VirtualPaddingSpec {
	PaddingMode mode = PaddingMode::None;
	PaddingCoordMode coord_mode = PaddingCoordMode::ExpandedCanvas;
	int top = 0;
	int bottom = 0;
	int left = 0;
	int right = 0;

	bool operator==(VirtualPaddingSpec const&) const = default;
};

struct SourceGeometry {
	int width = 0;
	int height = 0;
	int rotation_deg = 0; ///< Normalized clockwise rotation: 0, 90, 180, 270
	bool flip_h = false;
	bool flip_v = false;
};

struct LogicalCanvasMetrics {
	int source_w = 0;
	int source_h = 0;
	int oriented_w = 0;
	int oriented_h = 0;
	int pad_top = 0;
	int pad_bottom = 0;
	int pad_left = 0;
	int pad_right = 0;
	int canvas_w = 0;
	int canvas_h = 0;
	PaddingCoordMode coord_mode = PaddingCoordMode::ExpandedCanvas;

	bool HasPadding() const noexcept {
		return pad_top > 0 || pad_bottom > 0 || pad_left > 0 || pad_right > 0;
	}
};

struct Point2D {
	double x = 0.0;
	double y = 0.0;
};

struct ViewportRect {
	double x = 0.0;
	double y = 0.0;
	double width = 0.0;
	double height = 0.0;
};

/// Normalize arbitrary degree angle to {0, 90, 180, 270}.
int NormalizeRotationDegrees(int deg) noexcept;

/// Compute virtual padding dimensions and final logical canvas metrics.
LogicalCanvasMetrics ComputeLogicalCanvas(SourceGeometry const& src, VirtualPaddingSpec const& spec) noexcept;

/// Map display client coordinates into logical canvas pixel coordinates [0..canvas_w, 0..canvas_h].
Point2D ClientToCanvas(Point2D client_pt, ViewportRect const& viewport, LogicalCanvasMetrics const& metrics) noexcept;

/// Map logical canvas pixel coordinates back into display client coordinates.
Point2D CanvasToClient(Point2D canvas_pt, ViewportRect const& viewport, LogicalCanvasMetrics const& metrics) noexcept;

/// Map logical canvas coordinates into oriented source video coordinates.
/// Sets *in_source_bounds (when non-null) to true iff the point falls inside the unpadded video area.
Point2D CanvasToOrientedSource(Point2D canvas_pt, LogicalCanvasMetrics const& metrics, bool *in_source_bounds = nullptr) noexcept;

/// Map oriented source coordinates into logical canvas coordinates.
Point2D OrientedSourceToCanvas(Point2D oriented_pt, LogicalCanvasMetrics const& metrics) noexcept;

/// Map oriented source coordinates (post-rotation, post-flip) into raw decoded frame pixel coordinates.
Point2D OrientedSourceToRawPixel(Point2D oriented_pt, SourceGeometry const& src) noexcept;

/// Map raw decoded frame pixel coordinates into oriented source coordinates.
Point2D RawPixelToOrientedSource(Point2D raw_pt, SourceGeometry const& src) noexcept;

/// Lossless serialization for ASS Extradata / Project Garbage persistence.
std::string_view PaddingModeToString(PaddingMode mode) noexcept;
std::optional<PaddingMode> PaddingModeFromString(std::string_view text) noexcept;
std::string_view PaddingCoordModeToString(PaddingCoordMode mode) noexcept;
std::optional<PaddingCoordMode> PaddingCoordModeFromString(std::string_view text) noexcept;
std::string SerializePaddingSpec(VirtualPaddingSpec const& spec);
std::optional<VirtualPaddingSpec> DeserializePaddingSpec(std::string_view text);

} // namespace hibiki
