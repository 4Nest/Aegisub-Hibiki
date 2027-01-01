// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file dialog_font_picker.h
/// @brief Modeless floating Hibiki Font Picker dialog (like Ctrl+F Find/Replace):
///        - Non-blocking floating window: users can scrub video, switch subtitle lines, and edit freely
///        - Instant 16ms debounced live video preview (coalesced single Undo step via commit_id)
///        - Auto-follows active subtitle line & multi-line selection changes
///        - Fast fuzzy/contains search across both localized & English DirectWrite/GDI font names
///        - Quick tabs: All / In Script / Recent / Favorites (with HiDPI vector star & refresh icons)
///        - Full ASS font & geometry controls: \fn, \fs, \b, \i, \u, @ vertical toggle, \fscx, \fscy, \fsp.

#pragma once

#include <string>
#include <vector>

namespace agi { struct Context; }

namespace hibiki {

/// Open (or focus & refresh) the modeless floating Hibiki Font Picker for the given context.
void ShowHibikiFontPicker(agi::Context *c);

/// Pure helper: format numeric ASS tag value cleanly (no trailing ".0").
std::string FormatAssNumber(double v);

/// Pure helper: case-insensitive multi-token substring match across primary name and aliases.
bool MatchesFontQuery(
	std::string const& query_utf8,
	std::string const& primary_name,
	std::vector<std::string> const& aliases);

} // namespace hibiki
