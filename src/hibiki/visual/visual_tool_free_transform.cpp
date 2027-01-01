// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/visual_tool_free_transform.h"
#include "hibiki/visual_icons.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_override.h"
#include "ass_style.h"
#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "video_display.h"

#include <libaegisub/format.h>
#include <libaegisub/util.h>

#include <wx/bmpbndl.h>
#include <wx/bmpbuttn.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/statline.h>
#include <wx/toolbar.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

namespace hibiki {

namespace {

constexpr int kFreeTransformBtnBase = 1500;
constexpr int kBtnModeArch    = kFreeTransformBtnBase + 0;
constexpr int kBtnModeWarp    = kFreeTransformBtnBase + 1;
constexpr int kBtnModeDistort = kFreeTransformBtnBase + 2;
constexpr int kBtnModeFree    = kFreeTransformBtnBase + 3;
constexpr int kBtnFlipH       = kFreeTransformBtnBase + 5;
constexpr int kBtnFlipV       = kFreeTransformBtnBase + 6;
constexpr int kBtnReset       = kFreeTransformBtnBase + 7;

constexpr double kDefaultScreenZ = 312.5;
constexpr double kHandleHitRadiusPx = 10.5;
constexpr double kMidArchHitRadiusPx = 13.0;
constexpr double kPivotHitRadiusPx = 11.5;

inline Vec2d Sub(Vec2d a, Vec2d b) noexcept { return {a.x - b.x, a.y - b.y}; }
inline Vec2d Add(Vec2d a, Vec2d b) noexcept { return {a.x + b.x, a.y + b.y}; }
inline Vec2d Mul(Vec2d a, double s) noexcept { return {a.x * s, a.y * s}; }
inline double Dist(Vec2d a, Vec2d b) noexcept { return std::hypot(a.x - b.x, a.y - b.y); }
inline double Cross2(Vec2d a, Vec2d b) noexcept { return a.x * b.y - a.y * b.x; }

bool PointInQuad(Vec2d p, Quad2d const& q) noexcept {
	int pos = 0, neg = 0;
	for (int i = 0; i < 4; ++i) {
		Vec2d const e = Sub(q[(i + 1) % 4], q[i]);
		Vec2d const v = Sub(p, q[i]);
		double const c = Cross2(e, v);
		if (c > 0.0) ++pos;
		else if (c < 0.0) ++neg;
	}
	return (pos == 0 || neg == 0);
}

std::string FormatTagVal(double v, int prec) {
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

wxBitmapBundle MakeSubToolIconBundle(int size, char const* kind) {
	return MakeNativeStyleVisualIconBundle(size, kind);
}

std::string CollectPreservedAppearanceTags(AssDialogue &line) {
	auto blocks = line.ParseTags();
	std::string out;
	auto is_geometry_tag = [](std::string const& name) {
		for (auto const* k : {
			"\\pos", "\\move", "\\org", "\\an", "\\a",
			"\\fscx", "\\fscy", "\\fr", "\\frz", "\\frx", "\\fry", "\\fax", "\\fay",
			"\\fn", "\\fs", "\\fsp", "\\b", "\\i", "\\u", "\\s", "\\p", "\\pbo"
		}) {
			if (name == k) return true;
		}
		return false;
	};
	for (auto const& blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto const* ovr = static_cast<AssDialogueBlockOverride const*>(blk.get());
		for (auto const& tag : ovr->Tags) {
			if (!is_geometry_tag(tag.Name)) {
				out += static_cast<std::string>(tag);
			}
		}
		break;
	}
	return out;
}

TextOutlineStyle BuildOutlineStyleForLine(AssDialogue &line, AssStyle const* style) {
	TextOutlineStyle os{};
	if (style) {
		os.font_name = style->font;
		os.font_size = style->fontsize;
		os.bold = style->bold;
		os.italic = style->italic;
		os.spacing = style->spacing;
		os.scale_x = style->scalex;
		os.scale_y = style->scaley;
		os.alignment = style->alignment;
	}
	auto blocks = line.ParseTags();
	for (auto const& blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto const* ovr = static_cast<AssDialogueBlockOverride const*>(blk.get());
		for (auto const& tag : ovr->Tags) {
			if (tag.Name == "\\fn" && !tag.Params.empty()) os.font_name = tag.Params[0].Get<std::string>(os.font_name);
			else if (tag.Name == "\\fs" && !tag.Params.empty()) os.font_size = tag.Params[0].Get<double>(os.font_size);
			else if (tag.Name == "\\b" && !tag.Params.empty()) os.bold = tag.Params[0].Get<int>(os.bold ? 1 : 0) != 0;
			else if (tag.Name == "\\i" && !tag.Params.empty()) os.italic = tag.Params[0].Get<int>(os.italic ? 1 : 0) != 0;
			else if (tag.Name == "\\fsp" && !tag.Params.empty()) os.spacing = tag.Params[0].Get<double>(os.spacing);
			else if (tag.Name == "\\an" && !tag.Params.empty()) os.alignment = std::clamp(tag.Params[0].Get<int>(os.alignment), 1, 9);
		}
		break;
	}
	return os;
}

/// Pure function: produce updated ASS text with new transform tags without mutating the live AssDialogue.
std::string BuildTransformedAssText(
	std::string const& base_text,
	AssStyle const* style,
	AssTransformParams const& p,
	bool write_org)
{
	AssDialogue tmp;
	tmp.Text = base_text;
	auto blocks = tmp.ParseTags();

	auto matches_any = [](std::string const& name, std::initializer_list<char const*> list) {
		for (auto *k : list) {
			if (name == k) return true;
		}
		return false;
	};

	AssDialogueBlockOverride *first_ovr = nullptr;
	for (auto &blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto *ovr = static_cast<AssDialogueBlockOverride *>(blk.get());
		if (!first_ovr) first_ovr = ovr;
		auto &tags = ovr->Tags;
		tags.erase(
			std::remove_if(tags.begin(), tags.end(), [&](AssOverrideTag const& t) {
				return matches_any(t.Name, {
					"\\pos", "\\move", "\\org",
					"\\fscx", "\\fscy",
					"\\fr", "\\frz", "\\frx", "\\fry",
					"\\fax", "\\fay"
				});
			}),
			tags.end());
	}

	std::vector<std::string> new_tags;
	new_tags.push_back("\\pos(" + FormatTagVal(p.pos.x, 2) + "," + FormatTagVal(p.pos.y, 2) + ")");
	if (write_org || p.has_org) {
		new_tags.push_back("\\org(" + FormatTagVal(p.org.x, 2) + "," + FormatTagVal(p.org.y, 2) + ")");
	}

	double const def_sx = style ? style->scalex : 100.0;
	double const def_sy = style ? style->scaley : 100.0;
	double const def_rz = style ? style->angle : 0.0;

	if (std::fabs(p.fscx - def_sx) > 0.01) new_tags.push_back("\\fscx" + FormatTagVal(p.fscx, 2));
	if (std::fabs(p.fscy - def_sy) > 0.01) new_tags.push_back("\\fscy" + FormatTagVal(p.fscy, 2));
	if (std::fabs(p.frz - def_rz) > 0.005) new_tags.push_back("\\frz" + FormatTagVal(p.frz, 3));
	if (std::fabs(p.frx) > 0.005) new_tags.push_back("\\frx" + FormatTagVal(p.frx, 3));
	if (std::fabs(p.fry) > 0.005) new_tags.push_back("\\fry" + FormatTagVal(p.fry, 3));
	if (std::fabs(p.fax) > 1e-5) new_tags.push_back("\\fax" + FormatTagVal(p.fax, 5));
	if (std::fabs(p.fay) > 1e-5) new_tags.push_back("\\fay" + FormatTagVal(p.fay, 5));

	if (!first_ovr) {
		auto blk = std::make_unique<AssDialogueBlockOverride>("");
		first_ovr = blk.get();
		blocks.insert(blocks.begin(), std::move(blk));
	}
	for (auto const& t : new_tags) {
		first_ovr->AddTag(t);
	}

	tmp.UpdateText(blocks);
	return tmp.Text.get();
}

std::string StripTransformOverridesFromText(std::string const& base_text) {
	AssDialogue tmp;
	tmp.Text = base_text;
	auto blocks = tmp.ParseTags();
	auto matches_any = [](std::string const& name, std::initializer_list<char const*> list) {
		for (auto *k : list) {
			if (name == k) return true;
		}
		return false;
	};
	for (auto &blk : blocks) {
		if (blk->GetType() != AssBlockType::OVERRIDE) continue;
		auto *ovr = static_cast<AssDialogueBlockOverride *>(blk.get());
		auto &tags = ovr->Tags;
		tags.erase(
			std::remove_if(tags.begin(), tags.end(), [&](AssOverrideTag const& t) {
				return matches_any(t.Name, {
					"\\org", "\\fscx", "\\fscy",
					"\\fr", "\\frz", "\\frx", "\\fry",
					"\\fax", "\\fay"
				});
			}),
			tags.end());
	}
	tmp.UpdateText(blocks);
	return tmp.Text.get();
}

bool IsEdgeCurved(WarpNet const& net, int edge) noexcept {
	Vec2d const c0 = net.corner[edge];
	Vec2d const c1 = net.corner[(edge + 1) % 4];
	Vec2d const ideal0 = Add(c0, Mul(Sub(c1, c0), 1.0 / 3.0));
	Vec2d const ideal1 = Add(c0, Mul(Sub(c1, c0), 2.0 / 3.0));
	return Dist(net.tangent[edge * 2 + 0], ideal0) > 1.5 ||
	       Dist(net.tangent[edge * 2 + 1], ideal1) > 1.5;
}

} // namespace

VisualToolFreeTransform::VisualToolFreeTransform(VideoDisplay *parent, agi::Context *context)
: VisualToolBase(parent, context)
{
	RefreshFromActiveLine();
}

VisualToolFreeTransform::~VisualToolFreeTransform() {
	RestoreLiveVideoPreview();
	if (tool_bar) {
		tool_bar->Unbind(wxEVT_TOOL, &VisualToolFreeTransform::OnSubTool, this);
		tool_bar = nullptr;
	}
	if (action_bar_host) {
		action_bar_host->Show(false);
		action_bar_host->DestroyChildren();
	}
	btn_undo = nullptr;
	btn_redo = nullptr;
	btn_accept = nullptr;
	btn_cancel = nullptr;
	cb_clip = nullptr;
	btn_edit_nodes = nullptr;
}

double VisualToolFreeTransform::ScreenZ() const noexcept {
	double const ly = layout_res.Y() > 0.0f ? static_cast<double>(layout_res.Y()) : static_cast<double>(script_res.Y());
	double const sy = script_res.Y() > 0.0f ? static_cast<double>(script_res.Y()) : 1080.0;
	return kDefaultScreenZ * sy / std::max(1.0, ly);
}

Vec2d VisualToolFreeTransform::ToScriptVec(Vector2D screen_pt) const noexcept {
	Vector2D const s = ToScriptCoords(screen_pt);
	return {static_cast<double>(s.X()), static_cast<double>(s.Y())};
}

Vector2D VisualToolFreeTransform::FromScriptVec(Vec2d script_pt) const noexcept {
	return FromScriptCoords(Vector2D(static_cast<float>(script_pt.x), static_cast<float>(script_pt.y)));
}

// ---------------------------------------------------------------------------
// Unified Native wxWidgets Action Bar (Consistent across all 4 modes!)
// ---------------------------------------------------------------------------

void VisualToolFreeTransform::BuildNativeActionBar() {
	if (!parent) return;
	wxPanel *host = parent->GetActionBarHost();
	if (!host) return;

	action_bar_host = host;
	host->DestroyChildren();

	auto *row = new wxBoxSizer(wxHORIZONTAL);

	btn_undo = new wxBitmapButton(host, wxID_ANY, MakeSubToolIconBundle(16, "undo"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_undo->SetToolTip(_("Undo"));
	btn_undo->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		SessionUndo();
		parent->SetFocus();
	});

	btn_redo = new wxBitmapButton(host, wxID_ANY, MakeSubToolIconBundle(16, "redo"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_redo->SetToolTip(_("Redo"));
	btn_redo->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		SessionRedo();
		parent->SetFocus();
	});

	btn_accept = new wxButton(host, wxID_ANY, _("Accept"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_accept->SetBitmap(MakeSubToolIconBundle(16, "accept"));
	btn_accept->SetBitmapMargins(4, 0);
	btn_accept->SetToolTip(_("Apply (Enter)"));
	btn_accept->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		AcceptSession();
		parent->SetFocus();
	});

	btn_cancel = new wxButton(host, wxID_ANY, _("Cancel"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_cancel->SetBitmap(MakeSubToolIconBundle(16, "cancel"));
	btn_cancel->SetBitmapMargins(4, 0);
	btn_cancel->SetToolTip(_("Cancel (Esc)"));
	btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		CancelSession();
		parent->SetFocus();
	});

	cb_clip = new wxCheckBox(host, wxID_ANY, _("Sync \\clip"));
	cb_clip->SetValue(deform_clips);
	cb_clip->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &e) {
		deform_clips = e.IsChecked();
		if (mode != TransformMode::Free && warp_dirty) {
			PushLiveWarpPreviewToVideo(true);
		} else if (mode == TransformMode::Free && free_dirty && !initial_free_state.lines.empty()) {
			// Re-evaluate \clip sync cleanly from initial baseline to current quad
			Quad2d const target_quad = cur_quad;
			Vec2d const target_pivot = cur_pivot;
			drag_start_quad = initial_free_state.active_quad;
			drag_start_free_state = initial_free_state;
			UpdateFreeStateFromQuad(target_quad, target_pivot, false, true);
		}
		parent->SetFocus();
		parent->Render();
	});

