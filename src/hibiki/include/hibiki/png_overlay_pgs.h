// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file png_overlay_pgs.h
/// @brief Transparent RGBA PNG sequence processor (WIC decode / tight alpha auto-crop / duplicate merge)
///        and VSFilterMod (\1img) ASS line generator for AE / BAE / Blender VFX returns.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hibiki {

struct DecodedBgraImage {
	int width = 0;
	int height = 0;
	std::vector<uint8_t> bgra; ///< Straight-alpha BGRA8 top-down, stride = width * 4
	bool ok() const noexcept {
		return width > 0 && height > 0 &&
			bgra.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
	}
};

struct VsModPngImportOptions {
	std::string input_png_dir;   ///< Directory containing transparent RGBA PNG sequence
	std::string output_img_dir;  ///< Target directory for cropped/copied PNGs (defaults to input_png_dir/cropped if auto_crop)
	std::string ass_file_dir;    ///< Directory of current .ass file (used when use_relative_path is true)
	int start_video_frame = 0;   ///< Video frame index mapped to the first PNG frame
	int script_res_x = 1920;     ///< ASS PlayResX
	int script_res_y = 1080;     ///< ASS PlayResY
	int pad_left = 0;            ///< Active virtual padding left (px), for coordinate mapping if needed
	int pad_top = 0;             ///< Active virtual padding top (px)
	int pad_right = 0;           ///< Active virtual padding right (px)
	int pad_bottom = 0;          ///< Active virtual padding bottom (px)
	int padded_canvas_w = 0;     ///< Padded canvas width if virtual padding active
	int padded_canvas_h = 0;     ///< Padded canvas height if virtual padding active
	bool auto_crop = true;       ///< Tightly crop non-transparent bounding box
	bool lock_union_bbox = true; ///< Lock all frames to a single grid-snapped union bbox when area <= 65% (eliminates sub-pixel & resampling jitter)
	bool merge_duplicates = true;///< Merge consecutive identical frames into a single ASS line
	bool use_relative_path = true;///< Emit path relative to ass_file_dir when available
	std::string actor_name;      ///< Optional Actor field (empty by default)
};

struct VsModPngAssLine {
	int start_video_frame = 0;   ///< Inclusive start frame
	int end_video_frame = 0;     ///< Inclusive end frame
	int layer = 1;
	std::string actor;
	std::string effect;
	std::string text;            ///< Ready-to-insert VSFilterMod \1img + \p1 ASS dialogue text
};

struct VsModPngImportResult {
	bool ok = false;
	std::string output_dir;      ///< Directory holding the referenced PNG files
	int source_frame_count = 0;
	int generated_line_count = 0;
	int skipped_empty_frames = 0;
	int merged_duplicate_frames = 0;
	int full_width = 0;
	int full_height = 0;
	std::vector<VsModPngAssLine> lines;
	std::string error;
};

/// Decode a PNG image file into straight-alpha BGRA8 pixels (Windows WIC).
bool DecodePngFileToBgra8(
	std::string const& file_path,
	DecodedBgraImage &out_img,
	std::string *out_error = nullptr);

/// Encode a sub-rectangle [x..x+w, y..y+h) of a straight-alpha BGRA8 image to a lossless RGBA PNG file (Windows WIC),
/// optionally scaling to (dst_w, dst_h) via high-quality cubic WIC scaler and adding `pad_px` pixels of fully transparent
/// border on all 4 sides to guarantee zero VSFilterMod \1img wraparound artifacts.
bool EncodeBgra8RectToPngFile(
	DecodedBgraImage const& img,
	int x,
	int y,
	int w,
	int h,
	std::string const& out_png_path,
	std::string *out_error = nullptr,
	int pad_px = 0,
	int dst_w = 0,
	int dst_h = 0);

/// Combine RGB channels from a background-composited render (`rgb_png_path`, capturing real
/// Multiply/Overlay/Screen/SoftLight blend colors) with the Alpha channel from a footage-hidden
/// render (`alpha_png_path`, capturing exact foreground/effect opacity). Pixels with Alpha == 0
/// are zeroed to (0,0,0,0) for clean bounding-box cropping.
bool CompositeBakedRgbWithAlphaMaskPng(
	std::string const& rgb_png_path,
	std::string const& alpha_png_path,
	std::string const& out_png_path,
	std::string *out_error = nullptr);

/// Process a transparent PNG sequence (from AE / BAE / Blender / Mocha) into optimized VSFilterMod (\1img) ASS lines:
/// skips fully transparent frames, optionally tight-crops non-transparent bounding boxes, merges consecutive identical
/// frames, applies exact VSFilterMod y=-2 overlay offset compensation, and resolves relative/absolute paths.
VsModPngImportResult BuildVsModPngAssLines(VsModPngImportOptions const& opts);

} // namespace hibiki
