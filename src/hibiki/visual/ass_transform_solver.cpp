// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/ass_transform_solver.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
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
inline double Dot2(Vec2d a, Vec2d b) noexcept { return a.x * b.x + a.y * b.y; }
inline double Len2(Vec2d a) noexcept { return std::hypot(a.x, a.y); }

inline Vec3d operator+(Vec3d a, Vec3d b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3d operator-(Vec3d a, Vec3d b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3d operator*(Vec3d a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3d operator*(double s, Vec3d a) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3d Cross3(Vec3d a, Vec3d b) noexcept {
	return {
		a.y * b.z - a.z * b.y,
		a.z * b.x - a.x * b.z,
		a.x * b.y - a.y * b.x
	};
}

// Match Aegisub's Vector3D::RotateX/Y/Z conventions used by VisualToolPerspective & libass:
// RotateX(a): y' = y*cos - z*sin, z' = y*sin + z*cos
// RotateY(a): x' = x*cos - z*sin, z' = x*sin + z*cos
// RotateZ(a): x' = x*cos - y*sin, y' = x*sin + y*cos
inline Vec3d RotateX(Vec3d v, double rad) noexcept {
	double const c = std::cos(rad), s = std::sin(rad);
	return {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
}

inline Vec3d RotateY(Vec3d v, double rad) noexcept {
	double const c = std::cos(rad), s = std::sin(rad);
	return {v.x * c - v.z * s, v.y, v.x * s + v.z * c};
}

inline Vec3d RotateZ(Vec3d v, double rad) noexcept {
	double const c = std::cos(rad), s = std::sin(rad);
	return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}

bool Solve2x2(double a11, double a12, double a21, double a22, double b1, double b2, double &x1, double &x2) noexcept {
	if (std::fabs(a11) < std::fabs(a21)) {
		std::swap(b1, b2);
		std::swap(a11, a21);
		std::swap(a12, a22);
	}
	if (std::fabs(a11) < 1e-12) return false;
	double const factor = a21 / a11;
	double const u22 = a22 - factor * a12;
	if (std::fabs(u22) < 1e-12) return false;
	double const z2 = b2 - factor * b1;
	x2 = z2 / u22;
	x1 = (b1 - a12 * x2) / a11;
	return std::isfinite(x1) && std::isfinite(x2);
}

bool SolveLinear8x8(double A[8][9], double out[8]) noexcept {
	for (int col = 0; col < 8; ++col) {
		int pivot = col;
		double best = std::fabs(A[col][col]);
		for (int r = col + 1; r < 8; ++r) {
			double const v = std::fabs(A[r][col]);
			if (v > best) {
				best = v;
				pivot = r;
			}
		}
		if (best < 1e-12) return false;
		if (pivot != col) {
			for (int c = col; c < 9; ++c) std::swap(A[col][c], A[pivot][c]);
		}
		double const diag = A[col][col];
		for (int c = col; c < 9; ++c) A[col][c] /= diag;
		for (int r = 0; r < 8; ++r) {
			if (r == col) continue;
			double const f = A[r][col];
			if (f == 0.0) continue;
			for (int c = col; c < 9; ++c) A[r][c] -= f * A[col][c];
		}
	}
	for (int i = 0; i < 8; ++i) {
		if (!std::isfinite(A[i][8])) return false;
		out[i] = A[i][8];
	}
	return true;
}

std::string FormatTrimmed(double val, int precision) {
	if (std::fabs(val) < 1e-7) val = 0.0;
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", std::clamp(precision, 0, 6), val);
	std::string s(buf);
	if (s.find('.') != std::string::npos) {
		while (!s.empty() && s.back() == '0') s.pop_back();
		if (!s.empty() && s.back() == '.') s.pop_back();
	}
	if (s == "-0") s = "0";
	return s;
}

} // namespace

Vec2d Matrix3x3::Apply(Vec2d p, bool *valid) const noexcept {
	double const x = m[0] * p.x + m[1] * p.y + m[2];
	double const y = m[3] * p.x + m[4] * p.y + m[5];
	double const w = m[6] * p.x + m[7] * p.y + m[8];
	if (std::fabs(w) < 1e-12) {
		if (valid) *valid = false;
		return {0.0, 0.0};
	}
	if (valid) *valid = true;
	return {x / w, y / w};
}

Matrix3x3 Matrix3x3::operator*(Matrix3x3 const& rhs) const noexcept {
	Matrix3x3 out{};
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			out.m[r * 3 + c] =
				m[r * 3 + 0] * rhs.m[0 * 3 + c] +
				m[r * 3 + 1] * rhs.m[1 * 3 + c] +
				m[r * 3 + 2] * rhs.m[2 * 3 + c];
		}
	}
	return out;
}

std::optional<Matrix3x3> Matrix3x3::Inverse() const noexcept {
	double const a = m[0], b = m[1], c = m[2];
	double const d = m[3], e = m[4], f = m[5];
	double const g = m[6], h = m[7], i = m[8];

	double const c00 = e * i - f * h;
	double const c01 = -(d * i - f * g);
	double const c02 = d * h - e * g;

	double const det = a * c00 + b * c01 + c * c02;
	if (std::fabs(det) < 1e-12) return std::nullopt;
	double const inv_det = 1.0 / det;

	Matrix3x3 inv{};
	inv.m[0] = c00 * inv_det;
	inv.m[1] = -(b * i - c * h) * inv_det;
	inv.m[2] = (b * f - c * e) * inv_det;
	inv.m[3] = c01 * inv_det;
	inv.m[4] = (a * i - c * g) * inv_det;
	inv.m[5] = -(a * f - c * d) * inv_det;
	inv.m[6] = c02 * inv_det;
	inv.m[7] = -(a * h - b * g) * inv_det;
	inv.m[8] = (a * e - b * d) * inv_det;
	return inv;
}

Vec2d AlignmentAnchorOffset(double width, double height, int align) noexcept {
	int const a = std::clamp(align, 1, 9);
	double const shifth = (a % 3 == 0) ? 1.0 : ((a % 3 == 2) ? 0.5 : 0.0);
	double const shiftv = (a <= 3) ? 1.0 : ((a <= 6) ? 0.5 : 0.0);
	return {width * shifth, height * shiftv};
}

LocalBounds MakeLocalBoundsForAlignment(double width, double height, int align) noexcept {
	double const w = std::max(1.0, width);
	double const h = std::max(1.0, height);
	Vec2d const anchor = AlignmentAnchorOffset(w, h, align);
	return LocalBounds{
		.min_x = -anchor.x,
		.min_y = -anchor.y,
		.max_x = w - anchor.x,
		.max_y = h - anchor.y,
	};
}

Vec2d ProjectAssLocalPoint(
	Vec2d local_pt,
	AssTransformParams const& params,
	double screen_z) noexcept
{
	double const sx = params.fscx / 100.0;
	double const sy = params.fscy / 100.0;

	// Apply shear & scale matching libass/VSFilter:
	// x_s = (x + y * fax) * sx, y_s = (x * fay + y) * sy
	double const x_scaled = (local_pt.x + local_pt.y * params.fax) * sx;
	double const y_scaled = (local_pt.x * params.fay + local_pt.y) * sy;

	Vec2d const org = params.has_org ? params.org : params.pos;
	Vec3d p{
		params.pos.x + x_scaled - org.x,
		params.pos.y + y_scaled - org.y,
		0.0
	};

	// Forward rotation matching VisualToolPerspective inverse order:
	// Inverse was RotateY(roty) -> RotateX(rotx) -> RotateZ(-rotz) with
	// angle_x = rotx, angle_y = -roty, angle_z = -rotz.
	// Therefore forward is: RotateZ(-angle_z) -> RotateX(-angle_x) -> RotateY(angle_y).
	p = RotateZ(p, -params.frz * kDeg2Rad);
	p = RotateX(p, -params.frx * kDeg2Rad);
	p = RotateY(p, params.fry * kDeg2Rad);

	double const denom = std::max(1e-4, p.z + screen_z);
	double const factor = screen_z / denom;
	return {org.x + p.x * factor, org.y + p.y * factor};
}

Quad2d ProjectAssQuad(
	LocalBounds const& local_bounds,
	AssTransformParams const& params,
	double screen_z) noexcept
{
	return {
		ProjectAssLocalPoint({local_bounds.min_x, local_bounds.min_y}, params, screen_z),
		ProjectAssLocalPoint({local_bounds.max_x, local_bounds.min_y}, params, screen_z),
		ProjectAssLocalPoint({local_bounds.max_x, local_bounds.max_y}, params, screen_z),
		ProjectAssLocalPoint({local_bounds.min_x, local_bounds.max_y}, params, screen_z),
	};
}

Vec2d QuadProjectiveCenter(Quad2d const& quad) noexcept {
	Vec2d const diag1 = quad[2] - quad[0];
	Vec2d const diag2 = quad[1] - quad[3];
	Vec2d const b = quad[3] - quad[0];
	double la1 = 0.5, la2 = 0.5;
	if (!Solve2x2(diag1.x, diag2.x, diag1.y, diag2.y, b.x, b.y, la1, la2)) {
		return {
			0.25 * (quad[0].x + quad[1].x + quad[2].x + quad[3].x),
			0.25 * (quad[0].y + quad[1].y + quad[2].y + quad[3].y),
		};
	}
	return quad[0] + la1 * diag1;
}

std::optional<Matrix3x3> SolveHomography(Quad2d const& src, Quad2d const& dst) noexcept {
	double A[8][9]{};
	for (int i = 0; i < 4; ++i) {
		double const x = src[i].x, y = src[i].y;
		double const u = dst[i].x, v = dst[i].y;

		int const r0 = 2 * i;
		A[r0][0] = x; A[r0][1] = y; A[r0][2] = 1.0;
		A[r0][3] = 0.0; A[r0][4] = 0.0; A[r0][5] = 0.0;
		A[r0][6] = -u * x; A[r0][7] = -u * y; A[r0][8] = u;

		int const r1 = 2 * i + 1;
		A[r1][0] = 0.0; A[r1][1] = 0.0; A[r1][2] = 0.0;
		A[r1][3] = x; A[r1][4] = y; A[r1][5] = 1.0;
		A[r1][6] = -v * x; A[r1][7] = -v * y; A[r1][8] = v;
	}

	double h[8]{};
	if (!SolveLinear8x8(A, h)) return std::nullopt;
	return Matrix3x3{{h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], 1.0}};
}

