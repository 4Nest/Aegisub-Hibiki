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

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace hibiki {

namespace fs = std::filesystem;

namespace {

constexpr int kGridCols = 4;
constexpr int kGridRows = 3;
constexpr int kGridBins = 8;

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view s) {
	if (s.empty()) return {};
	int const len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0) return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
	return out;
}

std::string WideToUtf8(std::wstring_view ws) {
	if (ws.empty()) return {};
	int const len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
	if (len <= 0) return {};
	std::string out(static_cast<size_t>(len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
	return out;
}
#endif

fs::path Utf8Path(std::string const& s) {
#ifdef _WIN32
	return fs::path(Utf8ToWide(s));
#else
	return fs::path(s);
#endif
}

std::string PathToUtf8(fs::path const& p) {
#ifdef _WIN32
	return WideToUtf8(p.wstring());
#else
	return p.string();
#endif
}

uint64_t Fnv1a64(std::string_view data, uint64_t seed = 14695981039346656037ULL) noexcept {
	uint64_t h = seed;
	for (unsigned char c : data) {
		h ^= c;
		h *= 1099511628211ULL;
	}
	return h;
}

/// Fast block SAD on 8-bit luma plane.
inline uint32_t BlockSad(
	uint8_t const* a, int stride_a,
	uint8_t const* b, int stride_b,
	int bw, int bh) noexcept
{
	uint32_t sad = 0;
	for (int y = 0; y < bh; ++y) {
		uint8_t const* ra = a + y * stride_a;
		uint8_t const* rb = b + y * stride_b;
		for (int x = 0; x < bw; ++x) {
			int const d = static_cast<int>(ra[x]) - static_cast<int>(rb[x]);
			sad += static_cast<uint32_t>(d < 0 ? -d : d);
		}
	}
	return sad;
}

/// Block internal MAD around block mean (measures texture complexity, analogous to Xvid intra cost).
inline uint32_t BlockIntraDev(uint8_t const* a, int stride, int bw, int bh) noexcept {
	uint32_t sum = 0;
	for (int y = 0; y < bh; ++y) {
		uint8_t const* r = a + y * stride;
		for (int x = 0; x < bw; ++x) sum += r[x];
	}
	int const mean = static_cast<int>(sum / static_cast<uint32_t>(bw * bh));
	uint32_t dev = 0;
	for (int y = 0; y < bh; ++y) {
		uint8_t const* r = a + y * stride;
		for (int x = 0; x < bw; ++x) {
			int const d = static_cast<int>(r[x]) - mean;
			dev += static_cast<uint32_t>(d < 0 ? -d : d);
		}
	}
	return dev;
}

struct MotionCompMetrics {
	double raw_mad = 0.0;     ///< Uncompensated normalized luma MAD [0..1]
	double mc_mad = 0.0;      ///< Motion-compensated normalized luma MAD [0..1]
	double intra_ratio = 0.0; ///< Fraction of blocks where MC fails to beat intra cost (WWXD core)
};

/// Compute WWXD-inspired block motion-compensated residual via 3-step coarse-to-fine diamond search (±8 px).
MotionCompMetrics ComputeBlockMotionMetrics(
	std::vector<uint8_t> const& prev,
	std::vector<uint8_t> const& cur,
	int w, int h) noexcept
{
	MotionCompMetrics m{};
	if (w < 32 || h < 24 || prev.size() != static_cast<size_t>(w * h) || cur.size() != prev.size()) {
		return m;
	}

	constexpr int kBw = 16;
	constexpr int kBh = 14;
	constexpr int kRange = 8;

	// Auto-skip dark letterbox margins at top/bottom when present so 2.39:1 bars do not dilute scores.
	int active_top = kRange;
	int active_bot = h - kRange;
	auto row_is_black = [&](int y) {
		uint8_t const* r = cur.data() + y * w;
		uint32_t s = 0;
		for (int x = kRange; x < w - kRange; x += 4) s += r[x];
		int const cnt = std::max(1, (w - 2 * kRange + 3) / 4);
		return (s / static_cast<uint32_t>(cnt)) < 20;
	};
	while (active_top + 2 * kBh < active_bot && row_is_black(active_top)) active_top += 4;
	while (active_bot - 2 * kBh > active_top && row_is_black(active_bot - 1)) active_bot -= 4;
	if (active_bot - active_top < kBh * 2) {
		active_top = kRange;
		active_bot = h - kRange;
	}

	uint64_t total_raw_sad = 0;
	uint64_t total_mc_sad = 0;
	uint64_t total_pixels = 0;
	int intra_blocks = 0;
	int total_blocks = 0;

	static constexpr int kSearchSteps[3] = { 4, 2, 1 };
	static constexpr int kDirs[8][2] = {
		{-1, 0}, {1, 0}, {0, -1}, {0, 1},
		{-1, -1}, {1, -1}, {-1, 1}, {1, 1}
	};

	for (int by = active_top; by + kBh <= active_bot; by += kBh) {
		for (int bx = kRange; bx + kBw <= w - kRange; bx += kBw) {
			uint8_t const* cur_blk = cur.data() + by * w + bx;
			uint32_t const zero_sad = BlockSad(cur_blk, w, prev.data() + by * w + bx, w, kBw, kBh);
			total_raw_sad += zero_sad;

			int best_dx = 0, best_dy = 0;
			uint32_t best_sad = zero_sad;

			// Early out for near-static blocks (saves ~70% CPU on anime holds & static dialogue)
			if (zero_sad > static_cast<uint32_t>(kBw * kBh * 3)) {
				for (int step : kSearchSteps) {
					int cx = best_dx;
					int cy = best_dy;
					for (auto const& d : kDirs) {
						int const nx = std::clamp(cx + d[0] * step, -kRange, kRange);
						int const ny = std::clamp(cy + d[1] * step, -kRange, kRange);
						if (nx == best_dx && ny == best_dy) continue;
						uint32_t const s = BlockSad(cur_blk, w, prev.data() + (by + ny) * w + (bx + nx), w, kBw, kBh);
						if (s < best_sad) {
							best_sad = s;
							best_dx = nx;
							best_dy = ny;
						}
					}
				}
			}

			total_mc_sad += best_sad;
			total_pixels += static_cast<uint64_t>(kBw * kBh);
			++total_blocks;

			// Intra test (WWXD/Xvid style): if best motion-compensated residual exceeds intra texture dev + floor
			uint32_t const intra_dev = BlockIntraDev(cur_blk, w, kBw, kBh);
			if (best_sad > intra_dev + static_cast<uint32_t>(kBw * kBh * 6)) {
				++intra_blocks;
			}
		}
	}

	if (total_pixels > 0) {
		m.raw_mad = static_cast<double>(total_raw_sad) / (static_cast<double>(total_pixels) * 255.0);
		m.mc_mad = static_cast<double>(total_mc_sad) / (static_cast<double>(total_pixels) * 255.0);
	}
	if (total_blocks > 0) {
		m.intra_ratio = static_cast<double>(intra_blocks) / static_cast<double>(total_blocks);
	}
	return m;
}

struct FramePassStats {
	double score = 0.0;
	double mc_mad = 0.0;
	double intra_ratio = 0.0;
	double grid_diff = 0.0;
	double mean_luma = 0.0;
	bool dark = false;
};

struct SensitivityParams {
	double hard_thresh = 0.31;
	double peak_ratio = 2.45;
	double intra_boost_thresh = 0.42;
	double transnet_thresh = 0.45;
};

SensitivityParams GetSensitivityParams(KeyframeSensitivity s) noexcept {
	switch (s) {
		case KeyframeSensitivity::Strict:
			return { 0.38, 2.85, 0.52, 0.55 };
		case KeyframeSensitivity::Sensitive:
			return { 0.25, 2.05, 0.34, 0.35 };
		case KeyframeSensitivity::Balanced:
		default:
			return { 0.31, 2.45, 0.42, 0.45 };
	}
}

/// 2-Pass local adaptive peak picking over collected frame scores (WWXD + fade suppression).
std::vector<int> PickKeyframesTwoPass(
	std::vector<FramePassStats> const& stats,
	SceneDetectConfig const& cfg)
{
	std::vector<int> cuts;
	cuts.push_back(0);
	int const n = static_cast<int>(stats.size());
	if (n <= 2) return cuts;

	SensitivityParams const sp = GetSensitivityParams(cfg.sensitivity);
	double const base_thresh = (cfg.score_threshold > 0.0 && std::fabs(cfg.score_threshold - 0.34) > 1e-4)
		? cfg.score_threshold
		: sp.hard_thresh;
	int const min_len = std::max(2, cfg.min_scene_len_frames);

	constexpr int kWin = 12;
	std::vector<double> buf;
	buf.reserve(kWin * 2 + 1);

	int last_cut = 0;
	for (int i = 1; i < n; ++i) {
		auto const& cur = stats[i];
		auto const& prev = stats[i - 1];

		bool const in_dark_fade = prev.dark && cur.dark;
		bool const fade_exit = prev.dark && !cur.dark && (cur.mean_luma >= cfg.fade_black_luma + 8.0);
		if (in_dark_fade) continue;

		if (i - last_cut < min_len) continue;

		// Local maximum within ±2 frames prevents flash/interlaced double triggers
		double const sc = cur.score;
		bool const is_local_peak =
			(sc >= stats[i - 1].score) &&
			(i + 1 >= n || sc > stats[i + 1].score) &&
			(i < 2 || sc >= stats[i - 2].score) &&
			(i + 2 >= n || sc >= stats[i + 2].score);

		// Compute local window median excluding ±1 around i
		buf.clear();
		int const lo = std::max(1, i - kWin);
		int const hi = std::min(n - 1, i + kWin);
		for (int j = lo; j <= hi; ++j) {
			if (std::abs(j - i) <= 1) continue;
			buf.push_back(stats[j].score);
		}
		double local_med = 0.05;
		if (!buf.empty()) {
			size_t const mid = buf.size() / 2;
			std::nth_element(buf.begin(), buf.begin() + mid, buf.end());
			local_med = std::max(0.035, buf[mid]);
		}

		double const adaptive_thresh = std::max(base_thresh, local_med * sp.peak_ratio);
		bool const strong_wwxd_cut =
			is_local_peak && (
				sc >= adaptive_thresh ||
				(cur.intra_ratio >= sp.intra_boost_thresh && cur.grid_diff >= 0.22 && sc >= local_med * 1.9)
			);

		if (strong_wwxd_cut || fade_exit) {
			cuts.push_back(i);
			last_cut = i;
		}
	}
	return cuts;
}

std::string QuoteWinArg(std::string const& s) {
	std::string out = "\"";
	for (char c : s) {
		if (c == '"') out += "\\\"";
		else out.push_back(c);
	}
	out.push_back('"');
	return out;
}

std::string FindPythonExecutable(std::string const& override_path) {
	if (!override_path.empty()) {
		std::error_code ec;
		if (fs::is_regular_file(Utf8Path(override_path), ec)) return override_path;
	}
#ifdef _WIN32
	// Search PATH for python.exe
	wchar_t found[MAX_PATH * 4]{};
	if (SearchPathW(nullptr, L"python.exe", nullptr, static_cast<DWORD>(std::size(found)), found, nullptr) > 0) {
		return WideToUtf8(found);
	}
	if (wchar_t const* local = _wgetenv(L"LOCALAPPDATA")) {
		for (wchar_t const* ver : {L"Python313", L"Python312", L"Python311", L"Python310"}) {
			fs::path p = fs::path(local) / L"Programs" / L"Python" / ver / L"python.exe";
			std::error_code ec;
			if (fs::is_regular_file(p, ec)) return PathToUtf8(p);
		}
	}
#else
	return "python3";
#endif
	return {};
}

bool RunTransNetV2Subprocess(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg,
	std::function<bool(int, int, std::string const&)> const& progress_cb,
	SceneDetectResult &out_res)
{
#ifdef _WIN32
	std::string const script = FindTransNetV2Script(cfg.script_search_dir);
	if (script.empty()) {
		out_res.status_message = "TransNetV2 script (tools/hibiki_transnetv2.py) not found.";
		return false;
	}
	// Keep a backup copy in %LOCALAPPDATA%\Aegisub-Hibiki\scripts\ so portable exe moves never lose it
	if (wchar_t const* local = _wgetenv(L"LOCALAPPDATA")) {
		std::error_code copy_ec;
		fs::path src_p = Utf8Path(script);
		fs::path dst_p = fs::path(local) / L"Aegisub-Hibiki" / L"scripts" / L"hibiki_transnetv2.py";
		if (src_p != dst_p) {
			fs::create_directories(dst_p.parent_path(), copy_ec);
			fs::copy_file(src_p, dst_p, fs::copy_options::update_existing, copy_ec);
		}
	}
	std::string const py = FindPythonExecutable(cfg.python_path);
	if (py.empty()) {
		out_res.status_message = "Python executable not found for TransNetV2.";
		return false;
	}

	// Create temporary output file for keyframes v1
	std::error_code ec;
	fs::path tmp_kf = fs::temp_directory_path(ec) / ("hibiki_tnv2_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()) + ".keyframes.txt");
	std::string const tmp_kf_utf8 = PathToUtf8(tmp_kf);

	SensitivityParams const sp = GetSensitivityParams(cfg.sensitivity);
	char thr_buf[32];
	std::snprintf(thr_buf, sizeof(thr_buf), "%.3f", sp.transnet_thresh);

	std::string cmd = QuoteWinArg(py) + " -u " + QuoteWinArg(script)
		+ " --video " + QuoteWinArg(video_path_utf8)
		+ " --output " + QuoteWinArg(tmp_kf_utf8)
		+ " --threshold " + thr_buf;
	if (!cfg.weights_path.empty()) {
		cmd += " --weights " + QuoteWinArg(cfg.weights_path);
	}
	if (!cfg.model_cache_dir.empty()) {
		cmd += " --cache-dir " + QuoteWinArg(cfg.model_cache_dir);
	}
	if (cfg.engine == KeyframeEngine::Auto) {
		cmd += " --require-cuda";
	}

	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE rd_pipe = nullptr, wr_pipe = nullptr;
	if (!CreatePipe(&rd_pipe, &wr_pipe, &sa, 0)) {
		out_res.status_message = "Failed to create subprocess pipe.";
		return false;
	}
	SetHandleInformation(rd_pipe, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = wr_pipe;
	si.hStdError = wr_pipe;
	si.hStdInput = nullptr;

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
		jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
	}

	PROCESS_INFORMATION pi{};
	std::wstring wcmd = Utf8ToWide(cmd);
	DWORD const create_flags = CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0);
	BOOL const ok = CreateProcessW(
		nullptr, wcmd.data(), nullptr, nullptr, TRUE,
		create_flags, nullptr, nullptr, &si, &pi);
	CloseHandle(wr_pipe);

	if (!ok) {
		if (job) CloseHandle(job);
		CloseHandle(rd_pipe);
		out_res.status_message = "Failed to launch Python for TransNetV2.";
		return false;
	}

	if (job) {
		AssignProcessToJobObject(job, pi.hProcess);
		ResumeThread(pi.hThread);
	}

	std::string line_buf;
	std::string last_err;
	std::string cur_stage = "running|CUDA";
	bool cancelled = false;
	char chunk[512];
	DWORD avail = 0;

	auto handle_line = [&](std::string const& ln) {
		if (ln.rfind("PROGRESS ", 0) == 0) {
			int cur = 0, tot = 1, fps_i = 0;
			int const n = std::sscanf(ln.c_str() + 9, "%d %d %d", &cur, &tot, &fps_i);
			if (n >= 2) {
				out_res.total_frames = std::max(out_res.total_frames, tot);
				std::string msg = cur_stage;
				if (n >= 3 && fps_i > 0) {
					msg += "|fps=" + std::to_string(fps_i);
				}
				if (progress_cb && !progress_cb(cur, std::max(1, tot), msg)) {
					cancelled = true;
				}
			}
		} else if (ln.rfind("STAGE ", 0) == 0) {
			cur_stage = ln.substr(6);
			if (progress_cb && !progress_cb(-1, std::max(1, out_res.total_frames), cur_stage)) {
				cancelled = true;
			}
		} else if (ln.rfind("ERROR ", 0) == 0 || ln.find("Error") != std::string::npos || ln.find("Exception") != std::string::npos) {
			last_err = ln;
		}
	};

	while (!cancelled) {
		avail = 0;
		if (PeekNamedPipe(rd_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
			DWORD read_n = 0;
			if (ReadFile(rd_pipe, chunk, std::min<DWORD>(avail, sizeof(chunk)), &read_n, nullptr) && read_n > 0) {
				line_buf.append(chunk, read_n);
				size_t nl = 0;
				while ((nl = line_buf.find('\n')) != std::string::npos) {
					std::string ln = line_buf.substr(0, nl);
					if (!ln.empty() && ln.back() == '\r') ln.pop_back();
					line_buf.erase(0, nl + 1);
					if (!ln.empty()) handle_line(ln);
				}
			}
		} else {
			DWORD const wr = WaitForSingleObject(pi.hProcess, 30);
			if (wr == WAIT_OBJECT_0) {
				// Drain remaining buffered output
				while (PeekNamedPipe(rd_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
					DWORD read_n = 0;
					if (!ReadFile(rd_pipe, chunk, std::min<DWORD>(avail, sizeof(chunk)), &read_n, nullptr) || read_n == 0) break;
					line_buf.append(chunk, read_n);
				}
				size_t nl = 0;
				while ((nl = line_buf.find('\n')) != std::string::npos) {
					std::string ln = line_buf.substr(0, nl);
					if (!ln.empty() && ln.back() == '\r') ln.pop_back();
					line_buf.erase(0, nl + 1);
					if (!ln.empty()) handle_line(ln);
				}
				if (!line_buf.empty()) handle_line(line_buf);
				break;
			}
			if (progress_cb && !progress_cb(-1, std::max(1, out_res.total_frames), "")) {
				cancelled = true;
			}
		}
	}

	if (cancelled) {
		if (job) {
			TerminateJobObject(job, 1);
			CloseHandle(job);
		} else {
			TerminateProcess(pi.hProcess, 1);
		}
		WaitForSingleObject(pi.hProcess, 1500);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(rd_pipe);
		fs::remove(tmp_kf, ec);
		out_res.cancelled = true;
		return false;
	}

	DWORD exit_code = 1;
	GetExitCodeProcess(pi.hProcess, &exit_code);
	if (job) CloseHandle(job);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	CloseHandle(rd_pipe);

	if (exit_code != 0) {
		fs::remove(tmp_kf, ec);
		out_res.status_message = last_err.empty() ? "TransNetV2 process exited with error." : last_err;
		return false;
	}

	auto loaded = LoadKeyframesV1File(tmp_kf_utf8);
	fs::remove(tmp_kf, ec);
	if (!loaded || loaded->empty()) {
		out_res.status_message = "TransNetV2 produced no keyframes.";
		return false;
	}

	out_res.keyframes = std::move(*loaded);
	out_res.used_engine = KeyframeEngine::TransNetV2;
	out_res.used_fallback = false;
	out_res.status_message = "TransNetV2";
	return true;
#else
	(void)video_path_utf8; (void)cfg; (void)progress_cb;
	out_res.status_message = "TransNetV2 subprocess runner is Windows-only in this build.";
	return false;
#endif
}

} // namespace

FrameSceneFeatures ExtractSceneFeaturesYuv420(
	uint8_t const* y_plane, int y_stride,
	uint8_t const* u_plane, int u_stride,
	uint8_t const* v_plane, int v_stride,
	int width, int height)
{
	FrameSceneFeatures f{};
	if (!y_plane || width <= 0 || height <= 0) return f;

	f.width = width;
	f.height = height;
	size_t const npix = static_cast<size_t>(width) * static_cast<size_t>(height);
	f.luma_thumb.resize(npix);
	f.norm_luma.resize(npix);

	std::array<uint32_t, 256> hist256{};
	uint64_t sum_y = 0;
	uint64_t sum_y2 = 0;

	for (int y = 0; y < height; ++y) {
		uint8_t const* row = y_plane + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
		uint8_t *dst = f.luma_thumb.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
		std::memcpy(dst, row, static_cast<size_t>(width));

		int const gr = std::min(kGridRows - 1, (y * kGridRows) / height);
		for (int x = 0; x < width; ++x) {
			uint8_t const v = row[x];
			sum_y += v;
			sum_y2 += static_cast<uint64_t>(v) * static_cast<uint64_t>(v);
			++hist256[v];
			f.hist_y[v >> 4] += 1.0f;

			int const gc = std::min(kGridCols - 1, (x * kGridCols) / width);
			f.grid_hist_y[(gr * kGridCols + gc) * kGridBins + (v >> 5)] += 1.0f;
		}
	}

	float const inv_y = 1.0f / static_cast<float>(npix);
	f.mean_luma = static_cast<float>(sum_y) * inv_y;
	double const var_y = std::max(0.0, static_cast<double>(sum_y2) * inv_y - static_cast<double>(f.mean_luma) * f.mean_luma);
	f.luma_std = static_cast<float>(std::sqrt(var_y));

	for (float &b : f.hist_y) b *= inv_y;

	// Normalize each spatial grid cell histogram independently
	float const inv_cell = static_cast<float>(kGridCols * kGridRows) * inv_y;
	for (float &b : f.grid_hist_y) b *= inv_cell;

	// Compute p05 & p95 percentiles for dark-scene adaptive gain control (AGC)
	uint32_t const p05_target = static_cast<uint32_t>(npix * 0.05);
	uint32_t const p95_target = static_cast<uint32_t>(npix * 0.95);
	uint32_t acc = 0;
	int p05 = 0, p95 = 255;
	bool got_p05 = false;
	for (int i = 0; i < 256; ++i) {
		acc += hist256[i];
		if (!got_p05 && acc >= p05_target) { p05 = i; got_p05 = true; }
		if (acc >= p95_target) { p95 = i; break; }
	}
	f.luma_p05 = static_cast<float>(p05);
	f.luma_p95 = static_cast<float>(p95);

	// Soft dark-scene contrast normalization: boosts dim night scenes without amplifying pure black noise
	int const span = std::max(1, p95 - p05);
	if (f.mean_luma < 64.0f && span >= 12 && span < 120) {
		float const gain = std::min(3.0f, 140.0f / static_cast<float>(span));
		for (size_t i = 0; i < npix; ++i) {
			float const v = (static_cast<float>(f.luma_thumb[i]) - static_cast<float>(p05)) * gain;
			f.norm_luma[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 255));
		}
	} else {
		f.norm_luma = f.luma_thumb;
	}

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

	// 1. Block Motion-Compensated residual (WWXD core: immune to smooth pans/tilts)
	double mc_mad = 0.0;
	double intra_ratio = 0.0;
	if (prev.width >= 32 && prev.height >= 24 && prev.width == cur.width && prev.height == cur.height && !prev.norm_luma.empty()) {
		auto const mc = ComputeBlockMotionMetrics(prev.norm_luma, cur.norm_luma, cur.width, cur.height);
		mc_mad = mc.mc_mad;
		intra_ratio = mc.intra_ratio;
	} else {
		uint64_t sad = 0;
		size_t const n = prev.luma_thumb.size();
		for (size_t i = 0; i < n; ++i) {
			int const d = static_cast<int>(prev.luma_thumb[i]) - static_cast<int>(cur.luma_thumb[i]);
			sad += static_cast<uint64_t>(d < 0 ? -d : d);
		}
		mc_mad = static_cast<double>(sad) / (static_cast<double>(n) * 255.0);
	}

	// 2. 4x3 Spatial Grid Luma Histogram L1 distance [0..1] (catches shot/reverse-shot cuts)
	double grid_diff = 0.0;
	for (int c = 0; c < kGridCols * kGridRows; ++c) {
		double cell_l1 = 0.0;
		int const base = c * kGridBins;
		for (int b = 0; b < kGridBins; ++b) {
			cell_l1 += std::fabs(static_cast<double>(prev.grid_hist_y[base + b]) - static_cast<double>(cur.grid_hist_y[base + b]));
		}
		grid_diff += cell_l1 * 0.5;
	}
	grid_diff /= static_cast<double>(kGridCols * kGridRows);

	// 3. Global Y/U/V Histogram L1 distance [0..1]
	double diff_y = 0.0;
	for (int i = 0; i < 16; ++i) {
		diff_y += std::fabs(static_cast<double>(prev.hist_y[i]) - static_cast<double>(cur.hist_y[i]));
	}
	diff_y *= 0.5;

	double diff_c = 0.0;
	for (int i = 0; i < 8; ++i) {
		diff_c += std::fabs(static_cast<double>(prev.hist_u[i]) - static_cast<double>(cur.hist_u[i]));
		diff_c += std::fabs(static_cast<double>(prev.hist_v[i]) - static_cast<double>(cur.hist_v[i]));
	}
	diff_c *= 0.25;

	// Combined WWXD+MC+Grid score: heavily weights MC residual + spatial composition change
	double const score = 0.36 * std::min(1.0, mc_mad * 2.2)
	                   + 0.24 * intra_ratio
	                   + 0.22 * grid_diff
	                   + 0.10 * diff_y
	                   + 0.08 * diff_c;
	return score;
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

	// Fast multi-threaded analysis: skip deblocking loop filter for ~2x speedup with zero cut-accuracy loss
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

	int const tw = std::max(64, (cfg.thumb_width / 2) * 2);
	int const th = std::max(48, (cfg.thumb_height / 2) * 2);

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

	std::vector<FramePassStats> pass_stats;
	pass_stats.reserve(static_cast<size_t>(std::min(est_frames + 64, 300000)));

	FrameSceneFeatures prev_feat{};
	bool has_prev = false;
	int frame_idx = 0;
	bool cancelled = false;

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

		FramePassStats st_entry{};
		st_entry.mean_luma = cur_feat.mean_luma;
		st_entry.dark = (cur_feat.mean_luma < cfg.fade_black_luma && cur_feat.luma_std < 12.0f);

		if (has_prev) {
			auto const mc = ComputeBlockMotionMetrics(prev_feat.norm_luma, cur_feat.norm_luma, tw, th);
			st_entry.mc_mad = mc.mc_mad;
			st_entry.intra_ratio = mc.intra_ratio;

			double grid_diff = 0.0;
			for (int c = 0; c < kGridCols * kGridRows; ++c) {
				double cell_l1 = 0.0;
				int const base = c * kGridBins;
				for (int b = 0; b < kGridBins; ++b) {
					cell_l1 += std::fabs(static_cast<double>(prev_feat.grid_hist_y[base + b]) - static_cast<double>(cur_feat.grid_hist_y[base + b]));
				}
				grid_diff += cell_l1 * 0.5;
			}
			grid_diff /= static_cast<double>(kGridCols * kGridRows);
			st_entry.grid_diff = grid_diff;

			double diff_y = 0.0;
			for (int i = 0; i < 16; ++i) diff_y += std::fabs(static_cast<double>(prev_feat.hist_y[i]) - static_cast<double>(cur_feat.hist_y[i]));
			diff_y *= 0.5;

			double diff_c = 0.0;
			for (int i = 0; i < 8; ++i) {
				diff_c += std::fabs(static_cast<double>(prev_feat.hist_u[i]) - static_cast<double>(cur_feat.hist_u[i]));
				diff_c += std::fabs(static_cast<double>(prev_feat.hist_v[i]) - static_cast<double>(cur_feat.hist_v[i]));
			}
			diff_c *= 0.25;

			st_entry.score = 0.36 * std::min(1.0, mc.mc_mad * 2.2)
			               + 0.24 * mc.intra_ratio
			               + 0.22 * grid_diff
			               + 0.10 * diff_y
			               + 0.08 * diff_c;
		}
		pass_stats.push_back(st_entry);

		prev_feat = std::move(cur_feat);
		has_prev = true;
		++frame_idx;

		if (progress_cb && (frame_idx % 8 == 0)) {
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

	if (!cancelled) {
		cuts = PickKeyframesTwoPass(pass_stats, cfg);
	}
#else
	(void)video_path_utf8;
	(void)cfg;
	(void)progress_cb;
#endif

	return cuts;
}

SceneDetectResult DetectSceneCutsDualEngine(
	std::string const& video_path_utf8,
	SceneDetectConfig const& cfg,
	std::function<bool(int, int, std::string const&)> progress_cb)
{
	SceneDetectResult res{};

	// 1. Try TransNetV2 first for Auto or explicit TransNetV2
	if (cfg.engine == KeyframeEngine::TransNetV2 || cfg.engine == KeyframeEngine::Auto) {
		if (RunTransNetV2Subprocess(video_path_utf8, cfg, progress_cb, res)) {
			return res;
		}
		if (res.cancelled) {
			return res;
		}
		if (cfg.engine == KeyframeEngine::TransNetV2) {
			// Explicit TransNetV2 failed -> fall back gracefully and mark used_fallback
			res.used_fallback = true;
		} else {
			res.used_fallback = true;
		}
	}

	// 2. Built-in high-precision C++ WWXD+MC engine
	bool cancelled = false;
	auto const wwxd_t0 = std::chrono::steady_clock::now();
	auto cuts = DetectSceneCutsFFmpeg(video_path_utf8, cfg, [&](int cur, int tot) -> bool {
		res.total_frames = std::max(res.total_frames, tot);
		double const dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - wwxd_t0).count();
		int const fps_i = (dt > 0.15) ? static_cast<int>(cur / dt) : 0;
		std::string stage = (fps_i > 0) ? ("wwxd|fps=" + std::to_string(fps_i)) : std::string("wwxd");
		if (progress_cb && !progress_cb(cur, tot, stage)) {
			cancelled = true;
			return false;
		}
		return true;
	});

	res.cancelled = cancelled;
	res.used_engine = KeyframeEngine::BuiltinWWXD;
	if (!cancelled) {
		res.keyframes = std::move(cuts);
		if (res.status_message.empty()) {
			res.status_message = "Built-in WWXD+MC";
		}
	}
	return res;
}

std::string FindTransNetV2Script(std::string const& hint_dir) {
	std::vector<fs::path> candidates;
	if (!hint_dir.empty()) {
		fs::path h = Utf8Path(hint_dir);
		candidates.push_back(h / "tools" / "hibiki_transnetv2.py");
		candidates.push_back(h / "hibiki_transnetv2.py");
		candidates.push_back(h.parent_path() / "tools" / "hibiki_transnetv2.py");
	}
#ifdef _WIN32
	wchar_t exe_buf[MAX_PATH * 4]{};
	if (GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf))) > 0) {
		fs::path exe_dir = fs::path(exe_buf).parent_path();
		candidates.push_back(exe_dir / "tools" / "hibiki_transnetv2.py");
		candidates.push_back(exe_dir.parent_path() / "tools" / "hibiki_transnetv2.py");
		candidates.push_back(exe_dir.parent_path().parent_path() / "tools" / "hibiki_transnetv2.py");
	}
	if (wchar_t const* local = _wgetenv(L"LOCALAPPDATA")) {
		candidates.push_back(fs::path(local) / L"Aegisub-Hibiki" / L"scripts" / L"hibiki_transnetv2.py");
	}
