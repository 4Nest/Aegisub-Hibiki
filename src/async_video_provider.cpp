// Copyright (c) 2013, Thomas Goyne <plorkyeran@aegisub.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
// Aegisub Project http://www.aegisub.org/

#include "async_video_provider.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "export_fixstyle.h"
#include "hibiki/frame_padding.h"
#include "include/aegisub/subtitles_provider.h"
#include "options.h"
#include "video_frame.h"
#include "video_provider_manager.h"

#include <libaegisub/dispatch.h>

#include <boost/gil.hpp>
#include <cstring>

enum {
	NEW_SUBS_FILE = -1,
	SUBS_FILE_ALREADY_LOADED = -2
};

std::shared_ptr<VideoFrame> AsyncVideoProvider::AcquireBuffer(std::vector<std::shared_ptr<VideoFrame>> &pool) {
	for (auto& buffer : pool) {
		if (buffer.use_count() == 1) {
			return buffer;
		}
	}
	auto buf = std::make_shared<VideoFrame>();
	pool.push_back(buf);
	return buf;
}

std::pair<std::shared_ptr<VideoFrame>, std::shared_ptr<VideoFrame>> AsyncVideoProvider::ProcFramePair(int frame_number, double time, bool raw) {
	hibiki::VirtualPaddingSpec cur_spec;
	uint64_t cur_pad_gen = 0;
	{
		std::lock_guard lock(padding_mutex);
		cur_spec = padding_spec;
		cur_pad_gen = padding_gen;
	}

	// 1. Decode (or reuse cached) unpadded raw source frame
	if (!cached_raw_source || cached_raw_frame_num != frame_number || cached_raw_cs_gen != colorspace_gen) {
		auto src_frame = AcquireBuffer(raw_buffers);
		try {
			source_provider->GetFrame(frame_number, *src_frame);
		}
		catch (VideoProviderError const& err) { throw VideoProviderErrorEvent(err); }
		if (src_frame->source_width <= 0) src_frame->source_width = src_frame->width;
		if (src_frame->source_height <= 0) src_frame->source_height = src_frame->height;
		src_frame->pad_top = src_frame->pad_bottom = src_frame->pad_left = src_frame->pad_right = 0;

		cached_raw_source = std::move(src_frame);
		cached_raw_frame_num = frame_number;
		cached_raw_cs_gen = colorspace_gen;
		cached_padded_raw.reset();
	}

	// 2. Apply virtual padding to raw frame (zero-copy when no padding is active)
	hibiki::SourceGeometry const src_geom{
		.width = cached_raw_source->width,
		.height = cached_raw_source->height,
	};
	auto const metrics = hibiki::ComputeLogicalCanvas(src_geom, cur_spec);

	std::shared_ptr<VideoFrame> padded_raw;
	if (!metrics.HasPadding()) {
		padded_raw = cached_raw_source;
		cached_padded_raw = padded_raw;
		cached_padded_gen = cur_pad_gen;
	} else if (cached_padded_raw && cached_padded_gen == cur_pad_gen &&
	           cached_padded_raw->width == metrics.canvas_w && cached_padded_raw->height == metrics.canvas_h) {
		padded_raw = cached_padded_raw;
	} else {
		auto pad_buf = AcquireBuffer(raw_buffers);
		pad_buf->flipped = false;
		pad_buf->color_info = cached_raw_source->color_info;
		pad_buf->source_width = cached_raw_source->width;
		pad_buf->source_height = cached_raw_source->height;
		pad_buf->pad_top = metrics.pad_top;
		pad_buf->pad_bottom = metrics.pad_bottom;
		pad_buf->pad_left = metrics.pad_left;
		pad_buf->pad_right = metrics.pad_right;
		hibiki::ApplyVirtualPaddingBgra8(
			cached_raw_source->data.data(),
			cached_raw_source->width,
			cached_raw_source->height,
			cached_raw_source->pitch,
			cached_raw_source->flipped,
			metrics,
			pad_buf->data,
			pad_buf->width,
			pad_buf->height,
			pad_buf->pitch);
		cached_padded_raw = pad_buf;
		cached_padded_gen = cur_pad_gen;
		padded_raw = std::move(pad_buf);
	}

	if (raw || !subs_provider || !subs) {
		return { padded_raw, padded_raw };
	}

	// 3. Copy padded raw frame into compositing buffer so raw_frame remains pristine
	auto comp_frame = AcquireBuffer(buffers);
	comp_frame->width = padded_raw->width;
	comp_frame->height = padded_raw->height;
	comp_frame->pitch = padded_raw->pitch;
	comp_frame->flipped = padded_raw->flipped;
	comp_frame->color_info = padded_raw->color_info;
	comp_frame->source_width = padded_raw->source_width;
	comp_frame->source_height = padded_raw->source_height;
	comp_frame->pad_top = padded_raw->pad_top;
	comp_frame->pad_bottom = padded_raw->pad_bottom;
	comp_frame->pad_left = padded_raw->pad_left;
	comp_frame->pad_right = padded_raw->pad_right;
	comp_frame->data.resize(padded_raw->data.size());
	if (!padded_raw->data.empty()) {
		std::memcpy(comp_frame->data.data(), padded_raw->data.data(), padded_raw->data.size());
	}

	try {
		if (single_frame != frame_number && single_frame != SUBS_FILE_ALREADY_LOADED) {
			if (single_frame != NEW_SUBS_FILE) {
				subs_provider->LoadSubtitles(subs.get());
				single_frame = SUBS_FILE_ALREADY_LOADED;
			}
			else {
				AssFixStylesFilter::ProcessSubs(subs.get());
				single_frame = frame_number;
				subs_provider->LoadSubtitles(subs.get(), time);
			}
		}
	}
	catch (agi::Exception const& err) { throw SubtitlesProviderErrorEvent(err.GetMessage()); }

	try {
		subs_provider->SetCanvasMetrics(metrics);
		subs_provider->DrawSubtitles(*comp_frame, time / 1000.);
	}
	catch (agi::UserCancelException const&) { }

	return { std::move(comp_frame), std::move(padded_raw) };
}

