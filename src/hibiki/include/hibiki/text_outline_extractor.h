// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file text_outline_extractor.h
/// @brief Native text-to-\p1 ASS vector outline extractor using Windows GDI GetGlyphOutlineW
///        (lossless quadratic B-spline -> cubic Bezier elevation, multi-line \N, \an1..9,
///        and full initial ASS transform projection into absolute script coordinates).

#pragma once

#include "hibiki/ass_transform_solver.h"

#include <optional>
#include <string>
#include <string_view>

namespace hibiki {

struct TextOutlineStyle {
	std::string font_name = "Arial";
	double font_size = 48.0;
	bool bold = false;
	bool italic = false;
	double spacing = 0.0;
	double scale_x = 100.0;
	double scale_y = 100.0;
	int alignment = 2;
};

struct ExtractedOutlineResult {
	AssDrawingPath path; ///< Absolute script coordinates (render with {\an7\pos(0,0)\p1})
	LocalBounds ink_bounds;
	bool ok = false;
};

/// Extract exact glyph outlines for UTF-8 plain text (supporting `\N` / `\n` line breaks),
/// aligned according to `style.alignment` and projected into absolute script coordinates via `transform`.
ExtractedOutlineResult ExtractTextOutlineToScriptSpace(
	std::string_view utf8_plain_text,
	TextOutlineStyle const& style,
	AssTransformParams const& transform,
	double screen_z = 312.5);

} // namespace hibiki
