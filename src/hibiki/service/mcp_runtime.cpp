// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/mcp_runtime.h"

#include "hibiki/ass_transform_solver.h"
#include "hibiki/audio_dsp.h"
#include "hibiki/bridge_workbench.h"
#include "hibiki/commands.h"
#include "hibiki/context_ext.h"
#include "hibiki/frame_padding.h"
#include "hibiki/logical_canvas.h"
#include "hibiki/mocha_tracker.h"
#include "hibiki/scene_detector.h"
#include "hibiki/service_gateway.h"
#include "hibiki/smart_timing.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_info.h"
#include "ass_override.h"
#include "ass_style.h"
#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "utils.h"
#include "video_controller.h"
#include "video_display.h"
#include "video_frame.h"

#include <libaegisub/audio/provider.h>
#include <libaegisub/background_runner.h>
#include <libaegisub/charset_conv.h>
#include <libaegisub/dispatch.h>
#include <libaegisub/fs.h>
#include <libaegisub/log.h>
#include <libaegisub/path.h>
#include <libaegisub/vfr.h>

#include <nlohmann/json.hpp>

#include <wx/app.h>
#include <wx/base64.h>
#include <wx/image.h>
#include <wx/mstream.h>
#include <wx/msgdlg.h>
#include <wx/stdpaths.h>
#include <wx/thread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace hibiki {

namespace {

using json = nlohmann::json;

std::mutex g_host_mutex;
std::unique_ptr<ServiceGateway> g_gateway;
agi::Context *g_active_context = nullptr;
ServiceCliOverrides g_cli_overrides{};
std::atomic<bool> g_shutting_down{false};

// Commands known to open blocking modal dialogs (blocked from headless/MCP run_command)
const std::set<std::string_view> kBlockedModalCommands = {
	"subtitle/open", "subtitle/open/charset", "subtitle/save/as", "subtitle/export",
	"video/open", "video/open/dummy", "video/details", "video/aspect/custom", "video/jump",
	"audio/open", "audio/save/clip", "keyframe/open", "keyframe/save",
	"timecode/open", "timecode/save", "app/options", "app/about", "app/language",
	"tool/style/manager", "tool/export", "tool/properties", "tool/shift_times",
	"time/shift", "tool/time/postprocess", "tool/time/kanji",
	"hibiki/video/padding/custom",
	"hibiki/service/status",
};

std::string FmtVal(double v, int prec) {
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

std::string FormatHexColor(uint8_t r, uint8_t g, uint8_t b) {
	char buf[16];
	std::snprintf(buf, sizeof(buf), "&H%02X%02X%02X&", b, g, r);
	return buf;
}

/// Deadlock-safe, exception-isolated, bounded-timeout main-thread marshal.
ActionResult RunOnMainThreadSync(std::function<ActionResult(agi::Context *)> fn, int timeout_ms = 15000) {
	if (g_shutting_down.load(std::memory_order_acquire)) {
		return ActionResult::Fail("Aegisub-Hibiki is shutting down", 503, -32000);
	}

	auto run_guarded = [&]() -> ActionResult {
		agi::Context *ctx = nullptr;
		{
			std::lock_guard lock(g_host_mutex);
			ctx = g_active_context;
		}
		if (!ctx || !ctx->ass || !ctx->project) {
			return ActionResult::Fail("No active Aegisub project context", 503, -32001);
		}
		try {
			return fn(ctx);
		} catch (agi::Exception const& e) {
			return ActionResult::Fail(e.GetMessage(), 500, -32603);
		} catch (std::exception const& e) {
			return ActionResult::Fail(e.what(), 500, -32603);
		} catch (...) {
			return ActionResult::Fail("Unknown internal error", 500, -32603);
		}
	};

	if (wxThread::IsMain()) {
		return run_guarded();
	}

	auto prom = std::make_shared<std::promise<ActionResult>>();
	auto fut = prom->get_future();
	agi::dispatch::Main().Async([prom, fn = std::move(fn)]() mutable {
		if (g_shutting_down.load(std::memory_order_acquire)) {
			prom->set_value(ActionResult::Fail("Aegisub-Hibiki is shutting down", 503, -32000));
			return;
		}
		agi::Context *ctx = nullptr;
		{
			std::lock_guard lock(g_host_mutex);
			ctx = g_active_context;
		}
		if (!ctx || !ctx->ass || !ctx->project) {
			prom->set_value(ActionResult::Fail("No active Aegisub project context", 503, -32001));
			return;
		}
		try {
			prom->set_value(fn(ctx));
		} catch (agi::Exception const& e) {
			prom->set_value(ActionResult::Fail(e.GetMessage(), 500, -32603));
		} catch (std::exception const& e) {
			prom->set_value(ActionResult::Fail(e.what(), 500, -32603));
		} catch (...) {
			prom->set_value(ActionResult::Fail("Unknown internal error", 500, -32603));
		}
	});

	if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
		return ActionResult::Fail("Timed out waiting for Aegisub GUI thread", 504, -32002);
	}
	return fut.get();
}

json ParseArgs(std::string_view args_json) {
	if (args_json.empty()) return json::object();
	try {
		auto j = json::parse(args_json);
		return j.is_object() ? j : json::object();
	} catch (...) {
		return json::object();
	}
}

AssDialogue *FindLineByRow(AssFile &ass, int row) {
	if (row < 0) return nullptr;
	int idx = 0;
	for (auto &ev : ass.Events) {
		if (idx == row) return &ev;
		++idx;
	}
	return nullptr;
}

json DialogueToJson(AssDialogue const& d, int row) {
	return json{
		{"row", row},
		{"comment", d.Comment},
		{"layer", d.Layer},
		{"start_ms", static_cast<int>(d.Start)},
		{"end_ms", static_cast<int>(d.End)},
		{"style", d.Style.get()},
		{"actor", d.Actor.get()},
		{"effect", d.Effect.get()},
		{"margin_l", d.Margin[0]},
		{"margin_r", d.Margin[1]},
		{"margin_v", d.Margin[2]},
		{"text", d.Text.get()},
		{"plain_text", d.GetStrippedText()},
	};
}

json StyleToJson(AssStyle const& s) {
	return json{
		{"name", s.name},
		{"font", s.font},
		{"fontsize", s.fontsize},
		{"primary", s.primary.GetAssStyleFormatted()},
		{"secondary", s.secondary.GetAssStyleFormatted()},
		{"outline", s.outline.GetAssStyleFormatted()},
		{"shadow", s.shadow.GetAssStyleFormatted()},
		{"bold", s.bold},
		{"italic", s.italic},
		{"underline", s.underline},
		{"strikeout", s.strikeout},
		{"scalex", s.scalex},
		{"scaley", s.scaley},
		{"spacing", s.spacing},
		{"angle", s.angle},
		{"borderstyle", s.borderstyle},
		{"outline_w", s.outline_w},
		{"shadow_w", s.shadow_w},
		{"alignment", s.alignment},
		{"margin_l", s.Margin[0]},
		{"margin_r", s.Margin[1]},
		{"margin_v", s.Margin[2]},
		{"encoding", s.encoding},
	};
}

AssTransformParams ExtractTransformFromLine(AssDialogue const& line, AssStyle const* style, int res_x, int res_y) {
	AssTransformParams p{};
	p.align = style ? style->alignment : 2;
	p.fscx = style ? style->scalex : 100.0;
	p.fscy = style ? style->scaley : 100.0;
	p.frz = style ? style->angle : 0.0;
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
		int const ml = line.Margin[0] ? line.Margin[0] : (style ? style->Margin[0] : 10);
		int const mr = line.Margin[1] ? line.Margin[1] : (style ? style->Margin[1] : 10);
		int const mv = line.Margin[2] ? line.Margin[2] : (style ? style->Margin[2] : 10);
		double const x = (p.align % 3 == 1) ? ml : ((p.align % 3 == 0) ? (res_x - mr) : (ml + res_x - mr) * 0.5);
		double const y = (p.align <= 3) ? (res_y - mv) : ((p.align <= 6) ? (res_y * 0.5) : mv);
		p.pos = {x, y};
	}
	if (!p.has_org) p.org = p.pos;
	return p;
}

