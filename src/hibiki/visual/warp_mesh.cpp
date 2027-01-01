// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/warp_mesh.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <sstream>

namespace hibiki {

namespace {

constexpr double kDeg2Rad = std::numbers::pi / 180.0;
constexpr double kRad2Deg = 180.0 / std::numbers::pi;

inline Vec2d operator+(Vec2d a, Vec2d b) noexcept { return {a.x + b.x, a.y + b.y}; }
inline Vec2d operator-(Vec2d a, Vec2d b) noexcept { return {a.x - b.x, a.y - b.y}; }
inline Vec2d operator*(Vec2d a, double s) noexcept { return {a.x * s, a.y * s}; }
inline Vec2d operator*(double s, Vec2d a) noexcept { return {a.x * s, a.y * s}; }
inline double Dist2(Vec2d a, Vec2d b) noexcept { return std::hypot(a.x - b.x, a.y - b.y); }

inline void Bernstein3(double t, double out[4]) noexcept {
	double const u = 1.0 - t;
	out[0] = u * u * u;
	out[1] = 3.0 * u * u * t;
	out[2] = 3.0 * u * t * t;
	out[3] = t * t * t;
}

inline void Bernstein3Deriv(double t, double out[4]) noexcept {
	double const u = 1.0 - t;
	out[0] = -3.0 * u * u;
	out[1] = 3.0 * u * u - 6.0 * u * t;
	out[2] = 6.0 * u * t - 3.0 * t * t;
	out[3] = 3.0 * t * t;
}

Vec2d EvalCubicBezier(Vec2d p0, Vec2d p1, Vec2d p2, Vec2d p3, double t) noexcept {
	double b[4];
	Bernstein3(t, b);
	return p0 * b[0] + p1 * b[1] + p2 * b[2] + p3 * b[3];
}

/// Split cubic Bezier [p0, p1, p2, p3] at t=0.5 via de Casteljau
void SplitCubicHalf(
	Vec2d p0, Vec2d p1, Vec2d p2, Vec2d p3,
	Vec2d &l1, Vec2d &l2, Vec2d &mid, Vec2d &r1, Vec2d &r2) noexcept
{
	Vec2d const m01 = (p0 + p1) * 0.5;
	Vec2d const m12 = (p1 + p2) * 0.5;
	Vec2d const m23 = (p2 + p3) * 0.5;
	l2 = (m01 + m12) * 0.5;
	r1 = (m12 + m23) * 0.5;
	mid = (l2 + r1) * 0.5;
	l1 = m01;
	r2 = m23;
}

void EmitSubdividedCubic(
	Vec2d p0, Vec2d p1, Vec2d p2, Vec2d p3,
	PointMapFn const& map,
	double max_len,
	int depth,
	std::vector<Vec2d> &out_pts)
{
	double const chord = Dist2(p0, p3);
	double const poly = Dist2(p0, p1) + Dist2(p1, p2) + Dist2(p2, p3);
	if (depth < 4 && (poly > max_len * 2.5 || chord > max_len * 2.5)) {
		Vec2d l1, l2, mid, r1, r2;
		SplitCubicHalf(p0, p1, p2, p3, l1, l2, mid, r1, r2);
		EmitSubdividedCubic(p0, l1, l2, mid, map, max_len, depth + 1, out_pts);
		EmitSubdividedCubic(mid, r1, r2, p3, map, max_len, depth + 1, out_pts);
		return;
	}
	out_pts.push_back(map(p1));
	out_pts.push_back(map(p2));
	out_pts.push_back(map(p3));
}

bool TryParseFourNumbers(std::string_view inner, double out[4]) noexcept {
	std::string s(inner);
	std::vector<double> vals;
	size_t i = 0;
	while (i < s.size()) {
		while (i < s.size() && (s[i] == ',' || std::isspace(static_cast<unsigned char>(s[i])))) ++i;
		if (i >= s.size()) break;
		char *end = nullptr;
		double const v = std::strtod(s.c_str() + i, &end);
		if (end == s.c_str() + i) return false;
		vals.push_back(v);
		i = static_cast<size_t>(end - s.c_str());
	}
	if (vals.size() != 4) return false;
	for (int k = 0; k < 4; ++k) out[k] = vals[k];
	return true;
}

} // namespace

Vec2d OrientedBox::ToScript(Vec2d local) const noexcept {
	double const rad = angle_deg * kDeg2Rad;
	double const c = std::cos(rad), s = std::sin(rad);
	return {
		centre.x + local.x * c - local.y * s,
		centre.y + local.x * s + local.y * c,
	};
}

Vec2d OrientedBox::ToLocal(Vec2d script_pt) const noexcept {
	double const dx = script_pt.x - centre.x;
	double const dy = script_pt.y - centre.y;
	double const rad = -angle_deg * kDeg2Rad;
	double const c = std::cos(rad), s = std::sin(rad);
	return {
		dx * c - dy * s,
		dx * s + dy * c,
	};
}

Quad2d OrientedBox::Corners() const noexcept {
	return {
		ToScript({-half.x, -half.y}),
		ToScript({ half.x, -half.y}),
		ToScript({ half.x,  half.y}),
		ToScript({-half.x,  half.y}),
	};
}

OrientedBox OrientedBoxFromQuad(Quad2d const& quad) noexcept {
	OrientedBox box{};
	box.centre = (quad[0] + quad[1] + quad[2] + quad[3]) * 0.25;
	Vec2d const top = quad[1] - quad[0];
	Vec2d const left = quad[3] - quad[0];
	box.angle_deg = std::atan2(top.y, top.x) * kRad2Deg;
	box.half = {
		std::max(12.0, std::hypot(top.x, top.y) * 0.5),
		std::max(12.0, std::hypot(left.x, left.y) * 0.5),
	};
	return box;
}

void WarpResetFromQuad(Quad2d const& quad, WarpNet &net) noexcept {
	net.corner = quad;
	// 2 cubic Bezier handles per edge placed at 1/3 and 2/3 along each straight edge
	for (int e = 0; e < 4; ++e) {
		Vec2d const a = quad[e];
		Vec2d const b = quad[(e + 1) % 4];
		net.tangent[e * 2 + 0] = a + (b - a) * (1.0 / 3.0);
		net.tangent[e * 2 + 1] = a + (b - a) * (2.0 / 3.0);
	}
	net.inner.fill({0.0, 0.0});
}

void WarpReset(OrientedBox const& box, WarpNet &net) noexcept {
	WarpResetFromQuad(box.Corners(), net);
}

void WarpControls(WarpNet const& net, std::array<Vec2d, 16> &P) noexcept {
	// Boundary 12 points laid onto 4x4 grid (row j = 0..3 top->bottom, col i = 0..3 left->right)
	// Row 0 (Top edge UL -> UR): corner[0], tangent[0], tangent[1], corner[1]
	P[0]  = net.corner[0];
	P[1]  = net.tangent[0];
	P[2]  = net.tangent[1];
	P[3]  = net.corner[1];

	// Col 3 (Right edge UR -> LR): corner[1], tangent[2], tangent[3], corner[2]
	P[7]  = net.tangent[2];
	P[11] = net.tangent[3];
	P[15] = net.corner[2];

	// Row 3 (Bottom edge LL -> LR = reverse of edge 2 LR->LL)
	P[14] = net.tangent[4];
	P[13] = net.tangent[5];
	P[12] = net.corner[3];

	// Col 0 (Left edge UL -> LL = reverse of edge 3 LL->UL)
	P[8]  = net.tangent[6];
	P[4]  = net.tangent[7];

	// 4 Interior control points via discrete Coons patch blending + user inner drag offsets:
	// C(u,v) = (1-v)*top(u) + v*bot(u) + (1-u)*left(v) + u*right(v)
	//        - [(1-u)(1-v)*UL + u(1-v)*UR + (1-u)v*LL + u*v*LR]
	constexpr double kThird[2] = {1.0 / 3.0, 2.0 / 3.0};
	for (int iy = 0; iy < 2; ++iy) {
		double const v = kThird[iy];
		int const row = iy + 1;
		for (int ix = 0; ix < 2; ++ix) {
			double const u = kThird[ix];
			int const col = ix + 1;

			Vec2d const top_pt   = P[col];              // (col, 0)
			Vec2d const bot_pt   = P[12 + col];         // (col, 3)
			Vec2d const left_pt  = P[row * 4];          // (0, row)
			Vec2d const right_pt = P[row * 4 + 3];      // (3, row)

			Vec2d const bilin =
				P[0]  * ((1.0 - u) * (1.0 - v)) +
				P[3]  * (u * (1.0 - v)) +
				P[12] * ((1.0 - u) * v) +
				P[15] * (u * v);

			Vec2d const coons =
				top_pt * (1.0 - v) + bot_pt * v +
				left_pt * (1.0 - u) + right_pt * u -
				bilin;

			P[row * 4 + col] = coons + net.inner[iy * 2 + ix];
		}
	}
}

Vec2d WarpPoint(std::array<Vec2d, 16> const& ctrl, double u, double v) noexcept {
	double bu[4], bv[4];
	Bernstein3(u, bu);
	Bernstein3(v, bv);
	Vec2d acc{0.0, 0.0};
	for (int j = 0; j < 4; ++j) {
		for (int i = 0; i < 4; ++i) {
			double const w = bu[i] * bv[j];
			acc.x += ctrl[j * 4 + i].x * w;
			acc.y += ctrl[j * 4 + i].y * w;
		}
	}
	return acc;
}

void WarpCornerTangents(int corner_idx, int &t_prev, int &t_next) noexcept {
	// Edge e has handles (2*e) near corner e, and (2*e+1) near corner (e+1)%4.
	int const c = ((corner_idx % 4) + 4) % 4;
	int const prev_edge = (c + 3) % 4;
	t_prev = prev_edge * 2 + 1;
	t_next = c * 2 + 0;
}

void WarpMoveCorner(WarpNet &net, int corner_idx, Vec2d delta) noexcept {
	int const c = ((corner_idx % 4) + 4) % 4;
	int t0 = 0, t1 = 0;
	WarpCornerTangents(c, t0, t1);
	net.corner[c] = net.corner[c] + delta;
	net.tangent[t0] = net.tangent[t0] + delta;
	net.tangent[t1] = net.tangent[t1] + delta;
}

bool WarpLocate(
	std::array<Vec2d, 16> const& ctrl,
	Vec2d script_pt,
	double tolerance_px,
	double &out_u,
	double &out_v) noexcept
{
	// 1. Coarse 12x12 grid search for global initial guess
	double best_u = 0.5, best_v = 0.5;
	double best_d = 1e18;
	constexpr int kGrid = 12;
	for (int j = 0; j <= kGrid; ++j) {
		double const v = static_cast<double>(j) / kGrid;
		for (int i = 0; i <= kGrid; ++i) {
			double const u = static_cast<double>(i) / kGrid;
			double const d = Dist2(WarpPoint(ctrl, u, v), script_pt);
			if (d < best_d) {
				best_d = d;
				best_u = u;
				best_v = v;
			}
		}
	}

	// 2. Damped Newton-Raphson refinement
	double u = best_u, v = best_v;
	for (int iter = 0; iter < 8; ++iter) {
		double bu[4], bv[4], dbu[4], dbv[4];
		Bernstein3(u, bu);
		Bernstein3(v, bv);
		Bernstein3Deriv(u, dbu);
		Bernstein3Deriv(v, dbv);

		Vec2d p{0.0, 0.0}, pu{0.0, 0.0}, pv{0.0, 0.0};
		for (int j = 0; j < 4; ++j) {
			for (int i = 0; i < 4; ++i) {
				Vec2d const& c = ctrl[j * 4 + i];
				p  = p  + c * (bu[i] * bv[j]);
				pu = pu + c * (dbu[i] * bv[j]);
				pv = pv + c * (bu[i] * dbv[j]);
			}
		}
		Vec2d const err = p - script_pt;
		double const det = pu.x * pv.y - pu.y * pv.x;
		if (std::fabs(det) < 1e-9) break;
		double const du = (err.x * pv.y - err.y * pv.x) / det;
		double const dv = (pu.x * err.y - pu.y * err.x) / det;
		u = std::clamp(u - du, 0.0, 1.0);
		v = std::clamp(v - dv, 0.0, 1.0);
		if (std::hypot(du, dv) < 1e-5) break;
	}

	double const final_d = Dist2(WarpPoint(ctrl, u, v), script_pt);
	if (final_d <= tolerance_px) {
		out_u = u;
		out_v = v;
		return true;
	}
	return false;
}

void WarpDragInside(WarpNet &net, double u, double v, Vec2d delta) noexcept {
	// Minimum-norm update across the 4 interior control offsets and 8 boundary tangents
	// (corners remain fixed, matching Photoshop direct-mesh dragging).
	u = std::clamp(u, 0.02, 0.98);
	v = std::clamp(v, 0.02, 0.98);

	double bu[4], bv[4];
	Bernstein3(u, bu);
	Bernstein3(v, bv);

	// Direct Bernstein weights for inner[0..3] at grid (1,1),(2,1),(1,2),(2,2)
	double wi[4] = {
		bu[1] * bv[1],
		bu[2] * bv[1],
		bu[1] * bv[2],
		bu[2] * bv[2],
	};

	// Edge tangent weights (boundary contribution + their Coons carry into interior)
	double wt[8] = {
		bu[1] * bv[0], // tangent[0] (1,0)
		bu[2] * bv[0], // tangent[1] (2,0)
		bu[3] * bv[1], // tangent[2] (3,1)
		bu[3] * bv[2], // tangent[3] (3,2)
		bu[2] * bv[3], // tangent[4] (2,3)
		bu[1] * bv[3], // tangent[5] (1,3)
		bu[0] * bv[2], // tangent[6] (0,2)
		bu[0] * bv[1], // tangent[7] (0,1)
	};

	double sum_sq = 0.0;
	for (double w : wi) sum_sq += w * w;
	for (double w : wt) sum_sq += w * w;
	if (sum_sq < 1e-8) return;

	double const inv = 1.0 / sum_sq;
	for (int k = 0; k < 4; ++k) net.inner[k] = net.inner[k] + delta * (wi[k] * inv);
	for (int k = 0; k < 8; ++k) net.tangent[k] = net.tangent[k] + delta * (wt[k] * inv);
}

PointMapFn MakeWarpPointMap(OrientedBox const& box, WarpNet const& net) {
	std::array<Vec2d, 16> ctrl{};
	WarpControls(net, ctrl);
	double const inv_w = 1.0 / std::max(1e-4, box.half.x * 2.0);
	double const inv_h = 1.0 / std::max(1e-4, box.half.y * 2.0);

	return [box, ctrl, inv_w, inv_h](Vec2d script_pt) -> Vec2d {
		Vec2d const loc = box.ToLocal(script_pt);
		double const u = (loc.x + box.half.x) * inv_w;
		double const v = (loc.y + box.half.y) * inv_h;
		return WarpPoint(ctrl, u, v);
	};
}

PointMapFn MakeQuadDistortMap(Quad2d const& src_quad, Quad2d const& dst_quad) {
	auto h_opt = SolveHomography(src_quad, dst_quad);
	if (!h_opt) {
		return [](Vec2d p) { return p; };
	}
	Matrix3x3 const H = *h_opt;
	return [H](Vec2d p) -> Vec2d {
		bool ok = false;
		Vec2d const r = H.Apply(p, &ok);
		return (ok && std::isfinite(r.x) && std::isfinite(r.y)) ? r : p;
	};
}

AssDrawingPath MapDrawingPathNonlinear(
	AssDrawingPath const& src,
	PointMapFn const& map,
	bool subdivide,
	double max_segment_len)
{
	AssDrawingPath dst;
	if (!map) return src;
	double const seg_len = std::max(2.0, max_segment_len);

	Vec2d cur{0.0, 0.0};
	Vec2d contour_start{0.0, 0.0};
	bool has_cur = false;

	for (auto const& cmd : src.commands) {
		if (cmd.cmd == 'm' || cmd.cmd == 'n') {
			AssDrawingCommand out_c{};
			out_c.cmd = cmd.cmd;
			for (size_t i = 0; i < cmd.points.size(); ++i) {
				cur = cmd.points[i];
				if (i == 0) contour_start = cur;
				has_cur = true;
				out_c.points.push_back(map(cur));
			}
			dst.commands.push_back(std::move(out_c));
		} else if (cmd.cmd == 'l') {
			AssDrawingCommand out_c{};
			out_c.cmd = 'l';
			for (Vec2d const& target : cmd.points) {
				if (subdivide && has_cur) {
					double const d = Dist2(cur, target);
					int const steps = std::clamp(static_cast<int>(std::ceil(d / seg_len)), 1, 64);
					for (int s = 1; s <= steps; ++s) {
						double const t = static_cast<double>(s) / static_cast<double>(steps);
						out_c.points.push_back(map(cur + (target - cur) * t));
					}
				} else {
					out_c.points.push_back(map(target));
				}
				cur = target;
				has_cur = true;
			}
			dst.commands.push_back(std::move(out_c));
		} else if (cmd.cmd == 'b') {
			AssDrawingCommand out_c{};
			out_c.cmd = 'b';
			for (size_t i = 0; i + 2 < cmd.points.size(); i += 3) {
				Vec2d const p1 = cmd.points[i];
				Vec2d const p2 = cmd.points[i + 1];
				Vec2d const p3 = cmd.points[i + 2];
				if (subdivide && has_cur) {
					EmitSubdividedCubic(cur, p1, p2, p3, map, seg_len, 0, out_c.points);
				} else {
					out_c.points.push_back(map(p1));
					out_c.points.push_back(map(p2));
					out_c.points.push_back(map(p3));
				}
				cur = p3;
				has_cur = true;
			}
			if (!out_c.points.empty()) dst.commands.push_back(std::move(out_c));
		} else if (cmd.cmd == 'c') {
			// Close path cleanly if needed
			if (subdivide && has_cur && Dist2(cur, contour_start) > seg_len) {
				AssDrawingCommand close_l{};
				close_l.cmd = 'l';
				double const d = Dist2(cur, contour_start);
				int const steps = std::clamp(static_cast<int>(std::ceil(d / seg_len)), 1, 64);
				for (int s = 1; s <= steps; ++s) {
					double const t = static_cast<double>(s) / static_cast<double>(steps);
					close_l.points.push_back(map(cur + (contour_start - cur) * t));
				}
				dst.commands.push_back(std::move(close_l));
			}
			dst.commands.push_back(cmd);
			cur = contour_start;
		} else {
			AssDrawingCommand out_c{};
			out_c.cmd = cmd.cmd;
			for (Vec2d const& pt : cmd.points) {
				out_c.points.push_back(map(pt));
				cur = pt;
				has_cur = true;
			}
			dst.commands.push_back(std::move(out_c));
		}
	}
	return dst;
}

std::string TransformClipsInAssText(
	std::string_view ass_text,
	PointMapFn const& map,
	bool nonlinear,
	double max_segment_len)
{
	if (!map || ass_text.empty()) return std::string(ass_text);

	std::string out;
	out.reserve(ass_text.size() + 128);

	size_t i = 0;
	size_t const n = ass_text.size();
	while (i < n) {
		if (ass_text[i] == '{') {
			size_t const close_brace = ass_text.find('}', i + 1);
			if (close_brace == std::string_view::npos) {
				out.append(ass_text.substr(i));
				break;
			}
			std::string_view const block = ass_text.substr(i + 1, close_brace - i - 1);
			out.push_back('{');

			size_t k = 0;
			while (k < block.size()) {
				bool const is_clip = (k + 6 <= block.size() && block.substr(k, 6) == "\\clip(");
				bool const is_iclip = (k + 7 <= block.size() && block.substr(k, 7) == "\\iclip(");
				if (!is_clip && !is_iclip) {
					out.push_back(block[k++]);
					continue;
				}
				size_t const prefix_len = is_iclip ? 7 : 6;
				size_t const close_p = block.find(')', k + prefix_len);
				if (close_p == std::string_view::npos) {
					out.append(block.substr(k));
					break;
				}

				std::string_view const inner = block.substr(k + prefix_len, close_p - (k + prefix_len));
				out.append(block.substr(k, prefix_len));

				double rect[4]{};
				if (TryParseFourNumbers(inner, rect)) {
					// Convert rectangular clip (x1,y1,x2,y2) to vector polygon & deform through map
					AssDrawingPath rp;
					rp.commands.push_back({'m', {{rect[0], rect[1]}}});
					rp.commands.push_back({'l', {{rect[2], rect[1]}, {rect[2], rect[3]}, {rect[0], rect[3]}, {rect[0], rect[1]}}});
					auto warped = MapDrawingPathNonlinear(rp, map, nonlinear, max_segment_len);
					out.append(warped.Serialize(2));
				} else {
					// Vector clip: optional "<scale>," followed by drawing commands
					int scale = 1;
					std::string_view body = inner;
					size_t const comma = inner.find(',');
					if (comma != std::string_view::npos) {
						int const parsed_s = std::atoi(std::string(inner.substr(0, comma)).c_str());
						if (parsed_s >= 1 && parsed_s <= 16) {
							scale = parsed_s;
							body = inner.substr(comma + 1);
						}
					}
					double const sdiv = static_cast<double>(1 << std::max(0, scale - 1));
					auto vp = ParseAssDrawing(body);
					auto scaled_map = [&](Vec2d pt) -> Vec2d {
						Vec2d const mapped = map({pt.x / sdiv, pt.y / sdiv});
						return {mapped.x * sdiv, mapped.y * sdiv};
					};
					auto warped = MapDrawingPathNonlinear(vp, scaled_map, nonlinear, max_segment_len * sdiv);
					if (scale > 1) {
						out.append(std::to_string(scale));
						out.push_back(',');
					}
					out.append(warped.Serialize(2));
				}
				out.push_back(')');
				k = close_p + 1;
			}
			out.push_back('}');
			i = close_brace + 1;
		} else {
			out.push_back(ass_text[i++]);
		}
	}
	return out;
}

} // namespace hibiki
