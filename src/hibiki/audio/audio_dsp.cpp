// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/audio_dsp.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4127 4244 4305 4456)
#endif
#include <signalsmith-stretch/signalsmith-stretch.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

namespace hibiki {

namespace {

struct BiquadState {
	double b0 = 1.0, b1 = 0.0, b2 = 0.0;
	double a1 = 0.0, a2 = 0.0;
	double z1 = 0.0, z2 = 0.0;

	void Reset() noexcept { z1 = z2 = 0.0; }

	void SetHighPass(double sample_rate, double freq_hz, double q = 0.70710678) noexcept {
		double const w0 = 2.0 * std::numbers::pi * std::clamp(freq_hz, 10.0, sample_rate * 0.45) / sample_rate;
		double const cos_w0 = std::cos(w0);
		double const sin_w0 = std::sin(w0);
		double const alpha = sin_w0 / (2.0 * q);
		double const a0 = 1.0 + alpha;
		b0 = ((1.0 + cos_w0) * 0.5) / a0;
		b1 = -(1.0 + cos_w0) / a0;
		b2 = ((1.0 + cos_w0) * 0.5) / a0;
		a1 = (-2.0 * cos_w0) / a0;
		a2 = (1.0 - alpha) / a0;
	}

	void SetLowPass(double sample_rate, double freq_hz, double q = 0.70710678) noexcept {
		double const w0 = 2.0 * std::numbers::pi * std::clamp(freq_hz, 10.0, sample_rate * 0.45) / sample_rate;
		double const cos_w0 = std::cos(w0);
		double const sin_w0 = std::sin(w0);
		double const alpha = sin_w0 / (2.0 * q);
		double const a0 = 1.0 + alpha;
		b0 = ((1.0 - cos_w0) * 0.5) / a0;
		b1 = (1.0 - cos_w0) / a0;
		b2 = ((1.0 - cos_w0) * 0.5) / a0;
		a1 = (-2.0 * cos_w0) / a0;
		a2 = (1.0 - alpha) / a0;
	}