void ApplyTransformTagsToLine(AssDialogue &line, AssStyle const* style, AssTransformParams const& p, bool force_org) {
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

	if (!first_ovr) {
		auto blk = std::make_unique<AssDialogueBlockOverride>("");
		first_ovr = blk.get();
		blocks.insert(blocks.begin(), std::move(blk));
	}
	first_ovr->AddTag("\\pos(" + FmtVal(p.pos.x, 2) + "," + FmtVal(p.pos.y, 2) + ")");
	if (force_org || p.has_org) {
		first_ovr->AddTag("\\org(" + FmtVal(p.org.x, 2) + "," + FmtVal(p.org.y, 2) + ")");
	}
	double const def_sx = style ? style->scalex : 100.0;
	double const def_sy = style ? style->scaley : 100.0;
	double const def_rz = style ? style->angle : 0.0;
	if (std::fabs(p.fscx - def_sx) > 0.01) first_ovr->AddTag("\\fscx" + FmtVal(p.fscx, 2));
	if (std::fabs(p.fscy - def_sy) > 0.01) first_ovr->AddTag("\\fscy" + FmtVal(p.fscy, 2));
	if (std::fabs(p.frz - def_rz) > 0.005) first_ovr->AddTag("\\frz" + FmtVal(p.frz, 3));
	if (std::fabs(p.frx) > 0.005) first_ovr->AddTag("\\frx" + FmtVal(p.frx, 3));
	if (std::fabs(p.fry) > 0.005) first_ovr->AddTag("\\fry" + FmtVal(p.fry, 3));
	if (std::fabs(p.fax) > 1e-5) first_ovr->AddTag("\\fax" + FmtVal(p.fax, 5));
	if (std::fabs(p.fay) > 1e-5) first_ovr->AddTag("\\fay" + FmtVal(p.fay, 5));
	line.UpdateText(blocks);
}

json BuildProjectStateJson(agi::Context *c) {
	int res_x = 0, res_y = 0;
	c->ass->GetResolution(res_x, res_y);
	auto const* vp = c->project->VideoProvider();
	auto const* ap = c->project->AudioProvider();
	auto const pad = c->videoController ? c->videoController->GetVirtualPadding() : VirtualPaddingSpec{};

	json j = {
		{"ok", true},
		{"subtitles_file", c->subsController->Filename().string()},
		{"script_res_x", res_x},
		{"script_res_y", res_y},
		{"line_count", c->ass->Events.size()},
		{"style_count", c->ass->Styles.size()},
		{"keyframe_count", c->project->Keyframes().size()},
		{"video_loaded", vp != nullptr},
		{"video_file", c->project->VideoName().string()},
		{"video_width", vp ? vp->GetWidth() : 0},
		{"video_height", vp ? vp->GetHeight() : 0},
		{"video_source_width", vp ? vp->GetSourceWidth() : 0},
		{"video_source_height", vp ? vp->GetSourceHeight() : 0},
		{"video_frame_count", vp ? vp->GetFrameCount() : 0},
		{"current_frame", c->videoController ? c->videoController->GetFrameN() : 0},
		{"fps", c->project->Timecodes().IsLoaded() ? c->project->Timecodes().FPS() : 0.0},
		{"audio_loaded", ap != nullptr},
		{"audio_file", c->project->AudioName().string()},
		{"audio_channels", ap ? ap->GetChannels() : 0},
		{"audio_sample_rate", ap ? ap->GetSampleRate() : 0},
		{"padding", SerializePaddingSpec(pad)},
	};
	if (g_gateway && g_gateway->IsRunning()) {
		j["instance_id"] = g_gateway->InstanceId();
		j["port"] = g_gateway->BoundPort();
	}
	return j;
}

/// Apply structured Track / CornerPin / Camera Projection frames onto target dialogue line(s).
ActionResult ApplyTrackPayloadOnMain(agi::Context *c, json const& body, bool is_camera_project) {
	std::vector<AssDialogue *> targets;
	if (body.contains("row") && body["row"].is_number_integer() && body["row"].get<int>() >= 0) {
		if (auto *t = FindLineByRow(*c->ass, body["row"].get<int>())) targets.push_back(t);
	} else if (body.contains("rows") && body["rows"].is_array()) {
		for (auto const& rv : body["rows"]) {
			if (rv.is_number_integer()) {
				if (auto *t = FindLineByRow(*c->ass, rv.get<int>())) targets.push_back(t);
			}
		}
	} else if (c->selectionController) {
		targets = c->selectionController->GetSortedSelection();
	}
	if (targets.empty()) {
		return ActionResult::Fail("No active or selected subtitle rows found", 400);
	}

	MochaTrackData track{};
	if (body.contains("raw_ae_data") && body["raw_ae_data"].is_string()) {
		auto parsed = ParseAeKeyframeData(body["raw_ae_data"].get<std::string>());
		if (!parsed) return ActionResult::Fail("Invalid Adobe After Effects Keyframe Data", 400);
		track = std::move(*parsed);
	} else {
		track.fps = body.value("fps", c->project->Timecodes().IsLoaded() ? c->project->Timecodes().FPS() : 23.976);
		track.source_width = body.value("source_width", 1920.0);
		track.source_height = body.value("source_height", 1080.0);
		std::string const mode = is_camera_project ? "corner_pin" : body.value("mode", std::string("transform"));
		if (body.contains("frames") && body["frames"].is_array()) {
			for (auto const& fr : body["frames"]) {
				int const f = fr.value("frame", 0);
				if (mode == "corner_pin" || (fr.contains("ul") && fr.contains("ur") && fr.contains("lr") && fr.contains("ll"))) {
					TrackFrameCornerPin cp{};
					cp.frame = f;
					auto read_pt = [](json const& arr) -> std::optional<Vec2d> {
						if (arr.is_array() && arr.size() >= 2) return Vec2d{arr[0].get<double>(), arr[1].get<double>()};
						return std::nullopt;
					};
					cp.ul = read_pt(fr["ul"]);
					cp.ur = read_pt(fr["ur"]);
					cp.lr = read_pt(fr["lr"]);
					cp.ll = read_pt(fr["ll"]);
					if (cp.IsComplete()) track.corner_pins[f] = cp;
				} else {
					TrackFrameTransform tf{};
					tf.frame = f;
					if (fr.contains("pos") && fr["pos"].is_array() && fr["pos"].size() >= 2) {
						tf.position = Vec2d{fr["pos"][0].get<double>(), fr["pos"][1].get<double>()};
					}
					if (fr.contains("scale") && fr["scale"].is_array() && fr["scale"].size() >= 2) {
						tf.scale_pct = Vec2d{fr["scale"][0].get<double>(), fr["scale"][1].get<double>()};
					}
					if (fr.contains("rot") && fr["rot"].is_number()) {
						tf.rotation_deg = fr["rot"].get<double>();
					}
					track.transforms[f] = tf;
				}
			}
		}
	}

	if (!track.HasTransform() && !track.HasCornerPin()) {
		return ActionResult::Fail("No valid tracking frames supplied", 400);
	}

	MochaApplyOptions opts{};
	opts.frame_offset = body.value("frame_offset", 0);
	opts.reference_frame = body.value("reference_frame", track.MinFrame());
	opts.relative_mode = body.value("relative_mode", !is_camera_project);
	opts.apply_position = body.value("apply_position", true);
	opts.apply_scale = body.value("apply_scale", true);
	opts.apply_rotation = body.value("apply_rotation", true);
	opts.apply_corner_pin = body.value("apply_corner_pin", true);
	opts.use_org_nofax = body.value("use_nofax", false);
	opts.bake_drawing_vertices = body.value("bake_vector", false);

	std::string const tm_str = body.value("target_mode", std::string("text_and_clip"));
	if (tm_str == "text_only") opts.target_mode = TrackTargetMode::TextOnly;
	else if (tm_str == "clip_only") opts.target_mode = TrackTargetMode::ClipOnly;
	else opts.target_mode = TrackTargetMode::TextAndClip;

	int created_lines = 0;
	std::string err;
	std::string const desc = is_camera_project ? "3D camera plane projection" : "apply Bridge/MCP track";
	if (!ApplyMochaTrackToLines(c, targets, track, opts, created_lines, err, desc)) {
		return ActionResult::Fail(err, 422);
	}

	return ActionResult::Ok(json{
		{"ok", true},
		{"target_lines", targets.size()},
		{"applied_frames", created_lines},
		{"first_video_frame", track.MinFrame() + opts.frame_offset},
		{"last_video_frame", track.MaxFrame() + opts.frame_offset},
		{"target_mode", tm_str},
		{"bake_vector", opts.bake_drawing_vertices},
	}.dump());
}

