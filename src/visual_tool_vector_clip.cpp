// Copyright (c) 2011, Thomas Goyne <plorkyeran@aegisub.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Aegisub Project http://www.aegisub.org/

#include "visual_tool_vector_clip.h"

#include "ass_dialogue.h"
#include "compat.h"
#include "format.h"
#include "hibiki/visual_icons.h"
#include "include/aegisub/context.h"
#include "libresrc/libresrc.h"
#include "options.h"
#include "selection_controller.h"
#include "vector_brush.h"
#include "video_display.h"

#include <algorithm>
#include <boost/range/algorithm/copy.hpp>
#include <boost/range/algorithm/set_algorithm.hpp>
#include <wx/bmpbndl.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/toolbar.h>

namespace {
	constexpr int BUTTON_ID_BASE = 1300;

	wxBitmapBundle MakeActionBarIcon(char const* kind) {
		return hibiki::MakeNativeStyleVisualIconBundle(16, kind);
	}
}

VisualToolVectorClip::VisualToolVectorClip(VideoDisplay *parent, agi::Context *context, bool drawing)
: VisualTool<VisualToolVectorClipDraggableFeature>(parent, context)
, spline(this)
, featureSize(OPT_GET("Tool/Visual/Shape Handle Size")->GetInt())
, drawing_mode(drawing)
{
}

VisualToolVectorClip::~VisualToolVectorClip() {
	brush_popup.Close();
	if (toolBar) {
		toolBar->Unbind(wxEVT_TOOL, &VisualToolVectorClip::OnSubTool, this);
		toolBar = nullptr;
	}
	if (action_bar_host) {
		action_bar_host->Show(false);
		action_bar_host->DestroyChildren();
	}
	btn_new_shape = nullptr;
	btn_to_transform = nullptr;
	cb_brush_erase = nullptr;
	sp_brush_radius = nullptr;
	lbl_brush_radius = nullptr;
	lbl_status = nullptr;
}

void VisualToolVectorClip::AddTool(std::string command_name, VisualToolVectorClipMode m) {
	cmd::Command *command = cmd::get(command_name);
	int icon_size = OPT_GET("App/Toolbar Icon Size")->GetInt();
	auto icon = command->Icon(icon_size);
	if (m == VCLIP_BRUSH) icon = VisualToolPopup::WithMenuArrow(icon);
	toolBar->AddTool(BUTTON_ID_BASE + m, command->StrDisplay(c), icon, command->GetTooltip("Video"), wxITEM_CHECK);
}