	btn_edit_nodes = new wxButton(host, wxID_ANY, _("Edit Nodes"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_edit_nodes->SetBitmap(MakeSubToolIconBundle(16, "draw_edit"));
	btn_edit_nodes->SetBitmapMargins(4, 0);
	btn_edit_nodes->SetToolTip(_("Edit vector drawing nodes & brush"));
	btn_edit_nodes->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (IsCurrentModeDirty()) AcceptSession();
		auto *ctx = c;
		parent->CallAfter([ctx]() { cmd::call("video/tool/mask_edit", ctx); });
	});

	int const sep_h = dpi::FromDIP(host, 18);
	row->Add(btn_undo, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(btn_redo, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 3));
	row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, sep_h), wxLI_VERTICAL),
		0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	row->Add(btn_accept, 0, wxALIGN_CENTER_VERTICAL);
	row->Add(btn_cancel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(cb_clip, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 10));
	row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, sep_h), wxLI_VERTICAL),
		0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	row->Add(btn_edit_nodes, 0, wxALIGN_CENTER_VERTICAL);
	row->AddStretchSpacer(1);

	auto *root = new wxBoxSizer(wxVERTICAL);
	root->Add(row, 0, wxEXPAND | wxTOP | wxBOTTOM, dpi::FromDIP(host, 3));
	root->Add(new wxStaticLine(host, wxID_ANY), 0, wxEXPAND);
	host->SetSizer(root);

	host->Show(true);
	if (auto *p = host->GetParent()) p->Layout();
	if (parent && parent->GetGrandParent()) parent->GetGrandParent()->Layout();
	UpdateActionBarState();
}

bool VisualToolFreeTransform::IsCurrentModeDirty() const noexcept {
	return (mode == TransformMode::Free) ? free_dirty : warp_dirty;
}

void VisualToolFreeTransform::UpdateActionBarState() {
	if (!action_bar_host) return;

	bool const can_undo = (mode == TransformMode::Free) ? !free_undo_stack.empty() : !undo_stack.empty();
	bool const can_redo = (mode == TransformMode::Free) ? !free_redo_stack.empty() : !redo_stack.empty();
	bool const dirty = IsCurrentModeDirty();

	if (btn_undo) btn_undo->Enable(can_undo);
	if (btn_redo) btn_redo->Enable(can_redo);
	if (btn_accept) btn_accept->Enable(dirty);
	if (btn_cancel) btn_cancel->Enable(dirty);
	if (cb_clip) cb_clip->SetValue(deform_clips);
	if (btn_edit_nodes) {
		bool can_edit_nodes = false;
		if (active_line) {
			if (mode != TransformMode::Free && warp_dirty) {
				can_edit_nodes = true;
			} else {
				for (auto const& blk : active_line->ParseTags()) {
					if (blk->GetType() == AssBlockType::DRAWING) {
						auto const& d = static_cast<AssDialogueBlockDrawing const&>(*blk);
						if (d.Scale >= 1 && d.Scale <= 30) {
							can_edit_nodes = true;
							break;
						}
					}
				}
			}
		}
		btn_edit_nodes->Enable(can_edit_nodes);
	}
}

void VisualToolFreeTransform::SetToolbar(wxToolBar *tb) {
	tool_bar = tb;
	if (!tool_bar) return;

	int const icon_sz = std::clamp<int>(static_cast<int>(OPT_GET("App/Toolbar Icon Size")->GetInt()), 16, 48);
	tool_bar->AddSeparator();
	tool_bar->AddRadioTool(kBtnModeArch, _("Arch Bend"), MakeSubToolIconBundle(icon_sz, "arch"), wxNullBitmap,
		_("Arch Bend"));
	tool_bar->AddRadioTool(kBtnModeWarp, _("Mesh Warp"), MakeSubToolIconBundle(icon_sz, "warp"), wxNullBitmap,
		_("Mesh Warp"));
	tool_bar->AddRadioTool(kBtnModeDistort, _("Distort"), MakeSubToolIconBundle(icon_sz, "distort"), wxNullBitmap,
		_("Distort"));
	tool_bar->AddRadioTool(kBtnModeFree, _("Free Box"), MakeSubToolIconBundle(icon_sz, "free"), wxNullBitmap,
		_("Free Transform"));
	tool_bar->AddSeparator();
	tool_bar->AddTool(kBtnFlipH, _("Flip H"), MakeSubToolIconBundle(icon_sz, "fliph"), _("Flip Horizontally"));
	tool_bar->AddTool(kBtnFlipV, _("Flip V"), MakeSubToolIconBundle(icon_sz, "flipv"), _("Flip Vertically"));
	tool_bar->AddTool(kBtnReset, _("Reset"), MakeSubToolIconBundle(icon_sz, "reset"), _("Reset"));

	tool_bar->ToggleTool(kBtnModeArch + static_cast<int>(mode), true);
	tool_bar->Realize();
	tool_bar->Show(true);
	tool_bar->Bind(wxEVT_TOOL, &VisualToolFreeTransform::OnSubTool, this);

	BuildNativeActionBar();
}

void VisualToolFreeTransform::SetMode(TransformMode new_mode) {
	if (mode == new_mode) return;
	mode = new_mode;
	if (tool_bar) {
		tool_bar->ToggleTool(kBtnModeArch + static_cast<int>(mode), true);
	}
	if (mode == TransformMode::Free) {
		if (cur_free_state.lines.empty() && active_line) {
			if (session_snapshots.empty()) CaptureSelectionSnapshots(session_snapshots, false);
			InitFreeSessionState();
		}
		if (free_dirty) PushLiveFreePreviewToVideo(true);
		else RestoreLiveVideoPreview();
	} else {
		EnsureOutlinesExtracted();
		if (warp_dirty) PushLiveWarpPreviewToVideo(true);
		else RestoreLiveVideoPreview();
	}
	UpdateActionBarState();
	parent->SetCursor(GetCursor());
	parent->Render();
}

void VisualToolFreeTransform::OnSubTool(wxCommandEvent &e) {
	switch (e.GetId()) {
		case kBtnModeArch:    SetMode(TransformMode::Arch); break;
		case kBtnModeWarp:    SetMode(TransformMode::Warp); break;
		case kBtnModeDistort: SetMode(TransformMode::Distort); break;
		case kBtnModeFree:    SetMode(TransformMode::Free); break;
		case kBtnFlipH:       ApplyFlip(true); break;
		case kBtnFlipV:       ApplyFlip(false); break;
		case kBtnReset:       ResetTransform(); break;
		default: break;
	}
	parent->SetFocus();
	parent->Render();
}

