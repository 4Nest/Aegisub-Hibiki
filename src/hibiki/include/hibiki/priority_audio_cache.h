// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file priority_audio_cache.h
/// @brief Seek-prioritized RAM audio cache (instant scrubbing on 2h+ movies)
///        and Dual-View Audio Tap (channel-matrix-aware mono adapter for waveform/spectrum).

#pragma once

#include "hibiki/audio_dsp.h"

#include <libaegisub/audio/provider.h>

#include <atomic>
#include <memory>

namespace hibiki {

/// Create a RAM audio cache that decodes requested viewport/playback blocks with highest priority
/// while filling remaining blocks in the background, reporting per-range readiness via IsRangeDecoded().
std::unique_ptr<agi::AudioProvider> CreatePriorityRAMAudioProvider(
	std::unique_ptr<agi::AudioProvider> src);

/// Non-owning mono adapter that mixes multi-channel source PCM using a live AudioChannelMode
/// (e.g. StereoDownmix, 5.1 Front Center FC only, L-R diff) so waveform & spectrogram update live.
class ChannelTapAudioProvider final : public agi::AudioProviderWrapper<agi::AudioProvider *> {
	std::atomic<int> mode_;

	void FillBuffer(void *buf, int64_t start, int64_t count) const override;

public:
	explicit ChannelTapAudioProvider(agi::AudioProvider *src, AudioChannelMode initial_mode = AudioChannelMode::StereoDownmix);

	void SetChannelMode(AudioChannelMode mode) noexcept {
		mode_.store(static_cast<int>(mode), std::memory_order_relaxed);
	}

	AudioChannelMode GetChannelMode() const noexcept {
		return static_cast<AudioChannelMode>(mode_.load(std::memory_order_relaxed));
	}

	void HintDecodeWindow(int64_t start_frame, int64_t end_frame) override {
		source->HintDecodeWindow(start_frame, end_frame);
	}

	bool IsRangeDecoded(int64_t start_frame, int64_t count) const override {
		return source->IsRangeDecoded(start_frame, count);
	}
};

} // namespace hibiki
