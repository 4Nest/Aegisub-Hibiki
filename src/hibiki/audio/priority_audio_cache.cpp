// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/priority_audio_cache.h"

#include <libaegisub/util.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace hibiki {

namespace {

// 2 MiB blocks provide fast random viewport response (<50ms per block even for 6ch 48kHz audio).
constexpr size_t kBlockBytes = 1u << 21;

class PriorityRAMAudioProvider final : public agi::AudioProviderWrapper<> {
	size_t block_frames = 0;
	size_t num_blocks = 0;
	size_t frame_bytes = 0;

	std::vector<std::vector<uint8_t>> blocks;
	std::unique_ptr<std::atomic<uint8_t>[]> block_ready;

	std::atomic<bool> cancelled{false};
	std::atomic<int64_t> priority_block{-1};
	std::atomic<int64_t> priority_end_block{-1};
	std::atomic<size_t> ready_block_count{0};

	mutable std::mutex wake_mutex;
	std::condition_variable wake_cv;
	std::thread decoder;

	void DecodeBlock(size_t b) {
		if (b >= num_blocks || block_ready[b].load(std::memory_order_acquire) != 0) return;

		int64_t const start_frame = static_cast<int64_t>(b * block_frames);
		int64_t const count = std::min<int64_t>(
			static_cast<int64_t>(block_frames),
			num_sample_frames - start_frame);
		if (count <= 0) {
			block_ready[b].store(1, std::memory_order_release);
			return;
		}

		blocks[b].resize(static_cast<size_t>(count) * frame_bytes);
		source->GetAudio(blocks[b].data(), start_frame, count);
		block_ready[b].store(1, std::memory_order_release);

		// Advance legacy contiguous decoded_sample_frames watermark when prefix completes
		size_t const done_blocks = ready_block_count.fetch_add(1, std::memory_order_relaxed) + 1;
		int64_t cur_decoded = decoded_sample_frames.load(std::memory_order_relaxed);
		while (cur_decoded < num_sample_frames) {
			size_t const next_b = static_cast<size_t>(cur_decoded / static_cast<int64_t>(block_frames));
			if (next_b >= num_blocks || block_ready[next_b].load(std::memory_order_acquire) == 0) break;
			cur_decoded = std::min<int64_t>(num_sample_frames, static_cast<int64_t>((next_b + 1) * block_frames));
		}
		if (done_blocks >= num_blocks) cur_decoded = num_sample_frames;
		decoded_sample_frames.store(cur_decoded, std::memory_order_release);
	}

	void DecoderLoop() {
		agi::util::SetThreadName("HibikiAudioCache");
		size_t seq_cursor = 0;

		while (!cancelled.load(std::memory_order_acquire)) {
			size_t target = num_blocks;

			// 1. Prioritize any block inside the hinted viewport / playback window
			int64_t const p_start = priority_block.load(std::memory_order_acquire);
			int64_t const p_end = priority_end_block.load(std::memory_order_acquire);
			if (p_start >= 0 && p_end >= p_start) {
				size_t const lo = static_cast<size_t>(std::clamp<int64_t>(p_start, 0, static_cast<int64_t>(num_blocks - 1)));
				size_t const hi = static_cast<size_t>(std::clamp<int64_t>(p_end, 0, static_cast<int64_t>(num_blocks - 1)));
				for (size_t b = lo; b <= hi; ++b) {
					if (block_ready[b].load(std::memory_order_acquire) == 0) {
						target = b;
						break;
					}
				}
			}

			// 2. Otherwise resume sequential background fill
			if (target >= num_blocks) {
				while (seq_cursor < num_blocks && block_ready[seq_cursor].load(std::memory_order_acquire) != 0) {
					++seq_cursor;
				}
				if (seq_cursor < num_blocks) {
					target = seq_cursor;
				} else {
					break; // All blocks decoded!
				}
			}

			DecodeBlock(target);
		}
	}