	inline float Process(float x) noexcept {
		double const xd = static_cast<double>(x);
		double const y = b0 * xd + z1;
		z1 = b1 * xd - a1 * y + z2;
		z2 = b2 * xd - a2 * y;
		return static_cast<float>(y);
	}
};

inline int16_t FloatToS16(float v) noexcept {
	float const clamped = std::clamp(v, -1.0f, 1.0f);
	return static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
}

inline float SoftLimit(float x) noexcept {
	if (std::fabs(x) <= 0.85f) return x;
	return std::tanh(x);
}

} // namespace

AudioChannelMode ParseAudioChannelMode(std::string_view s) noexcept {
	if (s == "center_fc" || s == "fc") return AudioChannelMode::CenterFC;
	if (s == "diff_lr" || s == "lr_diff") return AudioChannelMode::DiffLR;
	if (s == "left") return AudioChannelMode::LeftOnly;
	if (s == "right") return AudioChannelMode::RightOnly;
	return AudioChannelMode::StereoDownmix;
}

std::string_view AudioChannelModeToString(AudioChannelMode m) noexcept {
	switch (m) {
		case AudioChannelMode::CenterFC: return "center_fc";
		case AudioChannelMode::DiffLR:   return "diff_lr";
		case AudioChannelMode::LeftOnly: return "left";
		case AudioChannelMode::RightOnly:return "right";
		default:                         return "stereo";
	}
}

void MixInterleavedS16ToMono(
	int16_t const* src,
	int src_channels,
	size_t frame_count,
	AudioChannelMode mode,
	int16_t *dst_mono) noexcept
{
	if (!src || !dst_mono || src_channels <= 0 || frame_count == 0) return;
	constexpr float kInv = 1.0f / 32768.0f;

	for (size_t i = 0; i < frame_count; ++i) {
		int16_t const* f = src + i * static_cast<size_t>(src_channels);
		float sample = 0.0f;
		if (src_channels == 1) {
			sample = f[0] * kInv;
		} else {
			switch (mode) {
				case AudioChannelMode::CenterFC:
					if (src_channels >= 3) {
						// Standard SMPTE / ITU / WAV / FFmpeg 5.1 & 7.1 layout: FL(0), FR(1), FC(2)
						sample = f[2] * kInv;
					} else {
						sample = 0.5f * (f[0] + f[1]) * kInv;
					}
					break;
				case AudioChannelMode::DiffLR:
					sample = 0.5f * (static_cast<float>(f[0]) - static_cast<float>(f[1])) * kInv;
					break;
				case AudioChannelMode::LeftOnly:
					sample = f[0] * kInv;
					break;
				case AudioChannelMode::RightOnly:
					sample = f[1] * kInv;
					break;
				case AudioChannelMode::StereoDownmix:
				default:
					if (src_channels >= 6) {
						// Weighted 5.1/7.1 downmix prioritizing dialogue clarity (FL, FR, FC, BL/SL, BR/SR)
						float const fl = f[0] * kInv;
						float const fr = f[1] * kInv;
						float const fc = f[2] * kInv;
						float const sl = f[4] * kInv;
						float const sr = f[5] * kInv;
						sample = std::clamp(0.35f * (fl + fr) + 0.50f * fc + 0.20f * (sl + sr), -1.0f, 1.0f);
					} else {
						float sum = 0.0f;
						for (int c = 0; c < src_channels; ++c) sum += f[c] * kInv;
						sample = sum / static_cast<float>(src_channels);
					}
					break;
			}
		}
		dst_mono[i] = FloatToS16(sample);
	}
}

void MixInterleavedS16ToStereoFloat(
	int16_t const* src,
	int src_channels,
	size_t frame_count,
	AudioChannelMode mode,
	float *dst_left,
	float *dst_right) noexcept
{
	if (!src || !dst_left || !dst_right || src_channels <= 0 || frame_count == 0) return;
	constexpr float kInv = 1.0f / 32768.0f;

	for (size_t i = 0; i < frame_count; ++i) {
		int16_t const* f = src + i * static_cast<size_t>(src_channels);
		float l = 0.0f, r = 0.0f;
		if (src_channels == 1) {
			l = r = f[0] * kInv;
		} else {
			switch (mode) {
				case AudioChannelMode::CenterFC:
					if (src_channels >= 3) {
						l = r = f[2] * kInv;
					} else {
						l = r = 0.5f * (f[0] + f[1]) * kInv;
					}
					break;
				case AudioChannelMode::DiffLR:
					l = r = 0.5f * (static_cast<float>(f[0]) - static_cast<float>(f[1])) * kInv;
					break;
				case AudioChannelMode::LeftOnly:
					l = r = f[0] * kInv;
					break;
				case AudioChannelMode::RightOnly:
					l = r = f[1] * kInv;
					break;
				case AudioChannelMode::StereoDownmix:
				default:
					if (src_channels >= 6) {
						float const fl = f[0] * kInv;
						float const fr = f[1] * kInv;
						float const fc = f[2] * kInv;
						float const sl = f[4] * kInv;
						float const sr = f[5] * kInv;
						l = std::clamp(0.50f * fl + 0.3535f * fc + 0.3535f * sl, -1.0f, 1.0f);
						r = std::clamp(0.50f * fr + 0.3535f * fc + 0.3535f * sr, -1.0f, 1.0f);
					} else {
						l = f[0] * kInv;
						r = f[1] * kInv;
					}
					break;
			}
		}
		dst_left[i] = l;
		dst_right[i] = r;
	}
}

struct AudioDspProcessor::Impl {
	int sample_rate = 48000;
	int output_channels = 2;
	AudioDspConfig config{};

	signalsmith::stretch::SignalsmithStretch<float> stretch;
	bool stretch_configured = false;

	BiquadState hp_l, hp_r;
	BiquadState lp_l, lp_r;
	std::vector<float> tmp_l, tmp_r;

