// Copyright (c) 2026, Aegisub contributors
// Copyright (c) 2027, Aegisub-Hibiki Contributors
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
// Shape geometry adapted from croni1012/Aegisub, visual_tool_shape.cpp.

#include "visual_tool_shape.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_style.h"
#include "command/command.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
#include "hibiki/visual_icons.h"
#include "include/aegisub/context.h"
#include "libresrc/libresrc.h"
#include "options.h"
#include "selection_controller.h"
#include "utils.h"
#include "vector_brush.h"
#include "video_controller.h"
#include "video_display.h"

#include <libaegisub/color.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <wx/bmpbndl.h>
#include <wx/bmpbuttn.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/graphics.h>
#include <wx/image.h>
#include <wx/menu.h>
#include <wx/panel.h>
#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statline.h>
#include <wx/stattext.h>

namespace {
	enum { KIND = 1800, STYLE = 1801, COLOUR = 1803 };
	constexpr int first_shape_id = 1900;
	constexpr int rounded_rect_preset_id = 1999;
	constexpr double pi = 3.14159265358979323846;
	constexpr float kCornerHandleHitPx = 10.5f;

	struct ShapeChoice {
		VisualShapeKind kind;
		const char *label;
	};

	constexpr ShapeChoice shape_choices[] = {
		{VisualShapeKind::Line, wxTRANSLATE("Line")},
		{VisualShapeKind::Rectangle, wxTRANSLATE("Rectangle")},
		{VisualShapeKind::Ellipse, wxTRANSLATE("Ellipse")},
		{VisualShapeKind::Triangle, wxTRANSLATE("Triangle")},
		{VisualShapeKind::Diamond, wxTRANSLATE("Diamond")},
		{VisualShapeKind::Hexagon, wxTRANSLATE("Hexagon")},
		{VisualShapeKind::Heart, wxTRANSLATE("Heart")},
		{VisualShapeKind::WideHeart, wxTRANSLATE("Wide heart")},
		{VisualShapeKind::Star5, wxTRANSLATE("5-point star")},
		{VisualShapeKind::Star6, wxTRANSLATE("6-point star")},
		{VisualShapeKind::Star8, wxTRANSLATE("8-point star")},
		{VisualShapeKind::Arrow, wxTRANSLATE("Arrow")},
		{VisualShapeKind::Freehand, wxTRANSLATE("Freehand")}
	};

	wxBitmapBundle MakeIconBundle(int size, char const* kind) {
		return hibiki::MakeNativeStyleVisualIconBundle(size, kind);
	}

	bool is_closed(VisualShapeKind kind) {
		return kind != VisualShapeKind::Line && kind != VisualShapeKind::Freehand;
	}

	std::vector<Vector2D> regular_polygon(Vector2D centre, float rx, float ry,
		int count, double start_angle = -pi / 2) {
		std::vector<Vector2D> result;
		result.reserve(count);
		for (int i = 0; i < count; ++i) {
			double angle = start_angle + 2.0 * pi * i / count;
			result.emplace_back(centre.X() + static_cast<float>(std::cos(angle) * rx),
				centre.Y() + static_cast<float>(std::sin(angle) * ry));
		}
		return result;
	}

	bool can_round(VisualShapeKind kind) {
		switch (kind) {
			case VisualShapeKind::Rectangle:
			case VisualShapeKind::Triangle:
			case VisualShapeKind::Diamond:
			case VisualShapeKind::Hexagon:
			case VisualShapeKind::Star5:
			case VisualShapeKind::Star6:
			case VisualShapeKind::Star8:
			case VisualShapeKind::Arrow:
				return true;
			default:
				return false;
		}
	}

	struct RoundedCorner {
		Vector2D incoming;
		Vector2D corner;
		Vector2D outgoing;
	};

	std::vector<RoundedCorner> rounded_corners(std::vector<Vector2D> const& points, float radius) {
		std::vector<RoundedCorner> result;
		if (points.size() < 3 || radius <= 0.f) return result;
		result.reserve(points.size());
		for (size_t i = 0; i < points.size(); ++i) {
			Vector2D corner = points[i];
			Vector2D to_previous = points[(i + points.size() - 1) % points.size()] - corner;
			Vector2D to_next = points[(i + 1) % points.size()] - corner;
			float distance = std::min({radius, to_previous.Len() * .5f, to_next.Len() * .5f});
			if (distance < .01f || to_previous.Len() < .01f || to_next.Len() < .01f)
				result.push_back({corner, corner, corner});
			else
				result.push_back({corner + to_previous.Unit() * distance, corner,
					corner + to_next.Unit() * distance});
		}
		return result;
	}

	std::vector<Vector2D> rounded_polygon_points(std::vector<Vector2D> const& points, float radius) {
		auto corners = rounded_corners(points, radius);
		if (corners.empty()) return points;
		std::vector<Vector2D> result;
		result.reserve(corners.size() * 5);
		for (auto const& corner : corners) {
			result.push_back(corner.incoming);
			for (int step = 1; step <= 4; ++step) {
				float t = step / 4.f;
				float inverse = 1.f - t;
				result.push_back(corner.incoming * (inverse * inverse) +
					corner.corner * (2.f * inverse * t) + corner.outgoing * (t * t));
			}
		}
		return result;
	}

	agi::Color active_colour(AssDialogue *line, AssStyle const *style) {
		agi::Color colour = style ? style->primary : agi::Color(255, 255, 255);
		if (!line) return colour;
		for (auto const& block : line->ParseTags()) {
			if (block->GetType() != AssBlockType::OVERRIDE) continue;
			auto const& override_block = static_cast<AssDialogueBlockOverride const&>(*block);
			for (auto const& tag : override_block.Tags) {
				if ((tag.Name == "\\c" || tag.Name == "\\1c") && !tag.Params.empty() && !tag.Params[0].omitted) {
					try { colour = agi::Color(tag.Params[0].Get<std::string>()); }
					catch (...) { }
				}
			}
		}
		return colour;
	}

	void append_polygon(std::string& drawing, std::vector<Vector2D> const& points,
		double centre_x, double centre_y) {
		if (points.size() < 3) return;
		if (!drawing.empty()) drawing += " ";
		drawing += "m ";
		for (size_t i = 0; i < points.size(); ++i) {
			if (i == 1) drawing += " l ";
			else if (i > 1) drawing += " ";
			drawing += float_to_string(points[i].X() - centre_x, 1) + " " +
				float_to_string(points[i].Y() - centre_y, 1);
		}
	}

