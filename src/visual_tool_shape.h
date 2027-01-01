// Copyright (c) 2026, Aegisub contributors
// Copyright (c) 2027, Aegisub-Hibiki Contributors
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include "visual_feature.h"
#include "visual_tool.h"
#include "visual_tool_popup.h"

#include <libaegisub/color.h>
#include <wx/weakref.h>

#include <optional>
#include <vector>

class wxBitmapButton;
class wxButton;
class wxCheckBox;
class wxPanel;
class wxSpinCtrl;
class wxSpinCtrlDouble;
class wxStaticText;

enum class VisualShapeKind {
	Line,
	Rectangle,
	Ellipse,
	Triangle,
	Diamond,
	Hexagon,
	Heart,
	WideHeart,
	Star5,
	Star6,
	Star8,
	Arrow,
	Freehand
};

class VisualToolShape final : public VisualTool<VisualDraggableFeature> {
	struct PendingShape {
		std::vector<Vector2D> geometry;
		VisualShapeKind kind;
		bool closed, filled;
		float stroke_size;
		int corner_radius;
	};

	struct CornerHandle {
		size_t vertex_idx = 0;
		Vector2D corner_script;
		Vector2D bisector_script; // 指向图形内部的单位角平分线
		float sin_half_angle = 0.70710678f;
		float max_radius_script = 0.f;
		Vector2D handle_screen;
		Vector2D corner_screen;
	};

	wxToolBar *toolbar = nullptr;
	VisualToolPopup settings_popup;

	// 顶部统一原生操作条（与自由变换工具共用 VideoDisplay::GetActionBarHost）
	wxWeakRef<wxPanel> action_bar_host;
	wxBitmapButton *btn_undo = nullptr;
	wxBitmapButton *btn_redo = nullptr;
	wxButton *btn_accept = nullptr;
	wxButton *btn_cancel = nullptr;
	wxButton *btn_accept_transform = nullptr;
	wxStaticText *lbl_corner_radius = nullptr;
	wxSpinCtrl *sp_corner_radius = nullptr;
	wxCheckBox *cb_filled = nullptr;
	wxStaticText *lbl_stroke_width = nullptr;
	wxSpinCtrlDouble *sp_stroke_width = nullptr;
	bool syncing_action_bar = false;

	VisualShapeKind shape = VisualShapeKind::Rectangle;
	std::vector<PendingShape> pending_shapes;
	std::vector<std::vector<PendingShape>> undo_stack;
	std::vector<std::vector<PendingShape>> redo_stack;
	std::vector<Vector2D> freehand_points;
	Vector2D shape_start, shape_end;
	bool filled = true;
	double stroke_size = 4.;
	int corner_radius = 0;
	double blur = .4;
	std::optional<agi::Color> selected_colour;

	// 画布内实时圆角拖拽组件状态
	bool dragging_corner = false;
	int hover_corner_idx = -1;
	int active_corner_idx = -1;
	CornerHandle drag_corner_ref{};
	int drag_corner_initial_radius = 0;
	std::vector<PendingShape> drag_corner_snapshot;

	void BuildNativeActionBar();
	void UpdateActionBarState();

	void PushUndoSnapshot();
	void SessionUndo();
	void SessionRedo();

	std::vector<CornerHandle> ComputeCornerHandles(PendingShape const& item) const;
	int HitTestCornerHandle(Vector2D mouse_screen, std::vector<CornerHandle> &out_handles) const;
	void DrawCornerHandles(PendingShape const& item);

	PendingShape Preview() const;
	void DrawShape(PendingShape const& item);
	void Draw() override;
	void OnToolbar(wxCommandEvent& event);
	void UpdateToolbar();
	void Settings();
	void UpdatePreview();
	bool CreateShape();
	void ClearPreview();
	void OnLineChanged() override { ClearPreview(); }
	void OnFileChanged() override { ClearPreview(); }

public:
	VisualToolShape(VideoDisplay *parent, agi::Context *context);
	~VisualToolShape() override;
	void OnMouseEvent(wxMouseEvent& event) override;
	bool OnKeyDown(wxKeyEvent& event) override;
	void SetToolbar(wxToolBar *tb) override;
	wxCursor GetCursor() const override;
};