void VisualToolFreeTransform::CaptureSelectionSnapshots(std::vector<LineSnapshot> &out, bool extract_outlines) {
	out.clear();
	if (!active_line) return;

	double const sz = ScreenZ();
	for (auto *line : c->selectionController->GetSelectedSet()) {
		LineSnapshot snap{};
		snap.line = line;
		snap.original_text = line->Text.get();
		auto const* style = c->ass->GetStyle(line->Style);
		if (extract_outlines) {
			snap.preserved_style_tags = CollectPreservedAppearanceTags(*line);
			if (style) {
				snap.style_needs_reset =
					std::fabs(style->scalex - 100.0) > 0.01 ||
					std::fabs(style->scaley - 100.0) > 0.01 ||
					std::fabs(style->angle) > 0.005;
			}
		}

		Vector2D const pos = GetLinePosition(line);
		Vector2D const org = GetLineOrigin(line);
		Vector2D scale(100.f, 100.f);
		GetLineScale(line, scale);
		float rx = 0.f, ry = 0.f, rz = 0.f;
		GetLineRotation(line, rx, ry, rz);
		float fax = 0.f, fay = 0.f;
		GetLineShear(line, fax, fay);
		int const align = GetLineAlignment(line);

		auto const ext = GetLineBaseExtents(line);
		double const bw = std::max(8.0, static_cast<double>(ext.second.X() - ext.first.X()));
		double const bh = std::max(8.0, static_cast<double>(ext.second.Y() - ext.first.Y()));
		snap.bounds = MakeLocalBoundsForAlignment(bw, bh, align);

		snap.params.pos = {pos.X(), pos.Y()};
		snap.params.org = org ? Vec2d{org.X(), org.Y()} : snap.params.pos;
		snap.params.has_org = static_cast<bool>(org);
		snap.params.fscx = std::fabs(scale.X()) < 1e-3 ? 100.0 : scale.X();
		snap.params.fscy = std::fabs(scale.Y()) < 1e-3 ? 100.0 : scale.Y();
		snap.params.frx = rx;
		snap.params.fry = ry;
		snap.params.frz = rz;
		snap.params.fax = fax;
		snap.params.fay = fay;
		snap.params.align = align;
		snap.quad = ProjectAssQuad(snap.bounds, snap.params, sz);

		if (extract_outlines) {
			if (auto span = FindAssDrawingSpan(snap.original_text)) {
				snap.is_drawing = true;
				snap.p_scale = span->p_scale;
				snap.orig_drawing = ParseAssDrawing(std::string_view(snap.original_text).substr(span->payload_start, span->payload_len));
				double const sdiv = static_cast<double>(1 << std::max(0, snap.p_scale - 1));
				auto b = snap.orig_drawing.ComputeBounds();
				double const dw = b ? b->Width() / sdiv : bw;
				double const dh = b ? b->Height() / sdiv : bh;
				Vec2d const anc = AlignmentAnchorOffset(dw, dh, align);
				double const min_x = b ? b->min_x / sdiv : 0.0;
				double const min_y = b ? b->min_y / sdiv : 0.0;

				snap.abs_outline = snap.orig_drawing;
				for (auto &cmd : snap.abs_outline.commands) {
					for (auto &pt : cmd.points) {
						Vec2d const loc{(pt.x / sdiv - min_x) - anc.x, (pt.y / sdiv - min_y) - anc.y};
						pt = ProjectAssLocalPoint(loc, snap.params, sz);
					}
				}
			} else {
				TextOutlineStyle const ost = BuildOutlineStyleForLine(*line, style);
				auto extracted = ExtractTextOutlineToScriptSpace(line->GetStrippedText(), ost, snap.params, sz);
				if (extracted.ok) {
					snap.abs_outline = std::move(extracted.path);
				}
			}
		}
		out.push_back(std::move(snap));
	}
}

void VisualToolFreeTransform::InitFreeSessionState() {
	cur_free_state.lines.clear();
	cur_free_state.lines.reserve(session_snapshots.size());
	for (auto const& snap : session_snapshots) {
		cur_free_state.lines.push_back({snap.original_text, snap.params, snap.quad});
	}
	cur_free_state.active_params = cur_params;
	cur_free_state.active_quad = cur_quad;
	cur_free_state.active_pivot = cur_pivot;
	initial_free_state = cur_free_state;
}

void VisualToolFreeTransform::EnsureOutlinesExtracted() {
	if (outlines_extracted && !session_snapshots.empty()) return;
	if (!active_line) return;

	CaptureSelectionSnapshots(session_snapshots, true);
	outlines_extracted = true;

	double min_x = 1e18, min_y = 1e18, max_x = -1e18, max_y = -1e18;
	bool has_ink = false;
	for (auto const& s : session_snapshots) {
		if (auto b = s.abs_outline.ComputeBounds()) {
			min_x = std::min(min_x, b->min_x);
			min_y = std::min(min_y, b->min_y);
			max_x = std::max(max_x, b->max_x);
			max_y = std::max(max_y, b->max_y);
			has_ink = true;
		}
	}
	if (has_ink && std::fabs(cur_params.frz) < 0.5 && std::fabs(cur_params.frx) < 0.5 && std::fabs(cur_params.fry) < 0.5) {
		double const ink_w = std::max(1.0, max_x - min_x);
		double const ink_h = std::max(1.0, max_y - min_y);
		double const cx = (min_x + max_x) * 0.5;
		double const cy = (min_y + max_y) * 0.5;
		double const half_w = std::max(48.0, ink_w * 0.5 + std::max(16.0, ink_w * 0.08));
		double const half_h = std::max(28.0, ink_h * 0.5 + std::max(14.0, ink_h * 0.16));
		Quad2d const ink_q{
			Vec2d{cx - half_w, cy - half_h},
			Vec2d{cx + half_w, cy - half_h},
			Vec2d{cx + half_w, cy + half_h},
			Vec2d{cx - half_w, cy + half_h},
		};
		rest_box = OrientedBoxFromQuad(ink_q);
	} else {
		rest_box = OrientedBoxFromQuad(cur_quad);
		rest_box.half.x = std::max(rest_box.half.x + 14.0, 48.0);
		rest_box.half.y = std::max(rest_box.half.y + 12.0, 28.0);
	}
	if (!warp_dirty) {
		WarpReset(rest_box, cur_net);
	}
}

void VisualToolFreeTransform::RefreshFromActiveLine() {
	RestoreLiveVideoPreview();
	outlines_extracted = false;
	if (!active_line) {
		session_snapshots.clear();
		cur_free_state = {};
		undo_stack.clear();
		redo_stack.clear();
		free_undo_stack.clear();
		free_redo_stack.clear();
		warp_dirty = false;
		free_dirty = false;
		UpdateActionBarState();
		return;
	}

	Vector2D const pos = GetLinePosition(active_line);
	Vector2D const org = GetLineOrigin(active_line);
	Vector2D scale(100.f, 100.f);
	GetLineScale(active_line, scale);
	float rx = 0.f, ry = 0.f, rz = 0.f;
	GetLineRotation(active_line, rx, ry, rz);
	float fax = 0.f, fay = 0.f;
	GetLineShear(active_line, fax, fay);
	int const align = GetLineAlignment(active_line);

	auto const ext = GetLineBaseExtents(active_line);
	double const bw = std::max(8.0, static_cast<double>(ext.second.X() - ext.first.X()));
	double const bh = std::max(8.0, static_cast<double>(ext.second.Y() - ext.first.Y()));
	cur_bounds = MakeLocalBoundsForAlignment(bw, bh, align);

	cur_params = {};
	cur_params.pos = {pos.X(), pos.Y()};
	cur_params.org = org ? Vec2d{org.X(), org.Y()} : cur_params.pos;
	cur_params.has_org = static_cast<bool>(org);
	cur_params.fscx = std::fabs(scale.X()) < 1e-3 ? 100.0 : static_cast<double>(scale.X());
	cur_params.fscy = std::fabs(scale.Y()) < 1e-3 ? 100.0 : static_cast<double>(scale.Y());
	cur_params.frx = rx;
	cur_params.fry = ry;
	cur_params.frz = rz;
	cur_params.fax = fax;
	cur_params.fay = fay;
	cur_params.align = align;

	cur_quad = ProjectAssQuad(cur_bounds, cur_params, ScreenZ());
	cur_pivot = cur_params.has_org ? cur_params.org : QuadProjectiveCenter(cur_quad);

	undo_stack.clear();
	redo_stack.clear();
	free_undo_stack.clear();
	free_redo_stack.clear();
	warp_dirty = false;
	free_dirty = false;

	if (mode != TransformMode::Free) {
		EnsureOutlinesExtracted();
	} else {
		CaptureSelectionSnapshots(session_snapshots, false);
		rest_box = OrientedBoxFromQuad(cur_quad);
		WarpReset(rest_box, cur_net);
	}
	InitFreeSessionState();
	UpdateActionBarState();
}

void VisualToolFreeTransform::DoRefresh() {
	if (!dragging) {
		RefreshFromActiveLine();
	}
}

// ---------------------------------------------------------------------------
// Real-time WYSIWYG libass Preview (Unified across all 4 modes, Zero Undo Churn)
// ---------------------------------------------------------------------------

PointMapFn VisualToolFreeTransform::BuildActivePointMap(bool &out_nonlinear) const {
	if (mode == TransformMode::Distort) {
		out_nonlinear = false;
		return MakeQuadDistortMap(rest_box.Corners(), cur_net.corner);
	}
	out_nonlinear = true;
	return MakeWarpPointMap(rest_box, cur_net);
}

std::string VisualToolFreeTransform::BuildWarpedLineText(
	LineSnapshot const& snap,
	PointMapFn const& map,
	bool nonlinear,
	double max_seg_len) const
{
	auto warped_path = MapDrawingPathNonlinear(snap.abs_outline, map, nonlinear, max_seg_len);
	std::string prefix = "{\\an7\\pos(0,0)";
	if (snap.style_needs_reset) {
		prefix += "\\fscx100\\fscy100\\frz0";
	}
	prefix += snap.preserved_style_tags;
	prefix += "\\p1}";
	if (deform_clips) {
		prefix = TransformClipsInAssText(prefix, map, nonlinear, std::max(6.0, max_seg_len));
	}
	return prefix + warped_path.Serialize(2);
}