	void append_rounded_polygon(std::string& drawing, std::vector<Vector2D> const& points,
		float radius, double centre_x, double centre_y) {
		if (radius <= 0 || points.size() < 3) {
			append_polygon(drawing, points, centre_x, centre_y);
			return;
		}
		auto corners = rounded_corners(points, static_cast<float>(radius));
		if (corners.empty()) {
			append_polygon(drawing, points, centre_x, centre_y);
			return;
		}
		auto coord = [&](Vector2D point) {
			return float_to_string(point.X() - centre_x, 1) + " " +
				float_to_string(point.Y() - centre_y, 1);
		};
		if (!drawing.empty()) drawing += " ";
		drawing += "m " + coord(corners.front().incoming);
		for (size_t i = 0; i < corners.size(); ++i) {
			auto const& corner = corners[i];
			if (i > 0) drawing += " l " + coord(corner.incoming);
			Vector2D control1 = corner.incoming + (corner.corner - corner.incoming) * (2.f / 3.f);
			Vector2D control2 = corner.outgoing + (corner.corner - corner.outgoing) * (2.f / 3.f);
			drawing += " b " + coord(control1) + " " + coord(control2) + " " + coord(corner.outgoing);
		}
	}

	std::vector<Vector2D> inset_polygon(std::vector<Vector2D> const& points, float distance) {
		if (points.size() < 3 || distance <= 0.f) return points;
		float area_twice = 0.f;
		for (size_t i = 0; i < points.size(); ++i)
			area_twice += points[i].Cross(points[(i + 1) % points.size()]);
		float direction = area_twice >= 0.f ? 1.f : -1.f;
		std::vector<Vector2D> result;
		result.reserve(points.size());
		for (size_t i = 0; i < points.size(); ++i) {
			Vector2D previous_edge = points[i] - points[(i + points.size() - 1) % points.size()];
			Vector2D next_edge = points[(i + 1) % points.size()] - points[i];
			if (previous_edge.Len() < .01f || next_edge.Len() < .01f) {
				result.push_back(points[i]);
				continue;
			}
			Vector2D previous_normal = previous_edge.Perpendicular().Unit() * direction;
			Vector2D next_normal = next_edge.Perpendicular().Unit() * direction;
			Vector2D join = previous_normal + next_normal;
			if (join.Len() < .01f) {
				result.push_back(points[i] + next_normal * distance);
				continue;
			}
			join = join.Unit();
			float denominator = join.Dot(next_normal);
			if (std::abs(denominator) < .25f) denominator = std::copysign(.25f, denominator == 0.f ? 1.f : denominator);
			float scale = std::clamp(distance / denominator, -distance * 4.f, distance * 4.f);
			result.push_back(points[i] + join * scale);
		}
		return result;
	}

	void append_outline(std::string& drawing, std::vector<Vector2D> const& points,
		float stroke_size, int corner_radius, double centre_x, double centre_y) {
		if (points.size() < 3) return;
		append_rounded_polygon(drawing, points, static_cast<float>(corner_radius), centre_x, centre_y);
		auto inner = inset_polygon(points, std::max(.1f, stroke_size));
		for (size_t i = 0; i < inner.size(); ++i) {
			auto j = (i + 1) % inner.size();
			if ((inner[j] - inner[i]).Dot(points[j] - points[i]) <= 0) return;
		}
		std::reverse(inner.begin(), inner.end());
		append_rounded_polygon(drawing, inner,
			std::max(0.f, static_cast<float>(corner_radius) - stroke_size), centre_x, centre_y);
	}

	void append_ellipse(std::string& drawing, std::vector<Vector2D> const& geometry,
		float stroke_size, bool filled, double centre_x, double centre_y) {
		if (geometry.empty()) return;
		float left = geometry.front().X(), right = left;
		float top = geometry.front().Y(), bottom = top;
		for (auto point : geometry) {
			left = std::min(left, point.X()); right = std::max(right, point.X());
			top = std::min(top, point.Y()); bottom = std::max(bottom, point.Y());
		}

		auto contour = [&](float l, float t, float r, float b, bool reverse) {
			if (r - l < 1.f || b - t < 1.f) return;
			constexpr float kappa = .5522847498f;
			float cx = (l + r) * .5f, cy = (t + b) * .5f;
			float rx = (r - l) * .5f, ry = (b - t) * .5f;
			auto coord = [&](float x, float y) {
				return float_to_string(x - centre_x, 1) + " " + float_to_string(y - centre_y, 1);
			};
			if (!drawing.empty()) drawing += " ";
			drawing += "m " + coord(cx + rx, cy);
			if (!reverse) {
				drawing += " b " + coord(cx + rx, cy + kappa * ry) + " " + coord(cx + kappa * rx, cy + ry) + " " + coord(cx, cy + ry);
				drawing += " b " + coord(cx - kappa * rx, cy + ry) + " " + coord(cx - rx, cy + kappa * ry) + " " + coord(cx - rx, cy);
				drawing += " b " + coord(cx - rx, cy - kappa * ry) + " " + coord(cx - kappa * rx, cy - ry) + " " + coord(cx, cy - ry);
				drawing += " b " + coord(cx + kappa * rx, cy - ry) + " " + coord(cx + rx, cy - kappa * ry) + " " + coord(cx + rx, cy);
			}
			else {
				drawing += " b " + coord(cx + rx, cy - kappa * ry) + " " + coord(cx + kappa * rx, cy - ry) + " " + coord(cx, cy - ry);
				drawing += " b " + coord(cx - kappa * rx, cy - ry) + " " + coord(cx - rx, cy - kappa * ry) + " " + coord(cx - rx, cy);
				drawing += " b " + coord(cx - rx, cy + kappa * ry) + " " + coord(cx - kappa * rx, cy + ry) + " " + coord(cx, cy + ry);
				drawing += " b " + coord(cx + kappa * rx, cy + ry) + " " + coord(cx + rx, cy + kappa * ry) + " " + coord(cx + rx, cy);
			}
		};

		contour(left, top, right, bottom, false);
		if (!filled) {
			float inset = std::max(.1f, stroke_size);
			if (right - left > inset * 2.f && bottom - top > inset * 2.f)
				contour(left + inset, top + inset, right - inset, bottom - inset, true);
		}
	}

