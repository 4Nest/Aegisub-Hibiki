// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file video_provider_ffmpeg_hw.cpp
/// @brief Hardware-accelerated (D3D11VA / DXVA2 / CUDA -> CPU fallback) FFmpeg 8.1 video provider
///        with fast packet indexing, frame-accurate seeking, and 16-bit HDR BT.2390 tone mapping.

#include "hibiki/hdr_tonemap.h"
#include "hibiki/logical_canvas.h"
#include "hibiki/video_color_info.h"

#include "include/aegisub/video_provider.h"
#include "options.h"
#include "video_frame.h"

#include <libaegisub/background_runner.h>
#include <libaegisub/fs.h>
#include <libaegisub/log.h>
#include <libaegisub/vfr.h>
#include <libaegisub/ycbcr.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

using agi::ycbcr_matrix;
using agi::ycbcr_range;
namespace ycbcr = agi::ycbcr;

struct FrameIndexEntry {
	int64_t pts = AV_NOPTS_VALUE;
	int64_t dts = AV_NOPTS_VALUE;
	bool keyframe = false;
};

int MapSwsColorSpace(ycbcr_matrix m) {
	switch (m) {
		case ycbcr_matrix::BT709: return SWS_CS_ITU709;
		case ycbcr_matrix::BT470BG:
		case ycbcr_matrix::SMPTE170M: return SWS_CS_ITU601;
		case ycbcr_matrix::SMPTE240M: return SWS_CS_SMPTE240M;
		case ycbcr_matrix::FCC: return SWS_CS_FCC;
		case ycbcr_matrix::BT2020_NCL:
		case ycbcr_matrix::BT2020_CL: return SWS_CS_BT2020;
		default: return SWS_CS_DEFAULT;
	}
}

bool DetectHdrFromAvFrame(AVFrame const* frame) {
	if (!frame) return false;
	if (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67) {
		return true;
	}
	if (frame->color_primaries == AVCOL_PRI_BT2020 ||
	    frame->color_primaries == AVCOL_PRI_SMPTE431 ||
	    frame->color_primaries == AVCOL_PRI_SMPTE432) {
		return true;
	}
	if (av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_RPU_BUFFER) != nullptr) {
		return true;
	}
	return false;
}

hibiki::VideoColorInfo ExtractColorInfo(AVFrame const* frame, bool is_hdr) {
	hibiki::VideoColorInfo info;
	if (!frame) return info;

	info.primaries = static_cast<hibiki::ColorPrimaries>(frame->color_primaries);
	info.transfer = static_cast<hibiki::ColorTransfer>(frame->color_trc);
	info.full_range = (frame->color_range == AVCOL_RANGE_JPEG);
	info.is_hdr = is_hdr;
	info.has_dolby_vision = (av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_RPU_BUFFER) != nullptr);

	auto const* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
	info.bit_depth = (desc && desc->nb_components > 0) ? desc->comp[0].depth : (is_hdr ? 10 : 8);

	if (auto const* md_sd = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
		auto const* md = reinterpret_cast<AVMasteringDisplayMetadata const*>(md_sd->data);
		if (md && md->has_luminance) {
			double const peak = av_q2d(md->max_luminance);
			if (peak > 50.0 && peak <= 10000.0) info.mastering_max_luminance = peak;
		}
	}
	if (auto const* cll_sd = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
		auto const* cll = reinterpret_cast<AVContentLightMetadata const*>(cll_sd->data);
		if (cll && cll->MaxCLL > 0) {
			info.max_cll = static_cast<double>(cll->MaxCLL);
		}
	}
	return info;
}

class FFmpegHWVideoProvider final : public VideoProvider {
	AVFormatContext *fmt_ctx = nullptr;
	AVCodecContext *codec_ctx = nullptr;
	AVBufferRef *hw_device_ctx = nullptr;
	SwsContext *sws_ctx = nullptr;
	AVPixelFormat sws_src_fmt = AV_PIX_FMT_NONE;
	AVPixelFormat sws_dst_fmt = AV_PIX_FMT_NONE;
	int sws_w = 0;
	int sws_h = 0;