void VisualToolVectorClip::BuildNativeActionBar() {
	if (!parent) return;
	wxPanel *host = parent->GetActionBarHost();
	if (!host) return;

	action_bar_host = host;
	host->DestroyChildren();
	btn_new_shape = nullptr;
	btn_to_transform = nullptr;
	cb_brush_erase = nullptr;
	sp_brush_radius = nullptr;
	lbl_brush_radius = nullptr;
	lbl_status = nullptr;

	auto *row = new wxBoxSizer(wxHORIZONTAL);

	if (drawing_mode) {
		btn_new_shape = new wxButton(host, wxID_ANY, _("New Shape"),
			wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
		btn_new_shape->SetBitmap(MakeActionBarIcon("shape_tool"));
		btn_new_shape->SetBitmapMargins(4, 0);
		btn_new_shape->SetToolTip(_("Draw a new vector shape"));
		btn_new_shape->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			auto *ctx = c;
			parent->CallAfter([ctx]() { cmd::call("video/tool/shape", ctx); });
		});

		btn_to_transform = new wxButton(host, wxID_ANY, _("Free Transform"),
			wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
		btn_to_transform->SetBitmap(MakeActionBarIcon("main_warp"));
		btn_to_transform->SetBitmapMargins(4, 0);
		btn_to_transform->SetToolTip(_("Switch to Free Transform / Warp"));
		btn_to_transform->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			auto *ctx = c;
			parent->CallAfter([ctx]() { cmd::call("hibiki/video/tool/free_transform", ctx); });
		});

		row->Add(btn_new_shape, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
		row->Add(btn_to_transform, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
		row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, dpi::FromDIP(host, 18)), wxLI_VERTICAL),
			0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	}

	// 画笔内联快捷控件（进入画笔子工具时直接可见，无需每次右键弹窗）
	cb_brush_erase = new wxCheckBox(host, wxID_ANY, _("Erase (E)"));
	cb_brush_erase->SetValue(erase);
	cb_brush_erase->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &e) {
		erase = e.IsChecked();
		parent->SetFocus();
		parent->Render();
	});

	lbl_brush_radius = new wxStaticText(host, wxID_ANY, _("Radius:"));
	sp_brush_radius = new wxSpinCtrl(host, wxID_ANY, wxEmptyString,
		wxDefaultPosition, dpi::FromDIP(host, wxSize(64, -1)), wxSP_ARROW_KEYS, 2, 200, brush_radius);
	sp_brush_radius->SetToolTip(_("Brush radius (px) ([ / ])"));
	sp_brush_radius->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent &e) {
		brush_radius = std::clamp(e.GetPosition(), 2, 200);
		parent->Render();
	});

	row->Add(cb_brush_erase, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, drawing_mode ? 0 : dpi::FromDIP(host, 6));
	row->Add(lbl_brush_radius, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 8));
	row->Add(sp_brush_radius, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));

	if (drawing_mode) {
		lbl_status = new wxStaticText(host, wxID_ANY, wxEmptyString);
		row->Add(lbl_status, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 10));
	}

	row->AddStretchSpacer(1);

	auto *root = new wxBoxSizer(wxVERTICAL);
	root->Add(row, 0, wxEXPAND | wxTOP | wxBOTTOM, dpi::FromDIP(host, 3));
	root->Add(new wxStaticLine(host, wxID_ANY), 0, wxEXPAND);
	host->SetSizer(root);

	UpdateActionBarState();
}

void VisualToolVectorClip::UpdateActionBarState() {
	if (!action_bar_host) return;

	bool const brush_active = (mode == VCLIP_BRUSH);
	bool const show_bar = drawing_mode || brush_active;

	if (cb_brush_erase) {
		cb_brush_erase->SetValue(erase);
		cb_brush_erase->Show(brush_active);
	}
	if (lbl_brush_radius) lbl_brush_radius->Show(brush_active);
	if (sp_brush_radius) {
		if (sp_brush_radius->GetValue() != brush_radius)
			sp_brush_radius->SetValue(brush_radius);
		sp_brush_radius->Show(brush_active);
	}
	if (btn_to_transform) {
		btn_to_transform->Enable(active_line != nullptr);
	}
	if (lbl_status) {
		if (!active_line)
			lbl_status->SetLabel(wxEmptyString);
		else if (!editable)
			lbl_status->SetLabel(_("No editable \\p drawing on active line"));
		else
			lbl_status->SetLabel(wxEmptyString);
	}

	bool const was_shown = action_bar_host->IsShown();
	action_bar_host->Show(show_bar);
	action_bar_host->Layout();
	if (was_shown != show_bar) {
		if (auto *p = action_bar_host->GetParent()) p->Layout();
		if (parent && parent->GetGrandParent()) parent->GetGrandParent()->Layout();
	}
}