	std::vector<Vector2D> shape_geometry(VisualShapeKind shape, Vector2D shape_start, Vector2D shape_end, bool alt_down) {
		if (!shape_start || !shape_end) return {};

		Vector2D end = shape_end;
		if (alt_down && shape == VisualShapeKind::Line) {
			Vector2D delta = end - shape_start;
			float length = delta.Len();
			if (length > .01f) {
				double angle = std::round(delta.Angle() / (pi / 4.0)) * (pi / 4.0);
				end = shape_start + Vector2D(static_cast<float>(std::cos(angle) * length),
					static_cast<float>(std::sin(angle) * length));
			}
		}
		if (shape == VisualShapeKind::Line) return {shape_start, end};
		if (alt_down) {
			float dx = end.X() - shape_start.X();
			float dy = end.Y() - shape_start.Y();
			float side = std::max(std::abs(dx), std::abs(dy));
			end = shape_start + Vector2D(std::copysign(side, dx == 0.f ? 1.f : dx),
				std::copysign(side, dy == 0.f ? 1.f : dy));
		}
		float left = std::min(shape_start.X(), end.X());
		float right = std::max(shape_start.X(), end.X());
		float top = std::min(shape_start.Y(), end.Y());
		float bottom = std::max(shape_start.Y(), end.Y());
		Vector2D centre((left + right) * .5f, (top + bottom) * .5f);
		float rx = (right - left) * .5f;
		float ry = (bottom - top) * .5f;
		if (rx < .5f || ry < .5f) return {};

		switch (shape) {
			case VisualShapeKind::Rectangle:
				return {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
			case VisualShapeKind::Ellipse:
				return regular_polygon(centre, rx, ry, 64);
			case VisualShapeKind::Triangle:
				return {{centre.X(), top}, {right, bottom}, {left, bottom}};
			case VisualShapeKind::Diamond:
				return {{centre.X(), top}, {right, centre.Y()}, {centre.X(), bottom}, {left, centre.Y()}};
			case VisualShapeKind::Hexagon:
				return regular_polygon(centre, rx, ry, 6);
			case VisualShapeKind::Heart:
			case VisualShapeKind::WideHeart: {
				std::vector<Vector2D> result;
				result.reserve(64);
				float width_factor = shape == VisualShapeKind::WideHeart ? 1.15f : 1.f;
				for (int i = 0; i < 64; ++i) {
					double t = 2.0 * pi * i / 64.0;
					double x = 16.0 * std::pow(std::sin(t), 3.0) / 17.0 * width_factor;
					double y = (13.0 * std::cos(t) - 5.0 * std::cos(2 * t) -
						2.0 * std::cos(3 * t) - std::cos(4 * t)) / 18.0;
					result.emplace_back(centre.X() + static_cast<float>(x * rx),
						centre.Y() - static_cast<float>(y * ry));
				}
				return result;
			}
			case VisualShapeKind::Star5:
			case VisualShapeKind::Star6:
			case VisualShapeKind::Star8: {
				int tips = shape == VisualShapeKind::Star5 ? 5 : shape == VisualShapeKind::Star6 ? 6 : 8;
				std::vector<Vector2D> result;
				result.reserve(tips * 2);
				for (int i = 0; i < tips * 2; ++i) {
					double angle = -pi / 2 + i * pi / tips;
					float inner = (i & 1) ? .42f : 1.f;
					result.emplace_back(centre.X() + static_cast<float>(std::cos(angle) * rx * inner),
						centre.Y() + static_cast<float>(std::sin(angle) * ry * inner));
				}
				return result;
			}
			case VisualShapeKind::Arrow:
				return {{left, centre.Y() - ry * .22f}, {left + rx * 1.15f, centre.Y() - ry * .22f},
					{left + rx * 1.15f, top}, {right, centre.Y()}, {left + rx * 1.15f, bottom},
					{left + rx * 1.15f, centre.Y() + ry * .22f}, {left, centre.Y() + ry * .22f}};
			default:
				return {};
		}
	}

	wxBitmap shape_preview(VisualShapeKind kind, int size, bool rounded_preset = false) {
		wxImage image(size, size);
		image.InitAlpha();
		std::fill_n(image.GetAlpha(), size * size, 0);
		std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(image));
		if (!gc) return {};
		gc->Scale(size / 24., size / 24.);
		auto ink = wxColour(30, 94, 178);
		gc->SetPen(wxPen(ink, is_closed(kind) ? 1.4 : 2.0));
		gc->SetBrush(wxBrush(wxColour(165, 206, 248)));
		auto path = gc->CreatePath();
		if (kind == VisualShapeKind::Freehand) {
			path.MoveToPoint(2, 17);
			path.AddCurveToPoint(12, -6, 10, 30, 22, 6);
		}
		else if (rounded_preset && kind == VisualShapeKind::Rectangle) {
			path.AddRoundedRectangle(3.0, 4.5, 18.0, 15.0, 4.5);
		}
		else {
			auto points = shape_geometry(kind, {3, 21}, {21, 3}, false);
			path.MoveToPoint(points.front().X(), points.front().Y());
			for (size_t i = 1; i < points.size(); ++i) path.AddLineToPoint(points[i].X(), points[i].Y());
			if (is_closed(kind)) path.CloseSubpath();
		}
		if (is_closed(kind)) gc->DrawPath(path);
		else gc->StrokePath(path);
		gc.reset();
		return wxBitmap(image);
	}
}

VisualToolShape::VisualToolShape(VideoDisplay *parent, agi::Context *context)
: VisualTool(parent, context)
{
}

VisualToolShape::~VisualToolShape() {
	settings_popup.Close();
	if (toolbar) {
		toolbar->Unbind(wxEVT_TOOL, &VisualToolShape::OnToolbar, this);
		toolbar = nullptr;
	}
	if (action_bar_host) {
		action_bar_host->Show(false);
		action_bar_host->DestroyChildren();
	}
	btn_undo = nullptr;
	btn_redo = nullptr;
	btn_accept = nullptr;
	btn_cancel = nullptr;
	btn_accept_transform = nullptr;
	lbl_corner_radius = nullptr;
	sp_corner_radius = nullptr;
	cb_filled = nullptr;
	lbl_stroke_width = nullptr;
	sp_stroke_width = nullptr;
}

// ---------------------------------------------------------------------------
// 顶部原生操作条（与 VisualToolFreeTransform 100% 统一风格）
// ---------------------------------------------------------------------------