#endif
	for (auto const& c : candidates) {
		std::error_code ec;
		if (fs::is_regular_file(c, ec)) {
			return PathToUtf8(c);
		}
	}
	return {};
}

std::string GetKeyframeCachePath(
	std::string const& cache_dir_utf8,
	std::string const& video_path_utf8,
	KeyframeEngine engine,
	KeyframeSensitivity sensitivity)
{
	if (cache_dir_utf8.empty() || video_path_utf8.empty()) return {};
	fs::path vp = Utf8Path(video_path_utf8);
	std::error_code ec;
	uint64_t fsize = 0;
	int64_t fmtime = 0;
	if (fs::is_regular_file(vp, ec)) {
		fsize = fs::file_size(vp, ec);
		auto ft = fs::last_write_time(vp, ec);
		fmtime = static_cast<int64_t>(ft.time_since_epoch().count());
	}
	std::string key_material = video_path_utf8 + "|" + std::to_string(fsize) + "|" + std::to_string(fmtime);
	uint64_t const h = Fnv1a64(key_material);

	char fname[96];
	char const* eng_tag = (engine == KeyframeEngine::TransNetV2) ? "tnv2" : "wwxd";
	std::snprintf(fname, sizeof(fname), "%016llx_%s_s%d.keyframes.txt",
		static_cast<unsigned long long>(h), eng_tag, static_cast<int>(sensitivity));

	fs::path dir = Utf8Path(cache_dir_utf8) / "keyframes";
	return PathToUtf8(dir / fname);
}

