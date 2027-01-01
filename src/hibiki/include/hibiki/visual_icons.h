// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file visual_icons.h
/// @brief 4x supersampled anti-aliased RGBA icon generator matching Aegisub's native
///        visual-tools palette (transparent background, steel-blue geometry #2362B0,
///        soft sky-blue fill #96C4F6, crisp red control anchors #DC2A2A).

#pragma once

#include "dpi.h"

#include <wx/bitmap.h>
#include <wx/bmpbndl.h>
#include <wx/image.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace hibiki {

namespace detail {

struct RgbaColor {
	uint8_t r, g, b, a;
};

class SupersampledIconCanvas {
	int w_, h_;
	std::vector<float> px_; // premultiplied RGBA [0..1]

	void BlendPixel(int x, int y, RgbaColor c, float cov) {
		if (x < 0 || y < 0 || x >= w_ || y >= h_ || cov <= 0.0f) return;
		float const sa = (c.a / 255.0f) * std::clamp(cov, 0.0f, 1.0f);
		float const sr = (c.r / 255.0f) * sa;
		float const sg = (c.g / 255.0f) * sa;
		float const sb = (c.b / 255.0f) * sa;
		size_t const idx = (static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x)) * 4;
		float const inv = 1.0f - sa;
		px_[idx + 0] = sr + px_[idx + 0] * inv;
		px_[idx + 1] = sg + px_[idx + 1] * inv;
		px_[idx + 2] = sb + px_[idx + 2] * inv;
		px_[idx + 3] = sa + px_[idx + 3] * inv;
	}

public:
	SupersampledIconCanvas(int out_size, int scale = 4)
	: w_(out_size * scale)
	, h_(out_size * scale)
	, px_(static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4, 0.0f)
	{}

	float Size() const noexcept { return static_cast<float>(w_); }

