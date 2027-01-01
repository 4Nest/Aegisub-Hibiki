// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file bridge_workbench.h
/// @brief Unified dockable native wxWidgets VFX Bridge Workbench (Mocha Pro / Blender / AE / BAE):
///        - Section 1: Auto-detect hosts, one-click plugin install, frame-accurate clip trim & launch
///        - Section 2: PNG Sequence return (VSFilterMod \1img auto-crop, duplicate-merge, default folded group)

#pragma once

#include "hibiki/host_bridge_manager.h"
#include "hibiki/mocha_tracker.h"
#include "hibiki/png_overlay_pgs.h"

#include <libaegisub/signal.h>

#include <string>
#include <vector>

#include <wx/panel.h>

class AssDialogue;
class wxButton;
class wxCheckBox;
class wxChoice;
class wxScrolledWindow;
class wxSpinCtrl;
class wxStaticText;

namespace agi { struct Context; }

namespace hibiki {

/// Shared multi-line + synchronized/clip-only Mocha/AE/Blender tracking applier.
/// Used by the Bridge Workbench, clipboard import command, and Bridge v1 / MCP RPCs.
bool ApplyMochaTrackToLines(
	agi::Context *c,
	std::vector<AssDialogue*> const& targets,
	MochaTrackData const& track,
	MochaApplyOptions const& opts,
	int &out_created_lines,
	std::string &out_error,
	std::string const& commit_desc = {});

/// Insert VSFilterMod \1img PNG lines into the ASS file, defaulting to a collapsed fold group
/// headed by a comment of the original active dialogue line (or a generated header comment).
bool InsertVsModPngLinesFolded(
	agi::Context *c,
	VsModPngImportResult const& import_res,
	std::string const& group_label,
	double fallback_fps,
	std::string &out_error);

/// Dockable native right-hand sidebar workbench for external VFX host integration.
class BridgeWorkbenchPanel final : public wxPanel {
	agi::Context *c;
	std::vector<agi::signal::Connection> connections;

	std::vector<HostInfo> hosts;
	int last_trim_start_frame = -1;
	int last_trim_end_frame = -1;
	bool trimming_busy = false;
	bool png_import_busy = false;
	std::string last_png_output_dir;

	// Resizable sash & scrollable body
	wxPanel *sash_handle = nullptr;
	wxScrolledWindow *scroll_body = nullptr;
	bool sash_dragging = false;
	bool sash_hovered = false;
	int sash_drag_start_x = 0;
	int sash_drag_start_w = 0;
	int current_width_dip = 300;

	// Section 1: Host & Trim Launch
	wxChoice *ch_host = nullptr;
	wxStaticText *lbl_host_status = nullptr;
	wxSpinCtrl *sp_buffer = nullptr;
	wxButton *btn_trim_launch = nullptr;
	wxButton *btn_trim_only = nullptr;
	wxButton *btn_install_plugin = nullptr;
	wxButton *btn_paths = nullptr;
	wxCheckBox *cb_bridge_on = nullptr;
	wxStaticText *lbl_bridge_port = nullptr;

	// Section 2: PNG Sequence Return (VSFilterMod \1img)
	wxButton *btn_bae_render_png = nullptr;
	wxButton *btn_import_png_dir = nullptr;
	wxSpinCtrl *sp_png_start_frame = nullptr;
	wxButton *btn_png_start_cur = nullptr;
	wxCheckBox *cb_png_autocrop = nullptr;
	wxCheckBox *cb_png_merge_dup = nullptr;
	wxCheckBox *cb_png_rel_path = nullptr;
	wxButton *btn_open_png_dir = nullptr;

	// Single-line compact feedback status
	wxStaticText *lbl_status = nullptr;

	HostKind SelectedHostKind() const noexcept;
	HostInfo const* SelectedHostInfo() const noexcept;
	std::string FindBaeExecutablePath() const;
	void RefreshHostDetection();
	void RefreshHostControls();
	void RefreshBridgeStatus();
	void RefreshSelectionSummary();
	void RefreshPngControls();
	void SyncStartFrameSpinners(int frame);
	void ApplyWorkbenchWidthDip(int width_dip, bool persist);
	void SetStatusLine(wxString const& msg, bool is_error = false);

	void StartTrim(bool launch_after);
	void OnInstallPlugin();
	void OnConfigurePaths();
	void OnToggleBridge(bool enabled);
	void OnBaeRenderAndImportPng();
	void OnImportPngFolder();
	void RunVsModPngImportAsync(std::string png_dir, std::string group_label, int start_frame, double fallback_fps, bool from_bae);
	void OnOpenPngDir();

public:
	BridgeWorkbenchPanel(wxWindow *parent, agi::Context *context);
	~BridgeWorkbenchPanel() override;

	void RefreshAll();
	void TogglePanelVisible();
};

/// Toggle / query dockable workbench visibility via the active FrameMain.
void ToggleBridgeWorkbench(agi::Context *c);
bool IsBridgeWorkbenchVisible(agi::Context *c);

} // namespace hibiki