void VisualToolVectorClip::SetToolbar(wxToolBar *tb) {
	this->toolBar = tb;

	toolBar->AddSeparator();

	AddTool("video/tool/vclip/drag", VCLIP_DRAG);
	AddTool("video/tool/vclip/line", VCLIP_LINE);
	AddTool("video/tool/vclip/bicubic", VCLIP_BICUBIC);
	AddTool("video/tool/vclip/brush", VCLIP_BRUSH);
	toolBar->AddSeparator();
	AddTool("video/tool/vclip/convert", VCLIP_CONVERT);
	AddTool("video/tool/vclip/append", VCLIP_APPEND);
	AddTool("video/tool/vclip/insert", VCLIP_INSERT);
	AddTool("video/tool/vclip/remove", VCLIP_REMOVE);
	toolBar->AddSeparator();
	AddTool("video/tool/vclip/freehand", VCLIP_FREEHAND);
	AddTool("video/tool/vclip/freehand_smooth", VCLIP_FREEHAND_SMOOTH);

	toolBar->ToggleTool(BUTTON_ID_BASE + VCLIP_DRAG, true);
	toolBar->Realize();
	toolBar->Show(true);
	toolBar->Bind(wxEVT_TOOL, &VisualToolVectorClip::OnSubTool, this);
	brush_popup.BindToTool(toolBar, BUTTON_ID_BASE + VCLIP_BRUSH, [this] {
		if (holding || dragging) return;
		SetSubTool(VCLIP_BRUSH);
		BrushSettings();
		parent->Render();
	});

	BuildNativeActionBar();
	SetSubTool(drawing_mode || !features.empty() ? VCLIP_DRAG : VCLIP_LINE);
}

void VisualToolVectorClip::OnSubTool(wxCommandEvent& event) {
	int const id = event.GetId() - BUTTON_ID_BASE;
	if (id < 0 || id >= VCLIP_LAST) {
		event.Skip();
		return;
	}
	SetSubTool(id);
	parent->SetFocus();
	parent->Render();
}

void VisualToolVectorClip::BrushSettings() {
	auto panel = brush_popup.Create(toolBar);
	auto layout = new wxBoxSizer(wxVERTICAL);
	brush_popup.AddModes(layout, _("Paint"), _("Erase"), !erase, [this](bool paint) {
		erase = !paint;
		UpdateActionBarState();
		parent->Render();
	});
	int padding = panel->FromDIP(10);
	auto hint = new wxStaticText(panel, wxID_ANY, _("Hold Alt to reverse"));
	layout->Add(hint, 0, wxLEFT | wxRIGHT | wxBOTTOM, padding);
	auto label = new wxStaticText(panel, wxID_ANY, fmt_tl("Brush radius: %d px", brush_radius));
	layout->Add(label, 0, wxEXPAND | wxLEFT | wxRIGHT, padding);
	auto slider = new wxSlider(panel, wxID_ANY, brush_radius, 2, 200, wxDefaultPosition,
		wxSize(panel->FromDIP(220), -1), wxSL_HORIZONTAL);
	layout->Add(slider, 0, wxEXPAND | wxALL, padding);
	slider->Bind(wxEVT_SLIDER, [this, label](wxCommandEvent& event) {
		brush_radius = event.GetInt();
		label->SetLabel(fmt_tl("Brush radius: %d px", brush_radius));
		UpdateActionBarState();
		parent->Render();
	});
	brush_popup.Show(toolBar, layout);
}

bool VisualToolVectorClip::OnKeyDown(wxKeyEvent& event) {
	if (mode != VCLIP_BRUSH) return false;
	if (holding && event.GetKeyCode() == WXK_ESCAPE) {
		holding = false;
		parent->ReleaseMouse();
		stroke.clear();
		parent->Render();
		return true;
	}
	if (holding || event.HasModifiers()) return false;
	switch (event.GetKeyCode()) {
		case '[': brush_radius = std::max(2, brush_radius - 2); break;
		case ']': brush_radius = std::min(200, brush_radius + 2); break;
		case 'E': case 'e': erase = !erase; break;
		default: return false;
	}
	UpdateActionBarState();
	parent->Render();
	return true;
}

void VisualToolVectorClip::OnMouseEvent(wxMouseEvent& event) {
	if (mode != VCLIP_BRUSH) {
		VisualTool::OnMouseEvent(event);
		return;
	}
	// 画笔输入优先于节点命中测试
	mouse_pos = event.Leaving() ? Vector2D() : Vector2D(event.GetPosition());
	alt_down = event.AltDown();
	if (event.LeftDown() && active_line && editable) {
		holding = true;
		erase_stroke = erase != alt_down;
		stroke = {mouse_pos};
		parent->CaptureMouse();
	}
	else if (holding && event.LeftUp()) {
		holding = false;
		parent->ReleaseMouse();
		if (mouse_pos != stroke.back()) stroke.push_back(mouse_pos);
		if (PaintVectorStroke(spline, stroke, static_cast<float>(brush_radius), erase_stroke)) {
			MakeFeatures();
			commit_id = -1;
			Commit(_("Brush"));
			commit_id = -1;
		}
		stroke.clear();
	}
	else if (holding && mouse_pos && (mouse_pos - stroke.back()).Len() >= std::max(1.f, brush_radius * .12f))
		stroke.push_back(mouse_pos);
	parent->Render();
}