std::shared_ptr<VideoFrame> AsyncVideoProvider::ProcFrame(int frame_number, double time, bool raw) {
	return ProcFramePair(frame_number, time, raw).first;
}

VideoFrame AsyncVideoProvider::GetBlankFrame(bool white) {
	VideoFrame result;
	result.width = GetWidth();
	result.height = GetHeight();
	result.pitch = result.width * 4;
	result.flipped = false;
	result.data.resize(result.pitch * result.height, white ? 255 : 0);
	return result;
}

VideoFrame AsyncVideoProvider::GetSubtitles(double time) {
	VideoFrame frame_black;
	worker->Sync([&] {
		frame_black = GetBlankFrame(false);
		if (!subs || !subs_provider) return;
		VideoFrame frame_white = GetBlankFrame(true);

		auto const metrics = GetCanvasMetrics();
		subs_provider->SetCanvasMetrics(metrics);
		subs_provider->LoadSubtitles(subs.get());
		single_frame = SUBS_FILE_ALREADY_LOADED;
		subs_provider->DrawSubtitles(frame_black, time / 1000.);
		subs_provider->DrawSubtitles(frame_white, time / 1000.);

		using namespace boost::gil;
		auto blackview = interleaved_view(frame_black.width, frame_black.height, (bgra8_pixel_t*) frame_black.data.data(), frame_black.width * 4);
		auto whiteview = interleaved_view(frame_white.width, frame_white.height, (bgra8_pixel_t*) frame_white.data.data(), frame_white.width * 4);

		transform_pixels(blackview, whiteview, blackview, [=](const bgra8_pixel_t black, const bgra8_pixel_t white) -> bgra8_pixel_t {
			int a = 255 - (white[0] - black[0]);

			bgra8_pixel_t ret;
			if (a == 0) {
				ret[0] = 0;
				ret[1] = 0;
				ret[2] = 0;
				ret[3] = 0;
			} else {
				ret[0] = black[0] / (a / 255.);
				ret[1] = black[1] / (a / 255.);
				ret[2] = black[2] / (a / 255.);
				ret[3] = a;
			}
			return ret;
		});
	});
	return frame_black;
}

std::pair<int, int> AsyncVideoProvider::GetDisplayResolution() const {
	int width = GetWidth();
	int height = GetHeight();
	double sar = double(width) / double(height);

	double dar = GetDAR();
	if (dar == 0)
		dar = sar;

	return std::make_pair(
		std::round(width * std::max(1., dar / sar)),
		std::round(height * std::max(1., sar / dar))
	);
}