std::optional<AssTransformParams> SolveAssParamsFromQuad(
	Quad2d const& target_quad,
	LocalBounds const& local_bounds,
	int align,
	double screen_z,
	OrgSolveMode org_mode,
	std::optional<Vec2d> preferred_org) noexcept
{
	if (local_bounds.Width() < 1e-4 || local_bounds.Height() < 1e-4 || screen_z <= 1e-3) {
		return std::nullopt;
	}

	Vec2d q0 = target_quad[0];
	Vec2d q1 = target_quad[1];
	Vec2d q2 = target_quad[2];
	Vec2d q3 = target_quad[3];

	// Solve projective parallelogram depths z1, z3 (matching VisualToolPerspective::InnerToText)
	Vec2d const diag = q2 - q0;
	Vec2d const side2 = q1 - q2;
	Vec2d const side3 = q3 - q2;
	double z1 = 1.0, z3 = 1.0;
	if (!Solve2x2(side2.x, side3.x, side2.y, side3.y, -diag.x, -diag.y, z1, z3)) {
		return std::nullopt;
	}
	double const z2 = z1 + z3 - 1.0;
	if (z1 <= 1e-4 || z2 <= 1e-4 || z3 <= 1e-4) {
		return std::nullopt;
	}

	Vec2d const midpoint = QuadProjectiveCenter(target_quad);
	Vec2d org = midpoint;
	if (org_mode == OrgSolveMode::KeepCustom && preferred_org.has_value()) {
		org = *preferred_org;
	} else if (org_mode == OrgSolveMode::MinimizeFax) {
		Vec2d const v1 = q1 - q0;
		Vec2d const v3 = q3 - q0;
		double const a = (1.0 - z1) * (1.0 - z3);
		Vec2d const b = z1 * v1 + z3 * v3 - z1 * z3 * (v1 + v3);
		double const c = z1 * z3 * Dot2(v1, v3) + (z1 - 1.0) * (z3 - 1.0) * screen_z * screen_z;

		Vec2d t = preferred_org.has_value() ? (q0 - *preferred_org) : (q0 - midpoint);
		if (std::fabs(a) < 1e-9) {
			double const blen2 = Dot2(b, b);
			if (blen2 > 1e-9) {
				t = t + b * ((c - Dot2(t, b)) / blen2);
			}
			org = q0 - t;
		} else {
			Vec2d const circle_center = b * (1.0 / (2.0 * a));
			double const sqradius = (Dot2(b, b) / (4.0 * a) - c) / a;
			if (sqradius <= 0.0) {
				org = circle_center;
			} else {
				double const radius = std::sqrt(sqradius);
				Vec2d const c2t = t - circle_center;
				double const d = Len2(c2t);
				if (d < 1e-9) t = circle_center + Vec2d{radius, 0.0};
				else t = circle_center + c2t * (radius / d);
				org = q0 - t;
			}
		}
	}

	q0 = q0 - org;
	q1 = q1 - org;
	q2 = q2 - org;
	q3 = q3 - org;

	std::array<Vec3d, 4> r{
		Vec3d{q0.x, q0.y, screen_z},
		Vec3d{q1.x * z1, q1.y * z1, screen_z * z1},
		Vec3d{q2.x * z2, q2.y * z2, screen_z * z2},
		Vec3d{q3.x * z3, q3.y * z3, screen_z * z3},
	};

	Vec3d const side0 = r[1] - r[0];
	Vec3d const side1 = r[3] - r[0];
	double orgla0 = 0.0, orgla1 = 0.0;
	if (!Solve2x2(side0.x, side1.x, side0.y, side1.y, -r[0].x, -r[0].y, orgla0, orgla1)) {
		return std::nullopt;
	}
	double const orgz = (r[0] + orgla0 * side0 + orgla1 * side1).z;
	if (std::fabs(orgz) < 1e-6) return std::nullopt;

	for (auto &pt : r) {
		pt = pt * (screen_z / orgz) - Vec3d{0.0, 0.0, screen_z};
	}

	// Compute 3D plane orientation
	Vec3d n = Cross3(r[1] - r[0], r[3] - r[0]);
	if (std::fabs(n.x) + std::fabs(n.y) + std::fabs(n.z) < 1e-9) return std::nullopt;

	double roty = std::atan2(n.x, n.z);
	n = RotateY(n, roty);
	double const rotx = std::atan2(n.y, n.z);

	for (auto &pt : r) {
		pt = RotateX(RotateY(pt, roty), rotx);
	}

	Vec3d ab = r[1] - r[0];
	double const rotz = std::atan2(ab.y, ab.x);
	for (auto &pt : r) {
		pt = RotateZ(pt, -rotz);
	}

	ab = r[1] - r[0];
	Vec3d const ad = r[3] - r[0];
	if (std::fabs(ad.y) < 1e-6) return std::nullopt;

	double const rawfax = ad.x / ad.y;
	double const quad_w = std::hypot(ab.x, ab.y);
	double const quad_h = std::fabs(ad.y);
	double const sign_y = ad.y >= 0.0 ? 1.0 : -1.0;

	double const scalex = quad_w / local_bounds.Width();
	double const scaley = (quad_h / local_bounds.Height()) * sign_y;
	if (std::fabs(scalex) < 1e-6 || std::fabs(scaley) < 1e-6) return std::nullopt;

	// Solve pos so that local corner (min_x, min_y) maps exactly to r[0]:
	// r[0].x = pos.x - org.x + (min_x + min_y * fax) * scalex
	// r[0].y = pos.y - org.y + min_y * scaley
	double const fax = rawfax * (scaley / scalex);
	Vec2d const pos{
		org.x + r[0].x - (local_bounds.min_x + local_bounds.min_y * fax) * scalex,
		org.y + r[0].y - local_bounds.min_y * scaley,
	};

	auto clean_zero = [](double v, double eps = 1e-4) {
		return std::fabs(v) < eps ? 0.0 : v;
	};

	AssTransformParams out{};
	out.pos = pos;
	out.org = org;
	out.has_org = (std::hypot(org.x - pos.x, org.y - pos.y) > 0.05) ||
	              (std::fabs(rotx) > 1e-4) || (std::fabs(roty) > 1e-4);
	out.fscx = scalex * 100.0;
	out.fscy = scaley * 100.0;
	out.frz = clean_zero(-rotz * kRad2Deg, 1e-3);
	out.frx = clean_zero(rotx * kRad2Deg, 1e-3);
	out.fry = clean_zero(-roty * kRad2Deg, 1e-3);
	out.fax = clean_zero(fax, 1e-5);
	out.fay = 0.0;
	out.align = std::clamp(align, 1, 9);

	for (double v : {out.pos.x, out.pos.y, out.org.x, out.org.y, out.fscx, out.fscy, out.frz, out.frx, out.fry, out.fax}) {
		if (!std::isfinite(v)) return std::nullopt;
	}
	return out;
}

