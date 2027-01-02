// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/bridge_workbench.h"

#include "hibiki/ass_transform_solver.h"
#include "hibiki/context_ext.h"
#include "hibiki/mcp_runtime.h"
#include "hibiki/png_overlay_pgs.h"
#include "hibiki/service_gateway.h"
#include "hibiki/warp_mesh.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_override.h"
#include "ass_style.h"
#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "dpi.h"
#include "fold_controller.h"
#include "frame_main.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "utils.h"
#include "video_controller.h"

#include <libaegisub/dispatch.h>
#include <libaegisub/log.h>
#include <libaegisub/vfr.h>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/cursor.h>
#include <wx/dcbuffer.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/msgdlg.h>
#include <wx/scrolwin.h>
#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>
#include <wx/weakref.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <regex>
#include <thread>

namespace hibiki {

namespace {

std::string FmtNum(double v, int prec) {
	if (std::fabs(v) < 1e-6) v = 0.0;
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
	std::string s(buf);
	if (s.find('.') != std::string::npos) {
		while (!s.empty() && s.back() == '0') s.pop_back();
		if (!s.empty() && s.back() == '.') s.pop_back();
	}
	if (s == "-0") s = "0";
	return s;
}

AssTransformParams ExtractLineTransform(AssDialogue const& line, AssStyle const* style, int res_x, int res_y) {
	AssTransformParams p{};
	p.align = style ? style->alignment : 2;
	p.fscx = style ? style->scalex : 100.0;
	p.fscy = style ? style->scaley : 100.0;
	p.frz = style ? style->angle : 0.0;

	int const ml = line.Margin[0] ? line.Margin[0] : (style ? style->Margin[0] : 10);
	int const mr = line.Margin[1] ? line.Margin[1] : (style ? style->Margin[1] : 10);
	int const mv = line.Margin[2] ? line.Margin[2] : (style ? style->Margin[2] : 10);

	bool has_pos = false;
	auto blocks = const_cast<AssDialogue &>(line).ParseTags();
	for (auto const& blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto const* ovr = static_cast<AssDialogueBlockOverride const*>(blk.get());
		for (auto const& tag : ovr->Tags) {
			if (tag.Name == "\\pos" && tag.Params.size() >= 2) {
				p.pos = {tag.Params[0].Get<double>(0.0), tag.Params[1].Get<double>(0.0)};
				has_pos = true;
			} else if (tag.Name == "\\org" && tag.Params.size() >= 2) {
				p.org = {tag.Params[0].Get<double>(0.0), tag.Params[1].Get<double>(0.0)};
				p.has_org = true;
			} else if (tag.Name == "\\an" && !tag.Params.empty()) {
				p.align = std::clamp(tag.Params[0].Get<int>(p.align), 1, 9);
			} else if (tag.Name == "\\fscx" && !tag.Params.empty()) {
				p.fscx = tag.Params[0].Get<double>(p.fscx);
			} else if (tag.Name == "\\fscy" && !tag.Params.empty()) {
				p.fscy = tag.Params[0].Get<double>(p.fscy);
			} else if ((tag.Name == "\\frz" || tag.Name == "\\fr") && !tag.Params.empty()) {
				p.frz = tag.Params[0].Get<double>(p.frz);
			} else if (tag.Name == "\\frx" && !tag.Params.empty()) {
				p.frx = tag.Params[0].Get<double>(p.frx);
			} else if (tag.Name == "\\fry" && !tag.Params.empty()) {
				p.fry = tag.Params[0].Get<double>(p.fry);
			} else if (tag.Name == "\\fax" && !tag.Params.empty()) {
				p.fax = tag.Params[0].Get<double>(p.fax);
			} else if (tag.Name == "\\fay" && !tag.Params.empty()) {
				p.fay = tag.Params[0].Get<double>(p.fay);
			}
		}
	}

	if (!has_pos) {
		double const x = (p.align % 3 == 1) ? ml : ((p.align % 3 == 0) ? (res_x - mr) : (ml + res_x - mr) * 0.5);
		double const y = (p.align <= 3) ? (res_y - mv) : ((p.align <= 6) ? (res_y * 0.5) : mv);
		p.pos = {x, y};
	}
	if (!p.has_org) p.org = p.pos;
	return p;
}

void WriteSolvedParamsToLine(AssDialogue &line, AssStyle const* style, AssTransformParams const& p, bool has_corner_pin) {
	auto blocks = line.ParseTags();
	AssDialogueBlockOverride *first_ovr = nullptr;
	for (auto &blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto *ovr = static_cast<AssDialogueBlockOverride *>(blk.get());
		if (!first_ovr) first_ovr = ovr;
		auto &tags = ovr->Tags;
		tags.erase(
			std::remove_if(tags.begin(), tags.end(), [&](AssOverrideTag const& t) {
				for (auto const* k : {"\\pos", "\\move", "\\org", "\\fscx", "\\fscy", "\\fr", "\\frz", "\\frx", "\\fry", "\\fax", "\\fay"}) {
					if (t.Name == k) return true;
				}
				return false;
			}),
			tags.end());
	}

	std::vector<std::string> new_tags;
	new_tags.push_back("\\pos(" + FmtNum(p.pos.x, 2) + "," + FmtNum(p.pos.y, 2) + ")");
	if (p.has_org || has_corner_pin) {
		new_tags.push_back("\\org(" + FmtNum(p.org.x, 2) + "," + FmtNum(p.org.y, 2) + ")");
	}
	double const def_sx = style ? style->scalex : 100.0;
	double const def_sy = style ? style->scaley : 100.0;
	double const def_rz = style ? style->angle : 0.0;
	if (std::fabs(p.fscx - def_sx) > 0.01) new_tags.push_back("\\fscx" + FmtNum(p.fscx, 2));
	if (std::fabs(p.fscy - def_sy) > 0.01) new_tags.push_back("\\fscy" + FmtNum(p.fscy, 2));
	if (std::fabs(p.frz - def_rz) > 0.005) new_tags.push_back("\\frz" + FmtNum(p.frz, 3));
	if (std::fabs(p.frx) > 0.005) new_tags.push_back("\\frx" + FmtNum(p.frx, 3));
	if (std::fabs(p.fry) > 0.005) new_tags.push_back("\\fry" + FmtNum(p.fry, 3));
	if (std::fabs(p.fax) > 1e-5) new_tags.push_back("\\fax" + FmtNum(p.fax, 5));

	if (!first_ovr) {
		auto blk = std::make_unique<AssDialogueBlockOverride>("");
		first_ovr = blk.get();
		blocks.insert(blocks.begin(), std::move(blk));
	}
	for (auto const& t : new_tags) {
		first_ovr->AddTag(t);
	}
	line.UpdateText(blocks);
}

std::string SafeGetOptStr(char const* key) {
	auto const* opt = OPT_GET(key);
	return opt ? opt->GetString() : std::string{};
}

std::string PathToUtf8(std::filesystem::path const& p) {
	auto u8 = p.u8string();
	return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

std::string SanitizeFolderToken(std::string_view raw) {
	std::string out;
	for (char ch : raw) {
		unsigned char const u = static_cast<unsigned char>(ch);
		if (std::isalnum(u) || ch == '_' || ch == '-') out.push_back(ch);
		else if (ch == ' ' || ch == '.') out.push_back('_');
	}
	if (out.empty()) out = "vsmod_fx";
	return out;
}

std::string ResolveBridgeProjectDir(agi::Context *c, std::string raw_dir) {
	auto trim = [](std::string s) {
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
		return s;
	};
	raw_dir = trim(std::move(raw_dir));
	if (raw_dir.empty()) return {};

	auto get_script_dir = [&]() -> std::filesystem::path {
		if (c && c->subsController) {
			auto const p = c->subsController->Filename();
			if (!p.empty() && p.has_parent_path()) return p.parent_path();
		}
		return {};
	};
	auto get_video_dir = [&]() -> std::filesystem::path {
		if (c && c->project) {
			auto const p = c->project->VideoName();
			std::string const s = p.string();
			if (!s.empty() && s[0] != '?' && p.has_parent_path()) return p.parent_path();
		}
		return {};
	};

	auto expand_token = [&](std::string_view token, std::filesystem::path const& primary, std::filesystem::path const& fallback) -> std::optional<std::string> {
		if (raw_dir.size() < token.size()) return std::nullopt;
		std::string prefix = raw_dir.substr(0, token.size());
		for (char &ch : prefix) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		if (prefix != token) return std::nullopt;
		if (raw_dir.size() > token.size() && raw_dir[token.size()] != '/' && raw_dir[token.size()] != '\\')
			return std::nullopt;

		std::filesystem::path base = !primary.empty() ? primary : fallback;
		if (base.empty()) return std::string{};
		std::string tail = raw_dir.substr(token.size());
		while (!tail.empty() && (tail.front() == '/' || tail.front() == '\\')) tail.erase(tail.begin());
		return PathToUtf8(tail.empty() ? base : (base / std::filesystem::u8path(tail)));
	};

	if (auto p = expand_token("?script", get_script_dir(), get_video_dir())) return *p;
	if (auto p = expand_token("?video", get_video_dir(), get_script_dir())) return *p;
	return raw_dir;
}

} // namespace

// ---------------------------------------------------------------------------
// Unified Multi-Line + Synchronized/Clip-Only Tracking Application Engine
// ---------------------------------------------------------------------------

bool ApplyMochaTrackToLines(
	agi::Context *c,
	std::vector<AssDialogue*> const& targets,
	MochaTrackData const& track,
	MochaApplyOptions const& base_opts,
	int &out_created_lines,
	std::string &out_error,
	std::string const& commit_desc)
{
	out_created_lines = 0;
	if (!c || !c->ass || targets.empty()) {
		out_error = "No target subtitle lines selected.";
		return false;
	}

	int res_x = 1920, res_y = 1080;
	c->ass->GetResolution(res_x, res_y);

	MochaApplyOptions opts = base_opts;
	opts.script_res_x = res_x;
	opts.script_res_y = res_y;
	if (c->hibiki && c->project && c->project->VideoProvider()) {
		auto const* vp = c->project->VideoProvider();
		opts.canvas_metrics = ComputeLogicalCanvas(
			SourceGeometry{vp->GetSourceWidth(), vp->GetSourceHeight()},
			c->hibiki->PaddingSpec());
	}

	auto const& tc = c->project->Timecodes();
	Selection new_sel;
	AssDialogue *first_new = nullptr;

	for (auto *target : targets) {
		if (!target) continue;
		auto const* style = c->ass->GetStyle(target->Style);
		AssTransformParams const base_params = ExtractLineTransform(*target, style, res_x, res_y);
		double const font_sz = style ? style->fontsize : 48.0;
		LocalBounds local_bounds = MakeLocalBoundsForAlignment(font_sz * 4.0, font_sz * 1.2, base_params.align);

		auto const draw_span = FindAssDrawingSpan(target->Text.get());
		AssDrawingPath orig_drawing;
		if (draw_span) {
			orig_drawing = ParseAssDrawing(std::string_view(target->Text.get()).substr(draw_span->payload_start, draw_span->payload_len));
			if (auto b = orig_drawing.ComputeBounds()) local_bounds = *b;
		}

		auto solved = SolveMochaTrackForAss(track, base_params, local_bounds, opts);
		if (solved.empty()) continue;

		auto insert_it = c->ass->Events.iterator_to(*target);
		target->Comment = true;
		++insert_it;

		bool const do_text = (opts.target_mode != TrackTargetMode::ClipOnly);
		bool const do_clip = (opts.target_mode != TrackTargetMode::TextOnly);
		bool const do_bake = do_text && opts.bake_drawing_vertices && draw_span.has_value() && !orig_drawing.Empty();

		for (auto const& sf : solved) {
			auto *nl = new AssDialogue(*target);
			nl->Comment = false;
			if (tc.IsLoaded()) {
				nl->Start = tc.TimeAtFrame(sf.video_frame, agi::vfr::START);
				nl->End = tc.TimeAtFrame(sf.video_frame, agi::vfr::END);
			} else {
				double const frame_ms = 1000.0 / std::max(1.0, track.fps);
				nl->Start = static_cast<int>(std::llround(sf.video_frame * frame_ms));
				nl->End = static_cast<int>(std::llround((sf.video_frame + 1) * frame_ms));
			}

			if (do_text) {
				if (do_bake && sf.homography) {
					double const scale_div = static_cast<double>(1 << std::max(0, draw_span->p_scale - 1));
					AssDrawingPath tr = orig_drawing;
					for (auto &cmd : tr.commands) {
						for (auto &pt : cmd.points) {
							Vec2d const script_pt{base_params.pos.x + pt.x / scale_div, base_params.pos.y + pt.y / scale_div};
							bool ok = false;
							Vec2d const mapped = sf.homography->Apply(script_pt, &ok);
							if (ok && std::isfinite(mapped.x) && std::isfinite(mapped.y)) {
								pt = {(mapped.x - base_params.pos.x) * scale_div, (mapped.y - base_params.pos.y) * scale_div};
							}
						}
					}
					std::string txt = nl->Text.get();
					if (auto sp = FindAssDrawingSpan(txt)) {
						txt.replace(sp->payload_start, sp->payload_len, tr.Serialize(2));
						nl->Text = txt;
					}
				} else {
					WriteSolvedParamsToLine(*nl, style, sf.params, sf.quad.has_value());
				}
			}

			if (do_clip && sf.homography) {
				Matrix3x3 const H = *sf.homography;
				PointMapFn clip_map = [H](Vec2d pt) -> Vec2d {
					bool ok = false;
					Vec2d const r = H.Apply(pt, &ok);
					return (ok && std::isfinite(r.x) && std::isfinite(r.y)) ? r : pt;
				};
				std::string const cur_txt = nl->Text.get();
				if (cur_txt.find("\\clip(") != std::string::npos || cur_txt.find("\\iclip(") != std::string::npos) {
					nl->Text = TransformClipsInAssText(cur_txt, clip_map, sf.quad.has_value(), 8.0);
				}
			}

			c->ass->Events.insert(insert_it, *nl);
			new_sel.insert(nl);
			if (!first_new) first_new = nl;
			++out_created_lines;
		}
	}

	if (out_created_lines == 0) {
		out_error = "Tracking solver produced zero frames.";
		return false;
	}

	if (first_new && c->selectionController) {
		c->selectionController->SetSelectionAndActive(std::move(new_sel), first_new);
	}
	c->ass->Commit(
		commit_desc.empty() ? _("apply Mocha/AE tracking data") : to_wx(commit_desc),
		AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
	return true;
}

std::optional<int> TryParseStartFrameFromToken(std::string const& token) {
	static std::regex const re_f(R"((?:^|[^A-Za-z0-9])f(\d+)(?:[_-]\d+)?(?:[^A-Za-z0-9]|$))", std::regex::icase);
	std::smatch m;
	if (std::regex_search(token, m, re_f) && m.size() >= 2) {
		try { return std::stoi(m[1].str()); } catch (...) {}
	}
	return std::nullopt;
}

std::optional<int> TryExtractTrailingFrameNumber(std::string const& stem) {
	size_t end = stem.size();
	while (end > 0 && !std::isdigit(static_cast<unsigned char>(stem[end - 1]))) --end;
	if (end == 0) return std::nullopt;
	size_t start = end;
	while (start > 0 && std::isdigit(static_cast<unsigned char>(stem[start - 1]))) --start;
	if (end - start > 8) return std::nullopt;
	try { return std::stoi(stem.substr(start, end - start)); } catch (...) { return std::nullopt; }
}

/// Infer start video frame from PNG folder name (e.g. `Hibiki_f2612_2738`) or
/// absolute frame numbers inside the PNG filenames (e.g. `frame_2612.png`, `2612.png`).
std::optional<int> InferStartFrameFromPngDir(std::string const& dir_utf8) {
	std::error_code ec;
	std::filesystem::path const dir_p = std::filesystem::u8path(dir_utf8);
	// 1. Folder name (e.g. Hibiki_f2612_2738_f2612, comp_f2612-2738)
	if (auto f = TryParseStartFrameFromToken(PathToUtf8(dir_p.filename()))) {
		return f;
	}
	// 2. Parent folder name if folder is a generic subfolder like `frames`
	std::string const leaf = PathToUtf8(dir_p.filename());
	if ((leaf == "frames" || leaf == "png" || leaf == "out" || leaf == "vsmod_crop") && dir_p.has_parent_path()) {
		if (auto f = TryParseStartFrameFromToken(PathToUtf8(dir_p.parent_path().filename()))) {
			return f;
		}
	}

	// 3. Inspect PNG filenames inside the folder
	std::vector<std::string> stems;
	for (auto const& entry : std::filesystem::directory_iterator(dir_p, ec)) {
		if (!entry.is_regular_file(ec)) continue;
		std::string ext = PathToUtf8(entry.path().extension());
		std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
		if (ext == ".png") {
			stems.push_back(PathToUtf8(entry.path().stem()));
		}
	}
	if (stems.empty()) return std::nullopt;

	// Natural sort by trailing frame number or lexicographical
	std::sort(stems.begin(), stems.end(), [](std::string const& a, std::string const& b) {
		auto na = TryExtractTrailingFrameNumber(a);
		auto nb = TryExtractTrailingFrameNumber(b);
		if (na && nb && *na != *nb) return *na < *nb;
		return a < b;
	});

	if (auto f = TryParseStartFrameFromToken(stems.front())) {
		return f;
	}
	// If filenames use absolute frame numbers (first >= 2 and consecutive sequence n, n+1...), adopt first frame number
	auto n0 = TryExtractTrailingFrameNumber(stems.front());
	if (n0 && *n0 >= 2) {
		if (stems.size() == 1) return n0;
		auto n1 = TryExtractTrailingFrameNumber(stems[1]);
		if (n1 && *n1 == *n0 + 1) return n0;
	}
	return std::nullopt;
}

bool LineMatchesTimeRange(AssDialogue const& d, int start_ms, int end_ms) noexcept {
	int const ds = static_cast<int>(d.Start);
	int const de = static_cast<int>(d.End);
	if (de <= ds) return false;
	if (std::abs(ds - start_ms) <= 180 && std::abs(de - end_ms) <= 250) return true;
	int const ov_s = std::max(ds, start_ms);
	int const ov_e = std::min(de, end_ms);
	if (ov_e <= ov_s) return false;
	double const ov = static_cast<double>(ov_e - ov_s);
	double const dur = static_cast<double>(std::max(1, std::min(de - ds, end_ms - start_ms)));
	return (ov / dur) >= 0.65 && std::abs(ds - start_ms) <= 600;
}

AssDialogue *FindBestAnchorLineByTime(AssFile &ass, int start_ms, int end_ms) {
	AssDialogue *best = nullptr;
	int best_score = std::numeric_limits<int>::max();
	for (auto &ev : ass.Events) {
		// Skip already-generated \1img lines and section header comments (0:00:00 -> 0:00:00)
		if (static_cast<int>(ev.End) <= static_cast<int>(ev.Start)) continue;
		if (ev.Text.get().find("\\1img(") != std::string::npos) continue;
		if (!LineMatchesTimeRange(ev, start_ms, end_ms)) continue;
		int const score = std::abs(static_cast<int>(ev.Start) - start_ms) + std::abs(static_cast<int>(ev.End) - end_ms);
		// Prefer non-folded original lines slightly over already-folded ones when scores tie
		int const penalty = ev.Fold.hasFold() ? 20 : 0;
		if (score + penalty < best_score) {
			best_score = score + penalty;
			best = &ev;
		}
	}
	return best;
}

// ---------------------------------------------------------------------------
// VSFilterMod (\1img) PNG Sequence Folded Group Inserter
// ---------------------------------------------------------------------------

bool InsertVsModPngLinesFolded(
	agi::Context *c,
	VsModPngImportResult const& import_res,
	std::string const& group_label,
	double fallback_fps,
	std::string &out_error)
{
	if (!c || !c->ass) {
		out_error = "No subtitle document open.";
		return false;
	}
	if (!import_res.ok || import_res.lines.empty()) {
		out_error = import_res.error.empty() ? "No PNG lines to insert." : import_res.error;
		return false;
	}

	auto const& tc = c->project ? c->project->Timecodes() : agi::vfr::Framerate{};
	double const fms = 1000.0 / std::max(1.0, fallback_fps);
	auto frame_start_ms = [&](int f) -> int {
		return tc.IsLoaded() ? tc.TimeAtFrame(f, agi::vfr::START) : static_cast<int>(std::llround(f * fms));
	};
	auto frame_end_ms = [&](int f) -> int {
		return tc.IsLoaded() ? tc.TimeAtFrame(f, agi::vfr::END) : static_cast<int>(std::llround((f + 1) * fms));
	};

	int const group_start_ms = frame_start_ms(import_res.lines.front().start_video_frame);
	int const group_end_ms = frame_end_ms(import_res.lines.back().end_video_frame);

	// Determine fold anchor line:
	// 1) If the currently active line matches the imported frame range, attach directly to it.
	// 2) Otherwise (e.g. cursor is on VFX #2 while importing VFX #1 via frame number), auto-locate
	//    the original line matching [group_start_ms, group_end_ms] so we never clobber the wrong line!
	AssDialogue *active = c->selectionController ? c->selectionController->GetActiveLine() : nullptr;
	AssDialogue *anchor = nullptr;
	if (active && LineMatchesTimeRange(*active, group_start_ms, group_end_ms) &&
	    active->Text.get().find("\\1img(") == std::string::npos) {
		anchor = active;
	} else {
		anchor = FindBestAnchorLineByTime(*c->ass, group_start_ms, group_end_ms);
		if (!anchor && active && active->Text.get().find("\\1img(") == std::string::npos &&
		    static_cast<int>(active->End) > static_cast<int>(active->Start)) {
			// Only fall back to active line if nothing in the script matches the frame timestamp at all
			anchor = active;
		}
	}

	AssDialogue *header_line = nullptr;
	auto insert_it = c->ass->Events.end();
	std::string base_style = "Default";

	if (anchor) {
		base_style = anchor->Style.get();
		if (!anchor->Fold.hasFold()) {
			// Turn the matched original line directly into the fold-group header comment
			anchor->Comment = true;
			header_line = anchor;
			insert_it = std::next(c->ass->Events.iterator_to(*anchor));
		} else {
			// Anchor line already belongs to a fold group; clone a clean comment header right after it
			auto *hdr = new AssDialogue(*anchor);
			hdr->Comment = true;
			hdr->Actor = "";
			hdr->Effect = "";
			hdr->ExtradataIds = std::vector<uint32_t>{};
			insert_it = std::next(c->ass->Events.iterator_to(*anchor));
			c->ass->Events.insert(insert_it, *hdr);
			header_line = hdr;
		}
	} else {
		auto *hdr = new AssDialogue;
		hdr->Comment = true;
		hdr->Layer = 0;
		hdr->Start = group_start_ms;
		hdr->End = group_end_ms;
		hdr->Actor = "";
		hdr->Effect = "";
		std::string label = group_label.empty() ? "PNG" : group_label;
		hdr->Text = label;
		// Insert chronologically when no matching anchor line exists
		for (auto it = c->ass->Events.begin(); it != c->ass->Events.end(); ++it) {
			if (static_cast<int>(it->End) > static_cast<int>(it->Start) &&
			    static_cast<int>(it->Start) > group_start_ms) {
				insert_it = it;
				break;
			}
		}
		c->ass->Events.insert(insert_it, *hdr);
		header_line = hdr;
	}

	AssDialogue *last_png_line = nullptr;
	for (auto const& src : import_res.lines) {
		auto *nl = new AssDialogue;
		nl->Comment = false;
		nl->Layer = src.layer;
		nl->Style = base_style;
		nl->Actor = src.actor;
		nl->Effect = src.effect;
		nl->Start = frame_start_ms(src.start_video_frame);
		nl->End = frame_end_ms(src.end_video_frame);
		nl->Text = src.text;
		c->ass->Events.insert(insert_it, *nl);
		last_png_line = nl;
	}

	if (header_line && c->selectionController) {
		Selection sel;
		sel.insert(header_line);
		c->selectionController->SetSelectionAndActive(std::move(sel), header_line);
	}

	// Commit line insertions first so AssDialogue::Row and FoldController state are synchronized
	c->ass->Commit(_("Import VSMod PNG Sequence"), AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);

	// Default-collapse [header_line .. last_png_line] into a single fold group
	if (c->foldController && header_line && last_png_line && header_line != last_png_line) {
		c->foldController->AddFold(*header_line, *last_png_line, true);
	}
	return true;
}

// ---------------------------------------------------------------------------
// Modeless Floating Native External VFX Bridge Workbench (like Ctrl+F dialog)
// ---------------------------------------------------------------------------

BridgeWorkbenchPanel::BridgeWorkbenchPanel(wxWindow *parent, agi::Context *context)
: wxDialog(parent, wxID_ANY, _("VFX Bridge Workbench"), wxDefaultPosition, wxDefaultSize,
	wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
, c(context)
{
	auto *root = new wxBoxSizer(wxVERTICAL);

	// --- Section 1 (Shared): Trim & Send to Host ---
	auto *box_send = new wxStaticBoxSizer(wxVERTICAL, this, _("1. Trim && Send to Host"));
	auto *sb1 = box_send->GetStaticBox();

	auto *host_row = new wxBoxSizer(wxHORIZONTAL);
	wxArrayString host_names;
	host_names.Add("Mocha Pro");
	host_names.Add("Blender");
	host_names.Add("After Effects");
	host_names.Add("BAE (BetterAfterEffects)");
	ch_host = new wxChoice(sb1, wxID_ANY, wxDefaultPosition, wxDefaultSize, host_names);
	ch_host->SetSelection(0);
	ch_host->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { RefreshHostControls(); });

	lbl_host_status = new wxStaticText(sb1, wxID_ANY, "");
	host_row->Add(ch_host, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
	host_row->Add(lbl_host_status, 0, wxALIGN_CENTER_VERTICAL);
	box_send->Add(host_row, 0, wxEXPAND | wxALL, 5);

	auto *trim_row = new wxBoxSizer(wxHORIZONTAL);
	trim_row->Add(new wxStaticText(sb1, wxID_ANY, _("Pad:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
	int const init_buf = std::clamp<int>(static_cast<int>(OPT_GET("Hibiki/Bridge/Trim Buffer Frames")->GetInt()), 0, 60);
	sp_buffer = new wxSpinCtrl(sb1, wxID_ANY, wxEmptyString, wxDefaultPosition, dpi::FromDIP(this, wxSize(58, -1)), wxSP_ARROW_KEYS, 0, 60, init_buf);
	sp_buffer->SetToolTip(_("Extra buffer frames before/after selected subtitle lines"));
	sp_buffer->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent &) {
		OPT_SET("Hibiki/Bridge/Trim Buffer Frames")->SetInt(sp_buffer->GetValue());
	});
	btn_trim_launch = new wxButton(sb1, wxID_ANY, _("Trim && Launch"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_trim_launch->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { StartTrim(true); });
	btn_trim_only = new wxButton(sb1, wxID_ANY, _("Trim"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_trim_only->SetToolTip(_("Export all-intra tracking clip only"));
	btn_trim_only->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { StartTrim(false); });

	trim_row->Add(sp_buffer, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
	trim_row->Add(btn_trim_launch, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
	trim_row->Add(btn_trim_only, 0, wxALIGN_CENTER_VERTICAL);
	box_send->Add(trim_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 5);

	auto *setup_row = new wxBoxSizer(wxHORIZONTAL);
	btn_install_plugin = new wxButton(sb1, wxID_ANY, _("Install Plugin"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_install_plugin->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { OnInstallPlugin(); });
	btn_paths = new wxButton(sb1, wxID_ANY, _("Paths..."), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_paths->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { OnConfigurePaths(); });
	cb_bridge_on = new wxCheckBox(sb1, wxID_ANY, "Bridge");
	cb_bridge_on->SetToolTip(_("Enable local Bridge v1 gateway for Blender / AE / BAE live push"));
	cb_bridge_on->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &e) { OnToggleBridge(e.IsChecked()); });
	lbl_bridge_port = new wxStaticText(sb1, wxID_ANY, "");

	setup_row->Add(btn_install_plugin, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
	setup_row->Add(btn_paths, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
	setup_row->Add(cb_bridge_on, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 3);
	setup_row->Add(lbl_bridge_port, 1, wxALIGN_CENTER_VERTICAL);
	box_send->Add(setup_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 5);

	root->Add(box_send, 0, wxEXPAND | wxALL, 8);

	// --- Section 2: PNG Sequence Return (VSFilterMod \1img) ---
	auto *box_png = new wxStaticBoxSizer(wxVERTICAL, this, _("2. PNG Overlay (VSMod)"));
	auto *sb2 = box_png->GetStaticBox();

	auto *png_src_row = new wxBoxSizer(wxHORIZONTAL);
	btn_bae_render_png = new wxButton(sb2, wxID_ANY, _("Render from BAE"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_bae_render_png->SetToolTip(_("Snapshot open BAE comp without modifying it, hide footage, GPU-render transparent PNGs and import as folded VSFilterMod \\1img group"));
	btn_bae_render_png->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { OnBaeRenderAndImportPng(); });

	btn_import_png_dir = new wxButton(sb2, wxID_ANY, _("Import Folder..."), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_import_png_dir->SetToolTip(_("Import any AE / BAE / Blender transparent PNG sequence folder as folded VSFilterMod \\1img group"));
	btn_import_png_dir->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { OnImportPngFolder(); });

	png_src_row->Add(btn_bae_render_png, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
	png_src_row->Add(btn_import_png_dir, 1, wxALIGN_CENTER_VERTICAL);
	box_png->Add(png_src_row, 0, wxEXPAND | wxALL, 5);

	auto *png_sf_row = new wxBoxSizer(wxHORIZONTAL);
	png_sf_row->Add(new wxStaticText(sb2, wxID_ANY, _("Start Frame:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
	sp_png_start_frame = new wxSpinCtrl(sb2, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 10000000, 0);
	btn_png_start_cur = new wxButton(sb2, wxID_ANY, _("Cur"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_png_start_cur->SetToolTip(_("Set PNG sequence start frame to current video frame"));
	btn_png_start_cur->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (c && c->videoController) SyncStartFrameSpinners(c->videoController->GetFrameN());
	});
	png_sf_row->Add(sp_png_start_frame, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
	png_sf_row->Add(btn_png_start_cur, 0, wxALIGN_CENTER_VERTICAL);
	box_png->Add(png_sf_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 5);

	auto *png_opt_grid = new wxFlexGridSizer(2, 5, 10);
	cb_png_autocrop = new wxCheckBox(sb2, wxID_ANY, _("Auto-Crop Alpha"));
	cb_png_autocrop->SetValue(true);
	cb_png_autocrop->SetToolTip(_("Trim transparent borders per frame to dramatically reduce disk & VSFilterMod render overhead"));
	cb_png_merge_dup = new wxCheckBox(sb2, wxID_ANY, _("Merge Static"));
	cb_png_merge_dup->SetValue(true);
	cb_png_merge_dup->SetToolTip(_("Merge consecutive identical frames into a single ASS line"));
	cb_png_rel_path = new wxCheckBox(sb2, wxID_ANY, _("Relative Path"));
	cb_png_rel_path->SetValue(true);
	cb_png_rel_path->SetToolTip(_("Emit \\1img path relative to saved .ass folder (falls back to absolute path if unsaved)"));
	btn_open_png_dir = new wxButton(sb2, wxID_ANY, _("Open Folder"), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_open_png_dir->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { OnOpenPngDir(); });

	png_opt_grid->Add(cb_png_autocrop, 0, wxALIGN_CENTER_VERTICAL);
	png_opt_grid->Add(cb_png_merge_dup, 0, wxALIGN_CENTER_VERTICAL);
	png_opt_grid->Add(cb_png_rel_path, 0, wxALIGN_CENTER_VERTICAL);
	png_opt_grid->Add(btn_open_png_dir, 0, wxALIGN_CENTER_VERTICAL);
	box_png->Add(png_opt_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 5);

	root->Add(box_png, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

	// Single-line compact feedback status pinned to bottom
	root->Add(new wxStaticLine(this), 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
	lbl_status = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
	lbl_status->SetForegroundColour(wxColour(90, 98, 112));
	root->Add(lbl_status, 0, wxEXPAND | wxALL, 8);

	SetSizerAndFit(root);
	wxSize const min_sz = GetSize();
	wxSize const pref_sz(std::max(min_sz.x, dpi::FromDIP(this, 360)), min_sz.y);
	SetMinSize(pref_sz);
	SetSize(pref_sz);
	CentreOnParent();

	// Closing or pressing Esc hides the floating dialog instead of destroying state (just like Ctrl+F)
	Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &e) {
		if (e.CanVeto()) {
			e.Veto();
			Hide();
		} else {
			Destroy();
		}
	});
	Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &e) {
		if (e.GetKeyCode() == WXK_ESCAPE) {
			Hide();
			return;
		}
		e.Skip();
	});

	if (c && c->selectionController) {
		connections.push_back(c->selectionController->AddSelectionListener(&BridgeWorkbenchPanel::RefreshSelectionSummary, this));
		connections.push_back(c->selectionController->AddActiveLineListener([this](AssDialogue *) { RefreshSelectionSummary(); }));
	}

	RefreshAll();
}

BridgeWorkbenchPanel::~BridgeWorkbenchPanel() = default;

HostKind BridgeWorkbenchPanel::SelectedHostKind() const noexcept {
	int const sel = ch_host ? ch_host->GetSelection() : 0;
	switch (sel) {
		case 1:  return HostKind::Blender;
		case 2:  return HostKind::AfterEffects;
		case 3:  return HostKind::BetterAfterEffects;
		default: return HostKind::MochaPro;
	}
}

HostInfo const* BridgeWorkbenchPanel::SelectedHostInfo() const noexcept {
	HostKind const k = SelectedHostKind();
	for (auto const& h : hosts) {
		if (h.kind == k) return &h;
	}
	return nullptr;
}

std::string BridgeWorkbenchPanel::FindBaeExecutablePath() const {
	for (auto const& h : hosts) {
		if (h.kind == HostKind::BetterAfterEffects && !h.executable_path.empty()) {
			return h.executable_path;
		}
	}
	return DetectHost(HostKind::BetterAfterEffects, SafeGetOptStr("Hibiki/Bridge/Host Path/BAE")).executable_path;
}

void BridgeWorkbenchPanel::RefreshHostDetection() {
	hosts = DetectAllHosts(
		SafeGetOptStr("Hibiki/Bridge/Host Path/Mocha"),
		SafeGetOptStr("Hibiki/Bridge/Host Path/Blender"),
		SafeGetOptStr("Hibiki/Bridge/Host Path/AE"),
		SafeGetOptStr("Hibiki/Bridge/Host Path/BAE"));
	RefreshHostControls();
}

void BridgeWorkbenchPanel::RefreshHostControls() {
	auto const* hi = SelectedHostInfo();
	if (!hi) return;
	bool const found = !hi->executable_path.empty();
	if (lbl_host_status) {
		lbl_host_status->SetLabel(found ? _("Ready") : _("Not set"));
		lbl_host_status->SetForegroundColour(found ? wxColour(34, 134, 68) : wxColour(190, 96, 24));
		lbl_host_status->SetToolTip(found ? to_wx(hi->executable_path) : _("Click Paths... to configure executable"));
	}
	if (btn_install_plugin) {
		if (!hi->plugin_required) {
			btn_install_plugin->SetLabel(_("No Plugin"));
			btn_install_plugin->Enable(false);
		} else {
			btn_install_plugin->SetLabel(hi->plugin_installed ? _("Update Plugin") : _("Install Plugin"));
			btn_install_plugin->Enable(true);
		}
	}
	if (btn_trim_launch) btn_trim_launch->Enable(!trimming_busy && found);
	if (btn_trim_only) btn_trim_only->Enable(!trimming_busy);
	RefreshPngControls();
	Layout();
}

void BridgeWorkbenchPanel::RefreshPngControls() {
	bool const has_bae = !FindBaeExecutablePath().empty();
	if (btn_bae_render_png) btn_bae_render_png->Enable(!png_import_busy && has_bae);
	if (btn_import_png_dir) btn_import_png_dir->Enable(!png_import_busy);
	if (btn_open_png_dir) btn_open_png_dir->Enable(!last_png_output_dir.empty());
}

void BridgeWorkbenchPanel::SyncStartFrameSpinners(int frame) {
	int const f = std::max(0, frame);
	if (sp_png_start_frame) sp_png_start_frame->SetValue(f);
}

void BridgeWorkbenchPanel::RefreshBridgeStatus() {
	uint16_t const port = GetActiveServicePort();
	bool const bridge_cfg = OPT_GET("Hibiki/Bridge/Enabled")->GetBool();
	if (cb_bridge_on) cb_bridge_on->SetValue(bridge_cfg);
	if (lbl_bridge_port) {
		if (port > 0 && bridge_cfg) {
			lbl_bridge_port->SetLabel(wxString::Format(":%u", port));
			lbl_bridge_port->SetForegroundColour(wxColour(34, 134, 68));
		} else {
			lbl_bridge_port->SetLabel("");
		}
	}
}

void BridgeWorkbenchPanel::RefreshSelectionSummary() {
	if (!c || !c->selectionController) return;
	auto const sel = c->selectionController->GetSortedSelection();

	if (!sel.empty() && c->project && c->project->Timecodes().IsLoaded()) {
		int min_ms = std::numeric_limits<int>::max();
		for (auto *line : sel) min_ms = std::min(min_ms, static_cast<int>(line->Start));
		if (min_ms < std::numeric_limits<int>::max()) {
			int const sf = c->project->Timecodes().FrameAtTime(min_ms, agi::vfr::START);
			if (last_trim_start_frame >= 0 && last_trim_end_frame >= last_trim_start_frame &&
			    sf >= last_trim_start_frame && sf <= last_trim_end_frame) {
				SyncStartFrameSpinners(last_trim_start_frame);
			} else {
				SyncStartFrameSpinners(sf);
			}
		}
	}
}

void BridgeWorkbenchPanel::SetStatusLine(wxString const& msg, bool is_error) {
	if (!lbl_status) return;
	lbl_status->SetLabel(msg);
	lbl_status->SetToolTip(msg);
	lbl_status->SetForegroundColour(is_error ? wxColour(185, 42, 46) : wxColour(64, 78, 96));
}

void BridgeWorkbenchPanel::RefreshAll() {
	RefreshHostDetection();
	RefreshBridgeStatus();
	RefreshSelectionSummary();
}

void BridgeWorkbenchPanel::TogglePanelVisible() {
	if (IsShown()) {
		Hide();
	} else {
		RefreshAll();
		Show();
		Raise();
	}
}

void BridgeWorkbenchPanel::StartTrim(bool launch_after) {
	if (trimming_busy) return;
	if (!c || !c->project || !c->project->VideoProvider()) {
		SetStatusLine(_("Please open a video file first."), true);
		return;
	}
	auto const sel = c->selectionController ? c->selectionController->GetSortedSelection() : std::vector<AssDialogue*>{};
	if (sel.empty()) {
		SetStatusLine(_("Please select at least one subtitle line."), true);
		return;
	}

	std::string const vid_path = c->project->VideoName().string();
	if (vid_path.empty() || vid_path[0] == '?') {
		SetStatusLine(_("Dummy video cannot be trimmed — open a real video file."), true);
		return;
	}

	auto const* hi = SelectedHostInfo();
	HostInfo host_copy = hi ? *hi : HostInfo{};
	if (launch_after && host_copy.executable_path.empty()) {
		SetStatusLine(_("Host executable not set — click Paths... first."), true);
		return;
	}

	if (launch_after && host_copy.kind != HostKind::MochaPro && !OPT_GET("Hibiki/Bridge/Enabled")->GetBool()) {
		OnToggleBridge(true);
	}

	auto const& tc = c->project->Timecodes();
	int const total_frames = c->project->VideoProvider()->GetFrameCount();
	int min_ms = std::numeric_limits<int>::max();
	int max_ms = 0;
	for (auto *line : sel) {
		min_ms = std::min(min_ms, static_cast<int>(line->Start));
		max_ms = std::max(max_ms, static_cast<int>(line->End));
	}

	int const buf_f = sp_buffer ? sp_buffer->GetValue() : 0;
	int sf = tc.IsLoaded() ? tc.FrameAtTime(min_ms, agi::vfr::START) : 0;
	int ef = tc.IsLoaded() ? tc.FrameAtTime(max_ms, agi::vfr::END) : std::max(0, total_frames - 1);
	sf = std::clamp(sf - buf_f, 0, std::max(0, total_frames - 1));
	ef = std::clamp(ef + buf_f, sf, std::max(0, total_frames - 1));

	TrimClipRequest req{};
	req.source_video_path = vid_path;
	req.start_frame = sf;
	req.end_frame = ef;
	req.start_sec = tc.IsLoaded() ? (tc.TimeAtFrame(sf, agi::vfr::START) / 1000.0) : (sf / 23.976);
	req.fps = tc.IsLoaded() ? tc.FPS() : 23.976;
	req.ffmpeg_path = SafeGetOptStr("Hibiki/Bridge/Host Path/FFmpeg");
	req.output_dir = ResolveBridgeProjectDir(c, SafeGetOptStr("Hibiki/Bridge/Project Dir"));

	if (c->hibiki && c->project && c->project->VideoProvider()) {
		auto const* vp = c->project->VideoProvider();
		auto const cm = ComputeLogicalCanvas(
			SourceGeometry{vp->GetSourceWidth(), vp->GetSourceHeight()},
			c->hibiki->PaddingSpec());
		if (cm.HasPadding()) {
			req.pad_left = cm.pad_left;
			req.pad_top = cm.pad_top;
			req.pad_right = cm.pad_right;
			req.pad_bottom = cm.pad_bottom;
			req.target_canvas_w = cm.canvas_w;
			req.target_canvas_h = cm.canvas_h;
		}
	}

	int bridge_port = 42062;
	if (uint16_t const p = GetActiveServicePort(); p > 0) {
		bridge_port = static_cast<int>(p);
	}

	trimming_busy = true;
	RefreshHostControls();
	SetStatusLine(wxString::Format(_("Trimming f%d..f%d (%d frames)..."), sf, ef, ef - sf + 1));

	wxWeakRef<BridgeWorkbenchPanel> self_ref(this);
	std::thread([self_ref, req, launch_after, host_copy, bridge_port]() {
		TrimClipResult const res = TrimClipForTracking(req);
		ActionStatus launch_st{true, ""};
		if (res.ok && launch_after) {
			launch_st = LaunchHostWithClip(host_copy, res, bridge_port);
		}
		agi::dispatch::Main().Async([self_ref, res, launch_after, launch_st, host_copy]() {
			if (!self_ref) return;
			self_ref->trimming_busy = false;
			self_ref->RefreshHostControls();
			if (!res.ok) {
				self_ref->SetStatusLine(to_wx(res.error), true);
				return;
			}
			self_ref->last_trim_start_frame = res.start_frame;
			self_ref->last_trim_end_frame = res.end_frame;
			self_ref->SyncStartFrameSpinners(res.start_frame);
			wxString pad_tag;
			if (res.pad_left > 0 || res.pad_top > 0 || res.pad_right > 0 || res.pad_bottom > 0) {
				if (res.padded_width > 0 && res.padded_height > 0)
					pad_tag = wxString::Format(" [+pad %dx%d]", res.padded_width, res.padded_height);
				else
					pad_tag = " [+pad]";
			}
			if (launch_after) {
				if (launch_st.ok) {
					self_ref->SetStatusLine(wxString::Format(
						_("Sent f%d..f%d (%d frames)%s -> %s"),
						res.start_frame, res.end_frame, res.frame_count, pad_tag, to_wx(host_copy.detected_name)));
				} else {
					self_ref->SetStatusLine(to_wx(launch_st.message), true);
				}
			} else {
				self_ref->SetStatusLine(wxString::Format(
					_("Clip saved: f%d..f%d%s (%s)"),
					res.start_frame, res.end_frame, pad_tag, to_wx(res.clip_path)));
			}
		});
	}).detach();
}

void BridgeWorkbenchPanel::OnInstallPlugin() {
	auto const* hi = SelectedHostInfo();
	if (!hi) return;
	auto const st = InstallHostPlugin(hi->kind, *hi);
	RefreshHostDetection();
	SetStatusLine(to_wx(st.message), !st.ok);
	if (!st.ok) {
		wxMessageBox(to_wx(st.message), _("Install Host Plugin"), wxOK | wxICON_WARNING, this);
	}
}

void BridgeWorkbenchPanel::OnConfigurePaths() {
	wxDialog dlg(this, wxID_ANY, _("External Host Paths"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
	auto *root = new wxBoxSizer(wxVERTICAL);
	auto *grid = new wxFlexGridSizer(3, 6, 6);
	grid->AddGrowableCol(1, 1);

	struct RowItem {
		wxString label;
		char const* opt_key;
		HostKind kind;
		bool is_ffmpeg;
		wxTextCtrl *ctrl = nullptr;
	};
	std::vector<RowItem> rows = {
		{"Mocha Pro",     "Hibiki/Bridge/Host Path/Mocha",   HostKind::MochaPro,           false},
		{"Blender",       "Hibiki/Bridge/Host Path/Blender", HostKind::Blender,            false},
		{"After Effects", "Hibiki/Bridge/Host Path/AE",      HostKind::AfterEffects,       false},
		{"BAE",           "Hibiki/Bridge/Host Path/BAE",     HostKind::BetterAfterEffects, false},
		{"FFmpeg",        "Hibiki/Bridge/Host Path/FFmpeg",  HostKind::MochaPro,           true},
	};

	for (auto &r : rows) {
		std::string cur = SafeGetOptStr(r.opt_key);
		if (cur.empty()) {
			cur = r.is_ffmpeg ? DetectFfmpegPath() : DetectHost(r.kind).executable_path;
		}
		grid->Add(new wxStaticText(&dlg, wxID_ANY, r.label + ":"), 0, wxALIGN_CENTER_VERTICAL);
		r.ctrl = new wxTextCtrl(&dlg, wxID_ANY, to_wx(cur), wxDefaultPosition, dpi::FromDIP(&dlg, wxSize(320, -1)));
		grid->Add(r.ctrl, 1, wxEXPAND);
		auto *btn = new wxButton(&dlg, wxID_ANY, _("Browse..."), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
		wxTextCtrl *target_ctrl = r.ctrl;
		btn->Bind(wxEVT_BUTTON, [&dlg, target_ctrl](wxCommandEvent &) {
			wxFileDialog fd(&dlg, _("Select Executable"), "", target_ctrl->GetValue(),
				"Executable (*.exe)|*.exe|All files (*.*)|*.*", wxFD_OPEN | wxFD_FILE_MUST_EXIST);
			if (fd.ShowModal() == wxID_OK) {
				target_ctrl->SetValue(fd.GetPath());
			}
		});
		grid->Add(btn, 0, wxALIGN_CENTER_VERTICAL);
	}

	// BAE 工程与切片保存目录（留空则走 %TEMP%/Aegisub-Hibiki/clips，支持 ?script/BAE 与 ?video/BAE）
	grid->Add(new wxStaticText(&dlg, wxID_ANY, _("Project / Clip Dir:")), 0, wxALIGN_CENTER_VERTICAL);
	auto *proj_dir_ctrl = new wxTextCtrl(&dlg, wxID_ANY, to_wx(SafeGetOptStr("Hibiki/Bridge/Project Dir")),
		wxDefaultPosition, dpi::FromDIP(&dlg, wxSize(320, -1)));
	proj_dir_ctrl->SetHint(_("Blank = %TEMP%/Aegisub-Hibiki/clips (supports ?script/BAE)"));
	grid->Add(proj_dir_ctrl, 1, wxEXPAND);
	auto *btn_proj_dir = new wxButton(&dlg, wxID_ANY, _("Browse..."), wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_proj_dir->Bind(wxEVT_BUTTON, [this, &dlg, proj_dir_ctrl](wxCommandEvent &) {
		std::string init_dir = ResolveBridgeProjectDir(c, from_wx(proj_dir_ctrl->GetValue()));
		if (init_dir.empty()) init_dir = DefaultTrackingClipDir();
		wxDirDialog dd(&dlg, _("Select Project & Clip Folder"), to_wx(init_dir), wxDD_DEFAULT_STYLE);
		if (dd.ShowModal() == wxID_OK) {
			proj_dir_ctrl->SetValue(dd.GetPath());
		}
	});
	grid->Add(btn_proj_dir, 0, wxALIGN_CENTER_VERTICAL);

	root->Add(grid, 1, wxEXPAND | wxALL, 10);

	auto *btn_row = new wxBoxSizer(wxHORIZONTAL);
	auto *btn_auto = new wxButton(&dlg, wxID_ANY, _("Auto-Detect"));
	btn_auto->Bind(wxEVT_BUTTON, [&rows](wxCommandEvent &) {
		for (auto &r : rows) {
			std::string p = r.is_ffmpeg ? DetectFfmpegPath() : DetectHost(r.kind).executable_path;
			if (!p.empty()) r.ctrl->SetValue(to_wx(p));
		}
	});
	btn_row->Add(btn_auto, 0, wxALIGN_CENTER_VERTICAL);
	btn_row->AddStretchSpacer(1);
	btn_row->Add(dlg.CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxALIGN_CENTER_VERTICAL);
	root->Add(btn_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);

	dlg.SetSizerAndFit(root);
	if (dlg.ShowModal() != wxID_OK) return;

	for (auto const& r : rows) {
		OPT_SET(r.opt_key)->SetString(from_wx(r.ctrl->GetValue().Trim(true).Trim(false)));
	}
	OPT_SET("Hibiki/Bridge/Project Dir")->SetString(from_wx(proj_dir_ctrl->GetValue().Trim(true).Trim(false)));
	RefreshHostDetection();
	SetStatusLine(_("Updated host executable paths."));
}

void BridgeWorkbenchPanel::OnToggleBridge(bool enabled) {
	OPT_SET("Hibiki/Bridge/Enabled")->SetBool(enabled);
	if (enabled) {
		OPT_SET("Hibiki/MCP/Allow Edit")->SetBool(true);
	}
	RefreshServiceHostFromOptions(c);
	RefreshBridgeStatus();
	uint16_t const port = GetActiveServicePort();
	if (enabled && port > 0) {
		SetStatusLine(wxString::Format(_("Bridge v1 active on 127.0.0.1:%u"), port));
	} else if (!enabled) {
		SetStatusLine(_("Bridge v1 stopped."));
	}
}

void BridgeWorkbenchPanel::OnBaeRenderAndImportPng() {
	if (png_import_busy) return;
	if (!c || !c->ass) {
		SetStatusLine(_("No subtitle document open."), true);
		return;
	}
	std::string const bae_exe = FindBaeExecutablePath();
	if (bae_exe.empty()) {
		SetStatusLine(_("BAE executable not set — click Paths... first."), true);
		return;
	}

	BaePngPullRequest req{};
	req.bae_executable_path = bae_exe;
	req.hide_background_footage = true;
	req.fallback_start_frame = sp_png_start_frame ? sp_png_start_frame->GetValue() : 0;

	png_import_busy = true;
	RefreshPngControls();
	SetStatusLine(_("Rendering transparent PNG sequence from BAE..."));

	wxWeakRef<BridgeWorkbenchPanel> self_ref(this);
	std::thread([self_ref, req]() {
		BaePngPullResult res = PullBaePngSequence(req);
		agi::dispatch::Main().Async([self_ref, res = std::move(res)]() mutable {
			if (!self_ref) return;
			if (!res.ok) {
				self_ref->png_import_busy = false;
				self_ref->RefreshPngControls();
				self_ref->SetStatusLine(to_wx(res.error), true);
				return;
			}
			self_ref->SyncStartFrameSpinners(res.start_video_frame);
			self_ref->RunVsModPngImportAsync(res.png_dir, res.comp_name, res.start_video_frame, res.fps, true);
		});
	}).detach();
}

void BridgeWorkbenchPanel::OnImportPngFolder() {
	if (png_import_busy) return;
	if (!c || !c->ass) {
		SetStatusLine(_("No subtitle document open."), true);
		return;
	}
	wxDirDialog dd(this, _("Select Transparent PNG Sequence Folder"), to_wx(last_png_output_dir),
		wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
	if (dd.ShowModal() != wxID_OK) return;

	std::string const dir = from_wx(dd.GetPath());
	std::string const label = PathToUtf8(std::filesystem::u8path(dir).filename());
	int sf = sp_png_start_frame ? sp_png_start_frame->GetValue() : 0;
	if (auto inferred = InferStartFrameFromPngDir(dir)) {
		sf = *inferred;
		SyncStartFrameSpinners(sf);
	}
	double const fps = (c->project && c->project->Timecodes().IsLoaded()) ? c->project->Timecodes().FPS() : 23.976023976;

	png_import_busy = true;
	RefreshPngControls();
	RunVsModPngImportAsync(dir, label, sf, fps, false);
}

void BridgeWorkbenchPanel::RunVsModPngImportAsync(
	std::string png_dir,
	std::string group_label,
	int start_frame,
	double fallback_fps,
	bool /*from_bae*/)
{
	if (!c || !c->ass) {
		png_import_busy = false;
		RefreshPngControls();
		return;
	}

	VsModPngImportOptions opts{};
	opts.input_png_dir = std::move(png_dir);
	opts.start_video_frame = start_frame;
	c->ass->GetResolution(opts.script_res_x, opts.script_res_y);
	opts.auto_crop = cb_png_autocrop ? cb_png_autocrop->GetValue() : true;
	opts.merge_duplicates = cb_png_merge_dup ? cb_png_merge_dup->GetValue() : true;
	opts.use_relative_path = cb_png_rel_path ? cb_png_rel_path->GetValue() : true;
	opts.actor_name.clear();

	if (c->subsController) {
		auto const ass_path = c->subsController->Filename();
		auto const ass_dir = ass_path.parent_path();
		if (!ass_dir.empty()) {
			opts.ass_file_dir = PathToUtf8(ass_dir);
			if (opts.auto_crop) {
				auto const sub_folder = SanitizeFolderToken(group_label) + "_f" + std::to_string(start_frame);
				opts.output_img_dir = PathToUtf8(ass_dir / "vsmod_img" / sub_folder);
			}
		}
	}

	if (c->hibiki && c->project && c->project->VideoProvider()) {
		auto const* vp = c->project->VideoProvider();
		auto const cm = ComputeLogicalCanvas(
			SourceGeometry{vp->GetSourceWidth(), vp->GetSourceHeight()},
			c->hibiki->PaddingSpec());
		if (cm.HasPadding()) {
			opts.pad_left = cm.pad_left;
			opts.pad_top = cm.pad_top;
			opts.pad_right = cm.pad_right;
			opts.pad_bottom = cm.pad_bottom;
			opts.padded_canvas_w = cm.canvas_w;
			opts.padded_canvas_h = cm.canvas_h;
		}
	}

	SetStatusLine(_("Processing PNG sequence for VSFilterMod \\1img..."));

	wxWeakRef<BridgeWorkbenchPanel> self_ref(this);
	std::thread([self_ref, opts = std::move(opts), group_label = std::move(group_label), fallback_fps]() {
		VsModPngImportResult res = BuildVsModPngAssLines(opts);
		agi::dispatch::Main().Async([self_ref, res = std::move(res), group_label, fallback_fps]() {
			if (!self_ref) return;
			self_ref->png_import_busy = false;
			if (!res.ok) {
				self_ref->RefreshPngControls();
				self_ref->SetStatusLine(to_wx(res.error), true);
				return;
			}

			std::string err;
			if (!InsertVsModPngLinesFolded(self_ref->c, res, group_label, fallback_fps, err)) {
				self_ref->RefreshPngControls();
				self_ref->SetStatusLine(to_wx(err), true);
				return;
			}

			self_ref->last_png_output_dir = res.output_dir;
			self_ref->RefreshPngControls();
			self_ref->SetStatusLine(wxString::Format(
				_("Imported %d folded \\1img lines (from %d frames, -%d empty, -%d static)"),
				res.generated_line_count, res.source_frame_count,
				res.skipped_empty_frames, res.merged_duplicate_frames));
		});
	}).detach();
}

void BridgeWorkbenchPanel::OnOpenPngDir() {
	if (last_png_output_dir.empty()) return;
	wxLaunchDefaultApplication(to_wx(last_png_output_dir));
}

void ToggleBridgeWorkbench(agi::Context *c) {
	if (c && c->frame) {
		c->frame->ToggleBridgeWorkbench();
	}
}

bool IsBridgeWorkbenchVisible(agi::Context *c) {
	return (c && c->frame) ? c->frame->IsBridgeWorkbenchShown() : false;
}

} // namespace hibiki