static std::unique_ptr<SubtitlesProvider> get_subs_provider(wxEvtHandler *evt_handler, agi::BackgroundRunner *br) {
	try {
		return SubtitlesProviderFactory::GetProvider(br);
	}
	catch (agi::Exception const& err) {
		evt_handler->AddPendingEvent(SubtitlesProviderErrorEvent(err.GetMessage()));
		return nullptr;
	}
}

AsyncVideoProvider::AsyncVideoProvider(agi::fs::path const& video_filename, agi::ycbcr::Header colormatrix, wxEvtHandler *parent, agi::BackgroundRunner *br)
: worker(agi::dispatch::Create())
, subs_provider(get_subs_provider(parent, br))
, source_provider(VideoProviderFactory::GetProvider(video_filename, colormatrix, br))
, parent(parent)
{
}

AsyncVideoProvider::~AsyncVideoProvider() {
	// Block until all currently queued jobs are complete
	worker->Sync([]{});
}

void AsyncVideoProvider::LoadSubtitles(const AssFile *new_subs) throw() {
	uint_fast32_t req_version = ++version;

	auto copy = new AssFile(*new_subs);
	worker->Async([=, this]{
		subs.reset(copy);
		single_frame = NEW_SUBS_FILE;
		ProcAsync(req_version, false);
	});
}

void AsyncVideoProvider::UpdateSubtitles(const AssDialogue *changed) throw() {
	uint_fast32_t req_version = ++version;

	// Copy just the line which were changed, then replace the line at the
	// same index in the worker's copy of the file with the new entry
	auto copy = new AssDialogue(*changed);
	worker->Async([=, this]{
		int i = 0;
		auto it = subs->Events.begin();
		std::advance(it, copy->Row - i);
		i = copy->Row;
		subs->Events.insert(it, *copy);
		delete &*it--;

		single_frame = NEW_SUBS_FILE;
		ProcAsync(req_version, true);
	});
}

void AsyncVideoProvider::RequestFrame(int new_frame, double new_time) throw() {
	uint_fast32_t req_version = ++version;

	worker->Async([=, this]{
		time = new_time;
		frame_number = new_frame;
		ProcAsync(req_version, false);
	});
}

bool AsyncVideoProvider::NeedUpdate(std::vector<AssDialogueBase const*> const& visible_lines) {
	// Always need to render after a seek
	if (single_frame != NEW_SUBS_FILE || frame_number != last_rendered)
		return true;

	// Obviously need to render if the number of visible lines has changed
	if (visible_lines.size() != last_lines.size())
		return true;

	for (size_t i = 0; i < last_lines.size(); ++i) {
		auto const& last = last_lines[i];
		auto const& cur = *visible_lines[i];
		if (last.Layer  != cur.Layer)  return true;
		if (last.Margin != cur.Margin) return true;
		if (last.Style  != cur.Style)  return true;
		if (last.Effect != cur.Effect) return true;
		if (last.Text   != cur.Text)   return true;

		// Changing the start/end time effects the appearance only if the
		// line is animated. This is obviously not a very accurate check for
		// animated lines, but false positives aren't the end of the world
		if ((last.Start != cur.Start || last.End != cur.End) &&
			(!cur.Effect.get().empty() || cur.Text.get().find('\\') != std::string::npos))
			return true;
	}

	return false;
}

void AsyncVideoProvider::ProcAsync(uint_fast32_t req_version, bool check_updated) {
	// Only actually produce the frame if there's no queued changes waiting
	if (req_version < version || frame_number < 0) return;

	std::vector<AssDialogueBase const*> visible_lines;
	for (auto const& line : subs->Events) {
		if (!line.Comment && !(line.Start > time || line.End <= time))
			visible_lines.push_back(&line);
	}

	if (check_updated && !NeedUpdate(visible_lines)) return;

	last_lines.clear();
	last_lines.reserve(visible_lines.size());
	for (auto line : visible_lines)
		last_lines.push_back(*line);
	last_rendered = frame_number;

	try {
		auto [comp_frame, raw_frame] = ProcFramePair(frame_number, time, false);
		auto evt = new FrameReadyEvent(std::move(comp_frame), std::move(raw_frame), time, frame_number);
		evt->SetEventType(EVT_FRAME_READY);
		parent->QueueEvent(evt);

		// Opportunistically warm up next frames in the underlying provider cache when idle.
		int const prefetch_count = std::clamp<int>(OPT_GET("Hibiki/Video/Prefetch Frames")->GetInt(), 0, 4);
		int const total_frames = source_provider->GetFrameCount();
		if (prefetch_count > 0 && source_provider->WantsCaching() && req_version == version) {
			int const base_frame = frame_number;
			worker->Async([this, req_version, base_frame, prefetch_count, total_frames] {
				VideoFrame scratch;
				for (int step = 1; step <= prefetch_count; ++step) {
					if (req_version != version) return;
					int const target = base_frame + step;
					if (target >= total_frames) break;
					try {
						source_provider->GetFrame(target, scratch);
					} catch (...) {
						break;
					}
				}
			});
		}
	}
	catch (wxEvent const& err) {
		// Pass error back to parent thread
		parent->QueueEvent(err.Clone());
	}
}