void VisualToolFreeTransform::PushLiveWarpPreviewToVideo(bool high_quality) {
	if (mode == TransformMode::Free || session_snapshots.empty()) return;
	if (!c || !c->project || !c->project->VideoProvider()) return;

	if (!high_quality) {
		auto const now = std::chrono::steady_clock::now();
		if (live_preview_active && (now - last_live_push) < std::chrono::milliseconds(16)) {
			return;
		}
		last_live_push = now;
	}

	bool nonlinear = true;
	PointMapFn const map = BuildActivePointMap(nonlinear);
	double const seg_len = high_quality ? 6.0 : 16.0;

	std::vector<AssDialogue*> touched;
	touched.reserve(session_snapshots.size());
	for (auto const& snap : session_snapshots) {
		if (!snap.line || snap.abs_outline.Empty()) continue;
		snap.line->Text = BuildWarpedLineText(snap, map, nonlinear, seg_len);
		touched.push_back(snap.line);
	}
	if (touched.empty()) return;

	auto *vp = c->project->VideoProvider();
	if (touched.size() == 1 && touched[0]->Row >= 0 &&
		static_cast<size_t>(touched[0]->Row) < c->ass->Events.size()) {
		vp->UpdateSubtitles(touched[0]);
	} else {
		vp->LoadSubtitles(c->ass.get());
	}

	for (auto const& snap : session_snapshots) {
		if (snap.line) snap.line->Text = snap.original_text;
	}
	live_preview_active = true;
}

void VisualToolFreeTransform::PushLiveFreePreviewToVideo(bool force) {
	if (mode != TransformMode::Free || session_snapshots.empty() ||
		cur_free_state.lines.size() != session_snapshots.size()) return;
	if (!c || !c->project || !c->project->VideoProvider()) return;

	if (!force) {
		auto const now = std::chrono::steady_clock::now();
		if (live_preview_active && (now - last_free_push) < std::chrono::milliseconds(14)) {
			return;
		}
		last_free_push = now;
	}

	std::vector<AssDialogue*> touched;
	touched.reserve(session_snapshots.size());
	for (size_t i = 0; i < session_snapshots.size(); ++i) {
		auto *line = session_snapshots[i].line;
		if (!line) continue;
		line->Text = cur_free_state.lines[i].text;
		touched.push_back(line);
	}
	if (touched.empty()) return;

	auto *vp = c->project->VideoProvider();
	if (touched.size() == 1 && touched[0]->Row >= 0 &&
		static_cast<size_t>(touched[0]->Row) < c->ass->Events.size()) {
		vp->UpdateSubtitles(touched[0]);
	} else {
		vp->LoadSubtitles(c->ass.get());
	}

	// Keep AssFile pristine until the user clicks Accept (or presses Enter)
	for (auto const& snap : session_snapshots) {
		if (snap.line) snap.line->Text = snap.original_text;
	}
	live_preview_active = true;
}

void VisualToolFreeTransform::RestoreLiveVideoPreview() {
	if (!live_preview_active) return;
	live_preview_active = false;
	if (c && c->project && c->project->VideoProvider() && c->ass) {
		c->project->VideoProvider()->LoadSubtitles(c->ass.get());
	}
}

void VisualToolFreeTransform::PushWarpUndo(WarpNet const& prev_net) {
	undo_stack.push_back(prev_net);
	if (undo_stack.size() > 64) undo_stack.erase(undo_stack.begin());
	redo_stack.clear();
	warp_dirty = true;
	UpdateActionBarState();
}

void VisualToolFreeTransform::PushFreeUndo(FreeSessionState const& prev_state) {
	free_undo_stack.push_back(prev_state);
	if (free_undo_stack.size() > 64) free_undo_stack.erase(free_undo_stack.begin());
	free_redo_stack.clear();
	free_dirty = true;
	UpdateActionBarState();
}

void VisualToolFreeTransform::SessionUndo() {
	if (mode == TransformMode::Free) {
		if (free_undo_stack.empty()) return;
		free_redo_stack.push_back(cur_free_state);
		cur_free_state = free_undo_stack.back();
		free_undo_stack.pop_back();
		cur_params = cur_free_state.active_params;
		cur_quad = cur_free_state.active_quad;
		cur_pivot = cur_free_state.active_pivot;
		free_dirty = !free_undo_stack.empty();
		if (free_dirty) PushLiveFreePreviewToVideo(true);
		else RestoreLiveVideoPreview();
		UpdateActionBarState();
		parent->Render();
		return;
	}

	if (undo_stack.empty()) return;
	redo_stack.push_back(cur_net);
	cur_net = undo_stack.back();
	undo_stack.pop_back();
	warp_dirty = !undo_stack.empty();
	if (warp_dirty) PushLiveWarpPreviewToVideo(true);
	else RestoreLiveVideoPreview();
	UpdateActionBarState();
	parent->Render();
}

void VisualToolFreeTransform::SessionRedo() {
	if (mode == TransformMode::Free) {
		if (free_redo_stack.empty()) return;
		free_undo_stack.push_back(cur_free_state);
		cur_free_state = free_redo_stack.back();
		free_redo_stack.pop_back();
		cur_params = cur_free_state.active_params;
		cur_quad = cur_free_state.active_quad;
		cur_pivot = cur_free_state.active_pivot;
		free_dirty = true;
		PushLiveFreePreviewToVideo(true);
		UpdateActionBarState();
		parent->Render();
		return;
	}

	if (redo_stack.empty()) return;
	undo_stack.push_back(cur_net);
	cur_net = redo_stack.back();
	redo_stack.pop_back();
	warp_dirty = true;
	PushLiveWarpPreviewToVideo(true);
	UpdateActionBarState();
	parent->Render();
}