void VisualToolVectorClip::SetSubTool(int subtool) {
	if (toolBar == nullptr) {
		throw agi::InternalError("Vector clip toolbar hasn't been set yet!");
	}
	if (subtool < 0 || subtool >= VCLIP_LAST || holding || dragging) return;
	if (subtool != VCLIP_BRUSH) brush_popup.Close();
	for (int i = 0; i < VCLIP_LAST; i++)
		toolBar->ToggleTool(BUTTON_ID_BASE + i, i == subtool);

	mode = subtool;
	UpdateActionBarState();
}

int VisualToolVectorClip::GetSubTool() {
	return mode;
}

void VisualToolVectorClip::Draw() {
	if (!active_line || !editable) return;
	if (mode == VCLIP_BRUSH) {
		bool removing = holding ? erase_stroke : erase != alt_down;
		auto color = to_wx((removing ? highlight_color_secondary_opt : highlight_color_primary_opt)->GetColor());
		gl.SetLineColour(color, 1.f, 2);
		gl.SetFillColour(color, .2f);
		if (mouse_pos) {
			gl.DrawCircle(mouse_pos, static_cast<float>(brush_radius));
			gl.DrawLine(mouse_pos - Vector2D(4, 0), mouse_pos + Vector2D(4, 0));
			if (!removing) gl.DrawLine(mouse_pos - Vector2D(0, 4), mouse_pos + Vector2D(0, 4));
		}
		if (holding && !stroke.empty()) {
			gl.SetLineColour(color, 0.f);
			gl.SetFillColour(color, .45f);
			for (size_t i = 0; i < stroke.size(); ++i) {
				gl.DrawCircle(stroke[i], static_cast<float>(brush_radius));
				if (!i) continue;
				auto a = stroke[i - 1], b = stroke[i];
				auto offset = (a - b).Perpendicular().Unit() * static_cast<float>(brush_radius);
				gl.DrawTriangle(a + offset, a - offset, b + offset);
				gl.DrawTriangle(b + offset, b - offset, a - offset);
			}
		}
	}
	if (spline.empty()) return;

	std::vector<int> start;
	std::vector<int> count;
	auto points = spline.GetPointList(start, count);
	assert(!start.empty());
	assert(!count.empty());

	wxColour line_color = to_wx(line_color_primary_opt->GetColor());
	wxColour highlight_color_primary = to_wx(highlight_color_primary_opt->GetColor());
	wxColour highlight_color_secondary = to_wx(highlight_color_secondary_opt->GetColor());
	float shaded_alpha = static_cast<float>(shaded_area_alpha_opt->GetDouble());

	gl.SetLineColour(line_color, .5f, 2);
	if (drawing_mode) {
		for (size_t i = 0; i < start.size(); ++i) {
			auto begin = points.begin() + 2 * start[i];
			std::vector<float> outline(begin, begin + 2 * count[i]);
			outline.insert(outline.end(), begin, begin + 2);
			gl.DrawLineStrip(2, outline);
		}
	}
	else {
		gl.SetFillColour(*wxBLACK, shaded_alpha);
		gl.DrawMultiPolygon(points, start, count, video_pos, video_size, !inverse);
	}
	if (mode == VCLIP_BRUSH) return;

	if (mode == VCLIP_DRAG && holding && drag_start && mouse_pos) {
		Vector2D top_left = drag_start.Min(mouse_pos);
		Vector2D bottom_right = drag_start.Max(mouse_pos);
		gl.DrawDashedLine(top_left, Vector2D(top_left.X(), bottom_right.Y()), 6);
		gl.DrawDashedLine(Vector2D(top_left.X(), bottom_right.Y()), bottom_right, 6);
		gl.DrawDashedLine(bottom_right, Vector2D(bottom_right.X(), top_left.Y()), 6);
		gl.DrawDashedLine(Vector2D(bottom_right.X(), top_left.Y()), top_left, 6);
	}

	Vector2D pt;
	float t;
	Spline::iterator highlighted_curve;
	if ((mode == VCLIP_CONVERT || mode == VCLIP_INSERT) && !active_feature && points.size() > 2) {
		auto edge = spline.GetClosestParametricPoint(mouse_pos, highlighted_curve, t, pt);
		auto highlighted_points = spline.GetPointList(highlighted_curve);
		if (highlighted_points.empty() && edge.type == SplineCurve::LINE)
			highlighted_points = {edge.p1.X(), edge.p1.Y(), edge.p2.X(), edge.p2.Y()};
		if (!highlighted_points.empty()) {
			gl.SetLineColour(highlight_color_secondary, 1.f, 2);
			gl.DrawLineStrip(2, highlighted_points);
		}
	}

	gl.SetLineColour(line_color, 0.9f, 1);
	for (auto const& curve : spline) {
		if (curve.type == SplineCurve::BICUBIC) {
			gl.DrawDashedLine(curve.p1, curve.p2, 6);
			gl.DrawDashedLine(curve.p3, curve.p4, 6);
		}
	}

	for (auto& feature : features) {
		wxColour feature_color = line_color;
		if (&feature == active_feature)
			feature_color = highlight_color_primary;
		else if (sel_features.count(&feature))
			feature_color = highlight_color_secondary;
		gl.SetFillColour(feature_color, .6f);

		if (feature.type == DRAG_SMALL_SQUARE) {
			gl.SetLineColour(line_color, .5f, 1);
			gl.DrawRectangle(feature.pos - featureSize, feature.pos + featureSize);
		}
		else {
			gl.SetLineColour(feature_color, .5f, 1);
			gl.DrawCircle(feature.pos, featureSize * 2.f / 3.f);
		}
	}

	if (mode == VCLIP_LINE || mode == VCLIP_BICUBIC) {
		if (spline.size() && mouse_pos) {
			auto c0 = std::find_if(spline.rbegin(), spline.rend(),
				[](SplineCurve const& s) { return s.type == SplineCurve::POINT; });
			SplineCurve *c1 = &spline.back();
			gl.DrawDashedLine(mouse_pos, c0->p1, 6);
			gl.DrawDashedLine(mouse_pos, c1->EndPoint(), 6);
		}
	}

	if (mode == VCLIP_INSERT && pt)
		gl.DrawCircle(pt, 4);
	if (mode == VCLIP_APPEND && mouse_pos) gl.DrawCircle(mouse_pos, 4);
}

