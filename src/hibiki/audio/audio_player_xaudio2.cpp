// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file audio_player_xaudio2.cpp
/// @brief On-demand system XAudio2 (xaudio2_9.dll) low-latency player with integrated Hibiki DSP
///        (inspired by AmusementClub / mojie dynamic XAudio2 loading, zero redistributable dependency).

#ifdef _WIN32

#include "hibiki/audio_dsp.h"

#include "include/aegisub/audio_player.h"
#include "options.h"

#include <libaegisub/audio/provider.h>
#include <libaegisub/log.h>
#include <libaegisub/util.h>

#include <xaudio2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using PFN_XAudio2Create = HRESULT(STDAPICALLTYPE*)(IXAudio2 **, UINT32, XAUDIO2_PROCESSOR);

hibiki::AudioDspConfig ReadXAudioDspConfig() {
	hibiki::AudioDspConfig cfg;
	cfg.playback_speed = std::clamp(OPT_GET("Hibiki/Audio/Playback Speed")->GetDouble(), 0.5, 2.0);
	cfg.channel_mode = hibiki::ParseAudioChannelMode(OPT_GET("Hibiki/Audio/Channel Mode")->GetString());
	int const filter_mode = OPT_GET("Hibiki/Audio/Vocal Filter Mode")->GetInt();
	if (filter_mode == 1) cfg.vocal_filter = hibiki::VocalFilterMode::HighPass80Hz;
	else if (filter_mode == 2 || OPT_GET("Hibiki/Audio/Vocal Filter")->GetBool()) cfg.vocal_filter = hibiki::VocalFilterMode::VocalBandPass;
	else cfg.vocal_filter = hibiki::VocalFilterMode::Off;
	cfg.normalize_limiter = OPT_GET("Hibiki/Audio/Normalize Limiter")->GetBool();
	return cfg;
}

class VoiceCallback final : public IXAudio2VoiceCallback {
	HANDLE event_ = nullptr;
public:
	explicit VoiceCallback(HANDLE ev) : event_(ev) {}
	void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
	void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
	void STDMETHODCALLTYPE OnStreamEnd() override { if (event_) SetEvent(event_); }
	void STDMETHODCALLTYPE OnBufferStart(void *) override {}
	void STDMETHODCALLTYPE OnBufferEnd(void *) override { if (event_) SetEvent(event_); }
	void STDMETHODCALLTYPE OnLoopEnd(void *) override {}
	void STDMETHODCALLTYPE OnVoiceError(void *, HRESULT) override { if (event_) SetEvent(event_); }
};

class XAudio2Player final : public AudioPlayer {
	agi::AudioProvider *provider = nullptr;
	HMODULE dll = nullptr;
	PFN_XAudio2Create create_fn = nullptr;
	IXAudio2 *xa = nullptr;
	IXAudio2MasteringVoice *master_voice = nullptr;
	IXAudio2SourceVoice *source_voice = nullptr;
	HANDLE wake_event = nullptr;
	std::unique_ptr<VoiceCallback> cb;

	std::thread worker;
	std::atomic<bool> quit{false};
	std::atomic<bool> playing{false};
	std::atomic<double> volume{1.0};
	std::atomic<int64_t> active_end{0};
	std::atomic<int64_t> current_source_pos{0};

	std::mutex cmd_mutex;
	bool pending_play = false;
	bool pending_stop = false;
	int64_t req_start = 0;
	int64_t req_end = 0;

	static constexpr int kNumBuffers = 4;
	static constexpr size_t kChunkFrames = 1024;

