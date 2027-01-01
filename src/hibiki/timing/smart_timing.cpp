// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/smart_timing.h"

#include "hibiki/simd_fft.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hibiki {

namespace {

float ComputeMedian(std::vector<float> vals) {
	if (vals.empty()) return 0.0f;
	size_t const mid = vals.size() / 2;
	std::nth_element(vals.begin(), vals.begin() + mid, vals.end());
	return vals[mid];
}

} // namespace

DetectedSpeechBounds DetectVocalSpeechBounds(
	int16_t const* samples,
	size_t sample_count,
	int sample_rate,
	int clip_start_ms,
	int hint_start_ms,
	int hint_end_ms,
	OnsetSnapConfig const& cfg) noexcept
{
	DetectedSpeechBounds result{ hint_start_ms, hint_end_ms, false };
	if (!samples || sample_count < 512 || sample_rate < 8000) return result;

	constexpr int kFftSize = 512;
	int const hop_samples = std::max(64, sample_rate / 100); // ~10ms hop resolution
	if (sample_count < static_cast<size_t>(kFftSize)) return result;

	size_t const num_frames = (sample_count - kFftSize) / static_cast<size_t>(hop_samples) + 1;
	if (num_frames < 4) return result;

	SimdRealFft fft(kFftSize);
	int const num_bins = fft.NumBins();
	int const bin_lo = std::clamp(static_cast<int>(std::floor(200.0 * kFftSize / sample_rate)), 1, num_bins - 1);
	int const bin_hi = std::clamp(static_cast<int>(std::ceil(4000.0 * kFftSize / sample_rate)), bin_lo, num_bins - 1);

	std::vector<float> cur_pow(static_cast<size_t>(num_bins), 0.0f);
	std::vector<float> prev_mag(static_cast<size_t>(num_bins), 0.0f);
	std::vector<float> vocal_energy(num_frames, 0.0f);
	std::vector<float> spectral_flux(num_frames, 0.0f);

	for (size_t f = 0; f < num_frames; ++f) {
		fft.ComputePowerSpectrum(samples + f * static_cast<size_t>(hop_samples), cur_pow.data());
		float energy = 0.0f;
		float flux = 0.0f;
		for (int b = bin_lo; b <= bin_hi; ++b) {
			float const mag = std::sqrt(std::max(cur_pow[b], 0.0f));
			energy += cur_pow[b];
			float const diff = mag - prev_mag[b];
			if (diff > 0.0f) flux += diff;
			prev_mag[b] = mag;
		}
		vocal_energy[f] = std::log1p(energy * 10000.0f);
		spectral_flux[f] = flux;
	}

	// Robust adaptive threshold using lower-quartile noise floor + peak reference
	std::vector<float> sorted_e = vocal_energy;
	std::sort(sorted_e.begin(), sorted_e.end());
	float const noise_floor = sorted_e[sorted_e.size() / 5];
	float const peak_level = sorted_e[(sorted_e.size() * 9) / 10];
	if (peak_level - noise_floor < 0.15f) {
		return result; // Near-silence clip; don't disturb manual timing
	}

	float const energy_thresh = noise_floor + 0.22f * (peak_level - noise_floor);
	float const flux_med = ComputeMedian(spectral_flux);
	float const flux_thresh = flux_med * 2.2f + 1e-4f;

	auto frame_to_ms = [&](size_t f) -> int {
		double const ms = static_cast<double>(f * static_cast<size_t>(hop_samples) + kFftSize / 2) * 1000.0 / sample_rate;
		return clip_start_ms + static_cast<int>(std::llround(ms));
	};

	auto ms_to_frame = [&](int ms) -> size_t {
		double const rel_s = static_cast<double>(ms - clip_start_ms) / 1000.0;
		double const idx = (rel_s * sample_rate - kFftSize * 0.5) / hop_samples;
		return static_cast<size_t>(std::clamp(static_cast<int>(std::llround(idx)), 0, static_cast<int>(num_frames - 1)));
	};

	// Search onset around hint_start_ms within +/- search_window_ms
	size_t const start_lo = ms_to_frame(hint_start_ms - cfg.search_window_ms);
	size_t const start_hi = ms_to_frame(hint_start_ms + cfg.search_window_ms);
	int detected_start = hint_start_ms;
	bool found_start = false;
	for (size_t f = start_lo; f <= start_hi && f < num_frames; ++f) {
		bool const sustained = (f + 1 < num_frames) && (vocal_energy[f] >= energy_thresh) && (vocal_energy[f + 1] >= energy_thresh * 0.85f);
		if (sustained || (vocal_energy[f] >= energy_thresh && spectral_flux[f] >= flux_thresh)) {
			detected_start = frame_to_ms(f) - cfg.lead_in_ms;
			found_start = true;
			break;
		}
	}

	// Search offset backwards around hint_end_ms within +/- search_window_ms
	size_t const end_lo = ms_to_frame(hint_end_ms - cfg.search_window_ms);
	size_t const end_hi = ms_to_frame(hint_end_ms + cfg.search_window_ms);
	int detected_end = hint_end_ms;
	bool found_end = false;
	for (size_t f = end_hi + 1; f-- > end_lo; ) {
		if (f < num_frames && vocal_energy[f] >= energy_thresh) {
			detected_end = frame_to_ms(f) + cfg.lead_out_ms;
			found_end = true;
			break;
		}
	}

	if (!found_start && !found_end) return result;
	if (detected_start < 0) detected_start = 0;
	if (detected_end < detected_start + cfg.min_duration_ms) {
		detected_end = detected_start + cfg.min_duration_ms;
	}

	result.onset_ms = detected_start;
	result.offset_ms = detected_end;
	result.found = true;
	return result;
}

int SnapToNearestKeyframeMs(int ts_ms, std::vector<int> const& keyframe_ms, int max_dist_ms) noexcept {
	if (keyframe_ms.empty() || max_dist_ms <= 0) return ts_ms;
	auto it = std::lower_bound(keyframe_ms.begin(), keyframe_ms.end(), ts_ms);
	int best = ts_ms;
	int best_dist = max_dist_ms + 1;
	if (it != keyframe_ms.end()) {
		int const d = std::abs(*it - ts_ms);
		if (d < best_dist) { best_dist = d; best = *it; }
	}
	if (it != keyframe_ms.begin()) {
		--it;
		int const d = std::abs(*it - ts_ms);
		if (d < best_dist) { best_dist = d; best = *it; }
	}
	return best;
}

} // namespace hibiki