void VisualToolShape::BuildNativeActionBar() {
	if (!parent) return;
	wxPanel *host = parent->GetActionBarHost();
	if (!host) return;

	action_bar_host = host;
	host->DestroyChildren();

	auto *row = new wxBoxSizer(wxHORIZONTAL);

	btn_undo = new wxBitmapButton(host, wxID_ANY, MakeIconBundle(16, "undo"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_undo->SetToolTip(_("Undo"));
	btn_undo->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		SessionUndo();
		parent->SetFocus();
	});

	btn_redo = new wxBitmapButton(host, wxID_ANY, MakeIconBundle(16, "redo"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_redo->SetToolTip(_("Redo"));
	btn_redo->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		SessionRedo();
		parent->SetFocus();
	});

	btn_accept = new wxButton(host, wxID_ANY, _("Accept"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_accept->SetBitmap(MakeIconBundle(16, "accept"));
	btn_accept->SetBitmapMargins(4, 0);
	btn_accept->SetToolTip(_("Add shape (Enter)"));
	btn_accept->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (CreateShape()) ClearPreview();
		parent->SetFocus();
		parent->Render();
	});

	btn_cancel = new wxButton(host, wxID_ANY, _("Cancel"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_cancel->SetBitmap(MakeIconBundle(16, "cancel"));
	btn_cancel->SetBitmapMargins(4, 0);
	btn_cancel->SetToolTip(_("Clear shapes (Esc)"));
	btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		ClearPreview();
		parent->SetFocus();
		parent->Render();
	});

	// 内联圆角组件（支持画前预设 + 画后实时联动画布拖拽手柄）
	lbl_corner_radius = new wxStaticText(host, wxID_ANY, _("Corner Radius:"));
	sp_corner_radius = new wxSpinCtrl(host, wxID_ANY, wxEmptyString,
		wxDefaultPosition, dpi::FromDIP(host, wxSize(64, -1)), wxSP_ARROW_KEYS, 0, 500, corner_radius);
	sp_corner_radius->SetToolTip(_("Corner radius (px) — or drag inner corner dots on canvas"));
	auto apply_radius = [this](int val) {
		if (syncing_action_bar) return;
		val = std::clamp(val, 0, 500);
		if (!pending_shapes.empty() && can_round(pending_shapes.back().kind)) {
			if (pending_shapes.back().corner_radius != val) {
				PushUndoSnapshot();
				pending_shapes.back().corner_radius = val;
			}
		}
		corner_radius = val;
		UpdateActionBarState();
		parent->Render();
	};
	sp_corner_radius->Bind(wxEVT_SPINCTRL, [apply_radius](wxSpinEvent &e) {
		apply_radius(e.GetPosition());
	});

	cb_filled = new wxCheckBox(host, wxID_ANY, _("Fill"));
	cb_filled->SetValue(filled);
	cb_filled->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &e) {
		if (syncing_action_bar) return;
		bool const new_filled = e.IsChecked();
		if (!pending_shapes.empty() && pending_shapes.back().closed && pending_shapes.back().filled != new_filled) {
			PushUndoSnapshot();
			pending_shapes.back().filled = new_filled;
		}
		filled = new_filled;
		UpdateActionBarState();
		parent->SetFocus();
		parent->Render();
	});

	lbl_stroke_width = new wxStaticText(host, wxID_ANY, _("Width:"));
	sp_stroke_width = new wxSpinCtrlDouble(host, wxID_ANY, wxEmptyString,
		wxDefaultPosition, dpi::FromDIP(host, wxSize(66, -1)), wxSP_ARROW_KEYS, 0.5, 200.0, stroke_size, 0.5);
	sp_stroke_width->SetToolTip(_("Stroke width (px)"));
	sp_stroke_width->Bind(wxEVT_SPINCTRLDOUBLE, [this](wxSpinDoubleEvent &e) {
		if (syncing_action_bar) return;
		double const val = std::clamp(e.GetValue(), 0.5, 200.0);
		if (!pending_shapes.empty() && std::abs(pending_shapes.back().stroke_size - static_cast<float>(val)) > 1e-3f) {
			PushUndoSnapshot();
			pending_shapes.back().stroke_size = static_cast<float>(val);
		}
		stroke_size = val;
		UpdateActionBarState();
		parent->Render();
	});

	btn_accept_transform = new wxButton(host, wxID_ANY, _("Accept & Transform"),
		wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
	btn_accept_transform->SetBitmap(MakeIconBundle(16, "main_warp"));
	btn_accept_transform->SetBitmapMargins(4, 0);
	btn_accept_transform->SetToolTip(_("Create shape and switch to Free Transform / Warp"));
	btn_accept_transform->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (CreateShape()) {
			ClearPreview();
			auto *ctx = c;
			parent->CallAfter([ctx]() { cmd::call("hibiki/video/tool/free_transform", ctx); });
		}
	});

	int const sep_h = dpi::FromDIP(host, 18);
	row->Add(btn_undo, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(btn_redo, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 3));
	row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, sep_h), wxLI_VERTICAL),
		0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	row->Add(btn_accept, 0, wxALIGN_CENTER_VERTICAL);
	row->Add(btn_cancel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, sep_h), wxLI_VERTICAL),
		0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	row->Add(lbl_corner_radius, 0, wxALIGN_CENTER_VERTICAL);
	row->Add(sp_corner_radius, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(cb_filled, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 8));
	row->Add(lbl_stroke_width, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 8));
	row->Add(sp_stroke_width, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dpi::FromDIP(host, 4));
	row->Add(new wxStaticLine(host, wxID_ANY, wxDefaultPosition, wxSize(-1, sep_h), wxLI_VERTICAL),
		0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, dpi::FromDIP(host, 6));
	row->Add(btn_accept_transform, 0, wxALIGN_CENTER_VERTICAL);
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

void VisualToolShape::UpdateActionBarState() {
	if (!action_bar_host) return;
	syncing_action_bar = true;

	bool const has_shapes = !pending_shapes.empty();
	bool const can_undo = !undo_stack.empty();
	bool const can_redo = !redo_stack.empty();

	if (btn_undo) btn_undo->Enable(can_undo);
	if (btn_redo) btn_redo->Enable(can_redo);
	if (btn_accept) btn_accept->Enable(has_shapes);
	if (btn_cancel) btn_cancel->Enable(has_shapes || can_undo || can_redo);
	if (btn_accept_transform) btn_accept_transform->Enable(has_shapes);

	// 目标样式优先反映最新未提交图形（若有），否则反映当前待绘形状预设
	VisualShapeKind const active_kind = has_shapes ? pending_shapes.back().kind : shape;
	bool const roundable = can_round(active_kind);
	bool const closed_kind = is_closed(active_kind);
	int const shown_radius = has_shapes ? pending_shapes.back().corner_radius : corner_radius;
	bool const shown_filled = has_shapes ? pending_shapes.back().filled : filled;
	double const shown_stroke = has_shapes ? static_cast<double>(pending_shapes.back().stroke_size) : stroke_size;

	if (lbl_corner_radius) lbl_corner_radius->Enable(roundable);
	if (sp_corner_radius) {
		sp_corner_radius->Enable(roundable);
		if (sp_corner_radius->GetValue() != shown_radius)
			sp_corner_radius->SetValue(shown_radius);
	}
	if (cb_filled) {
		cb_filled->Enable(closed_kind);
		cb_filled->SetValue(shown_filled);
	}
	bool const stroke_applicable = !closed_kind || !shown_filled;
	if (lbl_stroke_width) lbl_stroke_width->Enable(stroke_applicable);
	if (sp_stroke_width) {
		sp_stroke_width->Enable(stroke_applicable);
		if (std::abs(sp_stroke_width->GetValue() - shown_stroke) > 1e-3)
			sp_stroke_width->SetValue(shown_stroke);
	}

	syncing_action_bar = false;
}

