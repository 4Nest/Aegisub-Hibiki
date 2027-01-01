// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file scene_detector.h
/// @brief Built-in fast scene-cut (keyframe) detector using FFmpeg downscaled luma/chroma
///        histogram chi-square + MAD + fade suppression.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hibiki {

struct SceneDetectConfig {
	int thumb_width = 160;
	int thumb_height = 90;
	double score_threshold = 0.36; ///< Combined normalized cut score threshold [0..1+]
	int min_scene_len_frames = 8;  ///< Suppress consecutive double-triggers on flash frames
	double fade_black_luma = 18.0; ///< Mean luma below this is treated as fade-to-black region
};

struct FrameSceneFeatures {
	float mean_luma = 0.0f;
	float hist_y[16]{};
	float hist_u[8]{};
	float hist_v[8]{};
	std::vector<uint8_t> luma_thumb;
};

/// Compute normalized scene features from a downscaled planar YUV420P frame.
FrameSceneFeatures ExtractSceneFeaturesYuv420(
	uint8_t const* y_plane, int y_stride,
	uint8_t const* u_plane, int u_stride,
	uint8_t const* v_plane, int v_stride,
	int width, int height);

/// Compute combined scene-cut score between two consecutive feature snapshots.
double ComputeSceneCutScore(FrameSceneFeatures const& prev, FrameSceneFeatures const& cur) noexcept;

/// Run fast scene-cut detection over a media file via FFmpeg 8.1.
/// `progress_cb(current_frame, estimated_total)` returns false to cancel detection.
std::vector<int> DetectSceneCutsFFmpeg(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg = {},
	std::function<bool(int, int)> progress_cb = {});

} // namespace hibiki