void RegisterAllToolsAndBridge(ServiceGateway &gw) {
	// Live permission provider backed by Aegisub options
	gw.SetPermissionProvider([]() -> ServicePermissions {
		ServicePermissions p{};
		try {
			p.allow_edit = OPT_GET("Hibiki/MCP/Allow Edit")->GetBool();
			p.allow_files_and_commands = OPT_GET("Hibiki/MCP/Allow Files And Commands")->GetBool();
		} catch (...) {
		}
		return p;
	});

	// --- READ-ONLY TOOLS (1..13) ---
	gw.RegisterTool(
		{"get_project_state", "Get active Aegisub-Hibiki project state, video/audio metadata, resolution, FPS, and virtual padding.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				return ActionResult::Ok(BuildProjectStateJson(c).dump());
			});
		});

	gw.RegisterTool(
		{"list_subtitles", "List subtitle dialogue lines with optional paging and filters (style, actor, text_contains, comments_only).",
		 R"({"type":"object","properties":{"offset":{"type":"integer"},"limit":{"type":"integer"},"style":{"type":"string"},"actor":{"type":"string"},"text_contains":{"type":"string"},"comments_only":{"type":"boolean"}}})",
		 PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				int const offset = std::max(0, a.value("offset", 0));
				int const limit = std::clamp(a.value("limit", 200), 1, 2000);
				std::string const f_style = a.value("style", std::string{});
				std::string const f_actor = a.value("actor", std::string{});
				std::string const f_text = a.value("text_contains", std::string{});
				bool const comments_only = a.value("comments_only", false);

				json lines = json::array();
				int row = 0;
				int matched = 0;
				for (auto const& d : c->ass->Events) {
					bool ok = true;
					if (comments_only && !d.Comment) ok = false;
					if (ok && !f_style.empty() && d.Style.get() != f_style) ok = false;
					if (ok && !f_actor.empty() && d.Actor.get() != f_actor) ok = false;
					if (ok && !f_text.empty() && d.Text.get().find(f_text) == std::string::npos) ok = false;
					if (ok) {
						if (matched >= offset && static_cast<int>(lines.size()) < limit) {
							lines.push_back(DialogueToJson(d, row));
						}
						++matched;
					}
					++row;
				}
				return ActionResult::Ok(json{
					{"ok", true},
					{"total_lines", row},
					{"matched_count", matched},
					{"offset", offset},
					{"lines", std::move(lines)},
				}.dump());
			});
		});

	gw.RegisterTool(
		{"get_subtitle", "Get a single subtitle line by 0-based row index.",
		 R"({"type":"object","required":["row"],"properties":{"row":{"type":"integer"}}})", PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				int const row = a.value("row", -1);
				auto *d = FindLineByRow(*c->ass, row);
				if (!d) return ActionResult::Fail("Row out of range", 404);
				return ActionResult::Ok(DialogueToJson(*d, row).dump());
			});
		});

	gw.RegisterTool(
		{"get_selection", "Get the currently active subtitle row and all selected rows.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto *act = c->selectionController ? c->selectionController->GetActiveLine() : nullptr;
				json sel_rows = json::array();
				if (c->selectionController) {
					for (auto *d : c->selectionController->GetSortedSelection()) {
						sel_rows.push_back(d->Row);
					}
				}
				return ActionResult::Ok(json{
					{"ok", true},
					{"active_row", act ? act->Row : -1},
					{"selected_rows", std::move(sel_rows)},
				}.dump());
			});
		});

	gw.RegisterTool(
		{"list_styles", "List all ASS styles defined in the active script.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				json arr = json::array();
				for (auto const& s : c->ass->Styles) arr.push_back(StyleToJson(s));
				return ActionResult::Ok(json{{"ok", true}, {"styles", std::move(arr)}}.dump());
			});
		});

	gw.RegisterTool(
		{"get_script_info", "Read all [Script Info] key-value entries.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				json obj = json::object();
				for (auto const& kv : c->ass->Info) obj[kv.Key()] = kv.Value();
				return ActionResult::Ok(json{{"ok", true}, {"script_info", std::move(obj)}}.dump());
			});
		});

	gw.RegisterTool(
		{"get_keyframes", "Read current scene-cut keyframes (frame indices and timestamps).",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto const& kfs = c->project->Keyframes();
				auto const& tc = c->project->Timecodes();
				json arr = json::array();
				for (int kf : kfs) {
					arr.push_back({
						{"frame", kf},
						{"ms", tc.IsLoaded() ? tc.TimeAtFrame(kf, agi::vfr::START) : 0},
					});
				}
				return ActionResult::Ok(json{{"ok", true}, {"count", kfs.size()}, {"keyframes", std::move(arr)}}.dump());
			});
		});

	gw.RegisterTool(
		{"get_video_frame_png", "Capture the active or specified video frame (composited or raw) as a base64 PNG image for multimodal inspection.",
		 R"({"type":"object","properties":{"frame":{"type":"integer"},"raw":{"type":"boolean"}}})", PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				if (!c->project->VideoProvider()) return ActionResult::Fail("No video loaded", 400);
				int const f = a.contains("frame") ? a["frame"].get<int>() : c->videoController->GetFrameN();
				bool const raw = a.value("raw", false);
				auto vf = c->videoController->GetFrame(f, raw);
				if (!vf || vf->data.empty()) return ActionResult::Fail("Failed to fetch video frame", 500);

				wxImage img = GetImage(*vf);
				wxMemoryOutputStream mos;
				if (!img.SaveFile(mos, wxBITMAP_TYPE_PNG)) return ActionResult::Fail("PNG encoding failed", 500);
				auto const* buf = mos.GetOutputStreamBuffer();
				std::string const b64 = wxBase64Encode(buf->GetBufferStart(), buf->GetBufferSize()).ToStdString();

				auto ar = ActionResult::Ok(json{
					{"ok", true},
					{"frame", f},
					{"raw", raw},
					{"width", vf->width},
					{"height", vf->height},
					{"bytes", buf->GetBufferSize()},
				}.dump());
				ar.image_base64 = b64;
				ar.image_mime = "image/png";
				return ar;
			});
		});

	gw.RegisterTool(
		{"sample_video_color", "Sample exact RGB and ASS &HBBGGRR& color at canvas pixel (x, y) on a video frame with optional radius & median kernel.",
		 R"({"type":"object","required":["x","y"],"properties":{"x":{"type":"number"},"y":{"type":"number"},"frame":{"type":"integer"},"raw":{"type":"boolean"},"radius":{"type":"integer"},"median":{"type":"boolean"}}})",
		 PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				if (!c->project->VideoProvider()) return ActionResult::Fail("No video loaded", 400);
				int const f = a.contains("frame") ? a["frame"].get<int>() : c->videoController->GetFrameN();
				bool const raw = a.value("raw", true);
				double const x = a.value("x", 0.0);
				double const y = a.value("y", 0.0);
				int const radius = std::clamp(a.value("radius", 0), 0, 8);
				bool const use_med = a.value("median", false);

				auto vf = c->videoController->GetFrame(f, raw);
				if (!vf || vf->data.empty()) return ActionResult::Fail("Failed to fetch video frame", 500);

				auto const s = SampleBgra8Pixel(
					vf->data.data(), vf->width, vf->height, vf->pitch, vf->flipped,
					x, y, radius, use_med ? SampleKernelMode::Median : SampleKernelMode::Mean);
				if (!s.valid) return ActionResult::Fail("Coordinates out of frame bounds", 400);

				return ActionResult::Ok(json{
					{"ok", true},
					{"r", s.r}, {"g", s.g}, {"b", s.b},
					{"ass_color", FormatHexColor(s.r, s.g, s.b)},
					{"frame", f}, {"raw", raw},
				}.dump());
			});
		});

	gw.RegisterTool(
		{"get_padding_state", "Get current Hibiki virtual padding (black bar) mode, coordinates mode, and logical canvas metrics.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto const spec = c->videoController ? c->videoController->GetVirtualPadding() : VirtualPaddingSpec{};
				json j = {
					{"ok", true},
					{"spec", SerializePaddingSpec(spec)},
					{"top", spec.top}, {"bottom", spec.bottom}, {"left", spec.left}, {"right", spec.right},
				};
				if (auto const* vp = c->project->VideoProvider()) {
					auto const m = ComputeLogicalCanvas(SourceGeometry{vp->GetSourceWidth(), vp->GetSourceHeight()}, spec);
					j["canvas_w"] = m.canvas_w;
					j["canvas_h"] = m.canvas_h;
					j["pad_top"] = m.pad_top;
					j["pad_bottom"] = m.pad_bottom;
					j["pad_left"] = m.pad_left;
					j["pad_right"] = m.pad_right;
				}
				return ActionResult::Ok(j.dump());
			});
		});

	gw.RegisterTool(
		{"get_audio_state", "Get Hibiki audio playback speed, 5.1 channel monitor mode, vocal filter, and spectrum scale.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto const* ap = c->project->AudioProvider();
				return ActionResult::Ok(json{
					{"ok", true},
					{"loaded", ap != nullptr},
					{"channels", ap ? ap->GetChannels() : 0},
					{"sample_rate", ap ? ap->GetSampleRate() : 0},
					{"num_frames", ap ? ap->GetNumSampleFrames() : 0},
					{"playback_speed", OPT_GET("Hibiki/Audio/Playback Speed")->GetDouble()},
					{"channel_mode", OPT_GET("Hibiki/Audio/Channel Mode")->GetString()},
					{"vocal_filter_mode", OPT_GET("Hibiki/Audio/Vocal Filter Mode")->GetInt()},
					{"spectrum_scale", OPT_GET("Hibiki/Audio/Spectrum Scale")->GetString()},
					{"waveform_overlay", OPT_GET("Hibiki/Audio/Waveform Overlay")->GetBool()},
				}.dump());
			});
		});

	gw.RegisterTool(
		{"list_commands", "List registered Aegisub & Hibiki command names with optional substring filter.",
		 R"({"type":"object","properties":{"filter":{"type":"string"}}})", PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *) {
				std::string const flt = a.value("filter", std::string{});
				json arr = json::array();
				for (auto sv : cmd::get_registered_commands()) {
					if (flt.empty() || sv.find(flt) != std::string_view::npos) {
						arr.push_back(std::string(sv));
					}
				}
				return ActionResult::Ok(json{{"ok", true}, {"count", arr.size()}, {"commands", std::move(arr)}}.dump());
			});
		});

	gw.RegisterTool(
		{"list_instances", "List all active Aegisub-Hibiki desktop instances registered in instances.json.",
		 R"({"type":"object","properties":{}})", PermissionTier::ReadOnly},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto const state_dir = std::filesystem::path(c->path->Decode("?state").string());
				auto const live = ListLiveInstances(state_dir);
				json arr = json::array();
				for (auto const& r : live) {
					arr.push_back({
						{"pid", r.pid},
						{"instance_id", r.instance_id},
						{"port", r.port},
						{"http_url", r.http_url},
						{"pipe_name", r.pipe_name},
						{"project_file", r.project_file},
						{"video_file", r.video_file},
					});
				}
				return ActionResult::Ok(json{{"ok", true}, {"instances", std::move(arr)}}.dump());
			});
		});

	// --- EDITING TOOLS (14..29, Require Allow Edit) ---
	gw.RegisterTool(
		{"update_subtitle", "Edit fields of an existing subtitle line by 0-based row index.",
		 R"({"type":"object","required":["row"],"properties":{"row":{"type":"integer"},"start_ms":{"type":"integer"},"end_ms":{"type":"integer"},"text":{"type":"string"},"style":{"type":"string"},"actor":{"type":"string"},"effect":{"type":"string"},"layer":{"type":"integer"},"comment":{"type":"boolean"},"margin_l":{"type":"integer"},"margin_r":{"type":"integer"},"margin_v":{"type":"integer"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				int const row = a.value("row", -1);
				auto *d = FindLineByRow(*c->ass, row);
				if (!d) return ActionResult::Fail("Row out of range", 404);
				if (a.contains("start_ms")) d->Start = a["start_ms"].get<int>();
				if (a.contains("end_ms")) d->End = a["end_ms"].get<int>();
				if (a.contains("text")) d->Text = a["text"].get<std::string>();
				if (a.contains("style")) d->Style = a["style"].get<std::string>();
				if (a.contains("actor")) d->Actor = a["actor"].get<std::string>();
				if (a.contains("effect")) d->Effect = a["effect"].get<std::string>();
				if (a.contains("layer")) d->Layer = a["layer"].get<int>();
				if (a.contains("comment")) d->Comment = a["comment"].get<bool>();
				if (a.contains("margin_l")) d->Margin[0] = a["margin_l"].get<int>();
				if (a.contains("margin_r")) d->Margin[1] = a["margin_r"].get<int>();
				if (a.contains("margin_v")) d->Margin[2] = a["margin_v"].get<int>();
				c->ass->Commit(_("MCP edit subtitle"), AssFile::COMMIT_DIAG_FULL);
				return ActionResult::Ok(DialogueToJson(*d, row).dump());
			});
		});

	gw.RegisterTool(
		{"batch_update_subtitles", "Atomically update multiple subtitle rows in a single undo transaction.",
		 R"({"type":"object","required":["updates"],"properties":{"description":{"type":"string"},"updates":{"type":"array","items":{"type":"object"}}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				if (!a.contains("updates") || !a["updates"].is_array()) {
					return ActionResult::Fail("updates array required", 400);
				}
				std::vector<AssDialogue *> rows;
				for (auto &d : c->ass->Events) rows.push_back(&d);
				int updated = 0;
				for (auto const& u : a["updates"]) {
					int const r = u.value("row", -1);
					if (r < 0 || static_cast<size_t>(r) >= rows.size()) continue;
					auto *d = rows[static_cast<size_t>(r)];
					if (u.contains("start_ms")) d->Start = u["start_ms"].get<int>();
					if (u.contains("end_ms")) d->End = u["end_ms"].get<int>();
					if (u.contains("text")) d->Text = u["text"].get<std::string>();
					if (u.contains("style")) d->Style = u["style"].get<std::string>();
					if (u.contains("actor")) d->Actor = u["actor"].get<std::string>();
					if (u.contains("effect")) d->Effect = u["effect"].get<std::string>();
					if (u.contains("layer")) d->Layer = u["layer"].get<int>();
					if (u.contains("comment")) d->Comment = u["comment"].get<bool>();
					++updated;
				}
				std::string const desc = a.value("description", std::string("MCP batch update"));
				c->ass->Commit(to_wx(desc), AssFile::COMMIT_DIAG_FULL);
				return ActionResult::Ok(json{{"ok", true}, {"updated", updated}}.dump());
			});
		});

	gw.RegisterTool(
		{"insert_subtitle", "Insert a new subtitle dialogue line at optional 0-based row index (default appends at end).",
		 R"({"type":"object","properties":{"row":{"type":"integer"},"start_ms":{"type":"integer"},"end_ms":{"type":"integer"},"text":{"type":"string"},"style":{"type":"string"},"actor":{"type":"string"},"layer":{"type":"integer"},"comment":{"type":"boolean"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				auto *d = new AssDialogue();
				d->Start = a.value("start_ms", 0);
				d->End = a.value("end_ms", 5000);
				d->Text = a.value("text", std::string{});
				d->Style = a.value("style", std::string("Default"));
				d->Actor = a.value("actor", std::string{});
				d->Layer = a.value("layer", 0);
				d->Comment = a.value("comment", false);

				int const row = a.value("row", -1);
				auto it = c->ass->Events.end();
				if (row >= 0 && static_cast<size_t>(row) < c->ass->Events.size()) {
					it = c->ass->Events.begin();
					std::advance(it, row);
				}
				c->ass->Events.insert(it, *d);
				c->ass->Commit(_("MCP insert subtitle"), AssFile::COMMIT_DIAG_ADDREM);
				return ActionResult::Ok(DialogueToJson(*d, d->Row).dump());
			});
		});

	gw.RegisterTool(
		{"delete_subtitles", "Delete subtitle lines by 0-based row indices safely (preserves at least 1 line).",
		 R"({"type":"object","required":["rows"],"properties":{"rows":{"type":"array","items":{"type":"integer"}}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				if (!a.contains("rows") || !a["rows"].is_array()) return ActionResult::Fail("rows array required", 400);
				std::set<int> to_del;
				for (auto const& v : a["rows"]) to_del.insert(v.get<int>());

				std::vector<AssDialogue *> keep;
				std::vector<AssDialogue *> drop;
				int idx = 0;
				for (auto &d : c->ass->Events) {
					if (to_del.contains(idx)) drop.push_back(&d);
					else keep.push_back(&d);
					++idx;
				}
				if (keep.empty()) return ActionResult::Fail("Cannot delete every subtitle line in script", 400);
				if (drop.empty()) return ActionResult::Ok(json{{"ok", true}, {"deleted", 0}}.dump());

				if (c->selectionController) {
					c->selectionController->SetSelectionAndActive({keep.front()}, keep.front());
				}
				for (auto *d : drop) {
					c->ass->Events.erase(c->ass->Events.iterator_to(*d));
					delete d;
				}
				c->ass->Commit(_("MCP delete subtitles"), AssFile::COMMIT_DIAG_ADDREM);
				return ActionResult::Ok(json{{"ok", true}, {"deleted", drop.size()}}.dump());
			});
		});

	gw.RegisterTool(
		{"set_selection", "Set active subtitle row and selected row indices.",
		 R"({"type":"object","required":["active_row"],"properties":{"active_row":{"type":"integer"},"selected_rows":{"type":"array","items":{"type":"integer"}}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				auto *act = FindLineByRow(*c->ass, a.value("active_row", 0));
				if (!act) return ActionResult::Fail("active_row out of range", 404);
				Selection sel;
				if (a.contains("selected_rows") && a["selected_rows"].is_array()) {
					for (auto const& v : a["selected_rows"]) {
						if (auto *d = FindLineByRow(*c->ass, v.get<int>())) sel.insert(d);
					}
				}
				if (sel.empty()) sel.insert(act);
				c->selectionController->SetSelectionAndActive(std::move(sel), act);
				return ActionResult::Ok(json{{"ok", true}, {"active_row", act->Row}}.dump());
			});
		});

	gw.RegisterTool(
		{"upsert_style", "Create or update an ASS style by name.",
		 R"({"type":"object","required":["name"],"properties":{"name":{"type":"string"},"font":{"type":"string"},"fontsize":{"type":"number"},"bold":{"type":"boolean"},"italic":{"type":"boolean"},"outline_w":{"type":"number"},"shadow_w":{"type":"number"},"alignment":{"type":"integer"},"margin_l":{"type":"integer"},"margin_r":{"type":"integer"},"margin_v":{"type":"integer"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::string const name = a.value("name", std::string{});
				if (name.empty()) return ActionResult::Fail("Style name required", 400);
				auto *st = c->ass->GetStyle(name);
				if (!st) {
					st = new AssStyle();
					st->name = name;
					c->ass->Styles.push_back(*st);
				}
				if (a.contains("font")) st->font = a["font"].get<std::string>();
				if (a.contains("fontsize")) st->fontsize = a["fontsize"].get<double>();
				if (a.contains("bold")) st->bold = a["bold"].get<bool>();
				if (a.contains("italic")) st->italic = a["italic"].get<bool>();
				if (a.contains("outline_w")) st->outline_w = a["outline_w"].get<double>();
				if (a.contains("shadow_w")) st->shadow_w = a["shadow_w"].get<double>();
				if (a.contains("alignment")) st->alignment = std::clamp(a["alignment"].get<int>(), 1, 9);
				if (a.contains("margin_l")) st->Margin[0] = a["margin_l"].get<int>();
				if (a.contains("margin_r")) st->Margin[1] = a["margin_r"].get<int>();
				if (a.contains("margin_v")) st->Margin[2] = a["margin_v"].get<int>();
				st->UpdateData();
				c->ass->Commit(_("MCP upsert style"), AssFile::COMMIT_STYLES);
				return ActionResult::Ok(StyleToJson(*st).dump());
			});
		});

	gw.RegisterTool(
		{"set_script_info", "Set a [Script Info] key/value entry.",
		 R"({"type":"object","required":["key","value"],"properties":{"key":{"type":"string"},"value":{"type":"string"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::string const k = a.value("key", std::string{});
				std::string const v = a.value("value", std::string{});
				if (k.empty()) return ActionResult::Fail("key required", 400);
				c->ass->SetScriptInfo(k, v);
				c->ass->Commit(_("MCP edit script info"), AssFile::COMMIT_SCRIPTINFO);
				return ActionResult::Ok(json{{"ok", true}, {"key", k}, {"value", v}}.dump());
			});
		});

	gw.RegisterTool(
		{"seek_frame", "Seek video playback cursor to a frame number or millisecond timestamp.",
		 R"({"type":"object","properties":{"frame":{"type":"integer"},"time_ms":{"type":"integer"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				if (!c->project->VideoProvider()) return ActionResult::Fail("No video loaded", 400);
				if (a.contains("frame")) c->videoController->JumpToFrame(a["frame"].get<int>());
				else if (a.contains("time_ms")) c->videoController->JumpToTime(a["time_ms"].get<int>());
				else return ActionResult::Fail("Provide frame or time_ms", 400);
				return ActionResult::Ok(json{{"ok", true}, {"current_frame", c->videoController->GetFrameN()}}.dump());
			});
		});

	gw.RegisterTool(
		{"set_virtual_padding", "Configure Hibiki virtual black-bar padding mode (none/auto_16x9/auto_4x3/auto_239/custom) and coordinate mode.",
		 R"({"type":"object","properties":{"mode":{"type":"string"},"coord_mode":{"type":"string"},"top":{"type":"integer"},"bottom":{"type":"integer"},"left":{"type":"integer"},"right":{"type":"integer"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				VirtualPaddingSpec spec = c->videoController->GetVirtualPadding();
				if (a.contains("mode")) {
					std::string const m = a["mode"].get<std::string>();
					if (m == "auto_16x9") spec.mode = PaddingMode::Auto16x9;
					else if (m == "auto_4x3") spec.mode = PaddingMode::Auto4x3;
					else if (m == "auto_239") spec.mode = PaddingMode::Auto239;
					else if (m == "custom") spec.mode = PaddingMode::Custom;
					else spec.mode = PaddingMode::None;
				}
				if (a.contains("coord_mode")) {
					spec.coord_mode = (a["coord_mode"].get<std::string>() == "margin")
						? PaddingCoordMode::MarginPreserving
						: PaddingCoordMode::ExpandedCanvas;
				}
				if (a.contains("top")) spec.top = std::max(0, a["top"].get<int>());
				if (a.contains("bottom")) spec.bottom = std::max(0, a["bottom"].get<int>());
				if (a.contains("left")) spec.left = std::max(0, a["left"].get<int>());
				if (a.contains("right")) spec.right = std::max(0, a["right"].get<int>());
				c->videoController->SetVirtualPadding(spec);
				return ActionResult::Ok(json{{"ok", true}, {"spec", SerializePaddingSpec(spec)}}.dump());
			});
		});

	gw.RegisterTool(
		{"set_audio_monitor", "Configure Hibiki audio speed (0.5..2.0), channel mode (stereo/center_fc/diff_lr/left/right), vocal filter, spectrum scale, and waveform overlay.",
		 R"({"type":"object","properties":{"playback_speed":{"type":"number"},"channel_mode":{"type":"string"},"vocal_filter_mode":{"type":"integer"},"spectrum_scale":{"type":"string"},"waveform_overlay":{"type":"boolean"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *) {
				if (a.contains("playback_speed")) {
					OPT_SET("Hibiki/Audio/Playback Speed")->SetDouble(std::clamp(a["playback_speed"].get<double>(), 0.5, 2.0));
				}
				if (a.contains("channel_mode")) {
					OPT_SET("Hibiki/Audio/Channel Mode")->SetString(a["channel_mode"].get<std::string>());
				}
				if (a.contains("vocal_filter_mode")) {
					int const fm = std::clamp(a["vocal_filter_mode"].get<int>(), 0, 2);
					OPT_SET("Hibiki/Audio/Vocal Filter Mode")->SetInt(fm);
					OPT_SET("Hibiki/Audio/Vocal Filter")->SetBool(fm == 2);
				}
				if (a.contains("spectrum_scale")) {
					OPT_SET("Hibiki/Audio/Spectrum Scale")->SetString(a["spectrum_scale"].get<std::string>());
				}
				if (a.contains("waveform_overlay")) {
					OPT_SET("Hibiki/Audio/Waveform Overlay")->SetBool(a["waveform_overlay"].get<bool>());
				}
				return ActionResult::Ok(json{{"ok", true}}.dump());
			});
		});

	gw.RegisterTool(
		{"set_keyframes", "Replace the project's scene-cut keyframes list (sorted & deduplicated).",
		 R"({"type":"object","required":["keyframes"],"properties":{"keyframes":{"type":"array","items":{"type":"integer"}}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::vector<int> kfs;
				for (auto const& v : a["keyframes"]) kfs.push_back(v.get<int>());
				c->project->SetKeyframes(std::move(kfs));
				return ActionResult::Ok(json{{"ok", true}, {"count", c->project->Keyframes().size()}}.dump());
			});
		});

	gw.RegisterTool(
		{"detect_scene_cuts", "Run built-in fast FFmpeg scene-cut detection on the open video and optionally load keyframes into the timeline.",
		 R"({"type":"object","properties":{"threshold":{"type":"number"},"min_scene_frames":{"type":"integer"},"apply":{"type":"boolean"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			std::string video_path;
			auto r = RunOnMainThreadSync([&](agi::Context *c) {
				if (c->project->VideoName().empty()) return ActionResult::Fail("No video loaded", 400);
				video_path = c->project->VideoName().string();
				return ActionResult::Ok("{}");
			});
			if (!r.ok) return r;

			SceneDetectConfig cfg{};
			if (a.contains("threshold")) cfg.score_threshold = std::clamp(a["threshold"].get<double>(), 0.1, 0.9);
			if (a.contains("min_scene_frames")) cfg.min_scene_len_frames = std::max(1, a["min_scene_frames"].get<int>());

			auto cuts = DetectSceneCutsFFmpeg(video_path, cfg);
			if (a.value("apply", true)) {
				RunOnMainThreadSync([&](agi::Context *c) {
					c->project->SetKeyframes(cuts);
					return ActionResult::Ok("{}");
				});
			}
			return ActionResult::Ok(json{{"ok", true}, {"count", cuts.size()}, {"keyframes", cuts}}.dump());
		});

	gw.RegisterTool(
		{"smart_onset_snap", "Run Audio Onset + keyframe snapping on the given subtitle rows (or current selection).",
		 R"({"type":"object","properties":{"rows":{"type":"array","items":{"type":"integer"}}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				auto *ap = c->project->AudioProvider();
				if (!ap) return ActionResult::Fail("No audio loaded", 400);

				std::vector<AssDialogue *> targets;
				if (a.contains("rows") && a["rows"].is_array()) {
					for (auto const& v : a["rows"]) {
						if (auto *d = FindLineByRow(*c->ass, v.get<int>())) targets.push_back(d);
					}
				} else if (c->selectionController) {
					targets = c->selectionController->GetSortedSelection();
				}

				int const sr = ap->GetSampleRate();
				int const ch = ap->GetChannels();
				auto const& tc = c->project->Timecodes();
				std::vector<int> kf_ms;
				if (tc.IsLoaded()) {
					for (int kf : c->project->Keyframes()) kf_ms.push_back(tc.TimeAtFrame(kf, agi::vfr::START));
				}
				auto const ch_mode = ParseAudioChannelMode(OPT_GET("Hibiki/Audio/Channel Mode")->GetString());
				OnsetSnapConfig cfg{};

				int snapped = 0;
				std::vector<int16_t> raw, mono;
				for (auto *line : targets) {
					int const w0 = std::max(0, static_cast<int>(line->Start) - cfg.search_window_ms - 250);
					int const w1 = static_cast<int>(line->End) + cfg.search_window_ms + 350;
					int64_t const s0 = static_cast<int64_t>(w0) * sr / 1000;
					int64_t const s1 = std::min<int64_t>(ap->GetNumSampleFrames(), static_cast<int64_t>(w1) * sr / 1000);
					if (s1 <= s0) continue;
					size_t const n = static_cast<size_t>(s1 - s0);
					raw.resize(n * static_cast<size_t>(ch));
					mono.resize(n);
					ap->GetAudio(raw.data(), s0, static_cast<int64_t>(n));
					MixInterleavedS16ToMono(raw.data(), ch, n, ch_mode, mono.data());

					auto const res = DetectVocalSpeechBounds(mono.data(), n, sr, w0, line->Start, line->End, cfg);
					if (res.found) {
						int ns = SnapToNearestKeyframeMs(res.onset_ms, kf_ms, cfg.keyframe_snap_ms);
						int ne = SnapToNearestKeyframeMs(res.offset_ms, kf_ms, cfg.keyframe_snap_ms);
						if (ne - ns < cfg.min_duration_ms) ne = ns + cfg.min_duration_ms;
						line->Start = ns;
						line->End = ne;
						++snapped;
					}
				}
				if (snapped > 0) c->ass->Commit(_("MCP smart onset snap"), AssFile::COMMIT_DIAG_TIME);
				return ActionResult::Ok(json{{"ok", true}, {"snapped", snapped}}.dump());
			});
		});

	gw.RegisterTool(
		{"solve_free_transform", "Solve ASS tags (pos/org/fscx/fscy/frz/frx/fry/fax) from a target 4-point quad [UL,UR,LR,LL] and optionally apply to a subtitle row.",
		 R"({"type":"object","required":["quad"],"properties":{"quad":{"type":"array"},"width":{"type":"number"},"height":{"type":"number"},"align":{"type":"integer"},"row":{"type":"integer"},"apply":{"type":"boolean"},"use_nofax":{"type":"boolean"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			if (!a.contains("quad") || !a["quad"].is_array() || a["quad"].size() != 4) {
				return ActionResult::Fail("quad must be 4 [x,y] points [UL,UR,LR,LL]", 400);
			}
			Quad2d q{};
			for (int i = 0; i < 4; ++i) {
				q[i] = {a["quad"][i][0].get<double>(), a["quad"][i][1].get<double>()};
			}
			int const align = std::clamp(a.value("align", 5), 1, 9);
			auto const b = MakeLocalBoundsForAlignment(a.value("width", 200.0), a.value("height", 60.0), align);
			auto const solved = SolveAssParamsFromQuad(
				q, b, align, 312.5,
				a.value("use_nofax", false) ? OrgSolveMode::MinimizeFax : OrgSolveMode::QuadCenter);
			if (!solved) return ActionResult::Fail("Degenerate quad could not be decomposed", 422);

			if (a.value("apply", false)) {
				auto r = RunOnMainThreadSync([&](agi::Context *c) {
					auto *line = a.contains("row") ? FindLineByRow(*c->ass, a["row"].get<int>()) : c->selectionController->GetActiveLine();
					if (!line) return ActionResult::Fail("Target row not found", 404);
					ApplyTransformTagsToLine(*line, c->ass->GetStyle(line->Style), *solved, solved->has_org);
					c->ass->Commit(_("MCP free transform"), AssFile::COMMIT_DIAG_TEXT);
					return ActionResult::Ok("{}");
				});
				if (!r.ok) return r;
			}

			return ActionResult::Ok(json{
				{"ok", true},
				{"pos", {solved->pos.x, solved->pos.y}},
				{"org", {solved->org.x, solved->org.y}},
				{"fscx", solved->fscx}, {"fscy", solved->fscy},
				{"frz", solved->frz}, {"frx", solved->frx}, {"fry", solved->fry},
				{"fax", solved->fax},
			}.dump());
		});

	gw.RegisterTool(
		{"apply_mocha_track", "Apply Mocha Pro / AE Keyframe Data (raw text or structured frames) onto a subtitle row.",
		 R"({"type":"object","properties":{"row":{"type":"integer"},"raw_ae_data":{"type":"string"},"mode":{"type":"string"},"frames":{"type":"array"},"frame_offset":{"type":"integer"},"reference_frame":{"type":"integer"},"relative_mode":{"type":"boolean"},"bake_vector":{"type":"boolean"}}})",
		 PermissionTier::EditSubtitles},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				return ApplyTrackPayloadOnMain(c, a, false);
			});
		});

	gw.RegisterTool(
		{"export_ae_track", "Export specified (or selected) frame-by-frame subtitle rows as Adobe After Effects 6.0 Keyframe Data text.",
		 R"({"type":"object","properties":{"rows":{"type":"array","items":{"type":"integer"}}}})",
		 PermissionTier::ReadOnly},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::vector<AssDialogue *> lines;
				if (a.contains("rows") && a["rows"].is_array()) {
					for (auto const& v : a["rows"]) {
						if (auto *d = FindLineByRow(*c->ass, v.get<int>())) lines.push_back(d);
					}
				} else if (c->selectionController) {
					lines = c->selectionController->GetSortedSelection();
				}
				if (lines.empty()) return ActionResult::Fail("No lines to export", 400);

				int res_x = 1920, res_y = 1080;
				c->ass->GetResolution(res_x, res_y);
				auto const& tc = c->project->Timecodes();
				double const fps = tc.IsLoaded() ? tc.FPS() : 23.976;
				std::vector<SolvedTrackFrame> frames;
				int first_f = 0;
				for (size_t i = 0; i < lines.size(); ++i) {
					SolvedTrackFrame sf{};
					sf.video_frame = tc.IsLoaded()
						? tc.FrameAtTime(lines[i]->Start, agi::vfr::START)
						: static_cast<int>(std::llround(lines[i]->Start * fps / 1000.0));
					if (i == 0) first_f = sf.video_frame;
					sf.params = ExtractTransformFromLine(*lines[i], c->ass->GetStyle(lines[i]->Style), res_x, res_y);
					frames.push_back(sf);
				}
				return ActionResult::Ok(json{
					{"ok", true},
					{"frame_count", frames.size()},
					{"ae_keyframe_data", ExportAssTrackToAeKeyframeData(frames, fps, res_x, res_y, first_f)},
				}.dump());
			});
		});

	// --- FILES & COMMANDS TOOLS (30..35, Require Allow Files And Commands) ---
	gw.RegisterTool(
		{"open_subtitles", "Open a subtitle file (.ass/.srt) non-interactively without charset or linked-file popups.",
		 R"({"type":"object","required":["path"],"properties":{"path":{"type":"string"},"encoding":{"type":"string"}}})",
		 PermissionTier::FilesAndCommands},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::string const path_str = a.value("path", std::string{});
				if (path_str.empty()) return ActionResult::Fail("path required", 400);
				agi::fs::path const p(path_str);
				if (!agi::fs::FileExists(p)) return ActionResult::Fail("Subtitle file not found: " + path_str, 404);
				std::string enc = a.value("encoding", std::string("UTF-8"));
				c->subsController->Load(p, enc.c_str());
				return ActionResult::Ok(BuildProjectStateJson(c).dump());
			});
		});

	gw.RegisterTool(
		{"save_subtitles", "Save active subtitles non-interactively to current path or explicit target path.",
		 R"({"type":"object","properties":{"path":{"type":"string"},"encoding":{"type":"string"}}})",
		 PermissionTier::FilesAndCommands},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				agi::fs::path p = a.contains("path") && !a["path"].get<std::string>().empty()
					? agi::fs::path(a["path"].get<std::string>())
					: c->subsController->Filename();
				if (p.empty()) return ActionResult::Fail("No filename set; provide explicit path", 400);
				std::string const enc = a.value("encoding", std::string("UTF-8"));
				c->subsController->Save(p, enc.c_str());
				return ActionResult::Ok(json{{"ok", true}, {"saved_path", p.string()}}.dump());
			});
		});

	gw.RegisterTool(
		{"open_video", "Load a video file silently without modal progress or property-mismatch dialogs.",
		 R"({"type":"object","required":["path"],"properties":{"path":{"type":"string"}}})",
		 PermissionTier::FilesAndCommands},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *c) {
				std::string const path_str = a.value("path", std::string{});
				if (path_str.empty()) return ActionResult::Fail("path required", 400);
				std::string err;
				if (!c->project->LoadVideoSilent(agi::fs::path(path_str), err)) {
					return ActionResult::Fail(err.empty() ? "Failed to open video" : err, 500);
				}
				return ActionResult::Ok(BuildProjectStateJson(c).dump());
			}, 60000);
		});

	gw.RegisterTool(
		{"close_video", "Close the currently open video.",
		 R"({"type":"object","properties":{}})", PermissionTier::FilesAndCommands},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				c->project->CloseVideo();
				return ActionResult::Ok(json{{"ok", true}}.dump());
			});
		});

	gw.RegisterTool(
		{"set_subtitle_provider", "Hot-switch active subtitle rendering engine (e.g. libass / CSRI).",
		 R"({"type":"object","required":["provider"],"properties":{"provider":{"type":"string"}}})",
		 PermissionTier::FilesAndCommands},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			return RunOnMainThreadSync([a](agi::Context *) {
				std::string const prov = a.value("provider", std::string{});
				if (prov.empty()) return ActionResult::Fail("provider name required", 400);
				OPT_SET("Subtitle/Provider")->SetString(prov);
				return ActionResult::Ok(json{{"ok", true}, {"provider", prov}}.dump());
			});
		});

	gw.RegisterTool(
		{"run_command", "Invoke a non-modal Aegisub or Hibiki builtin command by name.",
		 R"({"type":"object","required":["name"],"properties":{"name":{"type":"string"}}})",
		 PermissionTier::FilesAndCommands},
		[](std::string_view args_s) {
			auto a = ParseArgs(args_s);
			std::string const name = a.value("name", std::string{});
			if (name.empty()) return ActionResult::Fail("command name required", 400);
			if (kBlockedModalCommands.contains(name)) {
				return ActionResult::Fail("Command '" + name + "' opens a modal UI dialog and is blocked in MCP mode", 403);
			}
			return RunOnMainThreadSync([name](agi::Context *c) {
				cmd::call(name, c);
				return ActionResult::Ok(json{{"ok", true}, {"executed", name}}.dump());
			});
		});

	// --- MCP RESOURCES (5) ---
	gw.RegisterResource(
		{"hibiki://project/state", "Project State", "Live Aegisub-Hibiki project metadata and active media state", "application/json"},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				return ActionResult::Ok(BuildProjectStateJson(c).dump(2));
			});
		});

	gw.RegisterResource(
		{"hibiki://subtitles/summary", "Subtitles Summary", "Overview of the first 200 subtitle lines in the active script", "application/json"},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				json arr = json::array();
				int r = 0;
				for (auto const& d : c->ass->Events) {
					if (r >= 200) break;
					arr.push_back(DialogueToJson(d, r++));
				}
				return ActionResult::Ok(json{{"total", c->ass->Events.size()}, {"lines", std::move(arr)}}.dump(2));
			});
		});

	gw.RegisterResource(
		{"hibiki://styles", "ASS Styles", "All styles defined in the active script", "application/json"},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				json arr = json::array();
				for (auto const& s : c->ass->Styles) arr.push_back(StyleToJson(s));
				return ActionResult::Ok(arr.dump(2));
			});
		});

	gw.RegisterResource(
		{"hibiki://keyframes", "Scene Keyframes", "Current timeline scene-cut keyframes", "application/json"},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				return ActionResult::Ok(json{{"keyframes", c->project->Keyframes()}}.dump(2));
			});
		});

	gw.RegisterResource(
		{"hibiki://instances", "Active Hibiki Instances", "All running Aegisub-Hibiki instances on this machine", "application/json"},
		[](std::string_view) {
			return RunOnMainThreadSync([](agi::Context *c) {
				auto const state_dir = std::filesystem::path(c->path->Decode("?state").string());
				json arr = json::array();
				for (auto const& r : ListLiveInstances(state_dir)) {
					arr.push_back({{"pid", r.pid}, {"instance_id", r.instance_id}, {"port", r.port}, {"http_url", r.http_url}});
				}
				return ActionResult::Ok(arr.dump(2));
			});
		});

	// --- HIBIKI BRIDGE v1 REST HANDLER (AE / BAE / Mocha Pro / Blender) ---
	gw.SetBridgeHandler([](std::string_view method, std::string_view path, std::string_view body_str) -> ActionResult {
		if (method == "GET" && (path == "/bridge/v1/health" || path == "/bridge/v1/project")) {
			return RunOnMainThreadSync([](agi::Context *c) {
				return ActionResult::Ok(BuildProjectStateJson(c).dump());
			});
		}

		if (method == "GET" && path == "/bridge/v1/subtitles") {
			return RunOnMainThreadSync([](agi::Context *c) {
				json lines = json::array();
				if (c->selectionController && !c->selectionController->GetSelectedSet().empty()) {
					for (auto *d : c->selectionController->GetSortedSelection()) {
						lines.push_back(DialogueToJson(*d, d->Row));
					}
				} else {
					int row = 0;
					for (auto const& d : c->ass->Events) {
						lines.push_back(DialogueToJson(d, row++));
					}
				}
				return ActionResult::Ok(json{{"ok", true}, {"lines", std::move(lines)}}.dump());
			});
		}

		if (method == "POST" && path == "/bridge/v1/seek") {
			auto body = ParseArgs(body_str);
			return RunOnMainThreadSync([body](agi::Context *c) {
				if (!c->project->VideoProvider()) return ActionResult::Fail("No video loaded", 400);
				if (body.contains("frame")) c->videoController->JumpToFrame(body["frame"].get<int>());
				else if (body.contains("time_ms")) c->videoController->JumpToTime(body["time_ms"].get<int>());
				return ActionResult::Ok(json{{"ok", true}, {"current_frame", c->videoController->GetFrameN()}}.dump());
			});
		}

		if (method == "POST" && (path == "/bridge/v1/track/apply" || path == "/bridge/v1/camera/project")) {
			bool const is_cam = (path == "/bridge/v1/camera/project");
			auto body = ParseArgs(body_str);
			return RunOnMainThreadSync([body, is_cam](agi::Context *c) {
				bool const allow_edit = OPT_GET("Hibiki/MCP/Allow Edit")->GetBool() ||
				                        OPT_GET("Hibiki/MCP/Allow Files And Commands")->GetBool() ||
				                        OPT_GET("Hibiki/Bridge/Enabled")->GetBool();
				if (!allow_edit) return ActionResult::Fail("Bridge write permission disabled", 403);
				return ApplyTrackPayloadOnMain(c, body, is_cam);
			});
		}

		if (method == "POST" && path == "/bridge/v1/subtitles/upsert") {
			auto body = ParseArgs(body_str);
			return RunOnMainThreadSync([body](agi::Context *c) {
				if (!body.contains("lines") || !body["lines"].is_array()) {
					return ActionResult::Fail("lines array required", 400);
				}
				int upserted = 0;
				for (auto const& item : body["lines"]) {
					int const row = item.value("row", -1);
					AssDialogue *d = row >= 0 ? FindLineByRow(*c->ass, row) : nullptr;
					if (!d) {
						d = new AssDialogue();
						c->ass->Events.push_back(*d);
					}
					if (item.contains("start_ms")) d->Start = item["start_ms"].get<int>();
					if (item.contains("end_ms")) d->End = item["end_ms"].get<int>();
					if (item.contains("text")) d->Text = item["text"].get<std::string>();
					if (item.contains("style")) d->Style = item["style"].get<std::string>();
					if (item.contains("actor")) d->Actor = item["actor"].get<std::string>();
					if (item.contains("comment")) d->Comment = item["comment"].get<bool>();
					++upserted;
				}
				std::string const desc = body.value("commit_description", std::string("Hibiki Bridge Upsert"));
				c->ass->Commit(to_wx(desc), AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
				return ActionResult::Ok(json{{"ok", true}, {"upserted", upserted}}.dump());
			});
		}

		return ActionResult::Fail("Unknown Bridge v1 endpoint: " + std::string(path), 404);
	});
}