	AVPacket *pkt = nullptr;
	AVFrame *dec_frame = nullptr;
	AVFrame *sw_frame = nullptr;

	int video_stream_idx = -1;
	AVPixelFormat hw_pix_fmt = AV_PIX_FMT_NONE;
	std::string hw_backend_name = "CPU";

	int width = 0;
	int height = 0;
	int rotation_deg = 0;
	double dar = 0.0;
	bool has_audio = false;
	bool is_hdr = false;
	hibiki::VideoColorInfo base_color_info{};

	ycbcr::header_colorspace video_colorspace = ycbcr::header_colorspace::unspecified();
	ycbcr::header_colorspace active_colorspace = ycbcr::header_colorspace::unspecified();

	std::vector<FrameIndexEntry> frame_index;
	std::vector<int> keyframes;
	agi::vfr::Framerate timecodes;

	int last_decoded_idx = -1;
	std::vector<uint8_t> rgba64_scratch;

	static AVPixelFormat SelectHwPixelFormat(AVCodecContext *ctx, AVPixelFormat const* pix_fmts) {
		auto const* self = static_cast<FFmpegHWVideoProvider const*>(ctx->opaque);
		for (auto const* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
			if (*p == self->hw_pix_fmt) return *p;
		}
		return pix_fmts[0];
	}

