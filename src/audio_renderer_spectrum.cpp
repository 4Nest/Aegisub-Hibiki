// Copyright (c) 2005-2006, Rodrigo Braz Monteiro
// Copyright (c) 2006-2010, Niels Martin Hansen
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
//   * Redistributions of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//   * Redistributions in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//   * Neither the name of the Aegisub Group nor the names of its contributors
//     may be used to endorse or promote products derived from this software
//     without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Aegisub Project http://www.aegisub.org/

/// @file audio_renderer_spectrum.cpp
/// @brief Caching frequency-power spectrum renderer for audio display
/// @ingroup audio_ui

#include "audio_renderer_spectrum.h"

#include "audio_colorscheme.h"
#include "hibiki/simd_fft.h"
#include "options.h"

#include <libaegisub/audio/provider.h>

#include <algorithm>
#include <cmath>

#include <wx/image.h>
#include <wx/dcmemory.h>

/// Allocates blocks of derived data for the audio spectrum
struct AudioSpectrumCacheBlockFactory {
	typedef std::unique_ptr<float, std::default_delete<float[]>> BlockType;

	/// Pointer back to the owning spectrum renderer
	AudioSpectrumRenderer *spectrum;

	/// @brief Allocate and fill a data block
	/// @param i Index of the block to produce data for
	/// @return Newly allocated and filled block
	///
	/// The filling is delegated to the spectrum renderer
	BlockType ProduceBlock(size_t i)
	{
		auto res = new float[((size_t)1)<<spectrum->derivation_size];
		spectrum->FillBlock(i, res);
		return BlockType(res);
	}

	/// @brief Calculate the in-memory size of a spec
	/// @return The size in bytes of a spectrum cache block
	size_t GetBlockSize() const
	{
		return sizeof(float) << spectrum->derivation_size;
	}
};

/// @brief Cache for audio spectrum frequency-power data
class AudioSpectrumCache
: public DataBlockCache<float, 10, AudioSpectrumCacheBlockFactory> {
public:
	AudioSpectrumCache(size_t block_count, AudioSpectrumRenderer *renderer)
	: DataBlockCache(block_count, AudioSpectrumCacheBlockFactory{renderer})
	{
	}
};

AudioSpectrumRenderer::AudioSpectrumRenderer(std::string const& color_scheme_name)
{
	colors.reserve(AudioStyle_MAX);
	for (int i = 0; i < AudioStyle_MAX; ++i)
		colors.emplace_back(12, color_scheme_name, i);
}

AudioSpectrumRenderer::~AudioSpectrumRenderer()
{
	// This sequence will clean up
	provider = nullptr;
	RecreateCache();
}

void AudioSpectrumRenderer::RecreateCache()
{
	update_derivation_values ();

#ifdef WITH_FFTW3
	if (dft_plan)
	{
		fftw_destroy_plan(dft_plan);
		fftw_free(dft_input);
		fftw_free(dft_output);
		dft_plan = nullptr;
		dft_input = nullptr;
		dft_output = nullptr;
	}
#endif

	if (provider)
	{
		size_t block_count = (size_t)((provider->GetNumSampleFrames() + ((size_t)1<<derivation_dist) - 1) >> derivation_dist);
		cache = std::make_unique<AudioSpectrumCache>(block_count, this);

#ifdef WITH_FFTW3
		dft_input = fftw_alloc_real(2<<derivation_size);
		dft_output = fftw_alloc_complex(2<<derivation_size);
		dft_plan = fftw_plan_dft_r2c_1d(
			2<<derivation_size,
			dft_input,
			dft_output,
			FFTW_MEASURE);
#else
		const int fft_n = 2 << derivation_size;
		simd_fft = std::make_unique<hibiki::SimdRealFft>(fft_n);
		simd_power.resize(static_cast<size_t>(simd_fft->NumBins()));
#endif
		audio_scratch.resize(2 << derivation_size);
	}
#ifndef WITH_FFTW3
	else
	{
		simd_fft.reset();
	}
#endif
}