	void DrawSegment(float x0, float y0, float x1, float y1, float thickness, RgbaColor c) {
		float const rad = std::max(0.5f, thickness * 0.5f);
		int const minx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - rad - 1.5f)));
		int const maxx = std::min(w_ - 1, static_cast<int>(std::ceil(std::max(x0, x1) + rad + 1.5f)));
		int const miny = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - rad - 1.5f)));
		int const maxy = std::min(h_ - 1, static_cast<int>(std::ceil(std::max(y0, y1) + rad + 1.5f)));

		float const dx = x1 - x0;
		float const dy = y1 - y0;
		float const len2 = dx * dx + dy * dy;

		for (int y = miny; y <= maxy; ++y) {
			for (int x = minx; x <= maxx; ++x) {
				float const px = x + 0.5f;
				float const py = y + 0.5f;
				float t = len2 > 1e-6f ? std::clamp(((px - x0) * dx + (py - y0) * dy) / len2, 0.0f, 1.0f) : 0.0f;
				float const dist = std::hypot(px - (x0 + t * dx), py - (y0 + t * dy));
				float const cov = std::clamp(rad + 0.75f - dist, 0.0f, 1.0f);
				if (cov > 0.0f) BlendPixel(x, y, c, cov);
			}
		}
	}

	void DrawQuadBezier(float x0, float y0, float cx, float cy, float x1, float y1, float thickness, RgbaColor c, int steps = 20) {
		float px = x0, py = y0;
		for (int i = 1; i <= steps; ++i) {
			float const t = static_cast<float>(i) / static_cast<float>(steps);
			float const u = 1.0f - t;
			float const nx = u * u * x0 + 2.0f * u * t * cx + t * t * x1;
			float const ny = u * u * y0 + 2.0f * u * t * cy + t * t * y1;
			DrawSegment(px, py, nx, ny, thickness, c);
			px = nx;
			py = ny;
		}
	}

	void FillRect(float x0, float y0, float x1, float y1, RgbaColor c) {
		int const minx = std::max(0, static_cast<int>(std::floor(x0)));
		int const maxx = std::min(w_ - 1, static_cast<int>(std::ceil(x1)));
		int const miny = std::max(0, static_cast<int>(std::floor(y0)));
		int const maxy = std::min(h_ - 1, static_cast<int>(std::ceil(y1)));
		for (int y = miny; y <= maxy; ++y) {
			for (int x = minx; x <= maxx; ++x) {
				if (x + 0.5f >= x0 && x + 0.5f <= x1 && y + 0.5f >= y0 && y + 0.5f <= y1) {
					BlendPixel(x, y, c, 1.0f);
				}
			}
		}
	}

	void FillCircle(float cx, float cy, float r, RgbaColor c) {
		int const minx = std::max(0, static_cast<int>(std::floor(cx - r - 1.5f)));
		int const maxx = std::min(w_ - 1, static_cast<int>(std::ceil(cx + r + 1.5f)));
		int const miny = std::max(0, static_cast<int>(std::floor(cy - r - 1.5f)));
		int const maxy = std::min(h_ - 1, static_cast<int>(std::ceil(cy + r + 1.5f)));
		for (int y = miny; y <= maxy; ++y) {
			for (int x = minx; x <= maxx; ++x) {
				float const d = std::hypot(x + 0.5f - cx, y + 0.5f - cy);
				float const cov = std::clamp(r + 0.75f - d, 0.0f, 1.0f);
				if (cov > 0.0f) BlendPixel(x, y, c, cov);
			}
		}
	}

	void StrokeCircle(float cx, float cy, float r, float thickness, RgbaColor c) {
		float const half_t = std::max(0.5f, thickness * 0.5f);
		int const minx = std::max(0, static_cast<int>(std::floor(cx - r - half_t - 1.5f)));
		int const maxx = std::min(w_ - 1, static_cast<int>(std::ceil(cx + r + half_t + 1.5f)));
		int const miny = std::max(0, static_cast<int>(std::floor(cy - r - half_t - 1.5f)));
		int const maxy = std::min(h_ - 1, static_cast<int>(std::ceil(cy + r + half_t + 1.5f)));
		for (int y = miny; y <= maxy; ++y) {
			for (int x = minx; x <= maxx; ++x) {
				float const d = std::fabs(std::hypot(x + 0.5f - cx, y + 0.5f - cy) - r);
				float const cov = std::clamp(half_t + 0.75f - d, 0.0f, 1.0f);
				if (cov > 0.0f) BlendPixel(x, y, c, cov);
			}
		}
	}

	void FillPolygon(std::vector<std::pair<float, float>> const& pts, RgbaColor c) {
		if (pts.size() < 3) return;
		float miny_f = pts[0].second, maxy_f = pts[0].second;
		for (auto const& p : pts) {
			miny_f = std::min(miny_f, p.second);
			maxy_f = std::max(maxy_f, p.second);
		}
		int const miny = std::max(0, static_cast<int>(std::floor(miny_f)));
		int const maxy = std::min(h_ - 1, static_cast<int>(std::ceil(maxy_f)));
		std::vector<float> nodes;
		for (int y = miny; y <= maxy; ++y) {
			float const py = y + 0.5f;
			nodes.clear();
			size_t j = pts.size() - 1;
			for (size_t i = 0; i < pts.size(); ++i) {
				float const yi = pts[i].second, yj = pts[j].second;
				float const xi = pts[i].first, xj = pts[j].first;
				if ((yi < py && yj >= py) || (yj < py && yi >= py)) {
					nodes.push_back(xi + (py - yi) / (yj - yi) * (xj - xi));
				}
				j = i;
			}
			std::sort(nodes.begin(), nodes.end());
			for (size_t k = 0; k + 1 < nodes.size(); k += 2) {
				int const x0 = std::max(0, static_cast<int>(std::floor(nodes[k])));
				int const x1 = std::min(w_ - 1, static_cast<int>(std::ceil(nodes[k + 1])));
				for (int x = x0; x <= x1; ++x) BlendPixel(x, y, c, 1.0f);
			}
		}
	}

	/// Downsample 4x4 premultiplied RGBA -> crisp true-alpha wxBitmap (zero black boxes on wxMSW!).
	wxBitmap ToBitmap(int out_size, int scale = 4) const {
		wxImage img(out_size, out_size, false);
		img.InitAlpha();
		unsigned char *rgb = img.GetData();
		unsigned char *alp = img.GetAlpha();
		float const inv_n = 1.0f / static_cast<float>(scale * scale);

		for (int y = 0; y < out_size; ++y) {
			for (int x = 0; x < out_size; ++x) {
				float r = 0, g = 0, b = 0, a = 0;
				for (int sy = 0; sy < scale; ++sy) {
					for (int sx = 0; sx < scale; ++sx) {
						size_t const idx = (static_cast<size_t>(y * scale + sy) * static_cast<size_t>(w_) + static_cast<size_t>(x * scale + sx)) * 4;
						r += px_[idx + 0];
						g += px_[idx + 1];
						b += px_[idx + 2];
						a += px_[idx + 3];
					}
				}
				r *= inv_n; g *= inv_n; b *= inv_n; a *= inv_n;
				size_t const o = static_cast<size_t>(y) * static_cast<size_t>(out_size) + static_cast<size_t>(x);
				if (a > 1e-4f) {
					rgb[o * 3 + 0] = static_cast<unsigned char>(std::clamp(std::lround((r / a) * 255.0f), 0L, 255L));
					rgb[o * 3 + 1] = static_cast<unsigned char>(std::clamp(std::lround((g / a) * 255.0f), 0L, 255L));
					rgb[o * 3 + 2] = static_cast<unsigned char>(std::clamp(std::lround((b / a) * 255.0f), 0L, 255L));
					alp[o] = static_cast<unsigned char>(std::clamp(std::lround(a * 255.0f), 0L, 255L));
				} else {
					rgb[o * 3 + 0] = rgb[o * 3 + 1] = rgb[o * 3 + 2] = 0;
					alp[o] = 0;
				}
			}
		}
		return wxBitmap(img);
	}
};

} // namespace detail