	bool TryInitHwAccel(AVCodec const* codec, std::string const& pref) {
		if (pref == "none" || pref == "off" || pref == "cpu") return false;

		std::vector<AVHWDeviceType> candidates;
		if (pref == "d3d11va") {
			candidates = { AV_HWDEVICE_TYPE_D3D11VA };
		} else if (pref == "dxva2") {
			candidates = { AV_HWDEVICE_TYPE_DXVA2 };
		} else if (pref == "cuda") {
			candidates = { AV_HWDEVICE_TYPE_CUDA };
		} else {
			// Auto order on Windows x64: D3D11VA -> DXVA2 -> CUDA
			candidates = {
				AV_HWDEVICE_TYPE_D3D11VA,
				AV_HWDEVICE_TYPE_DXVA2,
				AV_HWDEVICE_TYPE_CUDA,
			};
		}

		for (AVHWDeviceType hw_type : candidates) {
			AVPixelFormat matched_fmt = AV_PIX_FMT_NONE;
			for (int i = 0;; ++i) {
				AVCodecHWConfig const* cfg = avcodec_get_hw_config(codec, i);
				if (!cfg) break;
				if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == hw_type) {
					matched_fmt = cfg->pix_fmt;
					break;
				}
			}
			if (matched_fmt == AV_PIX_FMT_NONE) continue;

			AVBufferRef *dev = nullptr;
			if (av_hwdevice_ctx_create(&dev, hw_type, nullptr, nullptr, 0) == 0 && dev) {
				hw_device_ctx = dev;
				hw_pix_fmt = matched_fmt;
				codec_ctx->hw_device_ctx = av_buffer_ref(hw_device_ctx);
				codec_ctx->opaque = this;
				codec_ctx->get_format = &FFmpegHWVideoProvider::SelectHwPixelFormat;
				hw_backend_name = av_hwdevice_get_type_name(hw_type);
				LOG_I("hibiki/video/ffmpeghw") << "Hardware decode active: " << hw_backend_name;
				return true;
			}
		}
		return false;
	}

	void BuildPacketIndex() {
		AVStream *st = fmt_ctx->streams[video_stream_idx];
		double const tb_ms = av_q2d(st->time_base) * 1000.0;

		av_seek_frame(fmt_ctx, video_stream_idx, 0, AVSEEK_FLAG_BACKWARD);
		frame_index.clear();
		keyframes.clear();

		AVPacket *scan_pkt = av_packet_alloc();
		int64_t synthetic_pts = 0;
		while (av_read_frame(fmt_ctx, scan_pkt) >= 0) {
			if (scan_pkt->stream_index == video_stream_idx) {
				FrameIndexEntry e;
				e.pts = (scan_pkt->pts != AV_NOPTS_VALUE) ? scan_pkt->pts
				      : ((scan_pkt->dts != AV_NOPTS_VALUE) ? scan_pkt->dts : synthetic_pts);
				e.dts = scan_pkt->dts;
				e.keyframe = (scan_pkt->flags & AV_PKT_FLAG_KEY) != 0;
				frame_index.push_back(e);
				synthetic_pts += (scan_pkt->duration > 0) ? scan_pkt->duration : 1;
			}
			av_packet_unref(scan_pkt);
		}
		av_packet_free(&scan_pkt);

		if (frame_index.empty()) {
			throw VideoOpenError("FFmpegHW: no video frames found in stream.");
		}

		// Reorder index by presentation timestamp (B-frame reordering)
		std::stable_sort(frame_index.begin(), frame_index.end(),
			[](FrameIndexEntry const& a, FrameIndexEntry const& b) {
				return a.pts < b.pts;
			});

		std::vector<int> tc_ms;
		tc_ms.reserve(frame_index.size());
		int64_t const pts0 = frame_index.front().pts;
		for (size_t i = 0; i < frame_index.size(); ++i) {
			if (frame_index[i].keyframe) {
				keyframes.push_back(static_cast<int>(i));
			}
			int const ms = static_cast<int>(std::llround(static_cast<double>(frame_index[i].pts - pts0) * tb_ms));
			tc_ms.push_back(ms);
		}

		if (tc_ms.size() < 2 || tc_ms.back() <= tc_ms.front()) {
			double fps = av_q2d(av_guess_frame_rate(fmt_ctx, st, nullptr));
			if (fps <= 0.1 || fps > 240.0) fps = 24000.0 / 1001.0;
			timecodes = agi::vfr::Framerate(fps);
		} else {
			// Ensure strict non-decreasing timestamps for agi::vfr::Framerate
			for (size_t i = 1; i < tc_ms.size(); ++i) {
				if (tc_ms[i] <= tc_ms[i - 1]) tc_ms[i] = tc_ms[i - 1] + 1;
			}
			timecodes = agi::vfr::Framerate(tc_ms);
		}

		av_seek_frame(fmt_ctx, video_stream_idx, 0, AVSEEK_FLAG_BACKWARD);
	}

	AVFrame *DecodeNextFrame() {
		while (true) {
			int ret = avcodec_receive_frame(codec_ctx, dec_frame);
			if (ret == 0) {
				if (hw_device_ctx && dec_frame->format == hw_pix_fmt) {
					av_frame_unref(sw_frame);
					if (av_hwframe_transfer_data(sw_frame, dec_frame, 0) < 0) {
						return nullptr;
					}
					av_frame_copy_props(sw_frame, dec_frame);
					return sw_frame;
				}
				return dec_frame;
			}
			if (ret == AVERROR_EOF) return nullptr;
			if (ret != AVERROR(EAGAIN)) return nullptr;

			bool sent = false;
			while (av_read_frame(fmt_ctx, pkt) >= 0) {
				if (pkt->stream_index == video_stream_idx) {
					avcodec_send_packet(codec_ctx, pkt);
					av_packet_unref(pkt);
					sent = true;
					break;
				}
				av_packet_unref(pkt);
			}
			if (!sent) {
				avcodec_send_packet(codec_ctx, nullptr); // Flush decoder
			}
		}
	}

	void ConvertAndWriteFrame(AVFrame const* f, VideoFrame &out) {
		AVPixelFormat const src_fmt = static_cast<AVPixelFormat>(f->format);
		bool const use_hdr = is_hdr && OPT_GET("Hibiki/Video/HDR Tone Mapping")->GetBool();
		AVPixelFormat const dst_fmt = use_hdr ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_BGRA;

		if (!sws_ctx || sws_src_fmt != src_fmt || sws_dst_fmt != dst_fmt || sws_w != f->width || sws_h != f->height) {
			sws_freeContext(sws_ctx);
			sws_ctx = sws_getContext(
				f->width, f->height, src_fmt,
				f->width, f->height, dst_fmt,
				SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT,
				nullptr, nullptr, nullptr);
			if (!sws_ctx) throw VideoDecodeError("FFmpegHW: sws_getContext failed");
			sws_src_fmt = src_fmt;
			sws_dst_fmt = dst_fmt;
			sws_w = f->width;
			sws_h = f->height;
		}

		auto [cm, cr] = active_colorspace;
		int const* coeffs = sws_getCoefficients(MapSwsColorSpace(cm));
		int const src_full = (cr == ycbcr_range::JPEG) ? 1 : 0;
		sws_setColorspaceDetails(sws_ctx, coeffs, src_full, coeffs, 1, 0, 1 << 16, 1 << 16);

		hibiki::VideoColorInfo frame_color = ExtractColorInfo(f, is_hdr);
		frame_color.sdr_target_nits = OPT_GET("Hibiki/Video/HDR Target Nits")->GetDouble();
		frame_color.tone_map_mode = hibiki::ParseToneMapMode(OPT_GET("Hibiki/Video/HDR Tone Map Mode")->GetString());

		out.width = f->width;
		out.height = f->height;
		out.pitch = f->width * 4;
		out.flipped = false;
		out.color_info = frame_color;
		out.source_width = f->width;
		out.source_height = f->height;
		out.data.resize(static_cast<size_t>(out.pitch) * static_cast<size_t>(f->height));

		if (use_hdr) {
			int const rgba64_stride = f->width * 8;
			rgba64_scratch.resize(static_cast<size_t>(rgba64_stride) * static_cast<size_t>(f->height));
			uint8_t *dst_planes[4] = { rgba64_scratch.data(), nullptr, nullptr, nullptr };
			int dst_linesize[4] = { rgba64_stride, 0, 0, 0 };
			sws_scale(sws_ctx, f->data, f->linesize, 0, f->height, dst_planes, dst_linesize);

			hibiki::ConvertRgba64HdrToBgra8Sdr(
				rgba64_scratch.data(), rgba64_stride,
				out.data.data(), out.pitch,
				f->width, f->height, false, frame_color);
		} else {
			uint8_t *dst_planes[4] = { out.data.data(), nullptr, nullptr, nullptr };
			int dst_linesize[4] = { out.pitch, 0, 0, 0 };
			sws_scale(sws_ctx, f->data, f->linesize, 0, f->height, dst_planes, dst_linesize);
		}

		// Apply container rotation if present
		if (rotation_deg == 180) {
			std::vector<uint8_t> tmp(std::move(out.data));
			out.data.resize(static_cast<size_t>(f->width) * static_cast<size_t>(f->height) * 4);
			for (int y = 0; y < f->height; ++y)
				for (int x = 0; x < f->width; ++x)
					std::memcpy(&out.data[4 * (y * f->width + x)],
					            &tmp[4 * ((f->height - 1 - y) * f->width + (f->width - 1 - x))], 4);
		} else if (rotation_deg == 90) {
			std::vector<uint8_t> tmp(std::move(out.data));
			out.data.resize(static_cast<size_t>(f->width) * static_cast<size_t>(f->height) * 4);
			for (int y = 0; y < f->width; ++y)
				for (int x = 0; x < f->height; ++x)
					std::memcpy(&out.data[4 * (y * f->height + x)],
					            &tmp[4 * ((f->height - 1 - x) * f->width + y)], 4);
			out.width = f->height;
			out.height = f->width;
			out.source_width = out.width;
			out.source_height = out.height;
			out.pitch = out.width * 4;
		} else if (rotation_deg == 270) {
			std::vector<uint8_t> tmp(std::move(out.data));
			out.data.resize(static_cast<size_t>(f->width) * static_cast<size_t>(f->height) * 4);
			for (int y = 0; y < f->width; ++y)
				for (int x = 0; x < f->height; ++x)
					std::memcpy(&out.data[4 * (y * f->height + x)],
					            &tmp[4 * (x * f->width + (f->width - 1 - y))], 4);
			out.width = f->height;
			out.height = f->width;
			out.source_width = out.width;
			out.source_height = out.height;
			out.pitch = out.width * 4;
		}
	}

	void Cleanup() {
		sws_freeContext(sws_ctx);
		sws_ctx = nullptr;
		av_frame_free(&dec_frame);
		av_frame_free(&sw_frame);
		av_packet_free(&pkt);
		avcodec_free_context(&codec_ctx);
		av_buffer_unref(&hw_device_ctx);
		avformat_close_input(&fmt_ctx);
	}