void VisualToolShape::PushUndoSnapshot() {
	undo_stack.push_back(pending_shapes);
	if (undo_stack.size() > 64) undo_stack.erase(undo_stack.begin());
	redo_stack.clear();
}

void VisualToolShape::SessionUndo() {
	if (undo_stack.empty()) return;
	redo_stack.push_back(std::move(pending_shapes));
	pending_shapes = std::move(undo_stack.back());
	undo_stack.pop_back();
	if (!pending_shapes.empty() && can_round(pending_shapes.back().kind))
		corner_radius = pending_shapes.back().corner_radius;
	hover_corner_idx = -1;
	UpdateToolbar();
	parent->Render();
}

void VisualToolShape::SessionRedo() {
	if (redo_stack.empty()) return;
	undo_stack.push_back(std::move(pending_shapes));
	pending_shapes = std::move(redo_stack.back());
	redo_stack.pop_back();
	if (!pending_shapes.empty() && can_round(pending_shapes.back().kind))
		corner_radius = pending_shapes.back().corner_radius;
	hover_corner_idx = -1;
	UpdateToolbar();
	parent->Render();
}

// ---------------------------------------------------------------------------
// 画布内实时可拖拽圆角组件（Figma / Illustrator 风格内角手柄）
// ---------------------------------------------------------------------------

std::vector<VisualToolShape::CornerHandle> VisualToolShape::ComputeCornerHandles(PendingShape const& item) const {
	std::vector<CornerHandle> handles;
	if (!item.closed || !can_round(item.kind) || item.geometry.size() < 3) return handles;

	// 计算屏幕尺寸：过小的图形隐藏圆角手柄，避免遮挡主体
	Vector2D s_min = FromScriptCoords(item.geometry.front());
	Vector2D s_max = s_min;
	for (auto const& pt : item.geometry) {
		Vector2D sp = FromScriptCoords(pt);
		s_min = s_min.Min(sp);
		s_max = s_max.Max(sp);
	}
	if ((s_max.X() - s_min.X()) < 34.f || (s_max.Y() - s_min.Y()) < 34.f)
		return handles;

	// 判定多边形朝向，确保角平分线严格指向内部（对于星形等凹多边形仅对凸角放手柄，矩形4角全凸）
	float area_twice = 0.f;
	auto const& pts = item.geometry;
	size_t const n = pts.size();
	for (size_t i = 0; i < n; ++i)
		area_twice += pts[i].Cross(pts[(i + 1) % n]);
	float const winding = area_twice >= 0.f ? 1.f : -1.f;

	float global_max_r = 1e9f;
	for (size_t i = 0; i < n; ++i) {
		float const e1 = (pts[(i + n - 1) % n] - pts[i]).Len() * 0.5f;
		float const e2 = (pts[(i + 1) % n] - pts[i]).Len() * 0.5f;
		global_max_r = std::min({global_max_r, e1, e2});
	}
	if (global_max_r < 2.f) return handles;

	// 计算多边形质心用于限制屏幕手柄不要越过中心
	Vector2D centroid_screen(0.f, 0.f);
	for (auto const& pt : pts) centroid_screen = centroid_screen + FromScriptCoords(pt);
	centroid_screen = centroid_screen / static_cast<float>(n);

	handles.reserve(n);
	for (size_t i = 0; i < n; ++i) {
		Vector2D const corner = pts[i];
		Vector2D const to_prev = pts[(i + n - 1) % n] - corner;
		Vector2D const to_next = pts[(i + 1) % n] - corner;
		if (to_prev.Len() < 1.f || to_next.Len() < 1.f) continue;

		// 凹角跳过（例如五角星内凹点、箭头凹折点），只保留凸外角手柄更清爽
		if (winding * to_next.Cross(to_prev) < 0.f) continue;

		Vector2D const u_prev = to_prev.Unit();
		Vector2D const u_next = to_next.Unit();
		Vector2D const bis_raw = u_prev + u_next;
		if (bis_raw.Len() < 1e-4f) continue;
		Vector2D const bis = bis_raw.Unit();

		float const cos_half = std::clamp(u_prev.Dot(bis), 0.f, 1.f);
		float const sin_half = std::max(0.15f, std::sqrt(std::max(0.f, 1.f - cos_half * cos_half)));

		Vector2D const corner_scr = FromScriptCoords(corner);
		float const eff_r = std::clamp(static_cast<float>(item.corner_radius), 0.f, global_max_r);
		// 沿内角平分线定位圆弧中心，并确保 r=0 时仍有 14px 可见内缩，便于随时抓拖
		Vector2D const arc_center_scr = FromScriptCoords(corner + bis * (eff_r / sin_half));
		Vector2D dir_scr = FromScriptCoords(corner + bis * 20.f) - corner_scr;
		if (dir_scr.Len() < 1e-3f) continue;
		dir_scr = dir_scr.Unit();

		float const arc_dist_scr = (arc_center_scr - corner_scr).Len();
		float const max_scr_dist = (centroid_screen - corner_scr).Len() * 0.78f;
		float const handle_dist_scr = std::clamp(std::max(14.f, arc_dist_scr), 10.f, std::max(10.f, max_scr_dist));

		CornerHandle h{};
		h.vertex_idx = i;
		h.corner_script = corner;
		h.bisector_script = bis;
		h.sin_half_angle = sin_half;
		h.max_radius_script = global_max_r;
		h.corner_screen = corner_scr;
		h.handle_screen = corner_scr + dir_scr * handle_dist_scr;
		handles.push_back(h);
	}
	return handles;
}

int VisualToolShape::HitTestCornerHandle(Vector2D mouse_screen, std::vector<CornerHandle> &out_handles) const {
	out_handles.clear();
	if (pending_shapes.empty() || holding) return -1;
	out_handles = ComputeCornerHandles(pending_shapes.back());
	int best = -1;
	float best_d = kCornerHandleHitPx;
	for (int i = 0; i < static_cast<int>(out_handles.size()); ++i) {
		float const d = (mouse_screen - out_handles[i].handle_screen).Len();
		if (d <= best_d) {
			best_d = d;
			best = i;
		}
	}
	return best;
}

