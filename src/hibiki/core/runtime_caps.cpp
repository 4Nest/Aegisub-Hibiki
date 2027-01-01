// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/runtime_caps.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4127 4244 4305 4456)
#endif
#include <nlohmann/json.hpp>
#include <httplib/httplib.h>
#include <signalsmith-stretch/signalsmith-stretch.h>
#include <pffft.h>

#ifdef _WIN32
#include <avrt.h>
#include <d3d11.h>
#include <dxgi.h>
#endif

#include <cmath>
#include <numbers>
#include <vector>

namespace hibiki {

RuntimeCapabilities ProbeRuntimeCapabilities() {
	RuntimeCapabilities caps;
	caps.json_library = "nlohmann/json " +
		std::to_string(NLOHMANN_JSON_VERSION_MAJOR) + "." +
		std::to_string(NLOHMANN_JSON_VERSION_MINOR) + "." +
		std::to_string(NLOHMANN_JSON_VERSION_PATCH);
	caps.http_library = "cpp-httplib " CPPHTTPLIB_VERSION;
	caps.has_signalsmith_stretch = true;
	caps.has_pffft = true;

#ifdef _WIN32
	// Reference DXGI / D3D11 / Avrt symbols lightly to ensure link integrity on Windows x64.
	IDXGIFactory1 *factory = nullptr;
	HRESULT const hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory));
	if (SUCCEEDED(hr) && factory) {
		caps.has_win32_media_stack = true;
		factory->Release();
	}
#endif

#ifdef WITH_HIBIKI_FFMPEG_D3D11VA
	caps.ffmpeg_d3d11va = (WITH_HIBIKI_FFMPEG_D3D11VA != 0);
#endif
#ifdef WITH_HIBIKI_FFMPEG_DXVA2
	caps.ffmpeg_dxva2 = (WITH_HIBIKI_FFMPEG_DXVA2 != 0);
#endif
#ifdef WITH_HIBIKI_FFMPEG_NVDEC
	caps.ffmpeg_nvdec = (WITH_HIBIKI_FFMPEG_NVDEC != 0);
#endif

	return caps;
}

std::string SerializeCapabilitiesJson(RuntimeCapabilities const& caps) {
	nlohmann::json j = {
		{"foundation_version", caps.foundation_version},
		{"json_library", caps.json_library},
		{"http_library", caps.http_library},
		{"has_signalsmith_stretch", caps.has_signalsmith_stretch},
		{"has_pffft", caps.has_pffft},
		{"has_win32_media_stack", caps.has_win32_media_stack},
		{"ffmpeg_hwaccel", {
			{"d3d11va", caps.ffmpeg_d3d11va},
			{"dxva2", caps.ffmpeg_dxva2},
			{"nvdec", caps.ffmpeg_nvdec},
		}},
	};
	return j.dump();
}

bool SelfTestJsonAndHttp() {
	auto const raw = SerializeCapabilitiesJson(ProbeRuntimeCapabilities());
	auto const parsed = nlohmann::json::parse(raw);
	if (parsed.at("foundation_version").get<std::string>() != "M0") {
		return false;
	}

	// Verify cpp-httplib constructs cleanly in the isolated Winsock2 PCH TU.
	httplib::Server srv;
	srv.Get("/health", [](httplib::Request const&, httplib::Response &res) {
		res.set_content("{\"ok\":true}", "application/json");
	});
	return srv.is_valid();
}

double SelfTestAudioStretchRms(float speed_ratio) {
	constexpr float kSampleRate = 48000.0f;
	constexpr int kInSamples = 16384;
	int const out_samples = std::max(1024, static_cast<int>(kInSamples / speed_ratio));

	signalsmith::stretch::SignalsmithStretch<float> stretch;
	stretch.presetDefault(1, kSampleRate);

	std::vector<float> input(kInSamples);
	for (int i = 0; i < kInSamples; ++i) {
		input[i] = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * static_cast<float>(i) / kSampleRate);
	}
	std::vector<float> output(out_samples, 0.0f);

	float *in_ptrs[1] = { input.data() };
	float *out_ptrs[1] = { output.data() };
	stretch.process(in_ptrs, kInSamples, out_ptrs, out_samples);

	// Measure RMS on the steady-state second half after initial STFT latency settles.
	double sum_sq = 0.0;
	int const start = out_samples / 2;
	int const count = out_samples - start;
	for (int i = start; i < out_samples; ++i) {
		if (!std::isfinite(output[i])) return -1.0;
		sum_sq += static_cast<double>(output[i]) * static_cast<double>(output[i]);
	}
	return std::sqrt(sum_sq / static_cast<double>(count));
}

double SelfTestSimdFftPeakHz(int fft_size, float sample_rate, float tone_hz) {
	if (fft_size < 32 || (fft_size % 32) != 0) return -1.0;

	pffft::PFFFT_Setup *setup = pffft::pffft_new_setup(fft_size, pffft::PFFFT_REAL);
	if (!setup) return -1.0;

	auto *in = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size)));
	auto *out = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size)));
	auto *work = static_cast<float *>(pffft::pffft_aligned_malloc(sizeof(float) * static_cast<size_t>(fft_size)));

	for (int i = 0; i < fft_size; ++i) {
		// Hann window * pure sine
		double const win = 0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(fft_size)));
		double const sig = std::sin(2.0 * std::numbers::pi * static_cast<double>(tone_hz) * static_cast<double>(i) / static_cast<double>(sample_rate));
		in[i] = static_cast<float>(win * sig);
	}

	pffft::pffft_transform_ordered(setup, in, out, work, pffft::PFFFT_FORWARD);

	int best_bin = 0;
	double best_mag2 = -1.0;
	// Ordered real FFT layout: out[0]=DC, out[1]=Nyquist, out[2*k]=Re(k), out[2*k+1]=Im(k)
	for (int k = 1; k < fft_size / 2; ++k) {
		double const re = out[2 * k];
		double const im = out[2 * k + 1];
		double const mag2 = re * re + im * im;
		if (mag2 > best_mag2) {
			best_mag2 = mag2;
			best_bin = k;
		}
	}

	pffft::pffft_aligned_free(work);
	pffft::pffft_aligned_free(out);
	pffft::pffft_aligned_free(in);
	pffft::pffft_destroy_setup(setup);

	return static_cast<double>(best_bin) * static_cast<double>(sample_rate) / static_cast<double>(fft_size);
}

} // namespace hibiki

#ifdef _MSC_VER
#pragma warning(pop)
#endif
