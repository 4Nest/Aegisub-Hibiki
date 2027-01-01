// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file visual_tool_free_transform.h
/// @brief Unified Photoshop Free Transform & Mesh Warp / Arch Bend visual tool:
///        - Mode 1 (Arch):    Direct top/bottom center arch bend handles + 4 corners + 1/3 tangent fine-tune
///        - Mode 2 (Warp):    Full Photoshop 3x3 Bicubic Bezier Coons Patch + direct interior mesh drag
///        - Mode 3 (Distort): 4-corner projective distort
///        - Mode 4 (Free):    PS 8-handle affine box + draggable Pivot (\org) in pure ASS tags
///        All 4 modes share one consistent native wxWidgets inline action bar above the video canvas
///        (Undo / Redo / Accept / Cancel / Sync \clip) and a unified zero-undo-pollution live preview session.

#pragma once

#include "hibiki/ass_transform_solver.h"
#include "hibiki/text_outline_extractor.h"
#include "hibiki/warp_mesh.h"

#include "visual_tool.h"

#include <wx/weakref.h>

#include <array>
#include <chrono>
#include <string>
#include <vector>

class wxBitmapButton;
class wxButton;
class wxCheckBox;
class wxPanel;
class wxToolBar;

namespace hibiki {

class VisualToolFreeTransform final : public VisualToolBase {
public:
	enum class TransformMode : int {
		Arch = 0,    ///< Arch / curve bend with direct center bend handles
		Warp = 1,    ///< Full PS 3x3 bicubic Bezier Coons patch + direct interior mesh dragging
		Distort = 2, ///< 4-corner projective homography distort
		Free = 3,    ///< PS 8-handle affine box (move/scale/rotate/skew/pivot) in pure ASS tags
	};

private:
	enum class HandleKind {
		None = -1,
		// Free mode handles (0..10)
		CornerUL = 0,
		CornerUR = 1,
		CornerLR = 2,
		CornerLL = 3,
		EdgeTop = 4,
		EdgeRight = 5,
		EdgeBottom = 6,
		EdgeLeft = 7,
		Pivot = 8,
		InsideMove = 9,
		OutsideRotate = 10,
		// Warp / Arch / Distort handles
		WarpCorner0 = 100,   // ..103
		WarpTangent0 = 110,  // ..117
		ArchMidTop = 118,    // Direct symmetric top arch bend handle (t=0.5)
		ArchMidBottom = 119, // Direct symmetric bottom arch bend handle (t=0.5)
		WarpInside = 120,
	};

	struct LineSnapshot {
		AssDialogue *line = nullptr;
		std::string original_text;
		AssTransformParams params{};
		LocalBounds bounds{};
		Quad2d quad{};
		bool is_drawing = false;
		int p_scale = 0;
		AssDrawingPath orig_drawing{};
		/// Pre-extracted absolute script-space outline (text converted via GDI or absolute \p1)
		AssDrawingPath abs_outline{};
		std::string preserved_style_tags;
		bool style_needs_reset = false;
	};

	struct FreeLineState {
		std::string text;
		AssTransformParams params{};
		Quad2d quad{};
	};

	struct FreeSessionState {
		std::vector<FreeLineState> lines;
		AssTransformParams active_params{};
		Quad2d active_quad{};
		Vec2d active_pivot{};
	};

	wxToolBar *tool_bar = nullptr;
	TransformMode mode = TransformMode::Arch;
	bool use_nofax_org = false;
	bool deform_clips = true;

	// Native wxWidgets inline action bar (mounted on VideoDisplay::GetActionBarHost(), always visible in all 4 modes)
	wxWeakRef<wxPanel> action_bar_host;
	wxBitmapButton *btn_undo = nullptr;
	wxBitmapButton *btn_redo = nullptr;
	wxButton *btn_accept = nullptr;
	wxButton *btn_cancel = nullptr;
	wxCheckBox *cb_clip = nullptr;
	wxButton *btn_edit_nodes = nullptr;