/// Render a true-transparent, Aegisub-native-palette (steel blue + red accent) toolbar icon.
inline wxBitmap MakeNativeStyleVisualIcon(int size, std::string_view kind) {
	int const out_sz = std::clamp(size, 16, 64);
	constexpr int kScale = 4;
	detail::SupersampledIconCanvas c(out_sz, kScale);
	float const S = c.Size();
	float const u = S / 24.0f; // Normalized 24x24 design grid

	// Exact Aegisub visual toolbar palette (matching Drag / Rotate / Perspective / Scale / Clip)
	constexpr detail::RgbaColor kBlueDark  { 30,  94, 178, 255};
	constexpr detail::RgbaColor kBlueFill  {165, 206, 248, 215};
	constexpr detail::RgbaColor kBlueSoft  { 84, 148, 224, 235};
	constexpr detail::RgbaColor kRedAnchor {220,  42,  42, 255};
	constexpr detail::RgbaColor kRedDark   {150,  20,  20, 255};
	constexpr detail::RgbaColor kGreenMain { 42, 152,  68, 255};
	constexpr detail::RgbaColor kGreenDark { 24, 108,  44, 255};
	constexpr detail::RgbaColor kWhite     {255, 255, 255, 255};

	auto draw_node = [&](float nx, float ny, bool red) {
		float const r = red ? 2.15f * u : 1.75f * u;
		c.FillCircle(nx * u, ny * u, r + 0.6f * u, red ? kRedDark : kBlueDark);
		c.FillCircle(nx * u, ny * u, r, red ? kRedAnchor : kWhite);
	};

	if (kind == "main_warp" || kind == "arch") {
		// Arched ribbon/surface matching Aegisub blue fill + red top bend handle
		std::vector<std::pair<float, float>> poly;
		for (int i = 0; i <= 12; ++i) {
			float t = i / 12.0f;
			float x = (3.5f + 17.0f * t) * u;
			float y = (9.5f - 5.2f * std::sin(t * 3.1415926f)) * u;
			poly.push_back({x, y});
		}
		for (int i = 12; i >= 0; --i) {
			float t = i / 12.0f;
			float x = (3.5f + 17.0f * t) * u;
			float y = (19.0f - 4.8f * std::sin(t * 3.1415926f)) * u;
			poly.push_back({x, y});
		}
		c.FillPolygon(poly, kBlueFill);
		c.DrawQuadBezier(3.5f*u, 9.5f*u, 12.0f*u, 1.5f*u, 20.5f*u, 9.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(3.5f*u, 19.0f*u, 12.0f*u, 11.5f*u, 20.5f*u, 19.0f*u, 1.8f*u, kBlueDark);
		c.DrawSegment(3.5f*u, 9.5f*u, 3.5f*u, 19.0f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(20.5f*u, 9.5f*u, 20.5f*u, 19.0f*u, 1.7f*u, kBlueDark);
		draw_node(3.5f, 9.5f, false);
		draw_node(20.5f, 9.5f, false);
		draw_node(3.5f, 19.0f, false);
		draw_node(20.5f, 19.0f, false);
		draw_node(12.0f, 5.5f, true);
	} else if (kind == "warp") {
		// 3x3 curved Photoshop mesh grid
		std::vector<std::pair<float, float>> poly = {
			{3.5f*u, 5.5f*u}, {12.0f*u, 3.5f*u}, {20.5f*u, 6.5f*u},
			{19.5f*u, 19.5f*u}, {12.0f*u, 17.5f*u}, {4.5f*u, 20.5f*u}
		};
		c.FillPolygon(poly, kBlueFill);
		c.DrawQuadBezier(3.5f*u, 5.5f*u, 12.0f*u, 2.0f*u, 20.5f*u, 6.5f*u, 1.6f*u, kBlueDark);
		c.DrawQuadBezier(4.5f*u, 20.5f*u, 12.0f*u, 16.0f*u, 19.5f*u, 19.5f*u, 1.6f*u, kBlueDark);
		c.DrawQuadBezier(3.5f*u, 5.5f*u, 5.5f*u, 13.0f*u, 4.5f*u, 20.5f*u, 1.6f*u, kBlueDark);
		c.DrawQuadBezier(20.5f*u, 6.5f*u, 18.5f*u, 13.0f*u, 19.5f*u, 19.5f*u, 1.6f*u, kBlueDark);
		// Interior curved grid lines
		c.DrawQuadBezier(4.5f*u, 12.5f*u, 12.0f*u, 9.5f*u, 19.5f*u, 13.0f*u, 1.2f*u, kBlueSoft);
		c.DrawQuadBezier(12.0f*u, 4.0f*u, 11.2f*u, 11.5f*u, 12.0f*u, 18.0f*u, 1.2f*u, kBlueSoft);
		draw_node(11.6f, 11.0f, true);
		draw_node(3.5f, 5.5f, false);
		draw_node(20.5f, 6.5f, false);
		draw_node(4.5f, 20.5f, false);
		draw_node(19.5f, 19.5f, false);
	} else if (kind == "distort") {
		std::vector<std::pair<float, float>> poly = {
			{6.0f*u, 4.0f*u}, {19.5f*u, 6.5f*u}, {17.5f*u, 20.0f*u}, {3.5f*u, 17.5f*u}
		};
		c.FillPolygon(poly, kBlueFill);
		for (size_t i = 0; i < 4; ++i) {
			auto [x0, y0] = poly[i];
			auto [x1, y1] = poly[(i + 1) % 4];
			c.DrawSegment(x0, y0, x1, y1, 1.7f*u, kBlueDark);
		}
		draw_node(6.0f, 4.0f, true);
		draw_node(19.5f, 6.5f, false);
		draw_node(17.5f, 20.0f, false);
		draw_node(3.5f, 17.5f, false);
	} else if (kind == "free") {
		c.FillRect(4.5f*u, 4.5f*u, 19.5f*u, 19.5f*u, kBlueFill);
		c.DrawSegment(4.5f*u, 4.5f*u, 19.5f*u, 4.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(19.5f*u, 4.5f*u, 19.5f*u, 19.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(19.5f*u, 19.5f*u, 4.5f*u, 19.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(4.5f*u, 19.5f*u, 4.5f*u, 4.5f*u, 1.7f*u, kBlueDark);
		draw_node(4.5f, 4.5f, false);
		draw_node(19.5f, 4.5f, false);
		draw_node(19.5f, 19.5f, false);
		draw_node(4.5f, 19.5f, false);
		draw_node(12.0f, 12.0f, true);
	} else if (kind == "fliph") {
		c.FillPolygon({{4.0f*u, 6.0f*u}, {10.0f*u, 12.0f*u}, {4.0f*u, 18.0f*u}}, kBlueSoft);
		c.FillPolygon({{20.0f*u, 6.0f*u}, {14.0f*u, 12.0f*u}, {20.0f*u, 18.0f*u}}, kBlueFill);
		c.DrawSegment(4.0f*u, 6.0f*u, 10.0f*u, 12.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(10.0f*u, 12.0f*u, 4.0f*u, 18.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(4.0f*u, 18.0f*u, 4.0f*u, 6.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(20.0f*u, 6.0f*u, 14.0f*u, 12.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(14.0f*u, 12.0f*u, 20.0f*u, 18.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(20.0f*u, 18.0f*u, 20.0f*u, 6.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(12.0f*u, 3.5f*u, 12.0f*u, 20.5f*u, 1.8f*u, kRedAnchor);
	} else if (kind == "flipv") {
		c.FillPolygon({{6.0f*u, 4.0f*u}, {12.0f*u, 10.0f*u}, {18.0f*u, 4.0f*u}}, kBlueSoft);
		c.FillPolygon({{6.0f*u, 20.0f*u}, {12.0f*u, 14.0f*u}, {18.0f*u, 20.0f*u}}, kBlueFill);
		c.DrawSegment(6.0f*u, 4.0f*u, 12.0f*u, 10.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(12.0f*u, 10.0f*u, 18.0f*u, 4.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(18.0f*u, 4.0f*u, 6.0f*u, 4.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(6.0f*u, 20.0f*u, 12.0f*u, 14.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(12.0f*u, 14.0f*u, 18.0f*u, 20.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(18.0f*u, 20.0f*u, 6.0f*u, 20.0f*u, 1.5f*u, kBlueDark);
		c.DrawSegment(3.5f*u, 12.0f*u, 20.5f*u, 12.0f*u, 1.8f*u, kRedAnchor);
	} else if (kind == "accept") {
		// Native Aegisub green checkmark (matches audio commit green tick)
		c.DrawSegment(4.5f*u, 12.5f*u, 9.5f*u, 17.8f*u, 3.4f*u, kGreenDark);
		c.DrawSegment(9.5f*u, 17.8f*u, 19.5f*u, 6.2f*u, 3.4f*u, kGreenDark);
		c.DrawSegment(4.5f*u, 12.5f*u, 9.5f*u, 17.8f*u, 2.2f*u, kGreenMain);
		c.DrawSegment(9.5f*u, 17.8f*u, 19.5f*u, 6.2f*u, 2.2f*u, kGreenMain);
	} else if (kind == "cancel") {
		// Crisp native red X
		c.DrawSegment(6.0f*u, 6.0f*u, 18.0f*u, 18.0f*u, 3.0f*u, kRedDark);
		c.DrawSegment(18.0f*u, 6.0f*u, 6.0f*u, 18.0f*u, 3.0f*u, kRedDark);
		c.DrawSegment(6.0f*u, 6.0f*u, 18.0f*u, 18.0f*u, 1.9f*u, kRedAnchor);
		c.DrawSegment(18.0f*u, 6.0f*u, 6.0f*u, 18.0f*u, 1.9f*u, kRedAnchor);
	} else if (kind == "undo") {
		// Native curved-back undo arrow (steel blue)
		c.DrawSegment(5.0f*u, 10.0f*u, 10.5f*u, 5.0f*u, 2.1f*u, kBlueDark);
		c.DrawSegment(5.0f*u, 10.0f*u, 10.5f*u, 15.0f*u, 2.1f*u, kBlueDark);
		c.DrawQuadBezier(6.0f*u, 10.0f*u, 18.5f*u, 8.5f*u, 18.0f*u, 18.5f*u, 2.2f*u, kBlueDark);
	} else if (kind == "redo") {
		// Native curved-forward redo arrow (steel blue)
		c.DrawSegment(19.0f*u, 10.0f*u, 13.5f*u, 5.0f*u, 2.1f*u, kBlueDark);
		c.DrawSegment(19.0f*u, 10.0f*u, 13.5f*u, 15.0f*u, 2.1f*u, kBlueDark);
		c.DrawQuadBezier(18.0f*u, 10.0f*u, 5.5f*u, 8.5f*u, 6.0f*u, 18.5f*u, 2.2f*u, kBlueDark);
	} else if (kind == "draw_edit") {
		// Edit ASS vector drawing: curved blue vector path + red active control node + pen nib
		c.FillPolygon({{4.0f*u, 17.5f*u}, {7.0f*u, 7.5f*u}, {17.0f*u, 5.5f*u}, {19.5f*u, 15.5f*u}}, kBlueFill);
		c.DrawQuadBezier(4.0f*u, 17.5f*u, 6.5f*u, 5.5f*u, 17.0f*u, 5.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(17.0f*u, 5.5f*u, 20.5f*u, 11.5f*u, 19.5f*u, 16.0f*u, 1.8f*u, kBlueDark);
		c.DrawSegment(4.0f*u, 17.5f*u, 19.5f*u, 16.0f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(7.5f*u, 5.5f*u, 15.5f*u, 11.5f*u, 1.2f*u, kBlueSoft);
		draw_node(4.0f, 17.5f, false);
		draw_node(17.0f, 5.5f, false);
		draw_node(19.5f, 16.0f, false);
		draw_node(11.0f, 8.5f, true);
	} else if (kind == "shape_tool") {
		// Vector shapes: rounded rectangle + overlapping circle in native steel-blue & red anchor
		c.FillRect(3.5f*u, 8.5f*u, 15.0f*u, 19.5f*u, kBlueFill);
		c.DrawSegment(5.5f*u, 8.5f*u, 13.0f*u, 8.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(15.0f*u, 10.5f*u, 15.0f*u, 17.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(13.0f*u, 19.5f*u, 5.5f*u, 19.5f*u, 1.7f*u, kBlueDark);
		c.DrawSegment(3.5f*u, 17.5f*u, 3.5f*u, 10.5f*u, 1.7f*u, kBlueDark);
		c.DrawQuadBezier(3.5f*u, 10.5f*u, 3.5f*u, 8.5f*u, 5.5f*u, 8.5f*u, 1.7f*u, kBlueDark);
		c.DrawQuadBezier(13.0f*u, 8.5f*u, 15.0f*u, 8.5f*u, 15.0f*u, 10.5f*u, 1.7f*u, kBlueDark);
		c.DrawQuadBezier(15.0f*u, 17.5f*u, 15.0f*u, 19.5f*u, 13.0f*u, 19.5f*u, 1.7f*u, kBlueDark);
		c.DrawQuadBezier(5.5f*u, 19.5f*u, 3.5f*u, 19.5f*u, 3.5f*u, 17.5f*u, 1.7f*u, kBlueDark);
		c.FillCircle(15.5f*u, 9.0f*u, 5.2f*u, kBlueFill);
		c.StrokeCircle(15.5f*u, 9.0f*u, 5.2f*u, 1.7f*u, kBlueDark);
		draw_node(6.5f, 11.5f, true);
	} else if (kind == "rounded_rect") {
		// Rounded rectangle with corner-radius widget dot
		c.FillRect(4.5f*u, 5.5f*u, 19.5f*u, 18.5f*u, kBlueFill);
		c.DrawSegment(8.5f*u, 5.5f*u, 15.5f*u, 5.5f*u, 1.8f*u, kBlueDark);
		c.DrawSegment(19.5f*u, 9.5f*u, 19.5f*u, 14.5f*u, 1.8f*u, kBlueDark);
		c.DrawSegment(15.5f*u, 18.5f*u, 8.5f*u, 18.5f*u, 1.8f*u, kBlueDark);
		c.DrawSegment(4.5f*u, 14.5f*u, 4.5f*u, 9.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(4.5f*u, 9.5f*u, 4.5f*u, 5.5f*u, 8.5f*u, 5.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(15.5f*u, 5.5f*u, 19.5f*u, 5.5f*u, 19.5f*u, 9.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(19.5f*u, 14.5f*u, 19.5f*u, 18.5f*u, 15.5f*u, 18.5f*u, 1.8f*u, kBlueDark);
		c.DrawQuadBezier(8.5f*u, 18.5f*u, 4.5f*u, 18.5f*u, 4.5f*u, 14.5f*u, 1.8f*u, kBlueDark);
		draw_node(8.8f, 9.6f, true);
	} else if (kind == "brush") {
		// Vector brush: angled blue brush handle + round red paint tip
		c.FillPolygon({{17.5f*u, 3.5f*u}, {20.5f*u, 6.5f*u}, {11.5f*u, 15.5f*u}, {8.5f*u, 12.5f*u}}, kBlueFill);
		c.DrawSegment(17.5f*u, 3.5f*u, 20.5f*u, 6.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(20.5f*u, 6.5f*u, 11.5f*u, 15.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(11.5f*u, 15.5f*u, 8.5f*u, 12.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(8.5f*u, 12.5f*u, 17.5f*u, 3.5f*u, 1.6f*u, kBlueDark);
		c.FillCircle(7.0f*u, 17.0f*u, 3.6f*u, kRedAnchor);
		c.StrokeCircle(7.0f*u, 17.0f*u, 3.6f*u, 1.2f*u, kRedDark);
	} else if (kind == "append_pt") {
		// Start new disconnected contour: existing blue contour + new red origin node with '+'
		c.FillPolygon({{3.5f*u, 5.0f*u}, {12.5f*u, 5.0f*u}, {10.5f*u, 13.5f*u}, {3.5f*u, 12.0f*u}}, kBlueFill);
		c.DrawSegment(3.5f*u, 5.0f*u, 12.5f*u, 5.0f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(12.5f*u, 5.0f*u, 10.5f*u, 13.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(10.5f*u, 13.5f*u, 3.5f*u, 12.0f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(3.5f*u, 12.0f*u, 3.5f*u, 5.0f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(17.5f*u, 13.0f*u, 17.5f*u, 20.5f*u, 2.0f*u, kRedAnchor);
		c.DrawSegment(13.8f*u, 16.8f*u, 21.2f*u, 16.8f*u, 2.0f*u, kRedAnchor);
	} else if (kind == "shape_style") {
		// Fill & Stroke settings icon: overlapping filled & stroked squares
		c.FillRect(4.0f*u, 4.0f*u, 14.5f*u, 14.5f*u, kBlueSoft);
		c.DrawSegment(4.0f*u, 4.0f*u, 14.5f*u, 4.0f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(14.5f*u, 4.0f*u, 14.5f*u, 14.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(14.5f*u, 14.5f*u, 4.0f*u, 14.5f*u, 1.6f*u, kBlueDark);
		c.DrawSegment(4.0f*u, 14.5f*u, 4.0f*u, 4.0f*u, 1.6f*u, kBlueDark);
		c.FillRect(10.0f*u, 10.0f*u, 19.8f*u, 19.8f*u, kWhite);
		c.DrawSegment(10.0f*u, 10.0f*u, 19.8f*u, 10.0f*u, 2.0f*u, kBlueDark);
		c.DrawSegment(19.8f*u, 10.0f*u, 19.8f*u, 19.8f*u, 2.0f*u, kBlueDark);
		c.DrawSegment(19.8f*u, 19.8f*u, 10.0f*u, 19.8f*u, 2.0f*u, kBlueDark);
		c.DrawSegment(10.0f*u, 19.8f*u, 10.0f*u, 10.0f*u, 2.0f*u, kBlueDark);
	} else { // reset
		c.StrokeCircle(12.0f*u, 12.0f*u, 7.0f*u, 2.0f*u, kBlueDark);
		c.DrawSegment(14.5f*u, 4.5f*u, 19.5f*u, 6.0f*u, 2.0f*u, kRedAnchor);
		c.DrawSegment(17.5f*u, 1.5f*u, 19.5f*u, 6.0f*u, 2.0f*u, kRedAnchor);
		c.DrawSegment(7.5f*u, 16.5f*u, 16.5f*u, 7.5f*u, 1.6f*u, kRedAnchor);
	}

	return c.ToBitmap(out_sz, kScale);
}

/// Resolution-independent wxBitmapBundle that renders exact physical-pixel 4x supersampled
/// icons for any fractional DPI scale (100%, 125%, 150%, 175%, 200%, 250%) when dpi::enabled
/// is active, and stays fixed at 1x logical size when dpi::enabled is disabled on Windows.
inline wxBitmapBundle MakeNativeStyleVisualIconBundle(int logical_size, std::string_view kind) {
	int const base_sz = std::clamp(logical_size, 16, 48);

	class NativeStyleVisualIconBundleImpl final : public wxBitmapBundleImpl {
		int base_size_;
		std::string kind_;
		std::map<int, wxBitmap> cache_;
	public:
		NativeStyleVisualIconBundleImpl(int base_size, std::string kind)
		: base_size_(base_size), kind_(std::move(kind)) {}

		wxSize GetDefaultSize() const override {
			return wxSize(base_size_, base_size_);
		}

		wxSize GetPreferredBitmapSizeAtScale(double scale) const override {
#ifdef __WXMSW__
			if (!dpi::enabled) return wxSize(base_size_, base_size_);
#endif
			int const px = std::clamp(static_cast<int>(std::lround(base_size_ * scale)), 16, 128);
			return wxSize(px, px);
		}

		wxBitmap GetBitmap(wxSize const& size) override {
			int const px = std::clamp(std::max(size.x, size.y), 16, 128);
			if (auto it = cache_.find(px); it != cache_.end()) {
				return it->second;
			}
			int const render_px = std::min(px, 64);
			wxBitmap bmp = MakeNativeStyleVisualIcon(render_px, kind_);
			if (render_px != px) {
				bmp = wxBitmap(bmp.ConvertToImage().Scale(px, px, wxIMAGE_QUALITY_HIGH));
			}
			cache_.emplace(px, bmp);
			return bmp;
		}
	};

	return wxBitmapBundle::FromImpl(new NativeStyleVisualIconBundleImpl(base_sz, std::string(kind)));
}

} // namespace hibiki