void VisualToolVectorClip::MakeFeature(size_t idx) {
	auto feat = std::make_unique<Feature>();
	feat->idx = idx;

	auto const& curve = spline[idx];
	if (curve.type == SplineCurve::POINT) {
		feat->pos = curve.p1;
		feat->type = DRAG_SMALL_CIRCLE;
		feat->point = 0;
	}
	else if (curve.type == SplineCurve::LINE) {
		feat->pos = curve.p2;
		feat->type = DRAG_SMALL_CIRCLE;
		feat->point = 1;
	}
	else if (curve.type == SplineCurve::BICUBIC) {
		feat->pos = curve.p2;
		feat->point = 1;
		feat->type = DRAG_SMALL_SQUARE;
		features.push_back(*feat.release());

		feat = std::make_unique<Feature>();
		feat->idx = idx;
		feat->pos = curve.p3;
		feat->point = 2;
		feat->type = DRAG_SMALL_SQUARE;
		features.push_back(*feat.release());

		feat = std::make_unique<Feature>();
		feat->idx = idx;
		feat->pos = curve.p4;
		feat->point = 3;
		feat->type = DRAG_SMALL_CIRCLE;
	}
	features.push_back(*feat.release());
}

void VisualToolVectorClip::MakeFeatures() {
	sel_features.clear();
	features.clear();
	active_feature = nullptr;
	for (size_t i = 0; i < spline.size(); ++i)
		MakeFeature(i);
}