	void FillBuffer(void *buf, int64_t start, int64_t count) const override {
		if (!buf || count <= 0 || block_frames == 0) return;

		auto *dst = static_cast<uint8_t *>(buf);
		int64_t pos = start;
		int64_t rem = count;

		// Hint the decoder immediately if caller reads into an uncached region (e.g. playback seek)
		size_t const first_b = static_cast<size_t>(std::max<int64_t>(0, start) / static_cast<int64_t>(block_frames));
		size_t const last_b = static_cast<size_t>(std::max<int64_t>(0, start + count - 1) / static_cast<int64_t>(block_frames));
		if (first_b < num_blocks && block_ready[first_b].load(std::memory_order_acquire) == 0) {
			const_cast<PriorityRAMAudioProvider *>(this)->HintDecodeWindow(start, start + count + static_cast<int64_t>(block_frames * 2));
		}

		while (rem > 0) {
			size_t const b = static_cast<size_t>(pos / static_cast<int64_t>(block_frames));
			size_t const offset_in_block = static_cast<size_t>(pos % static_cast<int64_t>(block_frames));
			int64_t const chunk = std::min<int64_t>(rem, static_cast<int64_t>(block_frames - offset_in_block));
			size_t const bytes = static_cast<size_t>(chunk) * frame_bytes;

			if (b < num_blocks && block_ready[b].load(std::memory_order_acquire) != 0 &&
			    offset_in_block * frame_bytes + bytes <= blocks[b].size()) {
				std::memcpy(dst, blocks[b].data() + offset_in_block * frame_bytes, bytes);
			} else {
				std::memset(dst, 0, bytes);
			}

			dst += bytes;
			pos += chunk;
			rem -= chunk;
		}
		(void)last_b;
	}

public:
	explicit PriorityRAMAudioProvider(std::unique_ptr<agi::AudioProvider> src)
	: AudioProviderWrapper(std::move(src))
	{
		decoded_sample_frames = 0;
		frame_bytes = static_cast<size_t>(std::max(1, channels * bytes_per_sample));
		block_frames = std::max<size_t>(4096, kBlockBytes / frame_bytes);
		num_blocks = num_sample_frames > 0
			? static_cast<size_t>((num_sample_frames + static_cast<int64_t>(block_frames) - 1) / static_cast<int64_t>(block_frames))
			: 0;

		blocks.resize(num_blocks);
		block_ready = std::make_unique<std::atomic<uint8_t>[]>(num_blocks);
		for (size_t i = 0; i < num_blocks; ++i) {
			block_ready[i].store(0, std::memory_order_relaxed);
		}

		if (num_blocks > 0) {
			decoder = std::thread(&PriorityRAMAudioProvider::DecoderLoop, this);
		}
	}

	~PriorityRAMAudioProvider() override {
		cancelled.store(true, std::memory_order_release);
		wake_cv.notify_all();
		if (decoder.joinable()) decoder.join();
	}

	void HintDecodeWindow(int64_t start_frame, int64_t end_frame) override {
		if (num_blocks == 0 || block_frames == 0) return;
		int64_t const s = std::clamp<int64_t>(start_frame, 0, std::max<int64_t>(0, num_sample_frames - 1));
		int64_t const e = std::clamp<int64_t>(end_frame, s, std::max<int64_t>(0, num_sample_frames - 1));
		int64_t const b0 = s / static_cast<int64_t>(block_frames);
		int64_t const b1 = std::min<int64_t>(static_cast<int64_t>(num_blocks - 1), e / static_cast<int64_t>(block_frames) + 1);
		priority_block.store(b0, std::memory_order_release);
		priority_end_block.store(b1, std::memory_order_release);
	}

	bool IsRangeDecoded(int64_t start_frame, int64_t count) const override {
		if (num_blocks == 0 || count <= 0) return true;
		int64_t const s = std::max<int64_t>(0, start_frame);
		int64_t const e = std::min<int64_t>(num_sample_frames - 1, start_frame + count - 1);
		if (s > e) return true;
		size_t const b0 = static_cast<size_t>(s / static_cast<int64_t>(block_frames));
		size_t const b1 = static_cast<size_t>(e / static_cast<int64_t>(block_frames));
		for (size_t b = b0; b <= b1 && b < num_blocks; ++b) {
			if (block_ready[b].load(std::memory_order_acquire) == 0) return false;
		}
		return true;
	}
};

} // namespace

std::unique_ptr<agi::AudioProvider> CreatePriorityRAMAudioProvider(
	std::unique_ptr<agi::AudioProvider> src)
{
	return std::make_unique<PriorityRAMAudioProvider>(std::move(src));
}

ChannelTapAudioProvider::ChannelTapAudioProvider(agi::AudioProvider *src, AudioChannelMode initial_mode)
: AudioProviderWrapper<agi::AudioProvider *>(src)
, mode_(static_cast<int>(initial_mode))
{
	channels = 1;
	bytes_per_sample = 2;
	float_samples = false;
}

void ChannelTapAudioProvider::FillBuffer(void *buf, int64_t start, int64_t count) const {
	if (!buf || count <= 0) return;
	auto *dst = static_cast<int16_t *>(buf);

	int const src_ch = source->GetChannels();
	if (src_ch <= 1) {
		source->GetAudio(buf, start, count);
		return;
	}

	thread_local std::vector<int16_t> scratch;
	scratch.resize(static_cast<size_t>(count) * static_cast<size_t>(src_ch));
	source->GetAudio(scratch.data(), start, count);

	MixInterleavedS16ToMono(
		scratch.data(),
		src_ch,
		static_cast<size_t>(count),
		GetChannelMode(),
		dst);
}

} // namespace hibiki