void VisualToolFreeTransform::AcceptSession() {
	if (mode == TransformMode::Free) {
		if (!free_dirty || session_snapshots.empty() ||
			cur_free_state.lines.size() != session_snapshots.size()) {
			RestoreLiveVideoPreview();
			UpdateActionBarState();
			return;
		}
		for (size_t i = 0; i < session_snapshots.size(); ++i) {
			if (session_snapshots[i].line) {
				session_snapshots[i].line->Text = cur_free_state.lines[i].text;
			}
		}
		live_preview_active = false;
		Commit(_("free transform"));
		commit_id = -1;
		free_undo_stack.clear();
		free_redo_stack.clear();
		free_dirty = false;
		RefreshFromActiveLine();
		parent->Render();
		return;
	}

	if (session_snapshots.empty() || !warp_dirty) {
		RestoreLiveVideoPreview();
		UpdateActionBarState();
		return;
	}

	bool nonlinear = true;
	PointMapFn const map = BuildActivePointMap(nonlinear);

	Selection new_sel;
	AssDialogue *first_new = nullptr;
	bool changed = false;

	for (auto const& snap : session_snapshots) {
		if (!snap.line || snap.abs_outline.Empty()) continue;

		std::string const final_text = BuildWarpedLineText(snap, map, nonlinear, 6.0);
		snap.line->Text = snap.original_text;
		auto insert_it = c->ass->Events.iterator_to(*snap.line);
		snap.line->Comment = true;
		++insert_it;

		auto *nl = new AssDialogue(*snap.line);
		nl->Comment = false;
		nl->Text = final_text;
		c->ass->Events.insert(insert_it, *nl);
		new_sel.insert(nl);
		if (!first_new) first_new = nl;
		changed = true;
	}

	live_preview_active = false;
	if (changed) {
		if (first_new) {
			c->selectionController->SetSelectionAndActive(std::move(new_sel), first_new);
		}
		c->ass->Commit(_("warp / curve bend transform"), AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
	}
	commit_id = -1;
	undo_stack.clear();
	redo_stack.clear();
	warp_dirty = false;
	RefreshFromActiveLine();
	parent->Render();
}

void VisualToolFreeTransform::CancelSession() {
	if (mode == TransformMode::Free) {
		free_undo_stack.clear();
		free_redo_stack.clear();
		free_dirty = false;
		RestoreLiveVideoPreview();
	} else {
		WarpReset(rest_box, cur_net);
		undo_stack.clear();
		redo_stack.clear();
		warp_dirty = false;
		RestoreLiveVideoPreview();
	}
	RefreshFromActiveLine();
	parent->Render();
}

// ---------------------------------------------------------------------------
// Drawing: Clean Arch / PS 3x3 Warp Overlay & Free Box Overlay
// ---------------------------------------------------------------------------

void VisualToolFreeTransform::DrawDashedLine(Vector2D a, Vector2D b, float dash_px) {
	Vector2D const d = b - a;
	float const len = d.Len();
	if (len < 1.0f) return;
	Vector2D const dir = d / len;
	for (float t = 0.0f; t < len; t += dash_px * 2.0f) {
		float const t1 = std::min(len, t + dash_px);
		gl.DrawLine(a + dir * t, a + dir * t1);
	}
}

void VisualToolFreeTransform::DrawHandleNode(Vector2D pt, bool hot, int style_kind) {
	if (style_kind == 2) {
		float const r = hot ? 6.5f : 5.2f;
		gl.SetLineColour(hot ? wxColour(255, 245, 160) : wxColour(255, 255, 255), 1.0f, 2);
		gl.SetFillColour(hot ? wxColour(255, 92, 72) : wxColour(226, 48, 48), 0.95f);
		gl.DrawCircle(pt, r);
		gl.SetLineColour(wxColour(255, 255, 255), 0.95f, 1);
		gl.DrawLine(pt - Vector2D(r - 2.0f, 0.0f), pt + Vector2D(r - 2.0f, 0.0f));
		gl.DrawLine(pt - Vector2D(0.0f, r - 2.0f), pt + Vector2D(0.0f, r - 2.0f));
		return;
	}
	if (style_kind == 1) {
		float const r = hot ? 5.0f : 3.4f;
		gl.SetLineColour(hot ? wxColour(255, 238, 120) : wxColour(216, 72, 72), 0.95f, hot ? 2 : 1);
		gl.SetFillColour(hot ? wxColour(255, 245, 165) : wxColour(255, 255, 255), hot ? 0.95f : 0.85f);
		gl.DrawCircle(pt, r);
		return;
	}
	float const r = hot ? 5.5f : 4.2f;
	if (hot) {
		gl.SetLineColour(wxColour(255, 240, 120), 1.0f, 2);
		gl.SetFillColour(wxColour(255, 245, 160), 0.82f);
		gl.DrawCircle(pt, r + 1.2f);
	} else {
		gl.SetLineColour(wxColour(30, 30, 36), 0.95f, 1);
		gl.SetFillColour(wxColour(255, 255, 255), 0.72f);
		gl.DrawCircle(pt, r);
	}
	gl.SetLineColour(wxColour(26, 26, 32), 0.90f, 1);
	gl.DrawLine(pt - Vector2D(r + 2.5f, 0.0f), pt + Vector2D(r + 2.5f, 0.0f));
	gl.DrawLine(pt - Vector2D(0.0f, r + 2.5f), pt + Vector2D(0.0f, r + 2.5f));
}

void VisualToolFreeTransform::DrawWarpAndArchOverlay() {
	std::array<Vec2d, 16> ctrl{};
	WarpControls(cur_net, ctrl);

	constexpr int kSteps = 28;
	auto draw_iso_u = [&](double u_const, wxColour col, float alpha, int width) {
		gl.SetLineColour(col, alpha, width);
		Vector2D prev = FromScriptVec(WarpPoint(ctrl, u_const, 0.0));
		for (int s = 1; s <= kSteps; ++s) {
			Vector2D const nxt = FromScriptVec(WarpPoint(ctrl, u_const, static_cast<double>(s) / kSteps));
			gl.DrawLine(prev, nxt);
			prev = nxt;
		}
	};
	auto draw_iso_v = [&](double v_const, wxColour col, float alpha, int width) {
		gl.SetLineColour(col, alpha, width);
		Vector2D prev = FromScriptVec(WarpPoint(ctrl, 0.0, v_const));
		for (int s = 1; s <= kSteps; ++s) {
			Vector2D const nxt = FromScriptVec(WarpPoint(ctrl, static_cast<double>(s) / kSteps, v_const));
			gl.DrawLine(prev, nxt);
			prev = nxt;
		}
	};

	if (mode == TransformMode::Warp) {
		draw_iso_u(1.0 / 3.0, wxColour(235, 95, 95), 0.35f, 1);
		draw_iso_u(2.0 / 3.0, wxColour(235, 95, 95), 0.35f, 1);
		draw_iso_v(1.0 / 3.0, wxColour(235, 95, 95), 0.35f, 1);
		draw_iso_v(2.0 / 3.0, wxColour(235, 95, 95), 0.35f, 1);
	}

	wxColour const edge_col(228, 72, 72);
	if (mode == TransformMode::Distort) {
		gl.SetLineColour(edge_col, 0.92f, 2);
		for (int i = 0; i < 4; ++i) {
			gl.DrawLine(FromScriptVec(cur_net.corner[i]), FromScriptVec(cur_net.corner[(i + 1) % 4]));
		}
	} else {
		draw_iso_v(0.0, edge_col, 0.92f, 2);
		draw_iso_v(1.0, edge_col, 0.92f, 2);
		draw_iso_u(0.0, edge_col, 0.92f, 2);
		draw_iso_u(1.0, edge_col, 0.92f, 2);
	}

	if (mode == TransformMode::Arch || mode == TransformMode::Warp) {
		gl.SetLineColour(wxColour(225, 105, 105), 0.65f, 1);
		for (int e = 0; e < 4; ++e) {
			if (mode == TransformMode::Arch && (e == 1 || e == 3)) continue;
			int const hid0 = static_cast<int>(HandleKind::WarpTangent0) + e * 2;
			int const hid1 = hid0 + 1;
			bool const edge_hot =
				static_cast<int>(hover_handle) == hid0 || static_cast<int>(hover_handle) == hid1 ||
				(dragging && (static_cast<int>(active_handle) == hid0 || static_cast<int>(active_handle) == hid1)) ||
				(mode == TransformMode::Arch && e == 0 && (hover_handle == HandleKind::ArchMidTop || (dragging && active_handle == HandleKind::ArchMidTop))) ||
				(mode == TransformMode::Arch && e == 2 && (hover_handle == HandleKind::ArchMidBottom || (dragging && active_handle == HandleKind::ArchMidBottom)));
			if (!edge_hot && !IsEdgeCurved(cur_net, e)) continue;

			Vector2D const c0 = FromScriptVec(cur_net.corner[e]);
			Vector2D const c1 = FromScriptVec(cur_net.corner[(e + 1) % 4]);
			Vector2D const t0 = FromScriptVec(cur_net.tangent[e * 2 + 0]);
			Vector2D const t1 = FromScriptVec(cur_net.tangent[e * 2 + 1]);
			DrawDashedLine(c0, t0);
			DrawDashedLine(c1, t1);
		}
	}

	for (int i = 0; i < 4; ++i) {
		int const hid = static_cast<int>(HandleKind::WarpCorner0) + i;
		bool const hot = (static_cast<int>(hover_handle) == hid) || (dragging && static_cast<int>(active_handle) == hid);
		DrawHandleNode(FromScriptVec(cur_net.corner[i]), hot, 0);
	}

	if (mode == TransformMode::Arch || mode == TransformMode::Warp) {
		for (int t = 0; t < 8; ++t) {
			int const edge = t / 2;
			if (mode == TransformMode::Arch && (edge == 1 || edge == 3)) continue;
			int const hid = static_cast<int>(HandleKind::WarpTangent0) + t;
			bool const hot = (static_cast<int>(hover_handle) == hid) || (dragging && static_cast<int>(active_handle) == hid);
			DrawHandleNode(FromScriptVec(cur_net.tangent[t]), hot, 1);
		}
	}

	if (mode == TransformMode::Arch) {
		Vector2D const mid_top = FromScriptVec(WarpPoint(ctrl, 0.5, 0.0));
		Vector2D const mid_bot = FromScriptVec(WarpPoint(ctrl, 0.5, 1.0));
		bool const top_hot = (hover_handle == HandleKind::ArchMidTop) || (dragging && active_handle == HandleKind::ArchMidTop);
		bool const bot_hot = (hover_handle == HandleKind::ArchMidBottom) || (dragging && active_handle == HandleKind::ArchMidBottom);
		DrawHandleNode(mid_top, top_hot, 2);
		DrawHandleNode(mid_bot, bot_hot, 2);
	}
}

void VisualToolFreeTransform::DrawFreeBoxOverlay() {
	wxColour const col_line = to_wx(OPT_GET("Colour/Visual Tools/Lines Primary")->GetColor());
	wxColour const col_fill = to_wx(OPT_GET("Colour/Visual Tools/Lines Secondary")->GetColor());
	wxColour const col_hot  = to_wx(OPT_GET("Colour/Visual Tools/Highlight Primary")->GetColor());

	std::array<Vector2D, 4> sq;
	for (int i = 0; i < 4; ++i) sq[i] = FromScriptVec(cur_quad[i]);

	gl.SetLineColour(col_line, 0.95f, 2);
	gl.SetFillColour(col_fill, 0.05f);
	for (int i = 0; i < 4; ++i) {
		gl.DrawLine(sq[i], sq[(i + 1) % 4]);
	}

	if (dragging || std::fabs(cur_params.frx) > 0.05 || std::fabs(cur_params.fry) > 0.05) {
		gl.SetLineColour(col_line, 0.35f, 1);
		gl.DrawLine(sq[0], sq[2]);
		gl.DrawLine(sq[1], sq[3]);
	}

	auto const handles = ComputeEightHandles(cur_quad);
	for (int i = 0; i < 8; ++i) {
		Vector2D const hs = FromScriptVec(handles[i]);
		bool const is_hot = (static_cast<int>(hover_handle) == i) || (dragging && static_cast<int>(active_handle) == i);
		float const r = (i < 4) ? (is_hot ? 6.0f : 4.5f) : (is_hot ? 5.0f : 3.5f);
		gl.SetLineColour(is_hot ? col_hot : col_line, 1.0f, 2);
		gl.SetFillColour(is_hot ? col_hot : wxColour(255, 255, 255), 0.95f);
		gl.DrawRectangle(hs - Vector2D(r, r), hs + Vector2D(r, r));
	}

	Vector2D const piv = FromScriptVec(cur_pivot);
	bool const piv_hot = (hover_handle == HandleKind::Pivot) || (dragging && active_handle == HandleKind::Pivot);
	gl.SetLineColour(piv_hot ? col_hot : wxColour(255, 196, 48), 1.0f, 2);
	gl.SetFillColour(wxColour(0, 0, 0), 0.25f);
	gl.DrawRing(piv, 5.5f, 7.5f);
	gl.DrawLine(piv - Vector2D(10.0f, 0.0f), piv + Vector2D(10.0f, 0.0f));
	gl.DrawLine(piv - Vector2D(0.0f, 10.0f), piv + Vector2D(0.0f, 10.0f));
}

void VisualToolFreeTransform::Draw() {
	if (!active_line) return;
	if (mode == TransformMode::Free) DrawFreeBoxOverlay();
	else DrawWarpAndArchOverlay();
}

// ---------------------------------------------------------------------------
// Hit Testing & Mouse Interaction
// ---------------------------------------------------------------------------

std::array<Vec2d, 8> VisualToolFreeTransform::ComputeEightHandles(Quad2d const& q) const noexcept {
	return {
		q[0], q[1], q[2], q[3],
		Mul(Add(q[0], q[1]), 0.5),
		Mul(Add(q[1], q[2]), 0.5),
		Mul(Add(q[2], q[3]), 0.5),
		Mul(Add(q[3], q[0]), 0.5),
	};
}

VisualToolFreeTransform::HandleKind VisualToolFreeTransform::HitTestHandle(Vector2D mouse_screen) const {
	if (!active_line) return HandleKind::None;
	Vec2d const m{mouse_screen.X(), mouse_screen.Y()};

	if (mode != TransformMode::Free) {
		std::array<Vec2d, 16> ctrl{};
		WarpControls(cur_net, ctrl);

		if (mode == TransformMode::Arch) {
			Vector2D const mt = FromScriptVec(WarpPoint(ctrl, 0.5, 0.0));
			if (Dist(m, {mt.X(), mt.Y()}) <= kMidArchHitRadiusPx) return HandleKind::ArchMidTop;
			Vector2D const mb = FromScriptVec(WarpPoint(ctrl, 0.5, 1.0));
			if (Dist(m, {mb.X(), mb.Y()}) <= kMidArchHitRadiusPx) return HandleKind::ArchMidBottom;
		}
		for (int i = 0; i < 4; ++i) {
			Vector2D const cs = FromScriptVec(cur_net.corner[i]);
			if (Dist(m, {cs.X(), cs.Y()}) <= kHandleHitRadiusPx) {
				return static_cast<HandleKind>(static_cast<int>(HandleKind::WarpCorner0) + i);
			}
		}
		if (mode == TransformMode::Arch || mode == TransformMode::Warp) {
			for (int t = 0; t < 8; ++t) {
				int const edge = t / 2;
				if (mode == TransformMode::Arch && (edge == 1 || edge == 3)) continue;
				Vector2D const ts = FromScriptVec(cur_net.tangent[t]);
				if (Dist(m, {ts.X(), ts.Y()}) <= kHandleHitRadiusPx) {
					return static_cast<HandleKind>(static_cast<int>(HandleKind::WarpTangent0) + t);
				}
			}
		}
		double u = 0.5, v = 0.5;
		if (WarpLocate(ctrl, ToScriptVec(mouse_screen), 24.0, u, v)) {
			return HandleKind::WarpInside;
		}
		return HandleKind::None;
	}

	Vector2D const piv_s = FromScriptVec(cur_pivot);
	if (Dist(m, {piv_s.X(), piv_s.Y()}) <= kPivotHitRadiusPx) return HandleKind::Pivot;

	auto const handles = ComputeEightHandles(cur_quad);
	for (int i = 0; i < 8; ++i) {
		Vector2D const hs = FromScriptVec(handles[i]);
		if (Dist(m, {hs.X(), hs.Y()}) <= kHandleHitRadiusPx) {
			return static_cast<HandleKind>(i);
		}
	}

	Quad2d screen_quad{};
	for (int i = 0; i < 4; ++i) {
		Vector2D const p = FromScriptVec(cur_quad[i]);
		screen_quad[i] = {p.X(), p.Y()};
	}
	if (PointInQuad(m, screen_quad)) return HandleKind::InsideMove;
	return HandleKind::OutsideRotate;
}

wxCursor VisualToolFreeTransform::GetCursor() const {
	if (!active_line) return wxNullCursor;
	HandleKind const hk = dragging ? active_handle : hover_handle;
	int const hi = static_cast<int>(hk);
	if (hk == HandleKind::ArchMidTop || hk == HandleKind::ArchMidBottom) {
		return wxCursor(wxCURSOR_SIZENS);
	}
	if (hi >= static_cast<int>(HandleKind::WarpCorner0) && hi <= static_cast<int>(HandleKind::WarpTangent0) + 7) {
		return wxCursor(wxCURSOR_CROSS);
	}
	if (hk == HandleKind::WarpInside) {
		return wxCursor(mode == TransformMode::Warp ? wxCURSOR_HAND : wxCURSOR_SIZING);
	}
	switch (hk) {
		case HandleKind::CornerUL:
		case HandleKind::CornerLR:
			return wxCursor(wxCURSOR_SIZENWSE);
		case HandleKind::CornerUR:
		case HandleKind::CornerLL:
			return wxCursor(wxCURSOR_SIZENESW);
		case HandleKind::EdgeTop:
		case HandleKind::EdgeBottom:
			return wxCursor(wxCURSOR_SIZENS);
		case HandleKind::EdgeLeft:
		case HandleKind::EdgeRight:
			return wxCursor(wxCURSOR_SIZEWE);
		case HandleKind::Pivot:
			return wxCursor(wxCURSOR_CROSS);
		case HandleKind::InsideMove:
			return wxCursor(wxCURSOR_SIZING);
		case HandleKind::OutsideRotate:
			return wxCursor(wxCURSOR_HAND);
		default:
			return wxNullCursor;
	}
}

void VisualToolFreeTransform::UpdateFreeStateFromQuad(
	Quad2d const& new_quad,
	Vec2d const& new_pivot,
	bool perspective_drag,
	bool force_preview)
{
	if (session_snapshots.empty() ||
		drag_start_free_state.lines.size() != session_snapshots.size()) {
		return;
	}

	auto const h_opt = SolveHomography(drag_start_quad, new_quad);
	if (!h_opt) return;
	Matrix3x3 const& H = *h_opt;
	double const sz = ScreenZ();

	PointMapFn clip_map;
	if (deform_clips) {
		clip_map = [H](Vec2d pt) -> Vec2d {
			bool ok = false;
			Vec2d const r = H.Apply(pt, &ok);
			return (ok && std::isfinite(r.x) && std::isfinite(r.y)) ? r : pt;
		};
	}

	FreeSessionState next_state = drag_start_free_state;
	for (size_t i = 0; i < session_snapshots.size(); ++i) {
		auto const& snap = session_snapshots[i];
		auto const& base_ls = drag_start_free_state.lines[i];
		if (!snap.line) continue;

		Quad2d target_q{};
		bool ok_all = true;
		for (int k = 0; k < 4; ++k) {
			bool ok = false;
			target_q[k] = H.Apply(base_ls.quad[k], &ok);
			if (!ok) { ok_all = false; break; }
		}
		if (!ok_all) continue;

		Vec2d mapped_pivot = new_pivot;
		if (snap.line != active_line) {
			bool ok = false;
			Vec2d const p0 = base_ls.params.has_org ? base_ls.params.org : QuadProjectiveCenter(base_ls.quad);
			mapped_pivot = H.Apply(p0, &ok);
			if (!ok) mapped_pivot = QuadProjectiveCenter(target_q);
		}

		OrgSolveMode org_mode = OrgSolveMode::KeepCustom;
		if (perspective_drag) {
			org_mode = use_nofax_org ? OrgSolveMode::MinimizeFax : OrgSolveMode::QuadCenter;
		}

		auto solved = SolveAssParamsFromQuad(
			target_q, snap.bounds, base_ls.params.align, sz, org_mode, mapped_pivot);
		if (!solved) continue;

		bool const keep_org = perspective_drag || base_ls.params.has_org ||
			Dist(mapped_pivot, QuadProjectiveCenter(target_q)) > 0.5;
		auto const* style = c->ass->GetStyle(snap.line->Style);

		std::string new_text = BuildTransformedAssText(base_ls.text, style, *solved, keep_org);
		if (deform_clips && clip_map) {
			new_text = TransformClipsInAssText(new_text, clip_map, false, 8.0);
		}

		next_state.lines[i].text = std::move(new_text);
		next_state.lines[i].params = *solved;
		next_state.lines[i].quad = ProjectAssQuad(snap.bounds, *solved, sz);

		if (snap.line == active_line) {
			cur_params = *solved;
			cur_quad = next_state.lines[i].quad;
			cur_pivot = keep_org ? cur_params.org : QuadProjectiveCenter(cur_quad);
			next_state.active_params = cur_params;
			next_state.active_quad = cur_quad;
			next_state.active_pivot = cur_pivot;
		}
	}

	cur_free_state = std::move(next_state);
	if (!free_dirty) {
		free_dirty = true;
		UpdateActionBarState();
	}
	PushLiveFreePreviewToVideo(force_preview);
}

void VisualToolFreeTransform::OnMouseEvent(wxMouseEvent &event) {
	if (event.Leaving()) {
		if (!dragging && hover_handle != HandleKind::None) {
			hover_handle = HandleKind::None;
			parent->SetCursor(wxNullCursor);
			parent->Render();
		}
		return;
	}

	shift_down = event.ShiftDown();
	ctrl_down = event.CmdDown();
	alt_down = event.AltDown();

	if (!active_line) return;
	Vector2D const mouse_screen(event.GetPosition());
	Vec2d const mouse_script = ToScriptVec(mouse_screen);

	if (event.LeftDClick()) {
		if (mode == TransformMode::Free && HitTestHandle(mouse_screen) == HandleKind::Pivot) {
			CenterPivot();
			parent->Render();
			return;
		}
		OnDoubleClick();
		return;
	}

	if (event.LeftDown()) {
		active_handle = HitTestHandle(mouse_screen);
		if (active_handle == HandleKind::None) return;

		dragging = true;
		drag_moved = false;
		drag_start_script = mouse_script;
		drag_start_quad = cur_quad;
		drag_start_pivot = cur_pivot;
		drag_start_net = cur_net;

		if (mode != TransformMode::Free) {
			if (active_handle == HandleKind::WarpInside) {
				std::array<Vec2d, 16> ctrl{};
				WarpControls(cur_net, ctrl);
				WarpLocate(ctrl, mouse_script, 24.0, drag_warp_u, drag_warp_v);
			}
		} else {
			if (cur_free_state.lines.size() != session_snapshots.size()) {
				CaptureSelectionSnapshots(session_snapshots, false);
				InitFreeSessionState();
			}
			drag_start_free_state = cur_free_state;
		}

		if (!parent->HasCapture()) parent->CaptureMouse();
		parent->SetCursor(GetCursor());
		parent->Render();
		return;
	}

	if (event.LeftUp() && dragging) {
		bool const moved = drag_moved;
		dragging = false;
		drag_moved = false;
		active_handle = HandleKind::None;
		if (parent->HasCapture()) parent->ReleaseMouse();

		if (moved) {
			if (mode != TransformMode::Free) {
				PushWarpUndo(drag_start_net);
				PushLiveWarpPreviewToVideo(true);
			} else {
				PushFreeUndo(drag_start_free_state);
				PushLiveFreePreviewToVideo(true);
			}
		}
		hover_handle = HitTestHandle(mouse_screen);
		parent->SetCursor(GetCursor());
		parent->Render();
		return;
	}

	if (!dragging) {
		HandleKind const nh = HitTestHandle(mouse_screen);
		if (nh != hover_handle) {
			hover_handle = nh;
			parent->SetCursor(GetCursor());
			parent->Render();
		}
		return;
	}

	Vec2d const delta = Sub(mouse_script, drag_start_script);
	if (!drag_moved && std::hypot(delta.x, delta.y) < 0.5) return;
	drag_moved = true;

	// -----------------------------------------------------------------------
	// Arch / Warp / Distort live WYSIWYG drag
	// -----------------------------------------------------------------------
	if (mode != TransformMode::Free) {
		cur_net = drag_start_net;
		int const hi = static_cast<int>(active_handle);
		int const c_base = static_cast<int>(HandleKind::WarpCorner0);
		int const t_base = static_cast<int>(HandleKind::WarpTangent0);

		if (active_handle == HandleKind::ArchMidTop || active_handle == HandleKind::ArchMidBottom) {
			Vec2d const td = Mul(delta, 4.0 / 3.0);
			bool const is_top = (active_handle == HandleKind::ArchMidTop);
			int const t0 = is_top ? 0 : 4;
			int const t1 = is_top ? 1 : 5;
			int const o0 = is_top ? 4 : 0;
			int const o1 = is_top ? 5 : 1;

			cur_net.tangent[t0] = Add(drag_start_net.tangent[t0], td);
			cur_net.tangent[t1] = Add(drag_start_net.tangent[t1], td);

			if (alt_down) {
				Vec2d const inv_td = Mul(td, -1.0);
				cur_net.tangent[o0] = Add(drag_start_net.tangent[o0], inv_td);
				cur_net.tangent[o1] = Add(drag_start_net.tangent[o1], inv_td);
			} else if (!shift_down) {
				cur_net.tangent[o0] = Add(drag_start_net.tangent[o0], td);
				cur_net.tangent[o1] = Add(drag_start_net.tangent[o1], td);
			}
		} else if (hi >= c_base && hi < c_base + 4) {
			int const ci = hi - c_base;
			if (mode == TransformMode::Distort) {
				cur_net.corner[ci] = Add(drag_start_net.corner[ci], delta);
				WarpResetFromQuad(cur_net.corner, cur_net);
			} else {
				WarpMoveCorner(cur_net, ci, delta);
			}
		} else if (hi >= t_base && hi < t_base + 8) {
			int const ti = hi - t_base;
			cur_net.tangent[ti] = Add(drag_start_net.tangent[ti], delta);

			if (mode == TransformMode::Arch) {
				int const edge = ti / 2;
				int const peer = edge * 2 + (1 - (ti % 2));
				if (alt_down) {
					Vec2d const loc_d = Sub(rest_box.ToLocal(Add(rest_box.centre, delta)), rest_box.ToLocal(rest_box.centre));
					Vec2d const mir_d = Sub(rest_box.ToScript({-loc_d.x, loc_d.y}), rest_box.centre);
					cur_net.tangent[peer] = Add(drag_start_net.tangent[peer], mir_d);
				}
				if (shift_down) {
					int const opp_map[8] = {5, 4, 7, 6, 1, 0, 3, 2};
					int const opp = opp_map[ti];
					cur_net.tangent[opp] = Add(drag_start_net.tangent[opp], delta);
					if (alt_down) {
						int const opp_peer = opp_map[peer];
						Vec2d const loc_d = Sub(rest_box.ToLocal(Add(rest_box.centre, delta)), rest_box.ToLocal(rest_box.centre));
						Vec2d const mir_d = Sub(rest_box.ToScript({-loc_d.x, loc_d.y}), rest_box.centre);
						cur_net.tangent[opp_peer] = Add(drag_start_net.tangent[opp_peer], mir_d);
					}
				}
			}
		} else if (active_handle == HandleKind::WarpInside) {
			if (mode == TransformMode::Warp) {
				WarpDragInside(cur_net, drag_warp_u, drag_warp_v, delta);
			} else {
				for (auto &pt : cur_net.corner) pt = Add(pt, delta);
				for (auto &pt : cur_net.tangent) pt = Add(pt, delta);
			}
		}

		if (!warp_dirty) {
			warp_dirty = true;
			UpdateActionBarState();
		}
		PushLiveWarpPreviewToVideo(false);
		parent->Render();
		return;
	}

	// -----------------------------------------------------------------------
	// Free Mode (PS 8-Handle Affine Box — Unified Low-Latency Session)
	// -----------------------------------------------------------------------
	if (active_handle == HandleKind::Pivot) {
		Vec2d new_piv = Add(drag_start_pivot, delta);
		Vec2d const center = QuadProjectiveCenter(drag_start_quad);
		if (Dist(new_piv, center) < 8.0) new_piv = center;
		cur_pivot = new_piv;
		UpdateFreeStateFromQuad(drag_start_quad, cur_pivot, false, false);
		parent->Render();
		return;
	}

	if (active_handle == HandleKind::InsideMove) {
		Vec2d d = delta;
		if (shift_down) {
			if (std::fabs(d.x) >= std::fabs(d.y)) d.y = 0.0;
			else d.x = 0.0;
		}
		Quad2d nq = drag_start_quad;
		for (auto &pt : nq) pt = Add(pt, d);
		UpdateFreeStateFromQuad(nq, Add(drag_start_pivot, d), false, false);
		parent->Render();
		return;
	}

	if (active_handle == HandleKind::OutsideRotate) {
		Vec2d const v0 = Sub(drag_start_script, drag_start_pivot);
		Vec2d const v1 = Sub(mouse_script, drag_start_pivot);
		if (std::hypot(v0.x, v0.y) < 1e-3 || std::hypot(v1.x, v1.y) < 1e-3) return;
		double deg = -(std::atan2(v1.y, v1.x) - std::atan2(v0.y, v0.x)) * (180.0 / std::numbers::pi);
		if (shift_down) deg = std::round(deg / 15.0) * 15.0;
		Matrix3x3 const rot_mat = MakeAffineTransform2D(drag_start_pivot, {0.0, 0.0}, 1.0, 1.0, deg);
		Quad2d nq{};
		for (int i = 0; i < 4; ++i) nq[i] = rot_mat.Apply(drag_start_quad[i]);
		UpdateFreeStateFromQuad(nq, drag_start_pivot, false, false);
		parent->Render();
		return;
	}

	int const hi = static_cast<int>(active_handle);
	if (hi >= 0 && hi <= 3) {
		if (ctrl_down) {
			Quad2d nq = drag_start_quad;
			nq[hi] = Add(drag_start_quad[hi], delta);
			UpdateFreeStateFromQuad(nq, QuadProjectiveCenter(nq), true, false);
			parent->Render();
			return;
		}
		Vec2d const anchor = alt_down ? drag_start_pivot : drag_start_quad[(hi + 2) % 4];
		Vec2d const u_axis = Sub(drag_start_quad[1], drag_start_quad[0]);
		Vec2d const v_axis = Sub(drag_start_quad[3], drag_start_quad[0]);
		Vec2d const u_hat = Mul(u_axis, 1.0 / std::max(1e-3, std::hypot(u_axis.x, u_axis.y)));
		Vec2d const v_hat = Mul(v_axis, 1.0 / std::max(1e-3, std::hypot(v_axis.x, v_axis.y)));
		Vec2d const ov = Sub(drag_start_quad[hi], anchor);
		Vec2d const cv = Sub(Add(drag_start_quad[hi], delta), anchor);
		double const ou = ov.x * u_hat.x + ov.y * u_hat.y;
		double const ovp = ov.x * v_hat.x + ov.y * v_hat.y;
		double sx = std::fabs(ou) > 1e-3 ? ((cv.x * u_hat.x + cv.y * u_hat.y) / ou) : 1.0;
		double sy = std::fabs(ovp) > 1e-3 ? ((cv.x * v_hat.x + cv.y * v_hat.y) / ovp) : 1.0;
		if (shift_down) {
			double const u = (std::fabs(sx) + std::fabs(sy)) * 0.5;
			sx = sx < 0 ? -u : u;
			sy = sy < 0 ? -u : u;
		}
		if (std::fabs(sx) < 0.02) sx = sx < 0 ? -0.02 : 0.02;
		if (std::fabs(sy) < 0.02) sy = sy < 0 ? -0.02 : 0.02;
		Quad2d nq{};
		for (int i = 0; i < 4; ++i) {
			Vec2d const d = Sub(drag_start_quad[i], anchor);
			nq[i] = Add(anchor, Add(Mul(u_hat, (d.x * u_hat.x + d.y * u_hat.y) * sx), Mul(v_hat, (d.x * v_hat.x + d.y * v_hat.y) * sy)));
		}
		Vec2d const dp = Sub(drag_start_pivot, anchor);
		Vec2d const np = Add(anchor, Add(Mul(u_hat, (dp.x * u_hat.x + dp.y * u_hat.y) * sx), Mul(v_hat, (dp.x * v_hat.x + dp.y * v_hat.y) * sy)));
		UpdateFreeStateFromQuad(nq, np, false, false);
		parent->Render();
		return;
	}

	if (hi >= 4 && hi <= 7) {
		Vec2d const u_axis = Sub(drag_start_quad[1], drag_start_quad[0]);
		Vec2d const v_axis = Sub(drag_start_quad[3], drag_start_quad[0]);
		Vec2d const u_hat = Mul(u_axis, 1.0 / std::max(1e-3, std::hypot(u_axis.x, u_axis.y)));
		Vec2d const v_hat = Mul(v_axis, 1.0 / std::max(1e-3, std::hypot(v_axis.x, v_axis.y)));
		if (ctrl_down) {
			Quad2d nq = drag_start_quad;
			if (hi == 4 || hi == 6) {
				Vec2d const sh = Mul(u_hat, delta.x * u_hat.x + delta.y * u_hat.y);
				if (hi == 4) { nq[0] = Add(nq[0], sh); nq[1] = Add(nq[1], sh); }
				else         { nq[2] = Add(nq[2], sh); nq[3] = Add(nq[3], sh); }
			} else {
				Vec2d const sh = Mul(v_hat, delta.x * v_hat.x + delta.y * v_hat.y);
				if (hi == 5) { nq[1] = Add(nq[1], sh); nq[2] = Add(nq[2], sh); }
				else         { nq[0] = Add(nq[0], sh); nq[3] = Add(nq[3], sh); }
			}
			UpdateFreeStateFromQuad(nq, drag_start_pivot, false, false);
			parent->Render();
			return;
		}
		auto const handles = ComputeEightHandles(drag_start_quad);
		Vec2d const anchor = alt_down ? drag_start_pivot : handles[4 + ((hi - 4 + 2) % 4)];
		bool const scale_x = (hi == 5 || hi == 7);
		Vec2d const axis = scale_x ? u_hat : v_hat;
		Vec2d const ov = Sub(handles[hi], anchor);
		Vec2d const cv = Sub(Add(handles[hi], delta), anchor);
		double const op = ov.x * axis.x + ov.y * axis.y;
		double s = std::fabs(op) > 1e-3 ? ((cv.x * axis.x + cv.y * axis.y) / op) : 1.0;
		if (std::fabs(s) < 0.02) s = s < 0 ? -0.02 : 0.02;
		double const sx = scale_x ? s : 1.0;
		double const sy = scale_x ? 1.0 : s;
		Quad2d nq{};
		for (int i = 0; i < 4; ++i) {
			Vec2d const d = Sub(drag_start_quad[i], anchor);
			nq[i] = Add(anchor, Add(Mul(u_hat, (d.x * u_hat.x + d.y * u_hat.y) * sx), Mul(v_hat, (d.x * v_hat.x + d.y * v_hat.y) * sy)));
		}
		Vec2d const dp = Sub(drag_start_pivot, anchor);
		Vec2d const np = Add(anchor, Add(Mul(u_hat, (dp.x * u_hat.x + dp.y * u_hat.y) * sx), Mul(v_hat, (dp.x * v_hat.x + dp.y * v_hat.y) * sy)));
		UpdateFreeStateFromQuad(nq, np, false, false);
		parent->Render();
	}
}

bool VisualToolFreeTransform::OnKeyDown(wxKeyEvent &event) {
	if (!active_line) return false;
	int const kc = event.GetKeyCode();

	if (kc == WXK_ESCAPE) {
		CancelSession();
		return true;
	}
	if (kc == WXK_RETURN || kc == WXK_NUMPAD_ENTER) {
		AcceptSession();
		return true;
	}
	if (event.CmdDown() && (kc == 'Z' || kc == 'z')) {
		if (event.ShiftDown()) {
			bool const has_redo = (mode == TransformMode::Free) ? !free_redo_stack.empty() : !redo_stack.empty();
			if (!has_redo) return false; // Pass through to Aegisub main document Redo after Accept!
			SessionRedo();
		} else {
			bool const has_undo = (mode == TransformMode::Free) ? !free_undo_stack.empty() : !undo_stack.empty();
			if (!has_undo) return false; // Pass through to Aegisub main document Undo after Accept!
			SessionUndo();
		}
		return true;
	}
	if (event.CmdDown() && (kc == 'Y' || kc == 'y')) {
		bool const has_redo = (mode == TransformMode::Free) ? !free_redo_stack.empty() : !redo_stack.empty();
		if (!has_redo) return false; // Pass through to Aegisub main document Redo after Accept!
		SessionRedo();
		return true;
	}
	if (!event.HasAnyModifiers()) {
		if (kc == '1') { SetMode(TransformMode::Arch); return true; }
		if (kc == '2') { SetMode(TransformMode::Warp); return true; }
		if (kc == '3') { SetMode(TransformMode::Distort); return true; }
		if (kc == '4') { SetMode(TransformMode::Free); return true; }
	}

	double const step = event.ShiftDown() ? 10.0 : 1.0;
	Vec2d d{0.0, 0.0};
	if (kc == WXK_LEFT) d.x = -step;
	else if (kc == WXK_RIGHT) d.x = step;
	else if (kc == WXK_UP) d.y = -step;
	else if (kc == WXK_DOWN) d.y = step;
	else return false;

	if (mode != TransformMode::Free) {
		PushWarpUndo(cur_net);
		for (auto &pt : cur_net.corner) pt = Add(pt, d);
		for (auto &pt : cur_net.tangent) pt = Add(pt, d);
		PushLiveWarpPreviewToVideo(true);
		parent->Render();
		return true;
	}

	if (cur_free_state.lines.size() != session_snapshots.size()) {
		CaptureSelectionSnapshots(session_snapshots, false);
		InitFreeSessionState();
	}
	PushFreeUndo(cur_free_state);
	drag_start_quad = cur_quad;
	drag_start_pivot = cur_pivot;
	drag_start_free_state = cur_free_state;
	Quad2d nq = drag_start_quad;
	for (auto &pt : nq) pt = Add(pt, d);
	UpdateFreeStateFromQuad(nq, Add(drag_start_pivot, d), false, true);
	parent->Render();
	return true;
}

void VisualToolFreeTransform::OnDoubleClick() {
	if (mode == TransformMode::Free) CenterPivot();
	else {
		PushWarpUndo(cur_net);
		WarpReset(rest_box, cur_net);
		warp_dirty = false;
		RestoreLiveVideoPreview();
		UpdateActionBarState();
	}
	parent->Render();
}

void VisualToolFreeTransform::CenterPivot() {
	if (!active_line || cur_free_state.lines.size() != session_snapshots.size()) return;
	PushFreeUndo(cur_free_state);
	cur_pivot = QuadProjectiveCenter(cur_quad);
	cur_params.org = cur_pivot;
	cur_params.has_org = false;
	for (size_t i = 0; i < session_snapshots.size(); ++i) {
		auto &ls = cur_free_state.lines[i];
		ls.params.org = QuadProjectiveCenter(ls.quad);
		ls.params.has_org = false;
		auto const* style = c->ass->GetStyle(session_snapshots[i].line->Style);
		ls.text = BuildTransformedAssText(ls.text, style, ls.params, false);
	}
	cur_free_state.active_params = cur_params;
	cur_free_state.active_pivot = cur_pivot;
	PushLiveFreePreviewToVideo(true);
	parent->Render();
}

void VisualToolFreeTransform::ApplyFlip(bool horizontal) {
	if (!active_line) return;
	if (mode != TransformMode::Free) {
		PushWarpUndo(cur_net);
		Vec2d const c0 = rest_box.centre;
		auto mirror = [&](Vec2d p) -> Vec2d {
			return horizontal ? Vec2d{2.0 * c0.x - p.x, p.y} : Vec2d{p.x, 2.0 * c0.y - p.y};
		};
		for (auto &pt : cur_net.corner) pt = mirror(pt);
		for (auto &pt : cur_net.tangent) pt = mirror(pt);
		for (auto &pt : cur_net.inner) {
			if (horizontal) pt.x = -pt.x;
			else pt.y = -pt.y;
		}
		PushLiveWarpPreviewToVideo(true);
		parent->Render();
		return;
	}

	if (cur_free_state.lines.size() != session_snapshots.size()) {
		CaptureSelectionSnapshots(session_snapshots, false);
		InitFreeSessionState();
	}
	PushFreeUndo(cur_free_state);
	double const sz = ScreenZ();
	for (size_t i = 0; i < session_snapshots.size(); ++i) {
		auto &ls = cur_free_state.lines[i];
		auto const& snap = session_snapshots[i];
		if (!snap.line) continue;
		if (horizontal) ls.params.fry += 180.0;
		else            ls.params.frx += 180.0;
		if (ls.params.frx >= 360.0) ls.params.frx -= 360.0;
		if (ls.params.fry >= 360.0) ls.params.fry -= 360.0;
		auto const* style = c->ass->GetStyle(snap.line->Style);
		ls.text = BuildTransformedAssText(ls.text, style, ls.params, ls.params.has_org);
		ls.quad = ProjectAssQuad(snap.bounds, ls.params, sz);
		if (snap.line == active_line) {
			cur_params = ls.params;
			cur_quad = ls.quad;
			cur_pivot = ls.params.has_org ? ls.params.org : QuadProjectiveCenter(cur_quad);
		}
	}
	cur_free_state.active_params = cur_params;
	cur_free_state.active_quad = cur_quad;
	cur_free_state.active_pivot = cur_pivot;
	PushLiveFreePreviewToVideo(true);
	parent->Render();
}

void VisualToolFreeTransform::ResetTransform() {
	if (!active_line) return;
	if (mode != TransformMode::Free) {
		PushWarpUndo(cur_net);
		WarpReset(rest_box, cur_net);
		warp_dirty = false;
		RestoreLiveVideoPreview();
		UpdateActionBarState();
		parent->Render();
		return;
	}

	if (cur_free_state.lines.size() != session_snapshots.size()) {
		CaptureSelectionSnapshots(session_snapshots, false);
		InitFreeSessionState();
	}
	PushFreeUndo(cur_free_state);
	double const sz = ScreenZ();
	for (size_t i = 0; i < session_snapshots.size(); ++i) {
		auto &ls = cur_free_state.lines[i];
		auto const& snap = session_snapshots[i];
		if (!snap.line) continue;
		auto const* style = c->ass->GetStyle(snap.line->Style);
		ls.params.fscx = style ? style->scalex : 100.0;
		ls.params.fscy = style ? style->scaley : 100.0;
		ls.params.frx = 0.0;
		ls.params.fry = 0.0;
		ls.params.frz = style ? style->angle : 0.0;
		ls.params.fax = 0.0;
		ls.params.fay = 0.0;
		ls.params.has_org = false;
		ls.params.org = ls.params.pos;
		ls.text = StripTransformOverridesFromText(ls.text);
		ls.quad = ProjectAssQuad(snap.bounds, ls.params, sz);
		if (snap.line == active_line) {
			cur_params = ls.params;
			cur_quad = ls.quad;
			cur_pivot = QuadProjectiveCenter(cur_quad);
		}
	}
	cur_free_state.active_params = cur_params;
	cur_free_state.active_quad = cur_quad;
	cur_free_state.active_pivot = cur_pivot;
	PushLiveFreePreviewToVideo(true);
	parent->Render();
}

} // namespace hibiki
