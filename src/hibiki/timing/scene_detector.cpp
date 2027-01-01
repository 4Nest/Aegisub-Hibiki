// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/scene_detector.h"

#ifdef WITH_HIBIKI_FFMPEG_HW
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}
#endif

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hibiki {

FrameSceneFeatures ExtractSceneFeaturesYuv420(
	uint8_t const* y_plane, int y_stride,
	uint8_t const* u_plane, int u_stride,
	uint8_t const* v_plane, int v_stride,
	int width, int height)
{
	FrameSceneFeatures f{};
	if (!y_plane || width <= 0 || height <= 0) return f;

	size_t const npix = static_cast<size_t>(width) * static_cast<size_t>(height);
	f.luma_thumb.resize(npix);

	uint64_t sum_y = 0;
	for (int y = 0; y < height; ++y) {
		uint8_t const* row = y_plane + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
		uint8_t *dst = f.luma_thumb.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
		std::memcpy(dst, row, static_cast<size_t>(width));
		for (int x = 0; x < width; ++x) {
			uint8_t const v = row[x];
			sum_y += v;
			f.hist_y[v >> 4] += 1.0f;
		}
	}

	float const inv_y = 1.0f / static_cast<float>(npix);
	f.mean_luma = static_cast<float>(sum_y) * inv_y;
	for (float &b : f.hist_y) b *= inv_y;

	int const cw = std::max(1, width / 2);
	int const ch = std::max(1, height / 2);
	float const inv_c = 1.0f / static_cast<float>(cw * ch);
	if (u_plane && v_plane) {
		for (int y = 0; y < ch; ++y) {
			uint8_t const* ur = u_plane + static_cast<size_t>(y) * static_cast<size_t>(u_stride);
			uint8_t const* vr = v_plane + static_cast<size_t>(y) * static_cast<size_t>(v_stride);
			for (int x = 0; x < cw; ++x) {
				f.hist_u[ur[x] >> 5] += 1.0f;
				f.hist_v[vr[x] >> 5] += 1.0f;
			}
		}
		for (float &b : f.hist_u) b *= inv_c;
		for (float &b : f.hist_v) b *= inv_c;
	}
	return f;
}

double ComputeSceneCutScore(FrameSceneFeatures const& prev, FrameSceneFeatures const& cur) noexcept {
	if (prev.luma_thumb.empty() || prev.luma_thumb.size() != cur.luma_thumb.size()) {
		return 0.0;
	}

	// 1. Normalized luma MAD [0..1]
	uint64_t sad = 0;
	size_t const n = prev.luma_thumb.size();
	for (size_t i = 0; i < n; ++i) {
		int const d = static_cast<int>(prev.luma_thumb[i]) - static_cast<int>(cur.luma_thumb[i]);
		sad += static_cast<uint64_t>(d < 0 ? -d : d);
	}
	double const mad = static_cast<double>(sad) / (static_cast<double>(n) * 255.0);

	// 2. Histogram L1 (Bhattacharyya/intersection complement) across Y, U, V [0..1]
	double diff_y = 0.0;
	for (int i = 0; i < 16; ++i) diff_y += std::fabs(static_cast<double>(prev.hist_y[i]) - static_cast<double>(cur.hist_y[i]));
	diff_y *= 0.5;

	double diff_c = 0.0;
	for (int i = 0; i < 8; ++i) {
		diff_c += std::fabs(static_cast<double>(prev.hist_u[i]) - static_cast<double>(cur.hist_u[i]));
		diff_c += std::fabs(static_cast<double>(prev.hist_v[i]) - static_cast<double>(cur.hist_v[i]));
	}
	diff_c *= 0.25;

	// Weighted cut score: balances spatial motion (MAD) with global shot palette change (Y/UV hist)
	return 0.45 * mad + 0.35 * diff_y + 0.20 * diff_c;
}

std::vector<int> DetectSceneCutsFFmpeg(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg,
	std::function<bool(int, int)> progress_cb)
{
	std::vector<int> cuts;
	cuts.push_back(0);

#ifdef WITH_HIBIKI_FFMPEG_HW
	AVFormatContext *fmt_ctx = nullptr;
	if (avformat_open_input(&fmt_ctx, video_path_utf8.c_str(), nullptr, nullptr) < 0) {
		return cuts;
	}
	if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
		avformat_close_input(&fmt_ctx);
		return cuts;
	}

	int const vidx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (vidx < 0) {
		avformat_close_input(&fmt_ctx);
		return cuts;
	}

	AVStream *st = fmt_ctx->streams[vidx];
	AVCodec const* codec = avcodec_find_decoder(st->codecpar->codec_id);
	AVCodecContext *cctx = codec ? avcodec_alloc_context3(codec) : nullptr;
	if (!cctx || avcodec_parameters_to_context(cctx, st->codecpar) < 0) {
		avcodec_free_context(&cctx);
		avformat_close_input(&fmt_ctx);
		return cuts;
	}

	// Fast analysis settings: multi-threaded + skip deblocking loop filter for huge speedup
	cctx->thread_count = 0;
	cctx->skip_loop_filter = AVDISCARD_ALL;
	if (avcodec_open2(cctx, codec, nullptr) < 0) {
		avcodec_free_context(&cctx);
		avformat_close_input(&fmt_ctx);
		return cuts;
	}

	int est_frames = static_cast<int>(st->nb_frames);
	if (est_frames <= 0 && fmt_ctx->duration > 0) {
		double fps = av_q2d(av_guess_frame_rate(fmt_ctx, st, nullptr));
		if (fps <= 0.1 || fps > 240.0) fps = 24000.0 / 1001.0;
		est_frames = static_cast<int>((static_cast<double>(fmt_ctx->duration) / AV_TIME_BASE) * fps);
	}
	if (est_frames < 1) est_frames = 1;

	int const tw = std::max(32, (cfg.thumb_width / 2) * 2);
	int const th = std::max(32, (cfg.thumb_height / 2) * 2);

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	AVFrame *thumb = av_frame_alloc();
	thumb->format = AV_PIX_FMT_YUV420P;
	thumb->width = tw;
	thumb->height = th;
	av_frame_get_buffer(thumb, 32);

	SwsContext *sws = nullptr;
	AVPixelFormat sws_fmt = AV_PIX_FMT_NONE;
	int sws_w = 0, sws_h = 0;

	FrameSceneFeatures prev_feat{};
	bool has_prev = false;
	int frame_idx = 0;
	int last_cut_frame = 0;
	bool cancelled = false;
	double rolling_score = 0.05;

	auto process_frame = [&](AVFrame const* f) {
		AVPixelFormat const src_fmt = static_cast<AVPixelFormat>(f->format);
		if (!sws || sws_fmt != src_fmt || sws_w != f->width || sws_h != f->height) {
			sws_freeContext(sws);
			sws = sws_getContext(f->width, f->height, src_fmt, tw, th, AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
			sws_fmt = src_fmt;
			sws_w = f->width;
			sws_h = f->height;
		}
		if (!sws) return;

		sws_scale(sws, f->data, f->linesize, 0, f->height, thumb->data, thumb->linesize);
		auto cur_feat = ExtractSceneFeaturesYuv420(
			thumb->data[0], thumb->linesize[0],
			thumb->data[1], thumb->linesize[1],
			thumb->data[2], thumb->linesize[2],
			tw, th);

		if (has_prev) {
			double const score = ComputeSceneCutScore(prev_feat, cur_feat);
			bool const in_dark_fade = (prev_feat.mean_luma < cfg.fade_black_luma && cur_feat.mean_luma < cfg.fade_black_luma);
			bool const fade_exit = (prev_feat.mean_luma < cfg.fade_black_luma && cur_feat.mean_luma >= cfg.fade_black_luma + 10.0);
			double const adaptive_thresh = std::max(cfg.score_threshold, rolling_score * 2.4);

			if (!in_dark_fade && (frame_idx - last_cut_frame >= cfg.min_scene_len_frames)) {
				if (score >= adaptive_thresh || fade_exit) {
					cuts.push_back(frame_idx);
					last_cut_frame = frame_idx;
				}
			}
			rolling_score = 0.85 * rolling_score + 0.15 * std::min(score, 0.25);
		}

		prev_feat = std::move(cur_feat);
		has_prev = true;
		++frame_idx;

		if (progress_cb && (frame_idx % 24 == 0)) {
			if (!progress_cb(frame_idx, est_frames)) cancelled = true;
		}
	};

	while (!cancelled && av_read_frame(fmt_ctx, pkt) >= 0) {
		if (pkt->stream_index == vidx) {
			if (avcodec_send_packet(cctx, pkt) >= 0) {
				while (!cancelled && avcodec_receive_frame(cctx, frame) == 0) {
					process_frame(frame);
					av_frame_unref(frame);
				}
			}
		}
		av_packet_unref(pkt);
	}

	if (!cancelled) {
		avcodec_send_packet(cctx, nullptr);
		while (!cancelled && avcodec_receive_frame(cctx, frame) == 0) {
			process_frame(frame);
			av_frame_unref(frame);
		}
	}

	sws_freeContext(sws);
	av_frame_free(&thumb);
	av_frame_free(&frame);
	av_packet_free(&pkt);
	avcodec_free_context(&cctx);
	avformat_close_input(&fmt_ctx);
#else
	(void)video_path_utf8;
	(void)cfg;
	(void)progress_cb;
#endif

	return cuts;
}

} // namespace hibiki