	void ThreadMain() {
		agi::util::SetThreadName("HibikiXAudio2");
		int const sr = std::max(8000, provider->GetSampleRate());
		int const src_ch = std::max(1, provider->GetChannels());

		hibiki::AudioDspProcessor dsp;
		std::array<std::vector<float>, kNumBuffers> ring;
		for (auto &b : ring) b.resize(kChunkFrames * 2, 0.0f);
		int ring_idx = 0;

		std::vector<int16_t> raw_s16;
		std::vector<float> mix_l, mix_r;

		double src_cursor = 0.0;
		int64_t end_frame = 0;
		bool stream_active = false;
		bool eof_submitted = false;

		auto stop_voice = [&]() {
			if (source_voice) {
				source_voice->Stop(0);
				source_voice->FlushSourceBuffers();
			}
			stream_active = false;
			eof_submitted = false;
			playing.store(false, std::memory_order_release);
		};

		while (!quit.load(std::memory_order_acquire)) {
			bool do_play = false, do_stop = false;
			int64_t new_start = 0, new_end = 0;
			{
				std::lock_guard lock(cmd_mutex);
				if (pending_stop) { do_stop = true; pending_stop = false; }
				if (pending_play) { do_play = true; new_start = req_start; new_end = req_end; pending_play = false; }
			}

			if (do_stop) stop_voice();

			if (do_play) {
				stop_voice();
				auto const cfg = ReadXAudioDspConfig();
				dsp.Configure(sr, 2, cfg);
				dsp.Reset(new_start);
				src_cursor = static_cast<double>(new_start);
				end_frame = new_end;
				active_end.store(end_frame, std::memory_order_release);
				current_source_pos.store(new_start, std::memory_order_release);
				provider->HintDecodeWindow(new_start, std::min(provider->GetNumSampleFrames(), new_start + static_cast<int64_t>(sr) * 5));

				source_voice->SetVolume(static_cast<float>(std::clamp(volume.load(std::memory_order_relaxed), 0.0, 2.0)));
				if (SUCCEEDED(source_voice->Start(0))) {
					stream_active = true;
					eof_submitted = false;
					playing.store(true, std::memory_order_release);
				}
			}

			if (!stream_active) {
				WaitForSingleObject(wake_event, 50);
				continue;
			}

			XAUDIO2_VOICE_STATE st{};
			source_voice->GetState(&st);
			source_voice->SetVolume(static_cast<float>(std::clamp(volume.load(std::memory_order_relaxed), 0.0, 2.0)));

			if (eof_submitted) {
				if (st.BuffersQueued == 0) {
					current_source_pos.store(end_frame, std::memory_order_release);
					stop_voice();
				} else {
					WaitForSingleObject(wake_event, 20);
				}
				continue;
			}

			auto const cfg = ReadXAudioDspConfig();
			dsp.UpdateConfig(cfg);
			double const speed = dsp.Speed();
			end_frame = active_end.load(std::memory_order_acquire);

			while (st.BuffersQueued < kNumBuffers && !eof_submitted) {
				int64_t const cur_src = static_cast<int64_t>(std::llround(src_cursor));
				int64_t const rem = std::max<int64_t>(0, end_frame - cur_src);
				if (rem <= 0) {
					eof_submitted = true;
					break;
				}

				size_t const read_src = static_cast<size_t>(std::min<int64_t>(
					rem, std::max<int64_t>(1, static_cast<int64_t>(std::llround(kChunkFrames * speed)))));
				size_t const out_frames = std::clamp<size_t>(
					static_cast<size_t>(std::llround(static_cast<double>(read_src) / speed)), 1, kChunkFrames);

				raw_s16.resize(read_src * static_cast<size_t>(src_ch));
				provider->GetAudio(raw_s16.data(), cur_src, static_cast<int64_t>(read_src));

				mix_l.resize(read_src);
				mix_r.resize(read_src);
				hibiki::MixInterleavedS16ToStereoFloat(raw_s16.data(), src_ch, read_src, cfg.channel_mode, mix_l.data(), mix_r.data());

				auto &buf = ring[ring_idx];
				ring_idx = (ring_idx + 1) % kNumBuffers;
				dsp.ProcessBlock(mix_l.data(), mix_r.data(), read_src, buf.data(), out_frames);

				XAUDIO2_BUFFER xbuf{};
				xbuf.AudioBytes = static_cast<UINT32>(out_frames * 2 * sizeof(float));
				xbuf.pAudioData = reinterpret_cast<BYTE const*>(buf.data());
				if (cur_src + static_cast<int64_t>(read_src) >= end_frame) {
					xbuf.Flags = XAUDIO2_END_OF_STREAM;
					eof_submitted = true;
				}
				if (FAILED(source_voice->SubmitSourceBuffer(&xbuf))) {
					stop_voice();
					break;
				}

				src_cursor += static_cast<double>(read_src);
				double const queued_src = static_cast<double>(st.BuffersQueued * kChunkFrames) * speed;
				current_source_pos.store(
					std::clamp<int64_t>(static_cast<int64_t>(std::llround(src_cursor - queued_src)), 0, end_frame),
					std::memory_order_release);

				source_voice->GetState(&st);
			}

			if (stream_active) {
				WaitForSingleObject(wake_event, 20);
			}
		}
		stop_voice();
	}

public:
	explicit XAudio2Player(agi::AudioProvider *provider)
	: provider(provider)
	{
		dll = LoadLibraryW(L"xaudio2_9.dll");
		if (!dll) throw AudioPlayerOpenError("XAudio2: xaudio2_9.dll not available on this system");

		create_fn = reinterpret_cast<PFN_XAudio2Create>(GetProcAddress(dll, "XAudio2Create"));
		if (!create_fn) {
			FreeLibrary(dll);
			dll = nullptr;
			throw AudioPlayerOpenError("XAudio2: XAudio2Create symbol missing");
		}

		HRESULT hr = create_fn(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR);
		if (FAILED(hr) || !xa) {
			FreeLibrary(dll);
			dll = nullptr;
			throw AudioPlayerOpenError("XAudio2: XAudio2Create failed");
		}

		hr = xa->CreateMasteringVoice(&master_voice);
		if (FAILED(hr) || !master_voice) {
			xa->Release();
			FreeLibrary(dll);
			throw AudioPlayerOpenError("XAudio2: CreateMasteringVoice failed");
		}

		wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		cb = std::make_unique<VoiceCallback>(wake_event);

		WAVEFORMATEX fmt{};
		fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
		fmt.nChannels = 2;
		fmt.nSamplesPerSec = static_cast<DWORD>(std::max(8000, provider->GetSampleRate()));
		fmt.wBitsPerSample = 32;
		fmt.nBlockAlign = fmt.nChannels * (fmt.wBitsPerSample / 8);
		fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;

		hr = xa->CreateSourceVoice(&source_voice, &fmt, 0, XAUDIO2_DEFAULT_FREQ_RATIO, cb.get());
		if (FAILED(hr) || !source_voice) {
			master_voice->DestroyVoice();
			xa->Release();
			CloseHandle(wake_event);
			FreeLibrary(dll);
			throw AudioPlayerOpenError("XAudio2: CreateSourceVoice failed");
		}

		worker = std::thread(&XAudio2Player::ThreadMain, this);
	}