void AudioSpectrumRenderer::OnSetProvider()
{
	RecreateCache();
}

void AudioSpectrumRenderer::SetResolution(size_t _derivation_size, size_t _derivation_dist)
{
	if (derivation_dist_user != _derivation_dist)
	{
		derivation_dist_user = _derivation_dist;
		update_derivation_values ();
		AgeCache (0);
	}

	if (derivation_size_user != _derivation_size)
	{
		derivation_size_user = _derivation_size;
		RecreateCache();
	}
}

void AudioSpectrumRenderer::set_reference_frequency_position (float pos_fref_)
{
	assert (pos_fref_ > 0.f);
	assert (pos_fref_ < 1.f);

	pos_fref = pos_fref_;
}


template<class T>
void AudioSpectrumRenderer::ConvertToFloat(size_t count, T *dest) {
	for (size_t si = 0; si < count; ++si)
	{
		dest[si] = (T)(audio_scratch[si]) / 32768.0;
	}
}

void AudioSpectrumRenderer::update_derivation_values ()
{
	// Below this sampling rate (Hz), the derivation values are identical to
	// the user-provided ones. Otherwise, they are scaled according to the
	// ratio between the sampling rates.
	// The threshold is set at 50 kHz so with standard rates like 48 kHz,
	// the values are kept identical, and scaled with higher standard rates
	// like 88.2 or 96 kHz.
	constexpr float sample_rate_ref = 50000.f;

	derivation_dist = derivation_dist_user;
	derivation_size = derivation_size_user;

	if (provider != nullptr)
	{
		const int sample_rate = provider->GetSampleRate ();
		float mult = float (sample_rate) / sample_rate_ref;
		while (mult > 1)
		{
			++ derivation_dist;
			++ derivation_size;
			mult *= 0.5f;
		}
	}
}

void AudioSpectrumRenderer::FillBlock(size_t block_index, float *block)
{
	assert(cache);
	assert(block);

	int64_t first_sample = (((int64_t)block_index) << derivation_dist) - ((int64_t)1 << derivation_size);
	provider->GetAudio(&audio_scratch[0], first_sample, 2 << derivation_size);

	// Because the FFTs used here are unnormalized DFTs, we have to compensate
	// the possible length difference between derivation_size used in the
	// calculations and its user-provided counterpart. Thus, the display is
	// kept independent of the sampling rate.
	const float scale_fix =
		1.f / sqrtf (float (1 << (derivation_size - derivation_size_user)));

#ifdef WITH_FFTW3
	ConvertToFloat(2 << derivation_size, dft_input);

	fftw_execute(dft_plan);

	double scale_factor = scale_fix * 9 / sqrt(2 << (derivation_size + 1));

	fftw_complex *o = dft_output;
	for (size_t si = (size_t)1<<derivation_size; si > 0; --si)
	{
		*block++ = log10( sqrt(o[0][0] * o[0][0] + o[0][1] * o[0][1]) * scale_factor + 1 );
		o++;
	}
#else
	if (!simd_fft) return;
	simd_fft->ComputePowerSpectrum(audio_scratch.data(), simd_power.data());

	// SimdRealFft outputs (|X[k]|/N)^2 with Hann window (coherent gain 0.5).
	// Restore exact amplitude parity with Aegisub's reference spectrum color scale.
	const float fft_n = static_cast<float>(2 << derivation_size);
	const float combined_scale = scale_fix * 9.0f * std::sqrt(2.0f * fft_n);

	const size_t num_bins = static_cast<size_t>(1) << derivation_size;
	for (size_t si = 0; si < num_bins; ++si)
	{
		*block++ = std::log10(std::sqrt(simd_power[si]) * combined_scale + 1.0f);
	}
#endif
}