// ---------------------------------------------------------------------------
// GUI Commands for MCP & Bridge Control
// ---------------------------------------------------------------------------

struct hibiki_mcp_toggle final : public cmd::Command {
	CMD_NAME("hibiki/service/mcp/toggle")
	STR_MENU("Enable &MCP Server")
	STR_DISP("Toggle Native MCP Server")
	STR_HELP("Start or stop the local Aegisub-Hibiki MCP server (127.0.0.1 HTTP + Named Pipe)")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/MCP/Enabled")->GetBool();
	}

	void operator()(agi::Context *c) override {
		auto *opt = OPT_SET("Hibiki/MCP/Enabled");
		opt->SetBool(!opt->GetBool());
		RefreshServiceHostFromOptions(c);
	}
};

struct hibiki_mcp_allow_edit_toggle final : public cmd::Command {
	CMD_NAME("hibiki/service/mcp/allow_edit/toggle")
	STR_MENU("Allow &Editing Subtitles")
	STR_DISP("MCP Allow Editing")
	STR_HELP("Permit connected MCP agents to modify subtitle lines, styles, keyframes, and tracking")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/MCP/Allow Edit")->GetBool();
	}

	void operator()(agi::Context *) override {
		auto *opt = OPT_SET("Hibiki/MCP/Allow Edit");
		opt->SetBool(!opt->GetBool());
	}
};