void VisualToolVectorClip::Save() {
	if (drawing_mode) {
		SaveDrawing();
		return;
	}
	std::string value = "(";
	if (spline.GetScale() != 1)
		value += std::to_string(spline.GetScale()) + ",";
	value += spline.EncodeToAss() + ")";

	for (auto line : c->selectionController->GetSelectedSet()) {
		bool has_iclip = line->Text.get().find("\\iclip") != std::string::npos;
		auto tag = has_iclip ? "\\iclip" : "\\clip";
		if (spline.empty()) RemoveOverride(line, tag);
		else SetOverride(line, tag, value);
	}
}

void VisualToolVectorClip::Commit(wxString message) {
	if (!active_line || !editable || (mode == VCLIP_DRAG && !dragging && message.empty())) return;
	Save();
	VisualToolBase::Commit(message);
}

void VisualToolVectorClip::UpdateDrag(Feature *feature) {
	spline.MovePoint(spline.begin() + feature->idx, feature->point, feature->pos);
}

bool VisualToolVectorClip::InitializeDrag(Feature *feature) {
	if (mode != VCLIP_REMOVE) return true;

	auto curve = spline.begin() + feature->idx;
	if (curve->type == SplineCurve::BICUBIC && (feature->point == 1 || feature->point == 2)) {
		curve->type = SplineCurve::LINE;
		curve->p2 = curve->p4;
	}
	else {
		auto next = std::next(curve);
		if (next != spline.end() && next->type != SplineCurve::POINT) {
			if (curve->type == SplineCurve::POINT) {
				next->p1 = next->EndPoint();
				next->type = SplineCurve::POINT;
			}
			else {
				next->p1 = curve->p1;
			}
		}

		spline.erase(curve);
	}
	active_feature = nullptr;

	MakeFeatures();
	Commit(_("delete control point"));

	return false;
}

bool VisualToolVectorClip::InitializeHold() {
	if (!editable) return false;
	if (mode == VCLIP_APPEND) {
		spline.emplace_back(mouse_pos);
		MakeFeatures();
		Commit(_("Append a control point"));
		SetSubTool(VCLIP_LINE);
		return false;
	}
	if (mode == VCLIP_DRAG) {
		box_added.clear();
		return true;
	}

	if (mode == VCLIP_LINE || mode == VCLIP_BICUBIC) {
		SplineCurve curve;
		if (spline.empty()) {
			curve.p1 = mouse_pos;
			curve.type = SplineCurve::POINT;
		}
		else {
			curve.p1 = spline.back().EndPoint();
			curve.type = mode == VCLIP_LINE ? SplineCurve::LINE : SplineCurve::BICUBIC;
		}

		spline.push_back(curve);
		sel_features.clear();
		MakeFeature(spline.size() - 1);
		UpdateHold();
		return true;
	}

	if (mode == VCLIP_CONVERT || mode == VCLIP_INSERT) {
		Vector2D pt;
		Spline::iterator curve;
		float t;
		auto edge = spline.GetClosestParametricPoint(mouse_pos, curve, t, pt);
		if (edge.type == SplineCurve::POINT) return false;
		bool closing = curve == spline.end() || curve->type == SplineCurve::POINT;

		if (mode == VCLIP_CONVERT) {
			if (closing) curve = spline.insert(curve, edge);
			if (edge.type == SplineCurve::LINE)
				*curve = SplineCurve(edge.p1, edge.GetPoint(.25f), edge.GetPoint(.75f), edge.p2);
			else *curve = SplineCurve(edge.p1, edge.p4);
		}
		else if (closing)
			spline.insert(curve, SplineCurve(edge.p1, pt));
		else {
			auto split = edge.Split(t);
			*curve = split.first;
			spline.insert(++curve, split.second);
		}

		MakeFeatures();
		Commit();
		return false;
	}

	if (mode == VCLIP_FREEHAND || mode == VCLIP_FREEHAND_SMOOTH) {
		sel_features.clear();
		features.clear();
		active_feature = nullptr;
		spline.clear();
		spline.emplace_back(mouse_pos);
		return true;
	}

	return false;
}