std::shared_ptr<VideoFrame> AsyncVideoProvider::GetFrame(int frame, double time, bool raw) {
	std::shared_ptr<VideoFrame> ret;
	worker->Sync([&]{ ret = ProcFrame(frame, time, raw); });
	return ret;
}

void AsyncVideoProvider::SetColorSpace(agi::ycbcr::Header matrix) {
	uint_fast32_t req_version = ++version;
	worker->Async([this, matrix, req_version]() {
		source_provider->SetColorSpace(matrix);
		++colorspace_gen;
		cached_raw_source.reset();
		cached_padded_raw.reset();
		ProcAsync(req_version, false);
	});
}

void AsyncVideoProvider::ReloadSubtitlesProvider(agi::BackgroundRunner *br) {
	uint_fast32_t req_version = ++version;
	auto sp_box = std::make_shared<std::unique_ptr<SubtitlesProvider>>(get_subs_provider(parent, br));
	worker->Async([this, req_version, sp_box]() {
		subs_provider = std::move(*sp_box);
		single_frame = NEW_SUBS_FILE;
		last_rendered = -1;
		ProcAsync(req_version, false);
	});
}

void AsyncVideoProvider::SetPaddingSpec(hibiki::VirtualPaddingSpec const& spec) {
	{
		std::lock_guard lock(padding_mutex);
		if (padding_spec == spec) return;
		padding_spec = spec;
		++padding_gen;
	}
	uint_fast32_t req_version = ++version;
	worker->Async([this, req_version]() {
		cached_padded_raw.reset();
		last_rendered = -1;
		ProcAsync(req_version, false);
	});
}

hibiki::VirtualPaddingSpec AsyncVideoProvider::GetPaddingSpec() const {
	std::lock_guard lock(padding_mutex);
	return padding_spec;
}

hibiki::LogicalCanvasMetrics AsyncVideoProvider::GetCanvasMetrics() const {
	hibiki::SourceGeometry const geom{
		.width = source_provider->GetWidth(),
		.height = source_provider->GetHeight(),
	};
	return hibiki::ComputeLogicalCanvas(geom, GetPaddingSpec());
}

int AsyncVideoProvider::GetWidth() const {
	auto const m = GetCanvasMetrics();
	return m.canvas_w > 0 ? m.canvas_w : source_provider->GetWidth();
}

int AsyncVideoProvider::GetHeight() const {
	auto const m = GetCanvasMetrics();
	return m.canvas_h > 0 ? m.canvas_h : source_provider->GetHeight();
}

double AsyncVideoProvider::GetDAR() const {
	auto const m = GetCanvasMetrics();
	double const src_dar = source_provider->GetDAR();
	if (!m.HasPadding() || m.canvas_h <= 0 || m.oriented_w <= 0 || m.oriented_h <= 0) {
		return src_dar;
	}
	double const sar = (src_dar > 0.0)
		? (src_dar * static_cast<double>(m.oriented_h) / static_cast<double>(m.oriented_w))
		: 1.0;
	return (static_cast<double>(m.canvas_w) * sar) / static_cast<double>(m.canvas_h);
}

wxDEFINE_EVENT(EVT_FRAME_READY, FrameReadyEvent);
wxDEFINE_EVENT(EVT_VIDEO_ERROR, VideoProviderErrorEvent);
wxDEFINE_EVENT(EVT_SUBTITLES_ERROR, SubtitlesProviderErrorEvent);

VideoProviderErrorEvent::VideoProviderErrorEvent(VideoProviderError const& err)
: agi::Exception(std::string(err.GetMessage()))
{
	SetEventType(EVT_VIDEO_ERROR);
}
SubtitlesProviderErrorEvent::SubtitlesProviderErrorEvent(std::string const& err)
: agi::Exception(std::string(err))
{
	SetEventType(EVT_SUBTITLES_ERROR);
}