void VisualToolShape::DrawCornerHandles(PendingShape const& item) {
	auto const handles = ComputeCornerHandles(item);
	if (handles.empty()) return;

	wxColour const steel_blue(30, 94, 178);
	wxColour const hot_orange(232, 92, 36);
	wxColour const white(255, 255, 255);

	for (int i = 0; i < static_cast<int>(handles.size()); ++i) {
		auto const& h = handles[i];
		bool const hot = (dragging_corner && active_corner_idx == i) || (!dragging_corner && hover_corner_idx == i);
		wxColour const accent = hot ? hot_orange : steel_blue;

		// 辅助虚线连接角点与圆角手柄
		gl.SetLineColour(accent, hot ? 0.85f : 0.45f, 1);
		gl.DrawDashedLine(h.corner_screen, h.handle_screen, 4);

		// Figma 风格双环圆角控制点
		float const outer_r = hot ? 5.8f : 4.8f;
		gl.SetFillColour(white, 0.96f);
		gl.SetLineColour(accent, 1.f, hot ? 2 : 1);
		gl.DrawCircle(h.handle_screen, outer_r);

		gl.SetFillColour(accent, 1.f);
		gl.SetLineColour(accent, 0.f, 1);
		gl.DrawCircle(h.handle_screen, hot ? 2.4f : 1.7f);
	}
}

void VisualToolShape::DrawShape(PendingShape const& item) {
	auto geometry = item.geometry;
	if (item.closed && item.corner_radius > 0 && can_round(item.kind))
		geometry = rounded_polygon_points(geometry, static_cast<float>(item.corner_radius));
	if (geometry.size() < 2) return;
	std::vector<Vector2D> screen;
	std::vector<float> flat;
	screen.reserve(geometry.size() + 1);
	flat.reserve((geometry.size() + 1) * 2);
	for (auto point : geometry) screen.push_back(FromScriptCoords(point));
	if (item.closed) screen.push_back(screen.front());
	for (auto point : screen) {
		flat.push_back(point.X());
		flat.push_back(point.Y());
	}

	wxColour colour = to_wx(selected_colour.value_or(highlight_color_primary_opt->GetColor()));
	int visible_width = std::max(1, static_cast<int>(std::lround(
		item.stroke_size * video_size.X() / std::max(1.f, script_res.X()))));
	if (item.filled && item.closed) {
		std::vector<float> polygon_flat(flat.begin(), flat.end() - 2);
		std::vector<int> starts{0};
		std::vector<int> counts{static_cast<int>(geometry.size())};
		gl.SetFillColour(colour, .24f);
		gl.SetLineColour(colour, .9f, 2);
		gl.DrawMultiPolygon(polygon_flat, starts, counts, video_pos, video_size, false);
	}
	gl.SetLineColour(colour, .95f, item.filled && item.closed ? 1 : visible_width);
	gl.DrawLineStrip(2, flat);
}

bool VisualToolShape::CreateShape() {
	if (pending_shapes.empty() || holding || dragging_corner) return false;
	AssDialogue *source = c->selectionController->GetActiveLine();
	if (!source) return false;
	AssStyle *style = c->ass->GetStyle(source->Style.get());
	agi::Color colour = selected_colour.value_or(active_colour(source, style));

	float min_x = pending_shapes.front().geometry.front().X(), max_x = min_x;
	float min_y = pending_shapes.front().geometry.front().Y(), max_y = min_y;
	for (auto const& item : pending_shapes) {
		for (auto point : item.geometry) {
			min_x = std::min(min_x, point.X()); max_x = std::max(max_x, point.X());
			min_y = std::min(min_y, point.Y()); max_y = std::max(max_y, point.Y());
		}
	}
	double centre_x = std::round(((min_x + max_x) * .5) * 100.0) / 100.0;
	double centre_y = std::round(((min_y + max_y) * .5) * 100.0) / 100.0;
	std::string drawing_text;
	for (auto const& item : pending_shapes) {
		if (item.kind == VisualShapeKind::Ellipse)
			append_ellipse(drawing_text, item.geometry, item.stroke_size, item.filled, centre_x, centre_y);
		else if (item.closed && item.filled)
			append_rounded_polygon(drawing_text, item.geometry,
				can_round(item.kind) ? static_cast<float>(item.corner_radius) : 0.f, centre_x, centre_y);
		else if (item.closed)
			append_outline(drawing_text, item.geometry, item.stroke_size,
				can_round(item.kind) ? item.corner_radius : 0, centre_x, centre_y);
		else {
			auto path = item.geometry;
			for (auto& p : path) p = p - Vector2D(static_cast<float>(centre_x), static_cast<float>(centre_y));
			Spline stroke;
			if (PaintVectorStroke(stroke, path, item.stroke_size / 2, false)) {
				if (!drawing_text.empty()) drawing_text += ' ';
				drawing_text += stroke.EncodeToAss();
			}
		}
	}
	if (drawing_text.empty()) return false;
	auto line = new AssDialogue;
	line->Style = source->Style;
	line->Layer = source->Layer;
	int now = c->videoController->TimeAtFrame(frame_number, agi::vfr::EXACT);
	if (source->Start <= now && now < source->End) {
		line->Start = source->Start;
		line->End = source->End;
	}
	else {
		line->Start = c->videoController->TimeAtFrame(frame_number, agi::vfr::START);
		line->End = c->videoController->TimeAtFrame(frame_number, agi::vfr::END);
	}
	std::string tags = "{\\an7\\bord0\\shad0\\fscx100\\fscy100\\frz0\\pos" + Vector2D(static_cast<float>(centre_x), static_cast<float>(centre_y)).PStr();
	if (blur > 0) tags += "\\blur" + float_to_string(blur);
	line->Text = tags + "\\1a&H00&\\1c" + colour.GetAssOverrideFormatted() + "\\p1}" + drawing_text;
	c->ass->Events.insert(c->ass->iterator_to(*source), *line);
	c->ass->Commit(_("Add shape"), AssFile::COMMIT_DIAG_ADDREM);
	c->selectionController->SetSelectionAndActive({line}, line);
	return true;
}