static bool in_box(Vector2D top_left, Vector2D bottom_right, Vector2D p) {
	return p.X() >= top_left.X()
		&& p.X() <= bottom_right.X()
		&& p.Y() >= top_left.Y()
		&& p.Y() <= bottom_right.Y();
}

void VisualToolVectorClip::UpdateHold() {
	if (mode == VCLIP_DRAG) {
		std::set<Feature *> boxed_features;
		Vector2D p1 = drag_start.Min(mouse_pos);
		Vector2D p2 = drag_start.Max(mouse_pos);
		for (auto& feature : features) {
			if (in_box(p1, p2, feature.pos))
				boxed_features.insert(&feature);
		}

		boost::set_difference(boxed_features, sel_features,
			std::inserter(box_added, end(box_added)));

		boost::copy(boxed_features, std::inserter(sel_features, end(sel_features)));

		std::vector<Feature *> to_deselect;
		boost::set_difference(box_added, boxed_features, std::back_inserter(to_deselect));
		for (auto feature : to_deselect)
			sel_features.erase(feature);

		return;
	}

	if (mode == VCLIP_LINE) {
		spline.back().EndPoint() = mouse_pos;
		features.back().pos = mouse_pos;
	}
	else if (mode == VCLIP_BICUBIC) {
		SplineCurve &curve = spline.back();
		curve.EndPoint() = mouse_pos;

		if (spline.size() > 1 && spline[spline.size() - 2].type != SplineCurve::POINT) {
			SplineCurve &c0 = spline[spline.size() - 2];
			float len = (curve.p4 - curve.p1).Len();
			curve.p2 = (c0.type == SplineCurve::LINE ? c0.p2 - c0.p1 : c0.p4 - c0.p3).Unit() * (0.25f * len) + curve.p1;
		}
		else
			curve.p2 = curve.p1 * 0.75 + curve.p4 * 0.25;
		curve.p3 = curve.p1 * 0.25 + curve.p4 * 0.75;
		MakeFeatures();
	}
	else if (mode == VCLIP_FREEHAND || mode == VCLIP_FREEHAND_SMOOTH) {
		Vector2D const& last = spline.back().EndPoint();
		float len = (last - mouse_pos).SquareLen();
		if ((mode == VCLIP_FREEHAND && len >= 900) || (mode == VCLIP_FREEHAND_SMOOTH && len >= 3600)) {
			spline.emplace_back(last, mouse_pos);
			MakeFeature(spline.size() - 1);
		}
	}

	if (mode == VCLIP_CONVERT || mode == VCLIP_INSERT) return;

	if (!holding && mode == VCLIP_FREEHAND_SMOOTH)
		spline.Smooth();

	if (!holding && (mode == VCLIP_FREEHAND || mode == VCLIP_FREEHAND_SMOOTH)) {
		Commit(_("Freehand"));
		SetSubTool(VCLIP_DRAG);
		MakeFeatures();
	}
}

void VisualToolVectorClip::DoRefresh() {
	spline.clear();
	editable = false;
	if (active_line) {
		if (drawing_mode) {
			LoadDrawing();
			editable = drawing_level != 0;
		}
		else {
			int level;
			auto vect = GetLineVectorClip(active_line, level, inverse);
			spline.SetScale(level);
			editable = level == spline.GetScale() && spline.DecodeFromAss(vect);
			if (!editable) spline.clear();
		}
	}

	MakeFeatures();
	UpdateActionBarState();
}

void VisualToolVectorClip::OnFrameChanged() {
	if (drawing_mode && active_line && !dragging && !holding && active_line->Text.get().find("\\move(") != std::string::npos)
		DoRefresh();
}
