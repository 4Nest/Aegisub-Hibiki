// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file runtime_caps.h
/// @brief Probes and self-tests M0 foundation libraries (JSON, HTTP/Winsock, Stretch, SIMD FFT, Win32 libs).

#pragma once

#include <string>

namespace hibiki {

struct RuntimeCapabilities {
	std::string foundation_version = "M0";
	std::string json_library;
	std::string http_library;
	bool has_signalsmith_stretch = false;
	bool has_pffft = false;
	bool has_win32_media_stack = false;
	bool ffmpeg_d3d11va = false;
	bool ffmpeg_dxva2 = false;
	bool ffmpeg_nvdec = false;
};

RuntimeCapabilities ProbeRuntimeCapabilities();
std::string SerializeCapabilitiesJson(RuntimeCapabilities const& caps);

/// Smoke tests verifying compiled-in M0 dependencies execute cleanly with zero macro/ABI conflicts.
bool SelfTestJsonAndHttp();
double SelfTestAudioStretchRms(float speed_ratio = 1.5f);
double SelfTestSimdFftPeakHz(int fft_size = 1024, float sample_rate = 48000.0f, float tone_hz = 1500.0f);

} // namespace hibiki