void VisualToolShape::SetToolbar(wxToolBar *tb) {
	toolbar = tb;
	int size = OPT_GET("App/Toolbar Icon Size")->GetInt();
	auto add = [&](int id, wxString const& label, wxBitmapBundle const& icon) {
		tb->AddTool(id, label, icon, label);
	};
	tb->AddSeparator();
	add(KIND, _("Choose shape"), VisualToolPopup::WithMenuArrow(MakeIconBundle(size, "shape_tool")));
	add(STYLE, _("Shape style & blur"), VisualToolPopup::WithMenuArrow(MakeIconBundle(size, "shape_style")));
	add(COLOUR, _("Shape color"), GETBUNDLE(button_color_one, size));
	tb->Bind(wxEVT_TOOL, &VisualToolShape::OnToolbar, this);
	settings_popup.BindToTool(tb, STYLE, [this] {
		if (!holding && !dragging_corner) Settings();
	});
	tb->Realize();
	tb->Show();

	BuildNativeActionBar();
	UpdateToolbar();
}

void VisualToolShape::UpdateToolbar() {
	if (toolbar) {
		wxString name = wxGetTranslation(shape_choices[int(shape)].label);
		if (shape == VisualShapeKind::Rectangle && corner_radius > 0)
			name = _("Rounded rectangle");
		toolbar->SetToolShortHelp(KIND, agi::wxformat(_("Choose shape: %s"), name));
	}
	UpdateActionBarState();
}

void VisualToolShape::UpdatePreview() {
	if (!pending_shapes.empty() && pending_shapes.back().kind == shape) {
		auto& item = pending_shapes.back();
		item.filled = filled;
		item.stroke_size = static_cast<float>(stroke_size);
		item.corner_radius = corner_radius;
	}
	UpdateActionBarState();
	parent->Render();
}

void VisualToolShape::Settings() {
	auto panel = settings_popup.Create(toolbar);
	auto layout = new wxBoxSizer(wxVERTICAL);
	int padding = panel->FromDIP(10);
	if (is_closed(shape)) {
		settings_popup.AddModes(layout, _("Fill"), _("Outline"), filled, [this](bool value) {
			filled = value;
			UpdatePreview();
		});
	}
	else layout->AddSpacer(padding);

	auto add = [&](wxString const& label, auto& value, double min, double max, double step) {
		auto row = new wxBoxSizer(wxHORIZONTAL);
		row->Add(new wxStaticText(panel, wxID_ANY, label), 1, wxALIGN_CENTER_VERTICAL);
		auto spin = new wxSpinCtrlDouble(panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
			wxSize(panel->FromDIP(78), -1), wxSP_ARROW_KEYS, min, max, value, step);
		row->Add(spin);
		layout->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT, padding);
		auto slider = new wxSlider(panel, wxID_ANY, std::lround(value / step), std::lround(min / step),
			std::lround(max / step), wxDefaultPosition, wxSize(panel->FromDIP(220), -1), wxSL_HORIZONTAL);
		layout->Add(slider, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, padding);
		slider->Bind(wxEVT_SLIDER, [this, &value, step, spin](wxCommandEvent& event) {
			value = static_cast<std::remove_reference_t<decltype(value)>>(event.GetInt() * step);
			spin->SetValue(value);
			UpdatePreview();
		});
		auto update = [this, &value, min, max, step, slider](double number) {
			if (!std::isfinite(number) || number < min || number > max) return;
			value = static_cast<std::remove_reference_t<decltype(value)>>(number);
			slider->SetValue(std::lround(number / step));
			UpdatePreview();
		};
		spin->Bind(wxEVT_SPINCTRLDOUBLE, [update](wxSpinDoubleEvent& event) { update(event.GetValue()); });
		spin->Bind(wxEVT_TEXT, [update](wxCommandEvent& event) {
			double number;
			if (event.GetString().ToDouble(&number)) update(number);
		});
	};
	add(_("Stroke width (px):"), stroke_size, .5, 200., .5);
	if (can_round(shape)) add(_("Corner radius (px):"), corner_radius, 0., 500., 1.);
	add(_("Blur:"), blur, 0., 100., .1);
	settings_popup.Show(toolbar, layout);
}

void VisualToolShape::OnToolbar(wxCommandEvent& event) {
	int const id = event.GetId();
	if (id != KIND && id != STYLE && id != COLOUR) {
		event.Skip();
		return;
	}
	if (holding || dragging_corner) return;
	if (id == STYLE) {
		Settings();
		return;
	}
	settings_popup.Close();
	switch (id) {
		case KIND: {
			wxMenu menu;
			for (auto const& choice : shape_choices) {
				wxString label = wxGetTranslation(choice.label);
				bool const is_plain_rect_selected = (choice.kind == VisualShapeKind::Rectangle && shape == VisualShapeKind::Rectangle && corner_radius == 0);
				bool const is_other_selected = (choice.kind != VisualShapeKind::Rectangle && choice.kind == shape);
				if (is_plain_rect_selected || is_other_selected)
					label += wxS("  \u2713");
				auto item = new wxMenuItem(&menu, first_shape_id + int(choice.kind), label);
				item->SetBitmap(wxBitmapBundle::FromBitmaps(shape_preview(choice.kind, 22), shape_preview(choice.kind, 44)));
				menu.Append(item);

				// 紧跟矩形提供「圆角矩形」快捷预设，选中自动带圆角并可画布直接拖调
				if (choice.kind == VisualShapeKind::Rectangle) {
					wxString rlabel = _("Rounded rectangle");
					if (shape == VisualShapeKind::Rectangle && corner_radius > 0)
						rlabel += wxS("  \u2713");
					auto ritem = new wxMenuItem(&menu, rounded_rect_preset_id, rlabel);
					ritem->SetBitmap(wxBitmapBundle::FromBitmaps(
						shape_preview(VisualShapeKind::Rectangle, 22, true),
						shape_preview(VisualShapeKind::Rectangle, 44, true)));
					menu.Append(ritem);
				}
			}
			int picked = toolbar->GetPopupMenuSelectionFromUser(menu);
			if (picked == rounded_rect_preset_id) {
				shape = VisualShapeKind::Rectangle;
				if (corner_radius <= 0) corner_radius = 16;
			}
			else if (picked >= first_shape_id && picked < first_shape_id + int(std::size(shape_choices))) {
				shape = shape_choices[picked - first_shape_id].kind;
				if (shape == VisualShapeKind::Rectangle) corner_radius = 0;
			}
			break;
		}
		case COLOUR: {
			auto line = c->selectionController->GetActiveLine();
			if (!line) break;
			auto colour = selected_colour.value_or(active_colour(line, c->ass->GetStyle(line->Style)));
			if (GetColorFromUser(parent, colour, false, [&](agi::Color value) { colour = value; }))
				selected_colour = colour;
			break;
		}
	}
	UpdateToolbar();
	parent->SetFocus();
	parent->Render();
}

