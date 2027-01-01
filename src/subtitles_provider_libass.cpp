// Copyright (c) 2006-2007, Rodrigo Braz Monteiro, Evgeniy Stepanov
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

/// @file subtitles_provider_libass.cpp
/// @brief libass-based subtitle renderer
/// @ingroup subtitle_rendering
///

#include "subtitles_provider_libass.h"

#include "compat.h"
#include "include/aegisub/subtitles_provider.h"
#include "video_frame.h"

#include <libaegisub/background_runner.h>
#include <libaegisub/dispatch.h>
#include <libaegisub/exception.h>
#include <libaegisub/log.h>
#include <libaegisub/util.h>

#include <atomic>
#include <boost/gil.hpp>
#include <memory>
#include <mutex>

#include <wx/intl.h>
#include <wx/thread.h>

extern "C" {
#include <ass/ass.h>
}

namespace {
std::unique_ptr<agi::dispatch::Queue> cache_queue;
ASS_Library *library;

void msg_callback(int level, const char *fmt, va_list args, void *) {
	if (level >= 7) return;
	char buf[1024];
#ifdef _WIN32
	vsprintf_s(buf, sizeof(buf), fmt, args);
#else
	vsnprintf(buf, sizeof(buf), fmt, args);
#endif

	if (level < 2) // warning/error
		LOG_I("subtitle/provider/libass") << buf;
	else // verbose
		LOG_D("subtitle/provider/libass") << buf;
}

// Stuff used on the cache thread, owned by a shared_ptr in case the provider
// gets deleted before the cache finishing updating
struct cache_thread_shared {
	ASS_Renderer *renderer = nullptr;
	std::atomic<bool> ready{false};
	~cache_thread_shared() { if (renderer) ass_renderer_done(renderer); }
};

class LibassSubtitlesProvider final : public SubtitlesProvider {
	agi::BackgroundRunner *br;
	std::shared_ptr<cache_thread_shared> shared;
	ASS_Track* ass_track = nullptr;
	hibiki::LogicalCanvasMetrics canvas_metrics{};

	ASS_Renderer *renderer() {
		if (shared->ready)
			return shared->renderer;

		auto block = [&] {
			if (shared->ready)
				return;
			agi::util::sleep_for(250);
			if (shared->ready)
				return;
			br->Run([this](agi::ProgressSink *ps) {
				ps->SetTitle(from_wx(_("Updating font index")));
				ps->SetMessage(from_wx(_("This may take several minutes")));
				ps->SetIndeterminate();
				while (!shared->ready && !ps->IsCancelled())
					agi::util::sleep_for(250);
			});
		};

		if (wxThread::IsMain())
			block();
		else
			agi::dispatch::Main().Sync(block);
		return shared->renderer;
	}

public:
	LibassSubtitlesProvider(agi::BackgroundRunner *br);
	~LibassSubtitlesProvider();

	void LoadSubtitles(const char *data, size_t len) override {
		if (ass_track) ass_free_track(ass_track);
		ass_track = ass_read_memory(library, const_cast<char *>(data), len, nullptr);
		if (!ass_track) throw agi::InternalError("libass failed to load subtitles.");
	}

	void SetCanvasMetrics(hibiki::LogicalCanvasMetrics const& metrics) override {
		canvas_metrics = metrics;
	}

	void DrawSubtitles(VideoFrame &dst, double time) override;