Matrix3x3 MakeAffineTransform2D(
	Vec2d pivot,
	Vec2d translate,
	double scale_x,
	double scale_y,
	double rotate_deg,
	double shear_x,
	double shear_y) noexcept
{
	Matrix3x3 const t_to_origin{{
		1.0, 0.0, -pivot.x,
		0.0, 1.0, -pivot.y,
		0.0, 0.0, 1.0
	}};
	Matrix3x3 const s_mat{{
		scale_x, 0.0, 0.0,
		0.0, scale_y, 0.0,
		0.0, 0.0, 1.0
	}};
	Matrix3x3 const sh_mat{{
		1.0, shear_x, 0.0,
		shear_y, 1.0, 0.0,
		0.0, 0.0, 1.0
	}};
	// ASS positive frz rotates CCW on screen (Y-down), so standard clockwise canvas angle = -deg
	double const rad = -rotate_deg * kDeg2Rad;
	double const c = std::cos(rad), s = std::sin(rad);
	Matrix3x3 const r_mat{{
		c, -s, 0.0,
		s,  c, 0.0,
		0.0, 0.0, 1.0
	}};
	Matrix3x3 const t_back{{
		1.0, 0.0, pivot.x + translate.x,
		0.0, 1.0, pivot.y + translate.y,
		0.0, 0.0, 1.0
	}};
	return t_back * r_mat * sh_mat * s_mat * t_to_origin;
}