struct hibiki_mcp_allow_files_toggle final : public cmd::Command {
	CMD_NAME("hibiki/service/mcp/allow_files/toggle")
	STR_MENU("Allow &Files && Commands")
	STR_DISP("MCP Allow Files & Commands")
	STR_HELP("Permit connected MCP agents to open/save files and invoke non-modal commands")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/MCP/Allow Files And Commands")->GetBool();
	}

	void operator()(agi::Context *) override {
		auto *opt = OPT_SET("Hibiki/MCP/Allow Files And Commands");
		opt->SetBool(!opt->GetBool());
	}
};

struct hibiki_bridge_toggle final : public cmd::Command {
	CMD_NAME("hibiki/service/bridge/toggle")
	STR_MENU("Enable &Bridge Gateway")
	STR_DISP("Toggle Bridge v1")
	STR_HELP("Start or stop the local Hibiki Bridge v1 REST gateway for AE, BAE, Mocha Pro, and Blender")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Bridge/Enabled")->GetBool();
	}

	void operator()(agi::Context *c) override {
		auto *opt = OPT_SET("Hibiki/Bridge/Enabled");
		opt->SetBool(!opt->GetBool());
		RefreshServiceHostFromOptions(c);
	}
};

struct hibiki_mcp_copy_config final : public cmd::Command {
	CMD_NAME("hibiki/service/mcp/copy_config")
	STR_MENU("Copy MCP &Config JSON")
	STR_DISP("Copy MCP Client Config")
	STR_HELP("Copy ready-to-paste MCP server JSON snippet (stdio & HTTP + Bearer Token) to clipboard")

