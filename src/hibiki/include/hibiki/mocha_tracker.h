// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file mocha_tracker.h
/// @brief Native C++ Mocha Pro / Adobe After Effects Keyframe Data parser, solver, and exporter.
///        Supports Transform (Position/Scale/Rotation/Anchor) and 4-point Corner Pin / Power Pin
///        tracking directly in C++, compatible with Hibiki virtual padding & \p1 drawings.

#pragma once

#include "hibiki/ass_transform_solver.h"
#include "hibiki/logical_canvas.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hibiki {

struct TrackFrameTransform {
	int frame = 0;
	std::optional<Vec2d> anchor;
	std::optional<Vec2d> position;
	std::optional<Vec2d> scale_pct; ///< (scaleX%, scaleY%)
	std::optional<double> rotation_deg;
};

struct TrackFrameCornerPin {
	int frame = 0;
	std::optional<Vec2d> ul;
	std::optional<Vec2d> ur;
	std::optional<Vec2d> ll;
	std::optional<Vec2d> lr;

	bool IsComplete() const noexcept {
		return ul.has_value() && ur.has_value() && ll.has_value() && lr.has_value();
	}

	Quad2d ToClockwiseQuad() const noexcept {
		return {*ul, *ur, *lr, *ll};
	}
};

struct MochaTrackData {
	double fps = 23.976;
	double source_width = 1920.0;
	double source_height = 1080.0;
	double source_par = 1.0;
	double comp_par = 1.0;

	std::map<int, TrackFrameTransform> transforms;
	std::map<int, TrackFrameCornerPin> corner_pins;

	bool HasTransform() const noexcept { return !transforms.empty(); }
	bool HasCornerPin() const noexcept { return !corner_pins.empty(); }
	int MinFrame() const noexcept;
	int MaxFrame() const noexcept;
};

enum class TrackTargetMode : int {
	TextAndClip = 0, ///< Transform subtitle text/drawing AND synchronize \clip/\iclip masks
	TextOnly = 1,    ///< Transform subtitle text/drawing only (leave \clip untouched)
	ClipOnly = 2,    ///< Keep subtitle text static and only track \clip/\iclip masks
};

struct MochaApplyOptions {
	int frame_offset = 0;       ///< Video frame corresponding to Mocha frame 0
	int reference_frame = 0;    ///< Mocha frame where original subtitle alignment is anchored (relative mode)
	bool relative_mode = true;  ///< true: apply delta from reference_frame; false: absolute track coordinates
	bool apply_position = true;
	bool apply_scale = true;
	bool apply_rotation = true;
	bool apply_corner_pin = true;
	bool use_org_nofax = false;
	TrackTargetMode target_mode = TrackTargetMode::TextAndClip;
	bool bake_drawing_vertices = false;

	int script_res_x = 1920;
	int script_res_y = 1080;
	double screen_z = 312.5;

	/// Optional virtual padding offset (in source pixels) when source video is padded in Hibiki.
	LogicalCanvasMetrics canvas_metrics{};
};

struct SolvedTrackFrame {
	int video_frame = 0;
	AssTransformParams params{};
	std::optional<Quad2d> quad; ///< Set when Corner Pin solved a 4-point quad
	std::optional<Matrix3x3> homography; ///< Mapping from reference_frame quad to this frame's quad
};

/// Parse Adobe After Effects Keyframe Data (6.0 / 7.0 / 8.0) exported by Mocha Pro or After Effects.
std::optional<MochaTrackData> ParseAeKeyframeData(std::string_view clipboard_text);

/// Solve per-frame ASS transform parameters for a base subtitle state over the track's frame range.
std::vector<SolvedTrackFrame> SolveMochaTrackForAss(
	MochaTrackData const& data,
	AssTransformParams const& base_params,
	LocalBounds const& local_bounds,
	MochaApplyOptions const& opts);

/// Export a sequence of per-frame ASS transform parameters back to standard
/// Adobe After Effects 6.0 Keyframe Data (pasteable directly into AE / BAE).
std::string ExportAssTrackToAeKeyframeData(
	std::vector<SolvedTrackFrame> const& frames,
	double fps,
	int comp_width,
	int comp_height,
	int start_video_frame = 0);

} // namespace hibiki
