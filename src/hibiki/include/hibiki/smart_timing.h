// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file smart_timing.h
/// @brief Audio Onset / vocal-band spectral-flux boundary detector & line timing snap engine
///        (inspired by croni1012/Aegisub smart_timing).

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace hibiki {

struct OnsetSnapConfig {
	int search_window_ms = 350; ///< Search +/- around existing line start/end
	int lead_in_ms = 80;        ///< Protective lead-in applied before detected speech onset
	int lead_out_ms = 220;      ///< Protective lead-out applied after detected speech offset
	int min_duration_ms = 400;  ///< Minimum allowed line duration
	int keyframe_snap_ms = 180; ///< Snap to nearby scene cut if within threshold
};

struct DetectedSpeechBounds {
	int onset_ms = 0;
	int offset_ms = 0;
	bool found = false;
};

/// Detect vocal-band (200 Hz - 4000 Hz) speech onset & offset inside a mono int16 audio clip.
/// `clip_start_ms` is the timeline timestamp corresponding to `samples[0]`.
DetectedSpeechBounds DetectVocalSpeechBounds(
	int16_t const* samples,
	size_t sample_count,
	int sample_rate,
	int clip_start_ms,
	int hint_start_ms,
	int hint_end_ms,
	OnsetSnapConfig const& cfg = {}) noexcept;

/// Snap a timestamp to the nearest keyframe timestamp if within `max_dist_ms`.
int SnapToNearestKeyframeMs(int ts_ms, std::vector<int> const& keyframe_ms, int max_dist_ms) noexcept;

} // namespace hibiki
