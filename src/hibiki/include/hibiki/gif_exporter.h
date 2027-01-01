// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file gif_exporter.h
/// @brief One-click WYSIWYG GIF exporter from Aegisub rendered frames (supports libass,
///        VSFilterMod \1img, HDR tone mapping, virtual padding, and folded Groups) via FFmpeg palettegen.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hibiki {

enum class GifQualityPreset : int {
	Compact = 0,  ///< 480px, 12 fps, 128 colors (small file for chat)
	High = 1,     ///< 720px, 15 fps, 256 colors (recommended balance)
	Ultra = 2,    ///< 960px, up to 24 fps, 256 colors, Floyd-Steinberg
	Original = 3, ///< Source width (capped at 1280px), up to 24 fps, 256 colors
};

struct GifResolvedParams {
	int max_width = 720;
	double target_fps = 15.0;
	int max_colors = 256;
	std::string stats_mode = "diff";
	std::string dither = "sierra2_4a";
};

struct GifExportRequest {
	std::string output_gif_path;
	std::string ffmpeg_path;
	int source_width = 0;
	int source_height = 0;
	double source_fps = 23.976;
	GifQualityPreset preset = GifQualityPreset::High;
	int custom_width = 0; ///< 0 = follow preset
	int custom_fps = 0;   ///< 0 = follow preset
	bool burn_subtitles = true;
};

struct GifExportResult {
	bool ok = false;
	bool cancelled = false;
	std::string output_path;
	int exported_frames = 0;
	uint64_t file_size_bytes = 0;
	std::string error;
};

/// Resolve effective GIF encoding parameters from preset + optional custom overrides.
GifResolvedParams ResolveGifParams(
	GifQualityPreset preset,
	int source_width,
	double source_fps,
	int custom_width = 0,
	int custom_fps = 0) noexcept;

/// Build the monotonically increasing list of source video frame indices sampled at `target_fps`
/// over the inclusive range [start_frame, end_frame].
std::vector<int> BuildGifSampledFrames(
	int start_frame,
	int end_frame,
	double source_fps,
	double target_fps);

/// Stream tightly-packed top-down BGRA8 frames (width x height x 4 bytes each) supplied by `frame_fetcher`
/// directly into FFmpeg's single-pass split palettegen+paletteuse pipeline to produce a high-quality GIF.
/// `frame_fetcher(idx, out_bgra)` returns true on success; `progress_cb(done, total)` returns false to cancel.
GifExportResult EncodeGifFromBgraFrames(
	GifExportRequest const& req,
	int total_frames,
	std::function<bool(int idx, std::vector<uint8_t> &out_bgra, std::string &err)> const& frame_fetcher,
	std::function<bool(int done, int total)> const& progress_cb = {});

/// Initialize the `hibiki/video/export_gif` command for the subtitle grid context menu.
void InitGifExportCommand();

} // namespace hibiki