	~XAudio2Player() override {
		quit.store(true, std::memory_order_release);
		if (wake_event) SetEvent(wake_event);
		if (worker.joinable()) worker.join();
		if (source_voice) source_voice->DestroyVoice();
		if (master_voice) master_voice->DestroyVoice();
		if (xa) xa->Release();
		if (wake_event) CloseHandle(wake_event);
		if (dll) FreeLibrary(dll);
	}

	void Play(int64_t start, int64_t count) override {
		if (count <= 0) return;
		{
			std::lock_guard lock(cmd_mutex);
			req_start = std::max<int64_t>(0, start);
			req_end = std::min<int64_t>(provider->GetNumSampleFrames(), req_start + count);
			pending_play = true;
			pending_stop = false;
		}
		active_end.store(req_end, std::memory_order_release);
		current_source_pos.store(req_start, std::memory_order_release);
		playing.store(true, std::memory_order_release);
		SetEvent(wake_event);
	}

	void Stop() override {
		{
			std::lock_guard lock(cmd_mutex);
			pending_play = false;
			pending_stop = true;
		}
		playing.store(false, std::memory_order_release);
		SetEvent(wake_event);
	}

	bool IsPlaying() override { return playing.load(std::memory_order_acquire); }
	void SetVolume(double vol) override { volume.store(vol, std::memory_order_relaxed); }
	int64_t GetEndPosition() override { return active_end.load(std::memory_order_acquire); }
	int64_t GetCurrentPosition() override { return current_source_pos.load(std::memory_order_acquire); }
	void SetEndPosition(int64_t pos) override {
		active_end.store(std::clamp<int64_t>(pos, 0, provider->GetNumSampleFrames()), std::memory_order_release);
	}
};

} // namespace

std::unique_ptr<AudioPlayer> CreateXAudio2Player(agi::AudioProvider *provider, wxWindow *) {
	return std::make_unique<XAudio2Player>(provider);
}

#endif // _WIN32
