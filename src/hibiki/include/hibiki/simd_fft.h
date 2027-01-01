// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file simd_fft.h
/// @brief Thread-safe pffft SIMD Real FFT wrapper & linear/log/Mel frequency scale mappers.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace hibiki {

enum class SpectrumScale : int {
	Linear = 0,
	Log = 1,
	Mel = 2,
};

SpectrumScale ParseSpectrumScale(std::string_view s) noexcept;

/// Compute fractional FFT bin index for vertical spectrogram row `y_norm` in [0, 1] (0 = low freq, 1 = Nyquist).
double MapSpectrumRowToBin(
	double y_norm,
	int num_bins,
	double sample_rate,
	SpectrumScale scale,
	double min_hz = 40.0) noexcept;

/// SIMD-accelerated real-to-power-spectrum FFT using pffft (SSE/AVX/NEON).
class SimdRealFft {
public:
	explicit SimdRealFft(int fft_size);
	~SimdRealFft();

	SimdRealFft(SimdRealFft const&) = delete;
	SimdRealFft& operator=(SimdRealFft const&) = delete;

	int Size() const noexcept { return fft_size_; }
	int NumBins() const noexcept { return fft_size_ / 2 + 1; }

	/// Compute normalized power spectrum `out_power[0 .. fft_size/2]` from `fft_size` int16 samples
	/// with a precomputed Hann window. Thread-safe when each worker holds its own SimdRealFft instance.
	void ComputePowerSpectrum(int16_t const* samples, float *out_power) noexcept;

	/// Compute normalized power spectrum from float samples.
	void ComputePowerSpectrumFloat(float const* samples, float *out_power) noexcept;

private:
	struct Impl;
	int fft_size_ = 0;
	std::unique_ptr<Impl> impl_;
};

} // namespace hibiki
