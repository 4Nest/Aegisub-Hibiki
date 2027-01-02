// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/gif_exporter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace hibiki {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view s) {
	if (s.empty()) return {};
	int const n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (n <= 0) return {};
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

std::string WideToUtf8(std::wstring_view ws) {
	if (ws.empty()) return {};
	int const n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string out(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
	return out;
}

std::string ResolveFfmpegExe(std::string const& override_path) {
	std::error_code ec;
	if (!override_path.empty() && fs::is_regular_file(fs::path(Utf8ToWide(override_path)), ec)) {
		return override_path;
	}
	wchar_t found[MAX_PATH * 4]{};
	if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, static_cast<DWORD>(std::size(found)), found, nullptr) > 0) {
		return WideToUtf8(found);
	}
	return {};
}
#endif

} // namespace

GifResolvedParams ResolveGifParams(
	GifQualityPreset preset,
	int source_width,
	double source_fps,
	int custom_width,
	int custom_fps) noexcept
{
	double const s_fps = (source_fps > 1.0 && source_fps <= 120.0) ? source_fps : 23.976;
	int const s_w = (source_width > 0) ? source_width : 1920;

	GifResolvedParams p{};
	switch (preset) {
		case GifQualityPreset::Compact:
			p.max_width = 480;
			p.target_fps = std::min(12.0, s_fps);
			p.max_colors = 128;
			p.stats_mode = "diff";
			p.dither = "sierra2_4a";
			break;
		case GifQualityPreset::Ultra:
			p.max_width = 960;
			p.target_fps = std::min(24.0, s_fps);
			p.max_colors = 256;
			p.stats_mode = "full";
			p.dither = "floyd_steinberg";
			break;
		case GifQualityPreset::Original:
			p.max_width = std::min(s_w, 1280);
			p.target_fps = std::min(24.0, s_fps);
			p.max_colors = 256;
			p.stats_mode = "full";
			p.dither = "floyd_steinberg";
			break;
		case GifQualityPreset::High:
		default:
			p.max_width = 720;
			p.target_fps = std::min(15.0, s_fps);
			p.max_colors = 256;
			p.stats_mode = "full";
			p.dither = "sierra2_4a";
			break;
	}

	if (custom_width >= 120 && custom_width <= 1920) {
		p.max_width = custom_width;
	}
	if (custom_fps >= 5 && custom_fps <= 30) {
		p.target_fps = std::min<double>(static_cast<double>(custom_fps), s_fps);
	}
	// Never upscale beyond source width and keep even width
	p.max_width = std::max(64, (std::min(p.max_width, s_w) / 2) * 2);
	p.target_fps = std::clamp(p.target_fps, 5.0, 30.0);
	return p;
}

std::vector<int> BuildGifSampledFrames(
	int start_frame,
	int end_frame,
	double source_fps,
	double target_fps)
{
	std::vector<int> out;
	if (end_frame < start_frame) return out;
	if (start_frame == end_frame) {
		out.push_back(start_frame);
		return out;
	}

	double const s_fps = (source_fps > 1.0 && source_fps <= 120.0) ? source_fps : 23.976;
	double const t_fps = std::clamp(target_fps, 1.0, s_fps);
	double const step = s_fps / t_fps;

	int const count = end_frame - start_frame + 1;
	out.reserve(static_cast<size_t>(std::ceil(count / step)) + 2);
	for (double off = 0.0; ; off += step) {
		int const f = start_frame + static_cast<int>(std::llround(off));
		if (f > end_frame) break;
		if (out.empty() || out.back() != f) {
			out.push_back(f);
		}
		if (f == end_frame) break;
	}
	if (out.empty()) out.push_back(start_frame);
	return out;
}

