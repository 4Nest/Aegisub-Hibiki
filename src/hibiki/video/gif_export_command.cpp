// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file gif_export_command.cpp
/// @brief Subtitle grid context-menu command (`hibiki/video/export_gif`) supporting single line,
///        multi-line selection, and folded Groups (Folds), burning WYSIWYG rendered frames to GIF.

#include "hibiki/gif_exporter.h"
#include "hibiki/host_bridge_manager.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "dialog_progress.h"
#include "fold_controller.h"
#include "frame_main.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "video_frame.h"

#include <libaegisub/exception.h>
#include <libaegisub/log.h>
#include <libaegisub/vfr.h>

#include <wx/filedlg.h>
#include <wx/msgdlg.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <unordered_set>
#include <vector>

namespace hibiki {
namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
std::wstring Utf8ToWideLocal(std::string_view s) {
	if (s.empty()) return {};
	int const n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (n <= 0) return {};
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

std::string WideToUtf8Local(std::wstring_view ws) {
	if (ws.empty()) return {};
	int const n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string out(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
	return out;
}

void RevealFileInExplorer(std::string const& utf8_path) {
	std::wstring wparam = L"/select,\"" + Utf8ToWideLocal(utf8_path) + L"\"";
	ShellExecuteW(nullptr, L"open", L"explorer.exe", wparam.c_str(), nullptr, SW_SHOWNORMAL);
}
#endif

std::string PathToUtf8Local(fs::path const& p) {
#ifdef _WIN32
	return WideToUtf8Local(p.wstring());
#else
	return p.string();
#endif
}

fs::path Utf8ToPathLocal(std::string const& s) {
#ifdef _WIN32
	return fs::path(Utf8ToWideLocal(s));
#else
	return fs::path(s);
#endif
}

std::string SafeGetOptString(char const *key) {
	try {
		return OPT_GET(key)->GetString();
	} catch (...) {
		return {};
	}
}

/// Expand selected lines so any selected fold-group opener automatically includes the entire Group.
std::vector<AssDialogue const*> ExpandSelectionWithFoldGroups(agi::Context const *c) {
	std::vector<AssDialogue const*> out;
	if (!c || !c->ass || !c->selectionController) return out;

	auto const sorted = c->selectionController->GetSortedSelection();
	if (sorted.empty()) return out;

	std::unordered_set<AssDialogue const*> seen;
	auto add_line = [&](AssDialogue const *d) {
		if (d && seen.insert(d).second) out.push_back(d);
	};

	for (AssDialogue *line : sorted) {
		add_line(line);

		// If the user selected a fold/group starter (collapsed or expanded), include all lines through its counterpart.
		AssDialogue *opener = nullptr;
		if (line->Fold.hasFold() && !line->Fold.isEnd() && line->Fold.getCounterpart()) {
			opener = line;
		} else if (sorted.size() == 1 && line->Fold.isFolded() && line->Fold.getFoldOpener()) {
			opener = line->Fold.getFoldOpener();
		}

		if (opener && opener->Fold.getCounterpart()) {
			AssDialogue *closer = opener->Fold.getCounterpart();
			auto it = c->ass->Events.iterator_to(*opener);
			for (; it != c->ass->Events.end(); ++it) {
				add_line(&*it);
				if (&*it == closer) break;
			}
		}
	}
	return out;
}

std::pair<int, int> ComputeTimeRangeMs(std::vector<AssDialogue const*> const& lines) {
	int min_non_comment = std::numeric_limits<int>::max();
	int max_non_comment = 0;
	int min_all = std::numeric_limits<int>::max();
	int max_all = 0;

	for (AssDialogue const *d : lines) {
		int const s = static_cast<int>(d->Start);
		int const e = static_cast<int>(d->End);
		if (e <= s) continue;
		min_all = std::min(min_all, s);
		max_all = std::max(max_all, e);
		if (!d->Comment) {
			min_non_comment = std::min(min_non_comment, s);
			max_non_comment = std::max(max_non_comment, e);
		}
	}

	if (min_non_comment < max_non_comment) {
		return {min_non_comment, max_non_comment};
	}
	if (min_all < max_all) {
		return {min_all, max_all};
	}
	return {0, 0};
}

fs::path BuildUniqueGifOutputPath(agi::Context const *c, int start_frame, int end_frame) {
	fs::path base_dir;
	std::string stem = "clip";

	if (c->subsController && !c->subsController->Filename().empty()) {
		fs::path sp = Utf8ToPathLocal(c->subsController->Filename().string());
		if (sp.has_parent_path()) base_dir = sp.parent_path();
		if (!sp.stem().empty()) stem = PathToUtf8Local(sp.stem());
	}
	if (c->project && !c->project->VideoName().empty()) {
		std::string vn = c->project->VideoName().string();
		if (!vn.empty() && vn[0] != '?') {
			fs::path vp = Utf8ToPathLocal(vn);
			if (base_dir.empty() && vp.has_parent_path()) base_dir = vp.parent_path();
			if (stem == "clip" && !vp.stem().empty()) stem = PathToUtf8Local(vp.stem());
		}
	}
	if (base_dir.empty()) {
		std::error_code ec;
		base_dir = fs::temp_directory_path(ec);
	}

	std::string base_name = stem + "_f" + std::to_string(start_frame) + "-" + std::to_string(end_frame);
	fs::path candidate = base_dir / Utf8ToPathLocal(base_name + ".gif");
	std::error_code ec;
	for (int idx = 2; fs::exists(candidate, ec) && idx < 9999; ++idx) {
		candidate = base_dir / Utf8ToPathLocal(base_name + "_" + std::to_string(idx) + ".gif");
	}
	return candidate;
}

void CopyVideoFrameToTightBgra(VideoFrame const& vf, std::vector<uint8_t> &out_bgra) {
	size_t const row_bytes = static_cast<size_t>(vf.width) * 4;
	out_bgra.resize(row_bytes * static_cast<size_t>(vf.height));
	for (int y = 0; y < vf.height; ++y) {
		int const src_y = vf.flipped ? (vf.height - 1 - y) : y;
		uint8_t const *src = vf.data.data() + static_cast<size_t>(src_y) * static_cast<size_t>(vf.pitch);
		uint8_t *dst = out_bgra.data() + static_cast<size_t>(y) * row_bytes;
		std::memcpy(dst, src, row_bytes);
		// Force opaque alpha byte: Aegisub VideoFrame is BGRx and CSRI/VSFilterMod may leave
		// inverted or zero alpha in byte 3, which must never be treated as transparency.
		for (int x = 0; x < vf.width; ++x) {
			dst[static_cast<size_t>(x) * 4 + 3] = 255;
		}
	}
}

struct hibiki_export_gif final : public cmd::Command {
	CMD_NAME("hibiki/video/export_gif")
	STR_MENU("Export &GIF...")
	STR_DISP("Export GIF")
	STR_HELP("Export selected lines or folded Group as an animated GIF with subtitles (configure quality in Preferences -> Video)")
	CMD_TYPE(COMMAND_VALIDATE)

	bool Validate(const agi::Context *c) override {
		return c && c->project && c->project->VideoProvider() != nullptr
			&& c->selectionController && !c->selectionController->GetSelectedSet().empty();
	}

	void operator()(agi::Context *c) override {
		if (!Validate(c)) return;

		auto const expanded = ExpandSelectionWithFoldGroups(c);
		auto const [start_ms, end_ms] = ComputeTimeRangeMs(expanded);
		if (end_ms <= start_ms) {
			wxMessageBox(
				_("Selected lines have zero duration and cannot be exported as GIF."),
				_("Export GIF"),
				wxOK | wxICON_WARNING,
				c->parent);
			return;
		}

		auto *vp = c->project->VideoProvider();
		auto const& tc = c->project->Timecodes();
		int const total_video_frames = std::max(1, vp->GetFrameCount());
		double const src_fps = tc.IsLoaded() ? tc.FPS() : (vp->GetFPS().IsLoaded() ? vp->GetFPS().FPS() : 23.976);

		int sf = tc.IsLoaded()
			? tc.FrameAtTime(start_ms, agi::vfr::START)
			: static_cast<int>(std::llround((start_ms / 1000.0) * src_fps));
		int ef = tc.IsLoaded()
			? tc.FrameAtTime(end_ms, agi::vfr::END)
			: static_cast<int>(std::llround((end_ms / 1000.0) * src_fps));
		sf = std::clamp(sf, 0, total_video_frames - 1);
		ef = std::clamp(ef, sf, total_video_frames - 1);

		int const quality_i = std::clamp<int>(static_cast<int>(OPT_GET("Hibiki/Video/Gif/Quality")->GetInt()), 0, 3);
		bool const burn_subs = OPT_GET("Hibiki/Video/Gif/Burn Subtitles")->GetBool();
		bool const auto_save = OPT_GET("Hibiki/Video/Gif/Auto Save")->GetBool();
		bool const reveal_after = OPT_GET("Hibiki/Video/Gif/Reveal After Export")->GetBool();
		int const custom_w = static_cast<int>(OPT_GET("Hibiki/Video/Gif/Custom Width")->GetInt());
		int const custom_fps = static_cast<int>(OPT_GET("Hibiki/Video/Gif/Custom FPS")->GetInt());

		fs::path out_path = BuildUniqueGifOutputPath(c, sf, ef);
		if (!auto_save) {
			wxFileDialog fd(
				c->parent,
				_("Export GIF"),
				to_wx(PathToUtf8Local(out_path.parent_path())),
				to_wx(PathToUtf8Local(out_path.filename())),
				"GIF Animation (*.gif)|*.gif",
				wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
			if (fd.ShowModal() != wxID_OK) return;
			out_path = Utf8ToPathLocal(from_wx(fd.GetPath()));
		}

		// Probe exact rendered dimensions (includes Hibiki virtual padding if active)
		double const t0_ms = tc.IsLoaded() ? static_cast<double>(tc.TimeAtFrame(sf, agi::vfr::EXACT)) : (sf * 1000.0 / src_fps);
		auto first_vf = vp->GetFrame(sf, t0_ms, !burn_subs);
		if (!first_vf || first_vf->width <= 0 || first_vf->height <= 0 || first_vf->data.empty()) {
			wxMessageBox(_("Failed to decode video frame for GIF export."), _("Export GIF"), wxOK | wxICON_ERROR, c->parent);
			return;
		}

		GifExportRequest req{};
		req.output_gif_path = PathToUtf8Local(out_path);
		req.ffmpeg_path = DetectFfmpegPath(SafeGetOptString("Hibiki/Bridge/Host Path/FFmpeg"));
		req.source_width = first_vf->width;
		req.source_height = first_vf->height;
		req.source_fps = src_fps;
		req.preset = static_cast<GifQualityPreset>(quality_i);
		req.custom_width = custom_w;
		req.custom_fps = custom_fps;
		req.burn_subtitles = burn_subs;

		GifResolvedParams const resolved = ResolveGifParams(
			req.preset, req.source_width, req.source_fps, req.custom_width, req.custom_fps);
		std::vector<int> const sampled_frames = BuildGifSampledFrames(sf, ef, src_fps, resolved.target_fps);
		if (sampled_frames.empty()) return;

		// Ensure provider has latest subtitle snapshot before background worker fetches frames
		if (burn_subs && c->ass) {
			vp->LoadSubtitles(c->ass.get());
		}

		auto const t_begin = std::chrono::steady_clock::now();
		GifExportResult res{};
		bool user_cancelled = false;

		DialogProgress progress(
			c->parent,
			_("Exporting GIF"),
			wxString::Format(_("Rendering %zu frames (%dpx @ %.0f fps)..."),
				sampled_frames.size(), resolved.max_width, resolved.target_fps));
		try {
			progress.Run([&](agi::ProgressSink *ps) {
				res = EncodeGifFromBgraFrames(
					req,
					static_cast<int>(sampled_frames.size()),
					[&](int idx, std::vector<uint8_t> &out_bgra, std::string &err) -> bool {
						int const fno = sampled_frames[static_cast<size_t>(idx)];
						double const ftime = tc.IsLoaded()
							? static_cast<double>(tc.TimeAtFrame(fno, agi::vfr::EXACT))
							: (fno * 1000.0 / src_fps);
						auto vf = vp->GetFrame(fno, ftime, !burn_subs);
						if (!vf || vf->width != req.source_width || vf->height != req.source_height || vf->data.empty()) {
							err = "Video frame " + std::to_string(fno) + " returned empty or mismatched dimensions.";
							return false;
						}
						CopyVideoFrameToTightBgra(*vf, out_bgra);
						return true;
					},
					[&](int done, int total) -> bool {
						if (ps->IsCancelled()) return false;
						if (done >= static_cast<int>(sampled_frames.size())) {
							ps->SetMessage(from_wx(_("Optimizing GIF palette...")));
							ps->SetIndeterminate();
						} else {
							ps->SetProgress(done, total);
						}
						return true;
					});
			});
		}
		catch (agi::UserCancelException const&) {
			user_cancelled = true;
		}

		if (user_cancelled || res.cancelled) return;
		if (!res.ok) {
			wxMessageBox(
				_("GIF export failed: ") + to_wx(res.error),
				_("Export GIF"),
				wxOK | wxICON_ERROR,
				c->parent);
			return;
		}

		double const elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_begin).count();
		double const size_mb = static_cast<double>(res.file_size_bytes) / (1024.0 * 1024.0);
		wxString const msg = wxString::Format(
			_("Exported GIF: %s (%.2f MB, %d frames, %.1fs)"),
			to_wx(PathToUtf8Local(out_path.filename())), size_mb, res.exported_frames, elapsed_s);
		LOG_I("hibiki/gif") << from_wx(msg) << " -> " << res.output_path;
		if (c->frame) {
			c->frame->StatusTimeout(msg, 12000);
		}
#ifdef _WIN32
		if (reveal_after) {
			RevealFileInExplorer(res.output_path);
		}
#endif
	}
};

} // namespace

void InitGifExportCommand() {
	cmd::reg(std::make_unique<hibiki_export_gif>());
}

} // namespace hibiki
