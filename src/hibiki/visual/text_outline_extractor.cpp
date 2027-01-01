// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/text_outline_extractor.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <vector>

namespace hibiki {

namespace {

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view s) {
	if (s.empty()) return {};
	int const len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0) return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
	return out;
}

inline double FixedToDouble(FIXED f) noexcept {
	return static_cast<double>(f.value) + static_cast<double>(f.fract) / 65536.0;
}
#endif

std::vector<std::string> SplitAssNewlines(std::string_view text) {
	std::vector<std::string> rows;
	std::string cur;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == 'N' || text[i + 1] == 'n')) {
			rows.push_back(std::move(cur));
			cur.clear();
			++i;
		} else if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 'h') {
			cur.push_back(' ');
			++i;
		} else {
			cur.push_back(text[i]);
		}
	}
	rows.push_back(std::move(cur));
	return rows;
}

} // namespace

ExtractedOutlineResult ExtractTextOutlineToScriptSpace(
	std::string_view utf8_plain_text,
	TextOutlineStyle const& style,
	AssTransformParams const& transform,
	double screen_z)
{
	ExtractedOutlineResult res{};
#ifdef _WIN32
	if (utf8_plain_text.empty()) return res;

	HDC hdc = CreateCompatibleDC(nullptr);
	if (!hdc) return res;

	// Match VSFilter / libass GDI font scaling: render at large EM height (2048) then scale
	// by fontsize / tmHeight so extracted \p1 outlines match libass rendered text 1:1 without shrinking.
	constexpr int kProbeHeight = -2048;
	std::wstring const wface = Utf8ToWide(style.font_name.empty() ? "Arial" : style.font_name);

	LOGFONTW lf{};
	lf.lfHeight = kProbeHeight;
	lf.lfWeight = style.bold ? FW_BOLD : FW_NORMAL;
	lf.lfItalic = style.italic ? TRUE : FALSE;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfOutPrecision = OUT_TT_ONLY_PRECIS;
	lf.lfQuality = NONANTIALIASED_QUALITY;
	wcsncpy_s(lf.lfFaceName, wface.c_str(), LF_FACESIZE - 1);

	HFONT hfont = CreateFontIndirectW(&lf);
	if (!hfont) {
		DeleteDC(hdc);
		return res;
	}
	HGDIOBJ old_font = SelectObject(hdc, hfont);

	TEXTMETRICW tm{};
	GetTextMetricsW(hdc, &tm);
	double const unit_scale = std::max(4.0, style.font_size) / std::max(1.0, static_cast<double>(tm.tmHeight));
	double const ascent = static_cast<double>(tm.tmAscent) * unit_scale;
	double const line_height = static_cast<double>(tm.tmHeight + tm.tmExternalLeading) * unit_scale;

	MAT2 mat{};
	mat.eM11.value = 1;
	mat.eM22.value = 1;

	struct RowData {
		AssDrawingPath path;
		double width = 0.0;
	};

	auto const text_rows = SplitAssNewlines(utf8_plain_text);
	std::vector<RowData> rows_out;
	rows_out.reserve(text_rows.size());
	double max_row_w = 0.0;

	for (auto const& row_str : text_rows) {
		std::wstring const wrow = Utf8ToWide(row_str);
		RowData rd{};
		double pen_x = 0.0;

		for (size_t idx = 0; idx < wrow.size(); ++idx) {
			UINT glyph_code = static_cast<UINT>(wrow[idx]);
			GLYPHMETRICS gm{};
			DWORD const bytes = GetGlyphOutlineW(hdc, glyph_code, GGO_NATIVE | GGO_UNHINTED, &gm, 0, nullptr, &mat);

			if (bytes != GDI_ERROR && bytes > 0) {
				std::vector<uint8_t> buf(bytes);
				if (GetGlyphOutlineW(hdc, glyph_code, GGO_NATIVE | GGO_UNHINTED, &gm, bytes, buf.data(), &mat) != GDI_ERROR) {
					size_t offset = 0;
					while (offset + sizeof(TTPOLYGONHEADER) <= bytes) {
						auto const* hdr = reinterpret_cast<TTPOLYGONHEADER const*>(buf.data() + offset);
						if (hdr->cb < sizeof(TTPOLYGONHEADER) || offset + hdr->cb > bytes) break;

						auto map_pt = [&](POINTFX const& p) -> Vec2d {
							// GDI GetGlyphOutlineW uses Y-up relative to baseline; ASS uses Y-down from top of line box
							return {
								pen_x + FixedToDouble(p.x) * unit_scale,
								ascent - FixedToDouble(p.y) * unit_scale
							};
						};

						Vec2d const start_pt = map_pt(hdr->pfxStart);
						Vec2d cur_pt = start_pt;
						rd.path.commands.push_back({'m', {start_pt}});

						size_t c_off = offset + sizeof(TTPOLYGONHEADER);
						size_t const c_end = offset + hdr->cb;
						while (c_off + sizeof(TTPOLYCURVE) <= c_end) {
							auto const* curve = reinterpret_cast<TTPOLYCURVE const*>(buf.data() + c_off);
							size_t const curve_bytes = sizeof(TTPOLYCURVE) + (curve->cpfx > 0 ? (curve->cpfx - 1) * sizeof(POINTFX) : 0);
							if (c_off + curve_bytes > c_end) break;

							if (curve->wType == TT_PRIM_LINE) {
								AssDrawingCommand lc{'l', {}};
								for (WORD k = 0; k < curve->cpfx; ++k) {
									cur_pt = map_pt(curve->apfx[k]);
									lc.points.push_back(cur_pt);
								}
								if (!lc.points.empty()) rd.path.commands.push_back(std::move(lc));
							} else if (curve->wType == TT_PRIM_QSPLINE && curve->cpfx >= 2) {
								// Lossless degree elevation: quadratic B-spline -> ASS cubic Bezier
								AssDrawingCommand bc{'b', {}};
								for (WORD k = 0; k < curve->cpfx - 1; ++k) {
									Vec2d const q = map_pt(curve->apfx[k]);
									Vec2d p2{};
									if (k + 1 == curve->cpfx - 1) {
										p2 = map_pt(curve->apfx[k + 1]);
									} else {
										Vec2d const q_next = map_pt(curve->apfx[k + 1]);
										p2 = {(q.x + q_next.x) * 0.5, (q.y + q_next.y) * 0.5};
									}
									Vec2d const c1{cur_pt.x + (2.0 / 3.0) * (q.x - cur_pt.x), cur_pt.y + (2.0 / 3.0) * (q.y - cur_pt.y)};
									Vec2d const c2{p2.x + (2.0 / 3.0) * (q.x - p2.x), p2.y + (2.0 / 3.0) * (q.y - p2.y)};
									bc.points.push_back(c1);
									bc.points.push_back(c2);
									bc.points.push_back(p2);
									cur_pt = p2;
								}
								if (!bc.points.empty()) rd.path.commands.push_back(std::move(bc));
							}
							c_off += curve_bytes;
						}

						// Close contour cleanly if needed
						if (std::hypot(cur_pt.x - start_pt.x, cur_pt.y - start_pt.y) > 0.01) {
							rd.path.commands.push_back({'l', {start_pt}});
						}
						offset += hdr->cb;
					}
				}
				pen_x += static_cast<double>(gm.gmCellIncX) * unit_scale + style.spacing;
			} else {
				// Whitespace (space / tab) has zero outline bytes; advance by text extent
				SIZE sz{};
				wchar_t ch = wrow[idx];
				if (GetTextExtentPoint32W(hdc, &ch, 1, &sz)) {
					pen_x += static_cast<double>(sz.cx) * unit_scale + style.spacing;
				}
			}
		}

		rd.width = std::max(0.0, pen_x - (wrow.empty() ? 0.0 : style.spacing));
		max_row_w = std::max(max_row_w, rd.width);
		rows_out.push_back(std::move(rd));
	}

	SelectObject(hdc, old_font);
	DeleteObject(hfont);
	DeleteDC(hdc);

	double const total_h = std::max(1.0, line_height * static_cast<double>(rows_out.size()));
	int const align = std::clamp(transform.align, 1, 9);
	double const shifth = (align % 3 == 0) ? 1.0 : ((align % 3 == 2) ? 0.5 : 0.0);
	double const shiftv = (align <= 3) ? 1.0 : ((align <= 6) ? 0.5 : 0.0);

	// Assemble all rows in unscaled local space relative to alignment anchor, then project to absolute script space
	for (size_t r = 0; r < rows_out.size(); ++r) {
		double const row_x_off = -rows_out[r].width * shifth;
		double const row_y_off = static_cast<double>(r) * line_height - total_h * shiftv;

		for (auto const& cmd : rows_out[r].path.commands) {
			AssDrawingCommand out_c{};
			out_c.cmd = cmd.cmd;
			for (auto const& pt : cmd.points) {
				Vec2d const local_pt{pt.x + row_x_off, pt.y + row_y_off};
				out_c.points.push_back(ProjectAssLocalPoint(local_pt, transform, screen_z));
			}
			res.path.commands.push_back(std::move(out_c));
		}
	}

	if (auto b = res.path.ComputeBounds()) {
		res.ink_bounds = *b;
		res.ok = true;
	}
#else
	(void)utf8_plain_text;
	(void)style;
	(void)transform;
	(void)screen_z;
#endif
	return res;
}

} // namespace hibiki