	void operator()(agi::Context *c) override {
		std::lock_guard lock(g_host_mutex);
		std::string const exe = wxStandardPaths::Get().GetExecutablePath().ToStdString();
		if (g_gateway && g_gateway->IsRunning()) {
			SetClipboard(g_gateway->BuildMcpClientConfigJson(exe));
		} else {
			ServiceGateway tmp;
			std::filesystem::path const state_dir(c->path->Decode("?state").string());
			std::string const tok = LoadOrCreateBearerToken(state_dir);
			json j = {
				{"mcpServers", {
					{"aegisub-hibiki", {
						{"command", exe},
						{"args", json::array({"--mcp-stdio"})}
					}}
				}}
			};
			SetClipboard(j.dump(2));
			(void)tok;
		}
		LOG_I("hibiki/mcp") << "Copied MCP client configuration JSON to clipboard.";
	}
};

struct hibiki_service_status final : public cmd::Command {
	CMD_NAME("hibiki/service/status")
	STR_MENU("Service &Status...")
	STR_DISP("Hibiki Service Status")
	STR_HELP("Show active instance ID, port, Named Pipe, registered MCP tools, and permission levels")

	void operator()(agi::Context *c) override {
		wxString msg;
		{
			std::lock_guard lock(g_host_mutex);
			if (g_gateway && g_gateway->IsRunning()) {
				wxString const on_str = _("ON");
				wxString const off_str = _("OFF");
				msg = wxString::Format(
					_("Status: Running\nInstance ID: %s\nHTTP URL: %s\nNamed Pipe: %s\nRegistered MCP Tools: %zu\nAllow Edit: %s\nAllow Files/Commands: %s"),
					to_wx(g_gateway->InstanceId()),
					to_wx(g_gateway->HttpBaseUrl()),
					to_wx(g_gateway->PipeName()),
					g_gateway->ToolCount(),
					OPT_GET("Hibiki/MCP/Allow Edit")->GetBool() ? on_str : off_str,
					OPT_GET("Hibiki/MCP/Allow Files And Commands")->GetBool() ? on_str : off_str);
			} else {
				msg = _("Status: Stopped (Enable Native MCP Server or Bridge v1 in View -> Hibiki MCP & Bridge Service)");
			}
		}
		wxMessageBox(msg, _("Aegisub-Hibiki MCP & Bridge"), wxOK | wxICON_INFORMATION, c->parent);
	}
};

} // namespace

