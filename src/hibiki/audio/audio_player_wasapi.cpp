// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file audio_player_wasapi.cpp
/// @brief Native Windows WASAPI low-latency event-driven audio player with integrated
///        Signalsmith Stretch (0.5x-2.0x), multi-channel FC monitoring, vocal filters, and
///        exact source-timeline playback clock tracking.

#ifdef _WIN32

#include "hibiki/audio_dsp.h"

#include "include/aegisub/audio_player.h"
#include "options.h"

#include <libaegisub/audio/provider.h>
#include <libaegisub/log.h>
#include <libaegisub/util.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

struct ComInitGuard {
	HRESULT hr = E_FAIL;
	ComInitGuard() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
	~ComInitGuard() {
		if (SUCCEEDED(hr)) CoUninitialize();
	}
};

hibiki::AudioDspConfig ReadDspConfigFromOptions() {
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

class WASAPIPlayer final : public AudioPlayer {
	agi::AudioProvider *provider = nullptr;
	std::thread worker;
	std::atomic<bool> quit{false};
	std::atomic<bool> playing{false};
	std::atomic<double> volume{1.0};

	std::mutex cmd_mutex;
	HANDLE wake_event = nullptr;
	bool pending_play = false;
	bool pending_stop = false;
	int64_t req_start = 0;
	int64_t req_end = 0;

	std::atomic<int64_t> active_end{0};
	std::atomic<int64_t> current_source_pos{0};

	struct DeviceSession {
		ComPtr<IMMDevice> device;
		ComPtr<IAudioClient> client;
		ComPtr<IAudioRenderClient> render;
		WAVEFORMATEX *mix_fmt = nullptr;
		HANDLE audio_event = nullptr;
		UINT32 buffer_frames = 0;
		int out_channels = 2;
		int out_sample_rate = 48000;
		bool is_float = true;

		~DeviceSession() { Close(); }

		void Close() {
			if (client) client->Stop();
			render.Reset();
			client.Reset();
			device.Reset();
			if (mix_fmt) {
				CoTaskMemFree(mix_fmt);
				mix_fmt = nullptr;
			}
			if (audio_event) {
				CloseHandle(audio_event);
				audio_event = nullptr;
			}
		}

		bool Open() {
			Close();
			ComPtr<IMMDeviceEnumerator> enumerator;
			HRESULT hr = CoCreateInstance(
				__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
				__uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(enumerator.GetAddressOf()));
			if (FAILED(hr)) return false;

			hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf());
			if (FAILED(hr)) return false;

			hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
				reinterpret_cast<void **>(client.GetAddressOf()));
			if (FAILED(hr)) return false;

			hr = client->GetMixFormat(&mix_fmt);
			if (FAILED(hr) || !mix_fmt) return false;

			out_channels = mix_fmt->nChannels;
			out_sample_rate = static_cast<int>(mix_fmt->nSamplesPerSec);
			is_float = (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
			if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
				auto const* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(mix_fmt);
				is_float = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
			}

			audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!audio_event) return false;

			// 30ms shared-mode event-driven buffer: responsive yet immune to UI hiccups
			REFERENCE_TIME const hns_buffer = 300000;
			hr = client->Initialize(
				AUDCLNT_SHAREMODE_SHARED,
				AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
				hns_buffer, 0, mix_fmt, nullptr);
			if (FAILED(hr)) {
				// Retry without AUTOCONVERTPCM on older drivers
				hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, hns_buffer, 0, mix_fmt, nullptr);
				if (FAILED(hr)) return false;
			}

			hr = client->SetEventHandle(audio_event);
			if (FAILED(hr)) return false;

			hr = client->GetBufferSize(&buffer_frames);
			if (FAILED(hr) || buffer_frames == 0) return false;

			hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(render.GetAddressOf()));
			return SUCCEEDED(hr);
		}
	};

	void ThreadMain() {
		agi::util::SetThreadName("HibikiWASAPI");
		ComInitGuard com;

		DWORD task_idx = 0;
		HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

		DeviceSession dev;
		hibiki::AudioDspProcessor dsp;
		int const src_sr = std::max(8000, provider->GetSampleRate());
		int const src_ch = std::max(1, provider->GetChannels());

		std::vector<int16_t> raw_s16;
		std::vector<float> mix_l, mix_r, resamp_l, resamp_r, dsp_out;

		double src_cursor = 0.0;
		int64_t end_frame = 0;
		bool stream_active = false;
		bool draining = false;
		UINT32 drain_frames_left = 0;

		auto stop_stream = [&]() {
			if (stream_active && dev.client) {
				dev.client->Stop();
				dev.client->Reset();
			}
			stream_active = false;
			draining = false;
			playing.store(false, std::memory_order_release);
		};

		while (!quit.load(std::memory_order_acquire)) {
			// Handle pending play/stop commands
			bool do_play = false;
			bool do_stop = false;
			int64_t new_start = 0, new_end = 0;
			{
				std::lock_guard lock(cmd_mutex);
				if (pending_stop) {
					do_stop = true;
					pending_stop = false;
				}
				if (pending_play) {
					do_play = true;
					new_start = req_start;
					new_end = req_end;
					pending_play = false;
				}
			}

			if (do_stop) {
				stop_stream();
			}

			if (do_play) {
				stop_stream();
				if (!dev.client && !dev.Open()) {
					LOG_E("hibiki/audio/wasapi") << "Failed to open WASAPI audio device";
					continue;
				}

				auto const cfg = ReadDspConfigFromOptions();
				dsp.Configure(dev.out_sample_rate, 2, cfg);
				dsp.Reset(new_start);

				src_cursor = static_cast<double>(new_start);
				end_frame = new_end;
				active_end.store(end_frame, std::memory_order_release);
				current_source_pos.store(new_start, std::memory_order_release);

				// Hint priority audio cache immediately so target playback range decodes first
				provider->HintDecodeWindow(new_start, std::min(provider->GetNumSampleFrames(), new_start + static_cast<int64_t>(src_sr) * 5));

				if (FAILED(dev.client->Start())) {
					// Device invalidated (e.g. headset unplugged): reopen once
					if (!dev.Open() || FAILED(dev.client->Start())) {
						LOG_E("hibiki/audio/wasapi") << "WASAPI Start failed after reopen";
						continue;
					}
					dsp.Configure(dev.out_sample_rate, 2, cfg);
				}

				stream_active = true;
				draining = false;
				playing.store(true, std::memory_order_release);
			}

			if (!stream_active) {
				WaitForSingleObject(wake_event, 50);
				continue;
			}

			HANDLE waits[2] = { wake_event, dev.audio_event };
			DWORD const wait_res = WaitForMultipleObjects(2, waits, FALSE, 40);
			if (wait_res == WAIT_OBJECT_0) {
				// Command arrived; loop back immediately
				continue;
			}

			UINT32 padding = 0;
			HRESULT hr = dev.client->GetCurrentPadding(&padding);
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
				LOG_W("hibiki/audio/wasapi") << "Audio endpoint invalidated, reopening...";
				if (dev.Open() && SUCCEEDED(dev.client->Start())) {
					dsp.Configure(dev.out_sample_rate, 2, ReadDspConfigFromOptions());
					continue;
				}
				stop_stream();
				continue;
			}
			if (FAILED(hr)) {
				stop_stream();
				continue;
			}

			UINT32 const avail = dev.buffer_frames - padding;
			if (avail == 0) continue;

			// Refresh dynamic DSP settings (speed, channel mode, vocal filter) smoothly during playback
			auto const cfg = ReadDspConfigFromOptions();
			dsp.UpdateConfig(cfg);
			double const speed = dsp.Speed();
			end_frame = active_end.load(std::memory_order_acquire);

			BYTE *dst_bytes = nullptr;
			hr = dev.render->GetBuffer(avail, &dst_bytes);
			if (FAILED(hr) || !dst_bytes) {
				if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
					dev.Close();
				}
				stop_stream();
				continue;
			}

			if (draining) {
				std::memset(dst_bytes, 0, static_cast<size_t>(avail) * dev.mix_fmt->nBlockAlign);
				dev.render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
				if (avail >= drain_frames_left) {
					current_source_pos.store(end_frame, std::memory_order_release);
					stop_stream();
				} else {
					drain_frames_left -= avail;
				}
				continue;
			}

			// Compute how many source samples correspond to `avail` device frames at current speed
			double const sr_ratio = static_cast<double>(src_sr) / static_cast<double>(dev.out_sample_rate);
			double const needed_src_d = static_cast<double>(avail) * speed * sr_ratio;
			int64_t const cur_src_i = static_cast<int64_t>(std::llround(src_cursor));
			int64_t const remain_src = std::max<int64_t>(0, end_frame - cur_src_i);
			size_t const read_src = static_cast<size_t>(std::min<int64_t>(
				remain_src,
				std::max<int64_t>(1, static_cast<int64_t>(std::llround(needed_src_d)))));

			if (remain_src <= 0) {
				std::memset(dst_bytes, 0, static_cast<size_t>(avail) * dev.mix_fmt->nBlockAlign);
				dev.render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
				draining = true;
				drain_frames_left = padding;
				continue;
			}

			raw_s16.resize(read_src * static_cast<size_t>(src_ch));
			provider->GetAudio(raw_s16.data(), cur_src_i, static_cast<int64_t>(read_src));

			mix_l.resize(read_src);
			mix_r.resize(read_src);
			hibiki::MixInterleavedS16ToStereoFloat(raw_s16.data(), src_ch, read_src, cfg.channel_mode, mix_l.data(), mix_r.data());

			// Linearly resample from source sample rate to WASAPI mix rate if they differ
			float const* in_l = mix_l.data();
			float const* in_r = mix_r.data();
			size_t in_for_dsp = read_src;
			if (src_sr != dev.out_sample_rate && read_src > 1) {
				in_for_dsp = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(read_src) / sr_ratio)));
				resamp_l.resize(in_for_dsp);
				resamp_r.resize(in_for_dsp);
				double const step = static_cast<double>(read_src - 1) / static_cast<double>(std::max<size_t>(1, in_for_dsp - 1));
				for (size_t i = 0; i < in_for_dsp; ++i) {
					double const pos = i * step;
					size_t const idx0 = static_cast<size_t>(pos);
					size_t const idx1 = std::min(read_src - 1, idx0 + 1);
					float const frac = static_cast<float>(pos - static_cast<double>(idx0));
					resamp_l[i] = mix_l[idx0] + (mix_l[idx1] - mix_l[idx0]) * frac;
					resamp_r[i] = mix_r[idx0] + (mix_r[idx1] - mix_r[idx0]) * frac;
				}
				in_l = resamp_l.data();
				in_r = resamp_r.data();
			}

			size_t const valid_out = (read_src < static_cast<size_t>(std::llround(needed_src_d)))
				? std::clamp<size_t>(static_cast<size_t>(std::llround(static_cast<double>(read_src) / (speed * sr_ratio))), 1, avail)
				: avail;

			dsp_out.resize(valid_out * 2);
			dsp.ProcessBlock(in_l, in_r, in_for_dsp, dsp_out.data(), valid_out);

			float const vol = static_cast<float>(std::clamp(volume.load(std::memory_order_relaxed), 0.0, 2.0));
			if (dev.is_float) {
				auto *out_f = reinterpret_cast<float *>(dst_bytes);
				std::memset(out_f, 0, static_cast<size_t>(avail) * static_cast<size_t>(dev.out_channels) * sizeof(float));
				for (size_t i = 0; i < valid_out; ++i) {
					float const l = dsp_out[i * 2 + 0] * vol;
					float const r = dsp_out[i * 2 + 1] * vol;
					if (dev.out_channels == 1) {
						out_f[i] = 0.5f * (l + r);
					} else {
						out_f[i * dev.out_channels + 0] = l;
						out_f[i * dev.out_channels + 1] = r;
					}
				}
			} else {
				auto *out_s16 = reinterpret_cast<int16_t *>(dst_bytes);
				std::memset(out_s16, 0, static_cast<size_t>(avail) * static_cast<size_t>(dev.out_channels) * sizeof(int16_t));
				for (size_t i = 0; i < valid_out; ++i) {
					int16_t const l = static_cast<int16_t>(std::lrintf(std::clamp(dsp_out[i * 2 + 0] * vol, -1.0f, 1.0f) * 32767.0f));
					int16_t const r = static_cast<int16_t>(std::lrintf(std::clamp(dsp_out[i * 2 + 1] * vol, -1.0f, 1.0f) * 32767.0f));
					if (dev.out_channels == 1) {
						out_s16[i] = static_cast<int16_t>((static_cast<int>(l) + static_cast<int>(r)) / 2);
					} else {
						out_s16[i * dev.out_channels + 0] = l;
						out_s16[i * dev.out_channels + 1] = r;
					}
				}
			}

			dev.render->ReleaseBuffer(avail, 0);

			src_cursor += static_cast<double>(read_src);
			// Compensate for queued WASAPI latency so the visual cursor aligns with what is actually heard
			double const latency_src = static_cast<double>(padding) * speed * sr_ratio;
			int64_t const heard_pos = std::clamp<int64_t>(
				static_cast<int64_t>(std::llround(src_cursor - latency_src)),
				0, end_frame);
			current_source_pos.store(heard_pos, std::memory_order_release);

			if (static_cast<int64_t>(std::llround(src_cursor)) >= end_frame) {
				draining = true;
				drain_frames_left = padding + static_cast<UINT32>(valid_out);
			}
		}

		stop_stream();
		dev.Close();
		if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
	}