	void Reinitialize() override {
		// No need to reinit if we're not even done with the initial init
		if (!shared->ready)
			return;

		ass_renderer_done(shared->renderer);
		shared->renderer = ass_renderer_init(library);
		ass_set_font_scale(shared->renderer, 1.);
		ass_set_fonts(shared->renderer, nullptr, "Sans", 1, nullptr, true);
	}
};

LibassSubtitlesProvider::LibassSubtitlesProvider(agi::BackgroundRunner *br)
: br(br)
, shared(std::make_shared<cache_thread_shared>())
{
	auto state = shared;
	cache_queue->Async([state] {
		auto ass_renderer = ass_renderer_init(library);
		if (ass_renderer) {
			ass_set_font_scale(ass_renderer, 1.);
			ass_set_fonts(ass_renderer, nullptr, "Sans", 1, nullptr, true);
		}
		state->renderer = ass_renderer;
		state->ready = true;
	});
}

LibassSubtitlesProvider::~LibassSubtitlesProvider() {
	if (ass_track) ass_free_track(ass_track);
}

#define _r(c) ((c)>>24)
#define _g(c) (((c)>>16)&0xFF)
#define _b(c) (((c)>>8)&0xFF)
#define _a(c) ((c)&0xFF)

void LibassSubtitlesProvider::DrawSubtitles(VideoFrame &frame,double time) {
	ASS_Renderer *r = renderer();
	ass_set_frame_size(r, frame.width, frame.height);
	if (canvas_metrics.HasPadding() && canvas_metrics.coord_mode == hibiki::PaddingCoordMode::MarginPreserving) {
		ass_set_storage_size(r, canvas_metrics.oriented_w, canvas_metrics.oriented_h);
		ass_set_margins(r, canvas_metrics.pad_top, canvas_metrics.pad_bottom, canvas_metrics.pad_left, canvas_metrics.pad_right);
		ass_set_use_margins(r, 1);
	} else {
		ass_set_frame_size(r, frame.width, frame.height);
		ass_set_storage_size(r, frame.width, frame.height);
		ass_set_margins(r, 0, 0, 0, 0);
		ass_set_use_margins(r, 0);
	}

	// Add 1e-6 to guard against floating point imprecision errors on int -> float -> *1000 -> int round trips
	ASS_Image* img = ass_render_frame(r, ass_track, floor(time * 1000 + 1e-6), nullptr);

	uint8_t *const base = frame.data.data();
	int const pitch = frame.pitch > 0 ? frame.pitch : frame.width * 4;
	int const frame_w = frame.width;
	int const frame_h = frame.height;

	for (; img; img = img->next) {
		if (img->w <= 0 || img->h <= 0) continue;
		unsigned int const opacity = 255u - static_cast<unsigned int>(_a(img->color));
		if (opacity == 0) continue;
		unsigned int const r_col = static_cast<unsigned int>(_r(img->color));
		unsigned int const g_col = static_cast<unsigned int>(_g(img->color));
		unsigned int const b_col = static_cast<unsigned int>(_b(img->color));

		int const x0 = std::max(0, img->dst_x);
		int const y0 = std::max(0, img->dst_y);
		int const x1 = std::min(frame_w, img->dst_x + img->w);
		int const y1 = std::min(frame_h, img->dst_y + img->h);
		if (x0 >= x1 || y0 >= y1) continue;

		int const sx_off = x0 - img->dst_x;
		int const sy_off = y0 - img->dst_y;
		int const span = x1 - x0;

		for (int y = y0; y < y1; ++y) {
			int const dst_row_y = frame.flipped ? (frame_h - 1 - y) : y;
			uint8_t *dst_row = base + static_cast<size_t>(dst_row_y) * static_cast<size_t>(pitch) + static_cast<size_t>(x0) * 4;
			uint8_t const* src_row = img->bitmap + static_cast<size_t>(sy_off + (y - y0)) * static_cast<size_t>(img->stride) + sx_off;
			for (int i = 0; i < span; ++i) {
				unsigned int const s = src_row[i];
				if (s == 0) continue;
				unsigned int const k_prod = s * opacity + 127u;
				unsigned int const k = (k_prod + (k_prod >> 8)) >> 8;
				unsigned int const ck = 255u - k;
				uint8_t *px = dst_row + static_cast<size_t>(i) * 4;
				unsigned int const nb = k * b_col + ck * px[0] + 127u;
				unsigned int const ng = k * g_col + ck * px[1] + 127u;
				unsigned int const nr = k * r_col + ck * px[2] + 127u;
				px[0] = static_cast<uint8_t>((nb + (nb >> 8)) >> 8);
				px[1] = static_cast<uint8_t>((ng + (ng >> 8)) >> 8);
				px[2] = static_cast<uint8_t>((nr + (nr >> 8)) >> 8);
			}
		}
	}
}
}

namespace libass {
std::unique_ptr<SubtitlesProvider> Create(std::string const&, agi::BackgroundRunner *br) {
	return std::make_unique<LibassSubtitlesProvider>(br);
}

void CacheFonts() {
	// Initialize the cache worker thread
	cache_queue = agi::dispatch::Create();

	// Initialize libass
	library = ass_library_init();
	ass_set_message_cb(library, msg_callback, nullptr);

	// Initialize a renderer to force fontconfig to update its cache
	cache_queue->Async([] {
		auto ass_renderer = ass_renderer_init(library);
		ass_set_fonts(ass_renderer, nullptr, "Sans", 1, nullptr, true);
		ass_renderer_done(ass_renderer);
	});
}
}