	// Current active line state (in script coordinates)
	AssTransformParams cur_params{};
	LocalBounds cur_bounds{};
	Quad2d cur_quad{};
	Vec2d cur_pivot{};
	OrientedBox rest_box{};

	// Warp / Arch / Distort session state
	WarpNet cur_net{};
	WarpNet drag_start_net{};
	std::vector<WarpNet> undo_stack;
	std::vector<WarpNet> redo_stack;
	bool warp_dirty = false;

	// Free mode unified preview/undo/accept/cancel session state
	FreeSessionState initial_free_state{};
	FreeSessionState cur_free_state{};
	FreeSessionState drag_start_free_state{};
	std::vector<FreeSessionState> free_undo_stack;
	std::vector<FreeSessionState> free_redo_stack;
	bool free_dirty = false;

	bool live_preview_active = false;
	bool outlines_extracted = false;
	double drag_warp_u = 0.5;
	double drag_warp_v = 0.5;
	std::chrono::steady_clock::time_point last_live_push{};
	std::chrono::steady_clock::time_point last_free_push{};

	// Drag session state
	bool dragging = false;
	bool drag_moved = false;
	HandleKind active_handle = HandleKind::None;
	HandleKind hover_handle = HandleKind::None;
	Vec2d drag_start_script{};
	Quad2d drag_start_quad{};
	Vec2d drag_start_pivot{};
	std::vector<LineSnapshot> session_snapshots;

	double ScreenZ() const noexcept;
	Vec2d ToScriptVec(Vector2D screen_pt) const noexcept;
	Vector2D FromScriptVec(Vec2d script_pt) const noexcept;

	void BuildNativeActionBar();
	void UpdateActionBarState();
	void SetMode(TransformMode new_mode);
	void RefreshFromActiveLine();
	void CaptureSelectionSnapshots(std::vector<LineSnapshot> &out, bool extract_outlines);
	void EnsureOutlinesExtracted();
	void InitFreeSessionState();

	PointMapFn BuildActivePointMap(bool &out_nonlinear) const;
	std::string BuildWarpedLineText(LineSnapshot const& snap, PointMapFn const& map, bool nonlinear, double max_seg_len) const;
	void PushLiveWarpPreviewToVideo(bool high_quality);
	void PushLiveFreePreviewToVideo(bool force);
	void RestoreLiveVideoPreview();

	void PushWarpUndo(WarpNet const& prev_net);
	void PushFreeUndo(FreeSessionState const& prev_state);
	void SessionUndo();
	void SessionRedo();
	void AcceptSession();
	void CancelSession();
	bool IsCurrentModeDirty() const noexcept;

	void DrawWarpAndArchOverlay();
	void DrawFreeBoxOverlay();
	void DrawDashedLine(Vector2D a, Vector2D b, float dash_px = 5.0f);
	void DrawHandleNode(Vector2D pt, bool hot, int style_kind);

	HandleKind HitTestHandle(Vector2D mouse_screen) const;
	std::array<Vec2d, 8> ComputeEightHandles(Quad2d const& q) const noexcept;

	void UpdateFreeStateFromQuad(Quad2d const& new_quad, Vec2d const& new_pivot, bool perspective_drag, bool force_preview);
	void ApplyFlip(bool horizontal);
	void ResetTransform();
	void CenterPivot();
	void OnSubTool(wxCommandEvent &e);

	void Draw() override;
	void OnMouseEvent(wxMouseEvent &event) override;
	bool OnKeyDown(wxKeyEvent &event) override;
	void DoRefresh() override;
	void OnDoubleClick() override;
	void SetToolbar(wxToolBar *tb) override;
	wxCursor GetCursor() const override;

public:
	VisualToolFreeTransform(VideoDisplay *parent, agi::Context *context);
	~VisualToolFreeTransform() override;
};

} // namespace hibiki