// ---------------------------------------------------------------------------
// \p1 ASS Vector Drawing Parser & Direct Transformer
// ---------------------------------------------------------------------------

AssDrawingPath ParseAssDrawing(std::string_view drawing_text) {
	AssDrawingPath path;
	size_t i = 0;
	size_t const n = drawing_text.size();

	auto skip_ws = [&]() {
		while (i < n && std::isspace(static_cast<unsigned char>(drawing_text[i]))) ++i;
	};

	char active_cmd = 0;
	std::vector<double> nums;

	auto flush_cmd = [&]() {
		if (!active_cmd) return;
		AssDrawingCommand c{};
		c.cmd = active_cmd;
		if (active_cmd != 'c') {
			for (size_t k = 0; k + 1 < nums.size(); k += 2) {
				c.points.push_back({nums[k], nums[k + 1]});
			}
			if (c.points.empty()) {
				nums.clear();
				return;
			}
		}
		path.commands.push_back(std::move(c));
		nums.clear();
	};

	while (i < n) {
		skip_ws();
		if (i >= n) break;
		char const ch = drawing_text[i];
		char const lo = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		if (lo == 'm' || lo == 'n' || lo == 'l' || lo == 'b' || lo == 's' || lo == 'p' || lo == 'c') {
			flush_cmd();
			active_cmd = lo;
			++i;
			if (lo == 'c') {
				flush_cmd();
				active_cmd = 0;
			}
			continue;
		}
		// Parse floating point / integer coordinate
		size_t start = i;
		if (drawing_text[i] == '+' || drawing_text[i] == '-') ++i;
		bool has_digit = false;
		while (i < n && (std::isdigit(static_cast<unsigned char>(drawing_text[i])) || drawing_text[i] == '.')) {
			if (std::isdigit(static_cast<unsigned char>(drawing_text[i]))) has_digit = true;
			++i;
		}
		if (has_digit) {
			std::string tok(drawing_text.substr(start, i - start));
			nums.push_back(std::strtod(tok.c_str(), nullptr));
		} else {
			++i; // Skip unrecognized char safely
		}
	}
	flush_cmd();
	return path;
}

