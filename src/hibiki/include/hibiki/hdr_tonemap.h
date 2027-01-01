// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file hdr_tonemap.h
/// @brief ITU-R BT.2390 / Hable / Reinhard HDR (PQ / HLG / BT.2020 / P3) to SDR BT.709 tone mapping.

#pragma once

#include "hibiki/video_color_info.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace hibiki {

/// Map a single normalized [0, 1] encoded HDR/WCG RGB triple into [0, 1] sRGB/BT.709 SDR RGB.
std::array<float, 3> ToneMapHdrRgbToSdr(
	float r_norm,
	float g_norm,
	float b_norm,
	VideoColorInfo const& info) noexcept;

/// Convert a 16-bit little-endian RGBA64 frame (R, G, B, A uint16_t per pixel)
/// into an 8-bit BGRA8 SDR BT.709 buffer using LUT-accelerated tone mapping.
void ConvertRgba64HdrToBgra8Sdr(
	uint8_t const* src_rgba64,
	int src_stride,
	uint8_t *dst_bgra8,
	int dst_stride,
	int width,
	int height,
	bool flip_vertical,
	VideoColorInfo const& info) noexcept;

/// Parse tone map mode name from configuration string ("bt2390", "reinhard", "hable", "clip").
ToneMapMode ParseToneMapMode(std::string_view name) noexcept;

} // namespace hibiki