public:
	FFmpegHWVideoProvider(agi::fs::path const& filename, ycbcr::Header colormatrix, agi::BackgroundRunner *) {
		std::string const path_utf8 = filename.string();
		if (avformat_open_input(&fmt_ctx, path_utf8.c_str(), nullptr, nullptr) < 0) {
			Cleanup();
			throw VideoNotSupported("FFmpegHW: unable to open video container");
		}
		if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
			Cleanup();
			throw VideoOpenError("FFmpegHW: unable to probe stream info");
		}

		video_stream_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
		if (video_stream_idx < 0) {
			Cleanup();
			throw VideoNotSupported("FFmpegHW: no video stream found");
		}
		has_audio = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0;

		AVStream *st = fmt_ctx->streams[video_stream_idx];
		AVCodec const* codec = avcodec_find_decoder(st->codecpar->codec_id);
		if (!codec) {
			Cleanup();
			throw VideoOpenError("FFmpegHW: unsupported video codec");
		}

		codec_ctx = avcodec_alloc_context3(codec);
		if (!codec_ctx || avcodec_parameters_to_context(codec_ctx, st->codecpar) < 0) {
			Cleanup();
			throw VideoOpenError("FFmpegHW: failed to initialize codec parameters");
		}

		int const threads = OPT_GET("Provider/Video/FFmpegSource/Decoding Threads")->GetInt();
		codec_ctx->thread_count = threads > 0 ? threads : 0;

		std::string const hw_pref = OPT_GET("Hibiki/Video/Hardware Accel")->GetString();
		TryInitHwAccel(codec, hw_pref);

		if (avcodec_open2(codec_ctx, codec, nullptr) < 0) {
			// Fallback cleanly to CPU decode if HW codec open fails
			if (hw_device_ctx) {
				avcodec_free_context(&codec_ctx);
				av_buffer_unref(&hw_device_ctx);
				hw_pix_fmt = AV_PIX_FMT_NONE;
				hw_backend_name = "CPU";
				codec_ctx = avcodec_alloc_context3(codec);
				avcodec_parameters_to_context(codec_ctx, st->codecpar);
				codec_ctx->thread_count = threads > 0 ? threads : 0;
				if (avcodec_open2(codec_ctx, codec, nullptr) < 0) {
					Cleanup();
					throw VideoOpenError("FFmpegHW: failed to open decoder");
				}
			} else {
				Cleanup();
				throw VideoOpenError("FFmpegHW: failed to open decoder");
			}
		}

		pkt = av_packet_alloc();
		dec_frame = av_frame_alloc();
		sw_frame = av_frame_alloc();

		// Container rotation metadata
		if (auto const* sd = av_packet_side_data_get(
				st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX)) {
			double const angle = av_display_rotation_get(reinterpret_cast<int32_t const*>(sd->data));
			if (!std::isnan(angle)) {
				rotation_deg = hibiki::NormalizeRotationDegrees(static_cast<int>(std::llround(-angle)));
			}
		}

		BuildPacketIndex();

		// Decode first frame to probe exact dimensions & HDR metadata
		AVFrame *first = DecodeNextFrame();
		if (!first) {
			Cleanup();
			throw VideoOpenError("FFmpegHW: failed to decode initial frame");
		}
		last_decoded_idx = 0;

		width = first->width;
		height = first->height;
		AVRational sar = av_guess_sample_aspect_ratio(fmt_ctx, st, first);
		if (sar.num > 0 && sar.den > 0)
			dar = (static_cast<double>(width) * sar.num) / (static_cast<double>(height) * sar.den);
		else
			dar = static_cast<double>(width) / static_cast<double>(height);

		video_colorspace = {
			static_cast<ycbcr_matrix>(first->colorspace),
			static_cast<ycbcr_range>(first->color_range),
		};
		is_hdr = DetectHdrFromAvFrame(first);
		base_color_info = ExtractColorInfo(first, is_hdr);
		SetColorSpace(colormatrix);
	}

	~FFmpegHWVideoProvider() override {
		Cleanup();
	}

	void GetFrame(int n, VideoFrame &out) override {
		n = std::clamp(n, 0, static_cast<int>(frame_index.size()) - 1);
		int64_t const target_pts = frame_index[n].pts;

		bool need_seek = (last_decoded_idx < 0) || (n <= last_decoded_idx) || (n - last_decoded_idx > 12);
		if (need_seek) {
			// Find nearest preceding keyframe PTS
			int kf_idx = 0;
			auto it = std::upper_bound(keyframes.begin(), keyframes.end(), n);
			if (it != keyframes.begin()) {
				kf_idx = *(--it);
			}
			av_seek_frame(fmt_ctx, video_stream_idx, frame_index[kf_idx].pts, AVSEEK_FLAG_BACKWARD);
			avcodec_flush_buffers(codec_ctx);
			last_decoded_idx = kf_idx - 1;
		}

		AVFrame *best = nullptr;
		while (AVFrame *f = DecodeNextFrame()) {
			best = f;
			int64_t const fpts = (f->best_effort_timestamp != AV_NOPTS_VALUE) ? f->best_effort_timestamp : f->pts;
			if (fpts == AV_NOPTS_VALUE || fpts >= target_pts) {
				break;
			}
		}

		if (!best) {
			throw VideoDecodeError("FFmpegHW: failed to decode requested frame");
		}
		last_decoded_idx = n;
		ConvertAndWriteFrame(best, out);
	}

	void SetColorSpace(ycbcr::Header matrix) override {
		auto [cm, cr] = video_colorspace;
		matrix.override_colorspace(cm, cr, width, height);
		active_colorspace = {cm, cr};
	}

	int GetFrameCount() const override { return static_cast<int>(frame_index.size()); }
	int GetWidth() const override { return (rotation_deg == 90 || rotation_deg == 270) ? height : width; }
	int GetHeight() const override { return (rotation_deg == 90 || rotation_deg == 270) ? width : height; }
	double GetDAR() const override { return (rotation_deg == 90 || rotation_deg == 270) ? (dar > 0.0 ? 1.0 / dar : 0.0) : dar; }

	agi::vfr::Framerate GetFPS() const override { return timecodes; }
	ycbcr::header_colorspace GetColorSpace() const override { return active_colorspace; }
	ycbcr::header_colorspace GetRealColorSpace() const override { return video_colorspace; }
	bool IsHDRorWCG() const override { return is_hdr; }
	std::vector<int> GetKeyFrames() const override { return keyframes; }
	std::string GetDecoderName() const override { return "FFmpegHW (" + hw_backend_name + ")"; }
	bool WantsCaching() const override { return true; }
	bool HasAudio() const override { return has_audio; }
};

} // namespace

std::unique_ptr<VideoProvider> CreateFFmpegHWVideoProvider(
	agi::fs::path const& path,
	agi::ycbcr::Header colormatrix,
	agi::BackgroundRunner *br)
{
	return std::make_unique<FFmpegHWVideoProvider>(path, colormatrix, br);
}