public:
	explicit WASAPIPlayer(agi::AudioProvider *provider)
	: provider(provider)
	{
		wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!wake_event) throw AudioPlayerOpenError("WASAPI: failed to create wake event");

		// Probe default WASAPI endpoint synchronously so factory falls back cleanly if unavailable
		ComInitGuard com;
		DeviceSession probe;
		if (!probe.Open()) {
			CloseHandle(wake_event);
			wake_event = nullptr;
			throw AudioPlayerOpenError("WASAPI: unable to initialize default audio endpoint");
		}
		probe.Close();

		worker = std::thread(&WASAPIPlayer::ThreadMain, this);
	}

	~WASAPIPlayer() override {
		quit.store(true, std::memory_order_release);
		if (wake_event) SetEvent(wake_event);
		if (worker.joinable()) worker.join();
		if (wake_event) CloseHandle(wake_event);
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

	bool IsPlaying() override {
		return playing.load(std::memory_order_acquire);
	}

	void SetVolume(double vol) override {
		volume.store(vol, std::memory_order_relaxed);
	}

	int64_t GetEndPosition() override {
		return active_end.load(std::memory_order_acquire);
	}

	int64_t GetCurrentPosition() override {
		return current_source_pos.load(std::memory_order_acquire);
	}

	void SetEndPosition(int64_t pos) override {
		active_end.store(std::clamp<int64_t>(pos, 0, provider->GetNumSampleFrames()), std::memory_order_release);
	}
};

} // namespace

std::unique_ptr<AudioPlayer> CreateWASAPIPlayer(agi::AudioProvider *provider, wxWindow *) {
	return std::make_unique<WASAPIPlayer>(provider);
}

#endif // _WIN32
