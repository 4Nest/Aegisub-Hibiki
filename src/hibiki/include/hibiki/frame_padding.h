// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file frame_padding.h
/// @brief Fast BGRA8 virtual letterbox/pillarbox composition and raw pixel kernel sampling.

#pragma once

#include "hibiki/logical_canvas.h"

#include <array>
#include <cstdint>
#include <vector>

namespace hibiki {

enum class SampleKernelMode : int {
	Mean = 0,   ///< Arithmetic average inside (2*r+1)x(2*r+1) kernel
	Median = 1, ///< Per-channel median (outlier-resistant, AmusementClub style)
};

struct SampledColor {
	uint8_t r = 0;
	uint8_t g = 0;
	uint8_t b = 0;
	int pixel_x = 0;
	int pixel_y = 0;
	bool valid = false;
	bool inside_source_video = true;
};

/// Composite a source BGRA8 buffer into a padded canvas BGRA8 buffer with pure black bars (alpha = 255).
/// Always produces top-down output (dst_flipped = false) so downstream renderers and samplers stay uniform.
void ApplyVirtualPaddingBgra8(
	uint8_t const* src_data,
	int src_width,
	int src_height,
	int src_pitch,
	bool src_flipped,
	LogicalCanvasMetrics const& metrics,
	std::vector<uint8_t> &dst_data,
	int &dst_width,
	int &dst_height,
	int &dst_pitch) noexcept;

/// Sample exact RGB color from a BGRA8 frame at canvas coordinate (cx, cy) using a (2*radius+1)^2 kernel.
/// radius = 0 -> 1x1, radius = 1 -> 3x3, radius = 2 -> 5x5.
SampledColor SampleBgra8Pixel(
	uint8_t const* bgra_data,
	int width,
	int height,
	int pitch,
	bool flipped,
	double cx,
	double cy,
	int sample_radius,
	SampleKernelMode kernel_mode = SampleKernelMode::Mean) noexcept;

} // namespace hibiki
