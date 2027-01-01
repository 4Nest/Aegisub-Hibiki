// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file video_color_info.h
/// @brief Video color primaries, transfer characteristics, and HDR metadata descriptor.

#pragma once

#include <cstdint>

namespace hibiki {

enum class ColorPrimaries : int {
	Unspecified = 2,
	BT709 = 1,
	BT470M = 4,
	BT470BG = 5,
	SMPTE170M = 6,
	SMPTE240M = 7,
	BT2020 = 9,
	SMPTE431_DCIP3 = 11,
	SMPTE432_DisplayP3 = 12,
};

enum class ColorTransfer : int {
	Unspecified = 2,
	BT709 = 1,
	Gamma22 = 4,
	Gamma28 = 5,
	SMPTE170M = 6,
	Linear = 8,
	IEC61966_sRGB = 13,
	BT2020_10 = 14,
	BT2020_12 = 15,
	PQ_ST2084 = 16,
	HLG_ARIB_STD_B67 = 18,
};

enum class ToneMapMode : int {
	BT2390 = 0,   ///< ITU-R BT.2390 EETF smooth roll-off (film-accurate default)
	Reinhard = 1, ///< Simple luminance Reinhard roll-off
	Hable = 2,    ///< Uncharted 2 / Hable filmic curve
	Clip = 3,     ///< Hard clip to SDR peak (diagnostic)
};

struct VideoColorInfo {
	ColorPrimaries primaries = ColorPrimaries::BT709;
	ColorTransfer transfer = ColorTransfer::BT709;
	bool full_range = false;
	bool is_hdr = false;
	bool has_dolby_vision = false;
	int bit_depth = 8;
	double mastering_max_luminance = 1000.0; ///< nits (0 -> fallback to 1000)
	double max_cll = 0.0;                    ///< Content Light Level max nits (0 -> unknown)
	double sdr_target_nits = 203.0;          ///< Reference diffuse white (ITU-R BT.2408)
	ToneMapMode tone_map_mode = ToneMapMode::BT2390;

	bool NeedsHdrToneMapping() const noexcept {
		return transfer == ColorTransfer::PQ_ST2084 ||
		       transfer == ColorTransfer::HLG_ARIB_STD_B67 ||
		       is_hdr;
	}

	bool NeedsGamutMapping() const noexcept {
		return primaries == ColorPrimaries::BT2020 ||
		       primaries == ColorPrimaries::SMPTE431_DCIP3 ||
		       primaries == ColorPrimaries::SMPTE432_DisplayP3;
	}
};

} // namespace hibiki