std::optional<LocalBounds> AssDrawingPath::ComputeBounds() const noexcept {
	double min_x = std::numeric_limits<double>::infinity();
	double min_y = std::numeric_limits<double>::infinity();
	double max_x = -std::numeric_limits<double>::infinity();
	double max_y = -std::numeric_limits<double>::infinity();
	bool any = false;

	for (auto const& cmd : commands) {
		for (auto const& pt : cmd.points) {
			min_x = std::min(min_x, pt.x);
			min_y = std::min(min_y, pt.y);
			max_x = std::max(max_x, pt.x);
			max_y = std::max(max_y, pt.y);
			any = true;
		}
	}
	if (!any) return std::nullopt;
	return LocalBounds{min_x, min_y, max_x, max_y};
}

void AssDrawingPath::TransformInPlace(Matrix3x3 const& mat) noexcept {
	for (auto &cmd : commands) {
		for (auto &pt : cmd.points) {
			bool ok = false;
			Vec2d const mapped = mat.Apply(pt, &ok);
			if (ok && std::isfinite(mapped.x) && std::isfinite(mapped.y)) {
				pt = mapped;
			}
		}
	}
}

std::string AssDrawingPath::Serialize(int precision) const {
	std::string out;
	bool first = true;
	for (auto const& cmd : commands) {
		if (!first) out.push_back(' ');
		first = false;
		out.push_back(cmd.cmd);
		for (auto const& pt : cmd.points) {
			out.push_back(' ');
			out += FormatTrimmed(pt.x, precision);
			out.push_back(' ');
			out += FormatTrimmed(pt.y, precision);
		}
	}
	return out;
}