GifExportResult EncodeGifFromBgraFrames(
	GifExportRequest const& req,
	int total_frames,
	std::function<bool(int idx, std::vector<uint8_t> &out_bgra, std::string &err)> const& frame_fetcher,
	std::function<bool(int done, int total)> const& progress_cb)
{
	GifExportResult res{};
	if (req.output_gif_path.empty() || req.source_width <= 0 || req.source_height <= 0 || total_frames <= 0) {
		res.error = "Invalid GIF export parameters.";
		return res;
	}

#ifdef _WIN32
	std::string const ffmpeg = ResolveFfmpegExe(req.ffmpeg_path);
	if (ffmpeg.empty()) {
		res.error = "FFmpeg executable not found (configure FFmpeg path in Bridge Workbench or add ffmpeg.exe to PATH).";
		return res;
	}

	GifResolvedParams const params = ResolveGifParams(
		req.preset, req.source_width, req.source_fps, req.custom_width, req.custom_fps);

	fs::path const out_p(Utf8ToWide(req.output_gif_path));
	std::error_code ec;
	if (out_p.has_parent_path()) {
		fs::create_directories(out_p.parent_path(), ec);
	}

	char fps_buf[32];
	std::snprintf(fps_buf, sizeof(fps_buf), "%.4f", params.target_fps);

	// Single-pass split palettegen + paletteuse on opaque RGB24:
	// Input VideoFrame memory is BGRx (4th byte is undefined / inverted subtitle alpha from CSRI),
	// so we MUST read it as `bgr0` -> `format=rgb24` and set `reserve_transparent=0` to prevent
	// FFmpeg from punching transparent holes through rendered subtitle glyphs!
	std::ostringstream vf;
	vf << "format=rgb24,"
	   << "scale=" << params.max_width << ":-2:flags=lanczos,"
	   << "split[s0][s1];"
	   << "[s0]palettegen=max_colors=" << params.max_colors
	   << ":reserve_transparent=0:stats_mode=" << params.stats_mode << "[p];"
	   << "[s1][p]paletteuse=dither=" << params.dither << ":diff_mode=rectangle";

	std::ostringstream cmd_ss;
	cmd_ss << "\"" << ffmpeg << "\" -y -hide_banner -loglevel error"
	       << " -f rawvideo -pixel_format bgr0"
	       << " -video_size " << req.source_width << "x" << req.source_height
	       << " -framerate " << fps_buf
	       << " -i pipe:0"
	       << " -vf \"" << vf.str() << "\""
	       << " -loop 0 \"" << req.output_gif_path << "\"";

	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE stdin_rd = nullptr, stdin_wr = nullptr;
	HANDLE err_rd = nullptr, err_wr = nullptr;
	if (!CreatePipe(&stdin_rd, &stdin_wr, &sa, 4 * 1024 * 1024) || !CreatePipe(&err_rd, &err_wr, &sa, 0)) {
		if (stdin_rd) CloseHandle(stdin_rd);
		if (stdin_wr) CloseHandle(stdin_wr);
		if (err_rd) CloseHandle(err_rd);
		if (err_wr) CloseHandle(err_wr);
		res.error = "Failed to create FFmpeg IPC pipes.";
		return res;
	}
	SetHandleInformation(stdin_wr, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(err_rd, HANDLE_FLAG_INHERIT, 0);

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
		jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
	}

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = stdin_rd;
	si.hStdOutput = err_wr;
	si.hStdError = err_wr;

	PROCESS_INFORMATION pi{};
	std::wstring wcmd = Utf8ToWide(cmd_ss.str());
	DWORD const flags = CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0);
	BOOL const launched = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi);
	CloseHandle(stdin_rd);
	CloseHandle(err_wr);

	if (!launched) {
		if (job) CloseHandle(job);
		CloseHandle(stdin_wr);
		CloseHandle(err_rd);
		res.error = "Failed to launch FFmpeg for GIF encoding.";
		return res;
	}

	if (job) {
		AssignProcessToJobObject(job, pi.hProcess);
		ResumeThread(pi.hThread);
	}

	size_t const expected_bytes = static_cast<size_t>(req.source_width) * static_cast<size_t>(req.source_height) * 4;
	std::vector<uint8_t> frame_buf;
	bool cancelled = false;
	std::string fetch_err;
	int written_frames = 0;

	for (int i = 0; i < total_frames; ++i) {
		if (progress_cb && !progress_cb(i, total_frames + 1)) {
			cancelled = true;
			break;
		}
		if (!frame_fetcher(i, frame_buf, fetch_err)) {
			if (fetch_err.empty()) fetch_err = "Failed to render video frame " + std::to_string(i);
			break;
		}
		if (frame_buf.size() != expected_bytes) {
			fetch_err = "Unexpected BGRA frame buffer size.";
			break;
		}

		size_t sent = 0;
		while (sent < expected_bytes) {
			DWORD const chunk = static_cast<DWORD>(std::min<size_t>(expected_bytes - sent, 1 << 20));
			DWORD wrote = 0;
			if (!WriteFile(stdin_wr, frame_buf.data() + sent, chunk, &wrote, nullptr) || wrote == 0) {
				fetch_err = "Broken pipe while streaming frames to FFmpeg.";
				break;
			}
			sent += wrote;
		}
		if (!fetch_err.empty()) break;
		++written_frames;
	}

	// Close stdin to signal EOF so FFmpeg finalizes palettegen + GIF encoding
	CloseHandle(stdin_wr);

	if (cancelled || !fetch_err.empty()) {
		if (job) {
			TerminateJobObject(job, 1);
			CloseHandle(job);
		} else {
			TerminateProcess(pi.hProcess, 1);
		}
		WaitForSingleObject(pi.hProcess, 2000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(err_rd);
		fs::remove(out_p, ec);
		res.cancelled = cancelled;
		res.error = fetch_err;
		return res;
	}

	// Wait for FFmpeg palette optimization & file flush while polling cancellation
	std::string ffmpeg_stderr;
	char rbuf[512];
	while (true) {
		DWORD avail = 0;
		while (PeekNamedPipe(err_rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
			DWORD rd = 0;
			if (!ReadFile(err_rd, rbuf, std::min<DWORD>(avail, sizeof(rbuf)), &rd, nullptr) || rd == 0) break;
			ffmpeg_stderr.append(rbuf, rd);
		}
		DWORD const wr = WaitForSingleObject(pi.hProcess, 40);
		if (wr == WAIT_OBJECT_0) {
			while (PeekNamedPipe(err_rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
				DWORD rd = 0;
				if (!ReadFile(err_rd, rbuf, std::min<DWORD>(avail, sizeof(rbuf)), &rd, nullptr) || rd == 0) break;
				ffmpeg_stderr.append(rbuf, rd);
			}
			break;
		}
		if (progress_cb && !progress_cb(total_frames, total_frames + 1)) {
			cancelled = true;
			break;
		}
	}

	if (cancelled) {
		if (job) {
			TerminateJobObject(job, 1);
			CloseHandle(job);
		} else {
			TerminateProcess(pi.hProcess, 1);
		}
		WaitForSingleObject(pi.hProcess, 2000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(err_rd);
		fs::remove(out_p, ec);
		res.cancelled = true;
		return res;
	}

	DWORD exit_code = 1;
	GetExitCodeProcess(pi.hProcess, &exit_code);
	if (job) CloseHandle(job);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	CloseHandle(err_rd);

	if (exit_code != 0 || !fs::is_regular_file(out_p, ec)) {
		res.error = ffmpeg_stderr.empty()
			? ("FFmpeg exited with code " + std::to_string(exit_code))
			: ffmpeg_stderr;
		return res;
	}

	res.ok = true;
	res.output_path = req.output_gif_path;
	res.exported_frames = written_frames;
	res.file_size_bytes = fs::file_size(out_p, ec);
	return res;
#else
	(void)frame_fetcher; (void)progress_cb;
	res.error = "GIF export is currently implemented on Windows.";
	return res;
#endif
}

} // namespace hibiki