void VisualToolShape::ClearPreview() {
	pending_shapes.clear();
	undo_stack.clear();
	redo_stack.clear();
	freehand_points.clear();
	dragging_corner = false;
	hover_corner_idx = -1;
	active_corner_idx = -1;
	UpdateToolbar();
}

VisualToolShape::PendingShape VisualToolShape::Preview() const {
	auto points = shape == VisualShapeKind::Freehand ? freehand_points : shape_geometry(shape, shape_start, shape_end, alt_down);
	return {std::move(points), shape, is_closed(shape), filled, float(stroke_size), corner_radius};
}

void VisualToolShape::Draw() {
	for (auto const& item : pending_shapes) DrawShape(item);
	if (holding) DrawShape(Preview());
	else if (!pending_shapes.empty()) DrawCornerHandles(pending_shapes.back());
}

wxCursor VisualToolShape::GetCursor() const {
	if (dragging_corner || hover_corner_idx >= 0)
		return wxCursor(wxCURSOR_HAND);
	return wxCursor(wxCURSOR_CROSS);
}

void VisualToolShape::OnMouseEvent(wxMouseEvent& event) {
	Vector2D const screen_pt(event.GetPosition());

	// 1. 正在拖拽画布圆角手柄
	if (dragging_corner) {
		if (event.LeftUp()) {
			dragging_corner = false;
			active_corner_idx = -1;
			if (parent->HasCapture()) parent->ReleaseMouse();
			if (!pending_shapes.empty() && pending_shapes.back().corner_radius != drag_corner_initial_radius) {
				undo_stack.push_back(std::move(drag_corner_snapshot));
				if (undo_stack.size() > 64) undo_stack.erase(undo_stack.begin());
				redo_stack.clear();
			}
			drag_corner_snapshot.clear();
			UpdateToolbar();
			parent->SetCursor(GetCursor());
			parent->Render();
			return;
		}
		if (!pending_shapes.empty()) {
			Vector2D const cur_script = ToScriptCoords(screen_pt);
			float const proj = (cur_script - drag_corner_ref.corner_script).Dot(drag_corner_ref.bisector_script);
			float raw_r = std::clamp(proj * drag_corner_ref.sin_half_angle, 0.f, drag_corner_ref.max_radius_script);
			int new_r = static_cast<int>(std::lround(raw_r));
			if (event.ShiftDown()) new_r = (new_r / 5) * 5;
			new_r = std::clamp(new_r, 0, static_cast<int>(std::floor(drag_corner_ref.max_radius_script)));
			pending_shapes.back().corner_radius = new_r;
			corner_radius = new_r;
			UpdateActionBarState();
			parent->Render();
		}
		return;
	}

	// 2. 非绘制中：检测圆角手柄悬停与点击命中
	if (!holding) {
		if (event.Leaving()) {
			if (hover_corner_idx != -1) {
				hover_corner_idx = -1;
				parent->SetCursor(GetCursor());
				parent->Render();
			}
			return;
		}
		std::vector<CornerHandle> handles;
		int const hit = HitTestCornerHandle(screen_pt, handles);
		if (event.LeftDown() && hit >= 0 && !pending_shapes.empty()) {
			dragging_corner = true;
			active_corner_idx = hit;
			hover_corner_idx = hit;
			drag_corner_ref = handles[hit];
			drag_corner_initial_radius = pending_shapes.back().corner_radius;
			drag_corner_snapshot = pending_shapes;
			parent->CaptureMouse();
			parent->SetCursor(GetCursor());
			parent->Render();
			return;
		}
		if (!event.LeftDown()) {
			if (hit != hover_corner_idx) {
				hover_corner_idx = hit;
				parent->SetCursor(GetCursor());
				parent->Render();
			}
			return;
		}
	}

	// 3. 正常绘制图形
	alt_down = event.AltDown();
	shape_end = ToScriptCoords(screen_pt);
	if (event.LeftDown()) {
		hover_corner_idx = -1;
		shape_start = shape_end;
		freehand_points = {shape_start};
		holding = true;
		parent->CaptureMouse();
		parent->SetCursor(GetCursor());
	}
	else if (shape == VisualShapeKind::Freehand && !freehand_points.empty() && (shape_end - freehand_points.back()).Len() >= 1.f) {
		freehand_points.push_back(shape_end);
	}
	if (event.LeftUp()) {
		holding = false;
		if (parent->HasCapture()) parent->ReleaseMouse();
		auto item = Preview();
		if (item.geometry.size() >= 2 && (shape != VisualShapeKind::Line || shape_start != shape_end)) {
			PushUndoSnapshot();
			pending_shapes.push_back(std::move(item));
		}
		UpdateToolbar();
	}
	parent->Render();
}

bool VisualToolShape::OnKeyDown(wxKeyEvent& event) {
	int const key = event.GetKeyCode();
	if (dragging_corner && key == WXK_ESCAPE) {
		dragging_corner = false;
		active_corner_idx = -1;
		if (parent->HasCapture()) parent->ReleaseMouse();
		if (!drag_corner_snapshot.empty()) {
			pending_shapes = std::move(drag_corner_snapshot);
			if (!pending_shapes.empty()) corner_radius = pending_shapes.back().corner_radius;
		}
		UpdateToolbar();
		parent->SetCursor(GetCursor());
		parent->Render();
		return true;
	}
	if (holding && key == WXK_ESCAPE) {
		holding = false;
		if (parent->HasCapture()) parent->ReleaseMouse();
		parent->Render();
		return true;
	}
	if (holding || dragging_corner) return false;

	// 仅在存在未提交预览/内部撤销栈时拦截，避免提交后吞掉 Aegisub 主 Ctrl+Z / Ctrl+Y！
	if (key == WXK_RETURN || key == WXK_NUMPAD_ENTER) {
		if (pending_shapes.empty()) return false;
		if (CreateShape()) ClearPreview();
		parent->Render();
		return true;
	}
	if (key == WXK_ESCAPE) {
		if (pending_shapes.empty() && undo_stack.empty() && redo_stack.empty()) return false;
		ClearPreview();
		parent->Render();
		return true;
	}
	if (event.CmdDown() && (key == 'Z' || key == 'z')) {
		if (event.ShiftDown()) {
			if (redo_stack.empty()) return false;
			SessionRedo();
			return true;
		}
		if (undo_stack.empty()) return false;
		SessionUndo();
		return true;
	}
	if (event.CmdDown() && (key == 'Y' || key == 'y')) {
		if (redo_stack.empty()) return false;
		SessionRedo();
		return true;
	}
	return false;
}