bool SaveKeyframesV1File(std::string const& path_utf8, std::vector<int> const& keyframes, double fps) {
	if (path_utf8.empty()) return false;
	fs::path p = Utf8Path(path_utf8);
	std::error_code ec;
	if (p.has_parent_path()) {
		fs::create_directories(p.parent_path(), ec);
	}
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	if (!ofs.is_open()) return false;

	char hdr[64];
	std::snprintf(hdr, sizeof(hdr), "# keyframe format v1\nFPS %.6f\n", fps > 0.0 ? fps : 0.0);
	ofs << hdr;
	for (int kf : keyframes) {
		if (kf >= 0) ofs << kf << "\n";
	}
	return ofs.good();
}

std::optional<std::vector<int>> LoadKeyframesV1File(std::string const& path_utf8) {
	if (path_utf8.empty()) return std::nullopt;
	fs::path p = Utf8Path(path_utf8);
	std::error_code ec;
	if (!fs::is_regular_file(p, ec)) return std::nullopt;

	std::ifstream ifs(p, std::ios::binary);
	if (!ifs.is_open()) return std::nullopt;

	std::string line;
	if (!std::getline(ifs, line)) return std::nullopt;
	if (!line.empty() && line.back() == '\r') line.pop_back();
	if (line != "# keyframe format v1") return std::nullopt;

	std::vector<int> kfs;
	while (std::getline(ifs, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty() || line[0] == '#' || line.rfind("FPS", 0) == 0) continue;
		char *endp = nullptr;
		long v = std::strtol(line.c_str(), &endp, 10);
		if (endp != line.c_str() && v >= 0) {
			kfs.push_back(static_cast<int>(v));
		}
	}
	if (kfs.empty()) return std::nullopt;
	std::sort(kfs.begin(), kfs.end());
	kfs.erase(std::unique(kfs.begin(), kfs.end()), kfs.end());
	return kfs;
}