void AudioSpectrumRenderer::Render(wxBitmap &bmp, int start, AudioRenderingStyle style)
{
	// Misc. utility functions
	auto floor_int = [] (float val) { return int (floorf (val       )); };
	auto round_int = [] (float val) { return int (floorf (val + 0.5f)); };

	if (!cache)
		return;

	assert(bmp.IsOk());
	assert(bmp.GetDepth() == 24 || bmp.GetDepth() == 32);

	int end = start + bmp.GetWidth();

	assert(start >= 0);
	assert(end >= 0);
	assert(end >= start);

	// Prepare an image buffer to write
	wxImage img(bmp.GetSize());
	unsigned char *imgdata = img.GetData();
	ptrdiff_t stride = img.GetWidth()*3;
	int imgheight = img.GetHeight();

	const AudioColorScheme *pal = &colors[style];

	// Sampling rate, in Hz.
	const float sample_rate = float (provider->GetSampleRate ());

	// Number of FFT bins, excluding the "Nyquist" one
	const int nbr_bins = 1 << derivation_size;

	// minband and maxband define an half-open range.
	int minband = 1; // Starts at 1, we don't care about showing the DC.
	int maxband = std::min (
		round_int (nbr_bins * max_freq / (sample_rate * 0.5f)),
		nbr_bins
	);
	assert (minband < maxband);

	// Precomputes this once, this will be useful for the log curve.
	const float scale_log = logf (maxband / minband);

	// Turns the user-specified 1 kHz position into a ratio between the linear
	// and logarithmic curves that we can directly use in the following
	// calculations.
	assert (pos_fref > 0);
	assert (pos_fref < 1);
	float b_fref         = nbr_bins * freq_ref / (sample_rate * 0.5f);
	b_fref               = mid (1.f, b_fref, float (maxband - 1));
	const float clin     = minband + (maxband - minband) * pos_fref;
	const float clog     = minband * expf (pos_fref * scale_log);
	float log_ratio_calc = (b_fref - clin) / (clog - clin);
	log_ratio_calc       = mid (0.f, log_ratio_calc, 1.f);

	const auto scale_mode = hibiki::ParseSpectrumScale(OPT_GET("Hibiki/Audio/Spectrum Scale")->GetString());
	const bool overlay_waveform = OPT_GET("Hibiki/Audio/Waveform Overlay")->GetBool();
	const double effective_sr = std::min<double>(sample_rate, max_freq * 2.0);

	// Precompute vertical row -> FFT bin edges once per bitmap strip for Linear/Log/Mel
	std::vector<float> row_bins(static_cast<size_t>(imgheight + 1));
	for (int y = 0; y <= imgheight; ++y)
	{
		const double y_norm = static_cast<double>(y) / static_cast<double>(std::max(1, imgheight));
		double mapped = hibiki::MapSpectrumRowToBin(y_norm, maxband, effective_sr, scale_mode, 40.0);
		row_bins[static_cast<size_t>(y)] = static_cast<float>(std::clamp<double>(mapped, minband, maxband));
	}

	// ax = absolute x, absolute to the virtual spectrum bitmap
	for (int ax = start; ax < end; ++ax)
	{
		// Derived audio data
		size_t block_index = (size_t)(ax * pixel_ms * provider->GetSampleRate() / 1000) >> derivation_dist;
		float *power = &cache->Get(block_index);

		// Prepare bitmap writing
		unsigned char *px = imgdata + (imgheight-1) * stride + (ax - start) * 3;

		for (int y = 0; y < imgheight; ++y)
		{
			const float bin_prv = y > 0 ? row_bins[static_cast<size_t>(y - 1)] : row_bins[0];
			const float bin_cur = row_bins[static_cast<size_t>(y)];
			const float bin_nxt = row_bins[static_cast<size_t>(y + 1)];

			float val = 0;

			// Interpolate between consecutive bins
			if (bin_nxt - bin_prv < 2.0f)
			{
				const int   bin_0 = std::clamp(floor_int (bin_cur), 0, nbr_bins - 1);
				const int   bin_1 = std::min (bin_0 + 1, nbr_bins - 1);
				const float frac  = std::clamp(bin_cur - float (bin_0), 0.0f, 1.0f);
				const float v0    = power [bin_0];
				const float v1    = power [bin_1];
				val = v0 + frac * (v1 - v0);
			}
			// Pick the greatest bin on the interval
			else
			{
				int bin_inf = std::clamp(floor_int ((bin_prv + bin_cur) * 0.5f), 0, nbr_bins - 2);
				int bin_sup = std::clamp(floor_int ((bin_cur + bin_nxt) * 0.5f), bin_inf + 1, nbr_bins - 1);
				val = *std::max_element (&power [bin_inf], &power [bin_sup]);
			}

			pal->map (val * amplitude_scale, px);

			px -= stride;
		}
	}

	// Optional Hibiki waveform peak envelope overlay blended on top of the spectrogram
	if (overlay_waveform && imgheight >= 4)
	{
		const double samples_per_px = pixel_ms * provider->GetSampleRate() / 1000.0;
		const int64_t total_frames = provider->GetNumSampleFrames();
		const int64_t s_start = static_cast<int64_t>(std::floor(start * samples_per_px));
		const int64_t s_end = std::min<int64_t>(total_frames, static_cast<int64_t>(std::ceil(end * samples_per_px)));
		if (s_end > s_start)
		{
			std::vector<int16_t> pcm(static_cast<size_t>(s_end - s_start));
			provider->GetAudio(pcm.data(), s_start, s_end - s_start);
			const int mid_y = imgheight / 2;
			const float half_h = static_cast<float>(imgheight) * 0.48f * amplitude_scale;

			for (int ax = start; ax < end; ++ax)
			{
				const int64_t col_s0 = std::max<int64_t>(s_start, static_cast<int64_t>(std::floor(ax * samples_per_px)));
				const int64_t col_s1 = std::min<int64_t>(s_end, static_cast<int64_t>(std::ceil((ax + 1) * samples_per_px)));
				if (col_s1 <= col_s0) continue;

				int16_t vmin = 0, vmax = 0;
				for (int64_t s = col_s0; s < col_s1; ++s)
				{
					const int16_t v = pcm[static_cast<size_t>(s - s_start)];
					if (v < vmin) vmin = v;
					if (v > vmax) vmax = v;
				}
				const int y_top = std::clamp(mid_y - static_cast<int>(std::lround((vmax / 32768.0f) * half_h)), 0, imgheight - 1);
				const int y_bot = std::clamp(mid_y - static_cast<int>(std::lround((vmin / 32768.0f) * half_h)), 0, imgheight - 1);
				const int y0 = std::min(y_top, y_bot);
				const int y1 = std::max(y_top, y_bot);
				for (int y = y0; y <= y1; ++y)
				{
					unsigned char *px = imgdata + y * stride + (ax - start) * 3;
					const bool is_edge = (y == y0 || y == y1);
					const float alpha = is_edge ? 0.65f : 0.22f;
					px[0] = static_cast<unsigned char>(px[0] * (1.0f - alpha) + 235.0f * alpha);
					px[1] = static_cast<unsigned char>(px[1] * (1.0f - alpha) + 250.0f * alpha);
					px[2] = static_cast<unsigned char>(px[2] * (1.0f - alpha) + 255.0f * alpha);
				}
			}
		}
	}

	wxBitmap tmpbmp(img);
	wxMemoryDC targetdc(bmp);
	targetdc.DrawBitmap(tmpbmp, 0, 0);
}

void AudioSpectrumRenderer::RenderBlank(wxDC &dc, const wxRect &rect, AudioRenderingStyle style)
{
	// Get the colour of silence
	wxColour col = colors[style].get(0.0f);
	dc.SetBrush(wxBrush(col));
	dc.SetPen(wxPen(col));
	dc.DrawRectangle(rect);
}

void AudioSpectrumRenderer::AgeCache(size_t max_size)
{
	if (cache)
		cache->Age(max_size);
}