void AttachServiceHost(agi::Context *context, ServiceCliOverrides const& cli) {
	std::lock_guard lock(g_host_mutex);
	g_shutting_down.store(false, std::memory_order_release);
	g_active_context = context;
	g_cli_overrides = cli;

	if (!g_gateway) {
		g_gateway = std::make_unique<ServiceGateway>();
		RegisterAllToolsAndBridge(*g_gateway);
	}

	if (context && context->hibiki) {
		context->hibiki->RegisterShutdownHook([]() {
			ShutdownServiceHost();
		});
	}

	bool const mcp_on = cli.force_enable_mcp || OPT_GET("Hibiki/MCP/Enabled")->GetBool();
	bool const bridge_on = cli.force_enable_bridge || OPT_GET("Hibiki/Bridge/Enabled")->GetBool();
	if (mcp_on || bridge_on) {
		std::filesystem::path const state_dir(context->path->Decode("?state").string());
		uint16_t const pref_port = cli.port_override
			? cli.port_override
			: static_cast<uint16_t>(std::clamp<int64_t>(OPT_GET("Hibiki/MCP/Port")->GetInt(), 1024, 65535));
		std::string const opt_tok = OPT_GET("Hibiki/MCP/Token")->GetString();
		if (g_gateway->Start(state_dir, pref_port, opt_tok, mcp_on, bridge_on)) {
			LOG_I("hibiki/service") << "Gateway started at " << g_gateway->HttpBaseUrl()
				<< " pipe=" << g_gateway->PipeName()
				<< " tools=" << g_gateway->ToolCount();
		} else {
			LOG_E("hibiki/service") << "Failed to start Hibiki ServiceGateway";
		}
	}
}