std::optional<std::vector<int>> TryLoadCachedKeyframes(
	std::string const& cache_dir_utf8,
	std::string const& video_path_utf8,
	KeyframeEngine preferred_engine,
	KeyframeSensitivity preferred_sensitivity,
	std::string *out_source_path)
{
	if (video_path_utf8.empty()) return std::nullopt;

	// 1. Check sidecar `<video_stem>.keyframes.txt` and `<video>.keyframes.txt`
	fs::path vp = Utf8Path(video_path_utf8);
	std::vector<std::string> candidates;
	{
		fs::path side1 = vp;
		side1.replace_extension(".keyframes.txt");
		candidates.push_back(PathToUtf8(side1));
		candidates.push_back(video_path_utf8 + ".keyframes.txt");
	}

	// 2. Check cache directory (preferred engine first, then fallback engine)
	if (!cache_dir_utf8.empty()) {
		if (preferred_engine == KeyframeEngine::Auto) {
			candidates.push_back(GetKeyframeCachePath(cache_dir_utf8, video_path_utf8, KeyframeEngine::TransNetV2, preferred_sensitivity));
			candidates.push_back(GetKeyframeCachePath(cache_dir_utf8, video_path_utf8, KeyframeEngine::BuiltinWWXD, preferred_sensitivity));
		} else {
			candidates.push_back(GetKeyframeCachePath(cache_dir_utf8, video_path_utf8, preferred_engine, preferred_sensitivity));
		}
	}

	for (auto const& c : candidates) {
		if (auto loaded = LoadKeyframesV1File(c)) {
			if (out_source_path) *out_source_path = c;
			return loaded;
		}
	}
	return std::nullopt;
}

} // namespace hibiki