std::optional<AssDrawingSpan> FindAssDrawingSpan(std::string_view text) noexcept {
	int active_p = 0;
	size_t i = 0;
	size_t const n = text.size();
	while (i < n) {
		if (text[i] == '{') {
			size_t const close = text.find('}', i + 1);
			if (close == std::string_view::npos) break;
			std::string_view const block = text.substr(i + 1, close - i - 1);
			// Scan for \p<digit> (exclude \pos, \pbo, \pax etc.)
			for (size_t k = 0; k < block.size(); ++k) {
				if (block[k] == '\\' && k + 2 < block.size() && block[k + 1] == 'p' &&
				    std::isdigit(static_cast<unsigned char>(block[k + 2]))) {
					int val = 0;
					size_t d = k + 2;
					while (d < block.size() && std::isdigit(static_cast<unsigned char>(block[d]))) {
						val = val * 10 + (block[d] - '0');
						++d;
					}
					active_p = val;
				}
			}
			i = close + 1;
			if (active_p > 0) {
				size_t const next_brace = text.find('{', i);
				size_t const end = (next_brace == std::string_view::npos) ? n : next_brace;
				if (end > i) {
					return AssDrawingSpan{active_p, i, end - i};
				}
			}
		} else {
			++i;
		}
	}
	return std::nullopt;
}

} // namespace hibiki
