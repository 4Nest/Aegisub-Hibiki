// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file scene_detector.h
/// @brief Dual-engine high-precision keyframe / scene-cut detector:
///        - Engine 1 (Built-in C++ WWXD+MC): Zero-dependency FFmpeg multi-threaded decoder
///          with auto letterbox crop, dark-scene AGC, block motion-compensated residual
///          (diamond search), 4x3 spatial YUV grid histogram, and 2-pass adaptive local peak picking.
///        - Engine 2 (TransNetV2 AI): Optional PyTorch/CUDA GPU runner via silent subprocess
///          with live progress streaming, cancellation support, and automatic fallback to Built-in.
///        - Standard `# keyframe format v1` cache load/save keyed by file size + mtime + path.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace hibiki {

enum class KeyframeEngine : int {
	Auto = 0,       ///< Prefer TransNetV2 (when Python + Torch/CUDA ready), fall back to BuiltinWWXD
	BuiltinWWXD = 1,///< Zero-dependency high-precision C++ WWXD + block motion compensation + grid hist
	TransNetV2 = 2, ///< Deep-learning TransNetV2 (PyTorch GPU/CPU via external script)
};

enum class KeyframeSensitivity : int {
	Strict = 0,   ///< Fewer false positives on high-motion / strobing OP/ED
	Balanced = 1, ///< Default balanced precision & recall
	Sensitive = 2,///< Higher recall for dark / subtle live-action cuts
};

struct SceneDetectConfig {
	int thumb_width = 160;
	int thumb_height = 90;
	KeyframeEngine engine = KeyframeEngine::Auto;
	KeyframeSensitivity sensitivity = KeyframeSensitivity::Balanced;
	double score_threshold = 0.34; ///< Base cut score threshold (auto-scaled by sensitivity)
	int min_scene_len_frames = 6;  ///< Suppress consecutive double-triggers on flash frames
	double fade_black_luma = 18.0; ///< Mean luma below this is treated as fade-to-black region
	std::string python_path;       ///< Optional override for Python executable (TransNetV2)
	std::string weights_path;      ///< Optional override for transnetv2-pytorch-weights.pth
	std::string script_search_dir; ///< Base dir (?data / repo) to locate tools/hibiki_transnetv2.py
	std::string model_cache_dir;   ///< Cache dir (?cache/models) for auto-downloaded weights
};

struct FrameSceneFeatures {
	float mean_luma = 0.0f;
	float luma_std = 0.0f;
	float luma_p05 = 0.0f;
	float luma_p95 = 0.0f;
	int width = 0;
	int height = 0;
	float hist_y[16]{};
	float hist_u[8]{};
	float hist_v[8]{};
	/// 4x3 spatial grid of 8-bin Y histograms (12 * 8 = 96 floats) for shot/reverse-shot accuracy.
	float grid_hist_y[12 * 8]{};
	std::vector<uint8_t> luma_thumb;
	/// Dark-scene gain-normalized luma thumbnail for reliable block motion matching in night scenes.
	std::vector<uint8_t> norm_luma;
};

struct SceneDetectResult {
	std::vector<int> keyframes;
	KeyframeEngine used_engine = KeyframeEngine::BuiltinWWXD;
	bool used_fallback = false;
	bool cancelled = false;
	int total_frames = 0;
	std::string status_message;
};

/// Compute normalized scene features from a downscaled planar YUV420P frame.
FrameSceneFeatures ExtractSceneFeaturesYuv420(
	uint8_t const* y_plane, int y_stride,
	uint8_t const* u_plane, int u_stride,
	uint8_t const* v_plane, int v_stride,
	int width, int height);

/// Compute combined motion-compensated + spatial-grid scene-cut score between two consecutive frames.
double ComputeSceneCutScore(FrameSceneFeatures const& prev, FrameSceneFeatures const& cur) noexcept;

/// Run built-in high-precision WWXD+MC 2-pass scene-cut detection via FFmpeg.
/// `progress_cb(current_frame, estimated_total)` returns false to cancel detection.
std::vector<int> DetectSceneCutsFFmpeg(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg = {},
	std::function<bool(int, int)> progress_cb = {});

/// Run dual-engine keyframe detection (Auto / BuiltinWWXD / TransNetV2) with progress & cancellation.
/// `progress_cb(current_frame, estimated_total, stage_message)` returns false to cancel.
SceneDetectResult DetectSceneCutsDualEngine(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg,
	std::function<bool(int, int, std::string const&)> progress_cb = {});

/// Locate bundled tools/hibiki_transnetv2.py relative to exe / ?data / repo.
std::string FindTransNetV2Script(std::string const& hint_dir = {});

/// Compute deterministic cache path under `cache_dir` keyed by video path + size + mtime + engine/sensitivity.
std::string GetKeyframeCachePath(
	std::string const& cache_dir_utf8,
	std::string const& video_path_utf8,
	KeyframeEngine engine,
	KeyframeSensitivity sensitivity);

/// Try loading cached keyframes (checks sidecar `<video>.keyframes.txt` first, then cache dir).
std::optional<std::vector<int>> TryLoadCachedKeyframes(
	std::string const& cache_dir_utf8,
	std::string const& video_path_utf8,
	KeyframeEngine preferred_engine,
	KeyframeSensitivity preferred_sensitivity,
	std::string *out_source_path = nullptr);

/// Write standard `# keyframe format v1` text file.
bool SaveKeyframesV1File(std::string const& path_utf8, std::vector<int> const& keyframes, double fps = 0.0);

/// Load standard `# keyframe format v1` text file.
std::optional<std::vector<int>> LoadKeyframesV1File(std::string const& path_utf8);

} // namespace hibiki
