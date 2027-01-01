// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/simd_fft.h"

#include <pffft.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

namespace hibiki {

SpectrumScale ParseSpectrumScale(std::string_view s) noexcept {
	if (s == "linear") return SpectrumScale::Linear;
	if (s == "mel") return SpectrumScale::Mel;
	return SpectrumScale::Log;
}

double MapSpectrumRowToBin(
	double y_norm,
	int num_bins,
	double sample_rate,
	SpectrumScale scale,
	double min_hz) noexcept
{
	if (num_bins <= 1 || sample_rate <= 0.0) return 0.0;
	double const t = std::clamp(y_norm, 0.0, 1.0);
	double const nyquist = sample_rate * 0.5;
	double const max_bin = static_cast<double>(num_bins - 1);

	switch (scale) {
		case SpectrumScale::Linear:
			return t * max_bin;
		case SpectrumScale::Log: {
			double const fmin = std::clamp(min_hz, 20.0, nyquist * 0.25);
			double const hz = fmin * std::pow(nyquist / fmin, t);
			return std::clamp((hz / nyquist) * max_bin, 0.0, max_bin);
		}
		case SpectrumScale::Mel: {
			auto hz_to_mel = [](double hz) { return 2595.0 * std::log10(1.0 + hz / 700.0); };
			auto mel_to_hz = [](double mel) { return 700.0 * (std::pow(10.0, mel / 2595.0) - 1.0); };
			double const mel_min = hz_to_mel(std::max(0.0, min_hz));
			double const mel_max = hz_to_mel(nyquist);
			double const hz = mel_to_hz(mel_min + t * (mel_max - mel_min));
			return std::clamp((hz / nyquist) * max_bin, 0.0, max_bin);
		}
	}
	return t * max_bin;
}

struct SimdRealFft::Impl {
	pffft::PFFFT_Setup *setup = nullptr;
	float *in_buf = nullptr;
	float *out_buf = nullptr;
	float *work_buf = nullptr;
	std::vector<float> window;
	float inv_scale = 1.0f;

	~Impl() {
		if (work_buf) pffft::pffft_aligned_free(work_buf);
		if (out_buf) pffft::pffft_aligned_free(out_buf);
		if (in_buf) pffft::pffft_aligned_free(in_buf);
		if (setup) pffft::pffft_destroy_setup(setup);
	}
};

SimdRealFft::SimdRealFft(int fft_size)
: fft_size_(std::clamp(fft_size, 32, 16384))
, impl_(std::make_unique<Impl>())
{
	// Ensure multiple of 32 (required by pffft real transform)
	fft_size_ = (fft_size_ / 32) * 32;
	if (fft_size_ < 32) fft_size_ = 32;

	impl_->setup = pffft::pffft_new_setup(fft_size_, pffft::PFFFT_REAL);
	impl_->in_buf = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size_)));
	impl_->out_buf = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size_)));
	impl_->work_buf = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size_)));

	impl_->window.resize(static_cast<size_t>(fft_size_));
	for (int i = 0; i < fft_size_; ++i) {
		impl_->window[i] = static_cast<float>(
			0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(fft_size_))));
	}
	impl_->inv_scale = 1.0f / (static_cast<float>(fft_size_) * static_cast<float>(fft_size_));
}

SimdRealFft::~SimdRealFft() = default;

void SimdRealFft::ComputePowerSpectrum(int16_t const* samples, float *out_power) noexcept {
	if (!samples || !out_power || !impl_->setup) return;
	constexpr float kInvS16 = 1.0f / 32768.0f;
	for (int i = 0; i < fft_size_; ++i) {
		impl_->in_buf[i] = static_cast<float>(samples[i]) * kInvS16 * impl_->window[i];
	}
	pffft::pffft_transform_ordered(impl_->setup, impl_->in_buf, impl_->out_buf, impl_->work_buf, pffft::PFFFT_FORWARD);

	float const* o = impl_->out_buf;
	float const s = impl_->inv_scale;
	out_power[0] = (o[0] * o[0]) * s;
	int const half = fft_size_ / 2;
	for (int k = 1; k < half; ++k) {
		float const re = o[2 * k];
		float const im = o[2 * k + 1];
		out_power[k] = (re * re + im * im) * s;
	}
	out_power[half] = (o[1] * o[1]) * s;
}

void SimdRealFft::ComputePowerSpectrumFloat(float const* samples, float *out_power) noexcept {
	if (!samples || !out_power || !impl_->setup) return;
	for (int i = 0; i < fft_size_; ++i) {
		impl_->in_buf[i] = samples[i] * impl_->window[i];
	}
	pffft::pffft_transform_ordered(impl_->setup, impl_->in_buf, impl_->out_buf, impl_->work_buf, pffft::PFFFT_FORWARD);

	float const* o = impl_->out_buf;
	float const s = impl_->inv_scale;
	out_power[0] = (o[0] * o[0]) * s;
	int const half = fft_size_ / 2;
	for (int k = 1; k < half; ++k) {
		float const re = o[2 * k];
		float const im = o[2 * k + 1];
		out_power[k] = (re * re + im * im) * s;
	}
	out_power[half] = (o[1] * o[1]) * s;
}

} // namespace hibiki