void RefreshServiceHostFromOptions(agi::Context *context) {
	std::lock_guard lock(g_host_mutex);
	if (!context) context = g_active_context;
	if (!context) return;

	if (!g_gateway) {
		g_gateway = std::make_unique<ServiceGateway>();
		RegisterAllToolsAndBridge(*g_gateway);
	}

	bool const mcp_on = g_cli_overrides.force_enable_mcp || OPT_GET("Hibiki/MCP/Enabled")->GetBool();
	bool const bridge_on = g_cli_overrides.force_enable_bridge || OPT_GET("Hibiki/Bridge/Enabled")->GetBool();
	if (!mcp_on && !bridge_on) {
		g_gateway->Stop();
		LOG_I("hibiki/service") << "Gateway stopped.";
		return;
	}

	std::filesystem::path const state_dir(context->path->Decode("?state").string());
	uint16_t const pref_port = g_cli_overrides.port_override
		? g_cli_overrides.port_override
		: static_cast<uint16_t>(std::clamp<int64_t>(OPT_GET("Hibiki/MCP/Port")->GetInt(), 1024, 65535));
	std::string const opt_tok = OPT_GET("Hibiki/MCP/Token")->GetString();
	if (g_gateway->Start(state_dir, pref_port, opt_tok, mcp_on, bridge_on)) {
		LOG_I("hibiki/service") << "Gateway listening on " << g_gateway->HttpBaseUrl();
	}
}

void ShutdownServiceHost() {
	g_shutting_down.store(true, std::memory_order_release);
	std::unique_ptr<ServiceGateway> to_stop;
	{
		std::lock_guard lock(g_host_mutex);
		g_active_context = nullptr;
		to_stop = std::move(g_gateway);
	}
	if (to_stop) {
		to_stop->Stop();
	}
}

uint16_t GetActiveServicePort() {
	std::lock_guard lock(g_host_mutex);
	return (g_gateway && g_gateway->IsRunning()) ? g_gateway->BoundPort() : 0;
}

void InitServiceCommands() {
	cmd::reg(std::make_unique<hibiki_mcp_toggle>());
	cmd::reg(std::make_unique<hibiki_mcp_allow_edit_toggle>());
	cmd::reg(std::make_unique<hibiki_mcp_allow_files_toggle>());
	cmd::reg(std::make_unique<hibiki_bridge_toggle>());
	cmd::reg(std::make_unique<hibiki_mcp_copy_config>());
	cmd::reg(std::make_unique<hibiki_service_status>());
}

} // namespace hibiki