	void UpdateFilters() {
		double const sr = static_cast<double>(std::max(8000, sample_rate));
		if (config.vocal_filter == VocalFilterMode::HighPass80Hz) {
			hp_l.SetHighPass(sr, 80.0);
			hp_r.SetHighPass(sr, 80.0);
		} else if (config.vocal_filter == VocalFilterMode::VocalBandPass) {
			hp_l.SetHighPass(sr, 300.0);
			hp_r.SetHighPass(sr, 300.0);
			lp_l.SetLowPass(sr, 3400.0);
			lp_r.SetLowPass(sr, 3400.0);
		}
	}
};

AudioDspProcessor::AudioDspProcessor() : impl_(std::make_unique<Impl>()) {}
AudioDspProcessor::~AudioDspProcessor() = default;

void AudioDspProcessor::Configure(int sample_rate, int output_channels, AudioDspConfig const& cfg) {
	impl_->sample_rate = std::max(8000, sample_rate);
	impl_->output_channels = std::clamp(output_channels, 1, 2);
	impl_->config = cfg;
	impl_->config.playback_speed = std::clamp(cfg.playback_speed, 0.5, 2.0);

	impl_->stretch.presetCheaper(2, static_cast<float>(impl_->sample_rate));
	impl_->stretch.setTransposeFactor(1.0f);
	impl_->stretch_configured = true;
	impl_->hp_l.Reset();
	impl_->hp_r.Reset();
	impl_->lp_l.Reset();
	impl_->lp_r.Reset();
	impl_->UpdateFilters();
}

void AudioDspProcessor::UpdateConfig(AudioDspConfig const& cfg) {
	bool const filter_changed = (impl_->config.vocal_filter != cfg.vocal_filter);
	impl_->config = cfg;
	impl_->config.playback_speed = std::clamp(cfg.playback_speed, 0.5, 2.0);
	if (filter_changed) {
		impl_->hp_l.Reset();
		impl_->hp_r.Reset();
		impl_->lp_l.Reset();
		impl_->lp_r.Reset();
		impl_->UpdateFilters();
	}
}

AudioDspConfig const& AudioDspProcessor::Config() const noexcept {
	return impl_->config;
}

void AudioDspProcessor::Reset(int64_t) {
	if (impl_->stretch_configured) {
		impl_->stretch.reset();
	}
	impl_->hp_l.Reset();
	impl_->hp_r.Reset();
	impl_->lp_l.Reset();
	impl_->lp_r.Reset();
}

double AudioDspProcessor::Speed() const noexcept {
	return impl_->config.playback_speed;
}

void AudioDspProcessor::ProcessBlock(
	float const* in_left,
	float const* in_right,
	size_t in_frames,
	float *out_interleaved,
	size_t out_frames)
{
	if (!in_left || !out_interleaved || out_frames == 0) return;
	float const* in_r = in_right ? in_right : in_left;

	impl_->tmp_l.resize(out_frames);
	impl_->tmp_r.resize(out_frames);

	bool const bypass_stretch = (in_frames == out_frames) && (std::fabs(impl_->config.playback_speed - 1.0) < 1e-3);
	if (bypass_stretch || !impl_->stretch_configured) {
		size_t const copy_n = std::min(in_frames, out_frames);
		std::copy_n(in_left, copy_n, impl_->tmp_l.data());
		std::copy_n(in_r, copy_n, impl_->tmp_r.data());
		if (copy_n < out_frames) {
			std::fill(impl_->tmp_l.begin() + copy_n, impl_->tmp_l.end(), 0.0f);
			std::fill(impl_->tmp_r.begin() + copy_n, impl_->tmp_r.end(), 0.0f);
		}
	} else {
		float const* in_ptrs[2] = { in_left, in_r };
		float *out_ptrs[2] = { impl_->tmp_l.data(), impl_->tmp_r.data() };
		impl_->stretch.process(in_ptrs, static_cast<int>(in_frames), out_ptrs, static_cast<int>(out_frames));
	}

	bool const apply_hp = (impl_->config.vocal_filter == VocalFilterMode::HighPass80Hz ||
	                       impl_->config.vocal_filter == VocalFilterMode::VocalBandPass);
	bool const apply_lp = (impl_->config.vocal_filter == VocalFilterMode::VocalBandPass);
	bool const apply_lim = impl_->config.normalize_limiter || apply_lp;
	float const makeup_gain = apply_lp ? 1.35f : 1.0f;

	for (size_t i = 0; i < out_frames; ++i) {
		float l = impl_->tmp_l[i];
		float r = impl_->tmp_r[i];

		if (apply_hp) {
			l = impl_->hp_l.Process(l);
			r = impl_->hp_r.Process(r);
		}
		if (apply_lp) {
			l = impl_->lp_l.Process(l) * makeup_gain;
			r = impl_->lp_r.Process(r) * makeup_gain;
		}
		if (apply_lim) {
			l = SoftLimit(l);
			r = SoftLimit(r);
		} else {
			l = std::clamp(l, -1.0f, 1.0f);
			r = std::clamp(r, -1.0f, 1.0f);
		}

		if (impl_->output_channels == 1) {
			out_interleaved[i] = 0.5f * (l + r);
		} else {
			out_interleaved[i * 2 + 0] = l;
			out_interleaved[i * 2 + 1] = r;
		}
	}
}

} // namespace hibiki
