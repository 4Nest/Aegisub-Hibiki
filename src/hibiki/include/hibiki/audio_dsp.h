// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file audio_dsp.h
/// @brief Real-time audio DSP chain: Signalsmith Stretch (0.5x-2.0x pitch-preserving speed),
///        multi-channel monitoring matrix (5.1/7.1 FC isolation, L-R diff), vocal IIR filters,
///        and soft peak limiter.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace hibiki {

enum class AudioChannelMode : int {
	StereoDownmix = 0, ///< Standard stereo / ITU downmix
	CenterFC = 1,      ///< 5.1/7.1 Front Center (ch[2]) isolated; 2ch falls back to (L+R)*0.5
	DiffLR = 2,        ///< Side / Vocal cancel (L - R) * 0.5
	LeftOnly = 3,      ///< Left channel mono monitor
	RightOnly = 4,     ///< Right channel mono monitor
};

enum class VocalFilterMode : int {
	Off = 0,
	HighPass80Hz = 1,       ///< Remove low-end rumble/explosion below 80 Hz
	VocalBandPass = 2,      ///< Isolate 300 Hz - 3.4 kHz dialogue band
};

struct AudioDspConfig {
	double playback_speed = 1.0; ///< Clamped to [0.5, 2.0]
	AudioChannelMode channel_mode = AudioChannelMode::StereoDownmix;
	VocalFilterMode vocal_filter = VocalFilterMode::Off;
	bool normalize_limiter = false;

	bool operator==(AudioDspConfig const&) const = default;
};

AudioChannelMode ParseAudioChannelMode(std::string_view s) noexcept;
std::string_view AudioChannelModeToString(AudioChannelMode m) noexcept;

/// Mix interleaved N-channel int16 PCM into mono int16 according to AudioChannelMode.
/// Used by Dual-View Audio Tap so switching to "Center FC" simultaneously purifies waveform,
/// spectrogram, and Audio Onset without breaking 1ch int16_t legacy interfaces.
void MixInterleavedS16ToMono(
	int16_t const* src,
	int src_channels,
	size_t frame_count,
	AudioChannelMode mode,
	int16_t *dst_mono) noexcept;

/// Mix interleaved N-channel int16 PCM into stereo float [-1, 1] according to AudioChannelMode.
void MixInterleavedS16ToStereoFloat(
	int16_t const* src,
	int src_channels,
	size_t frame_count,
	AudioChannelMode mode,
	float *dst_left,
	float *dst_right) noexcept;

/// Real-time stateful DSP processor pulling source frames on demand and emitting pitch-preserved
/// stereo float frames for WASAPI / XAudio2 playback.
class AudioDspProcessor {
public:
	AudioDspProcessor();
	~AudioDspProcessor();

	AudioDspProcessor(AudioDspProcessor const&) = delete;
	AudioDspProcessor& operator=(AudioDspProcessor const&) = delete;

	void Configure(int sample_rate, int output_channels, AudioDspConfig const& cfg);
	void UpdateConfig(AudioDspConfig const& cfg);
	AudioDspConfig const& Config() const noexcept;

	void Reset(int64_t source_sample_pos = 0);

	/// Process stereo/mono float input of `in_frames` into `out_frames` output (pitch-preserved).
	/// `out_interleaved` must hold `out_frames * output_channels` floats.
	void ProcessBlock(
		float const* in_left,
		float const* in_right,
		size_t in_frames,
		float *out_interleaved,
		size_t out_frames);

	/// Exact playback speed currently applied.
	double Speed() const noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace hibiki
