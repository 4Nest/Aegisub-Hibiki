// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file dialog_font_picker.h
/// @brief Enhanced Hibiki Font Picker dialog inspired by AmusementClub/Aegisub:
///        - Live video-frame preview (16ms debounced, zero undo pollution, clean revert on cancel)
///        - Fast fuzzy/contains search across both localized & English DirectWrite/GDI font names
///        - Quick category tabs: All / In Script / Recent / Favorites (star toggle, persisted)
///        - Full ASS font & geometry controls: \fn, \fs, \b (numeric weight), \i, \u, @ vertical toggle,
///          \fscx, \fscy, \fsp (only writes modified fields)
///        - Built-in live glyph preview strip + GDI 31-char limit warning + native dialog fallback.

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

class wxWindow;

namespace hibiki {

struct FontPickerState {
	std::string face_name;
	double font_size = 20.0;
	int weight = 400;     ///< 400 = normal (\b0), 700 = bold (\b1), or numeric 100..900 (\b<w>)
	bool italic = false;
	bool underline = false;
	double scale_x = 100.0;
	double scale_y = 100.0;
	double spacing = 0.0;

	// Modification flags — only fields toggled/edited by the user are written back as ASS tags.
	bool face_modified = false;
	bool size_modified = false;
	bool weight_modified = false;
	bool italic_modified = false;
	bool underline_modified = false;
	bool scale_x_modified = false;
	bool scale_y_modified = false;
	bool spacing_modified = false;
};

struct FontPickerHooks {
	/// Temporary live preview (must be idempotent and not push undo entries).
	std::function<void(FontPickerState const&)> on_preview;
	/// Final permanent commit (creates a single undo entry).
	std::function<void(FontPickerState const&)> on_commit;
	/// Discard temporary preview on Cancel / Esc / close.
	std::function<void()> on_revert;
};

/// Show the Hibiki enhanced font picker modal dialog.
/// @param parent       Parent window
/// @param initial      Initial resolved font state at cursor/selection
/// @param script_fonts Deduplicated font names already used in the active ASS script
/// @param sample_text  Initial sample text (typically active line plain text) for the preview bar
/// @param hooks        Live preview / commit / revert callbacks
/// @return Committed state on OK, or std::nullopt if cancelled.
std::optional<FontPickerState> ShowHibikiFontPickerDialog(
	wxWindow *parent,
	FontPickerState const& initial,
	std::vector<std::string> const& script_fonts,
	std::string const& sample_text,
	FontPickerHooks hooks = {});

/// Pure helper: format numeric ASS tag value cleanly (no trailing ".0").
std::string FormatAssNumber(double v);

/// Pure helper: case-insensitive multi-token substring match across primary name and aliases.
bool MatchesFontQuery(
	std::string const& query_utf8,
	std::string const& primary_name,
	std::vector<std::string> const& aliases);

} // namespace hibiki
