// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file ass_transform_solver.h
/// @brief Unified ASS 2D/3D projective transform solver, 3x3 homography DLT,
///        and \p1 vector drawing path parser/transformer.
///        Shared by PS-style Free Transform, Mocha Pro Corner Pin, and AE/Blender Bridge v1.

#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hibiki {

struct Vec2d {
	double x = 0.0;
	double y = 0.0;
};

struct Vec3d {
	double x = 0.0;
	double y = 0.0;
	double z = 0.0;
};

/// 3x3 projective homography matrix stored row-major:
/// [x', y', w']^T = H * [x, y, 1]^T, result = (x'/w', y'/w').
struct Matrix3x3 {
	std::array<double, 9> m{
		1.0, 0.0, 0.0,
		0.0, 1.0, 0.0,
		0.0, 0.0, 1.0
	};

	Vec2d Apply(Vec2d p, bool *valid = nullptr) const noexcept;
	Matrix3x3 operator*(Matrix3x3 const& rhs) const noexcept;
	std::optional<Matrix3x3> Inverse() const noexcept;
};

/// Canonical ASS transform state in script coordinates (PlayResX x PlayResY).
struct AssTransformParams {
	Vec2d pos{0.0, 0.0};
	Vec2d org{0.0, 0.0};
	bool has_org = false;

	double fscx = 100.0;
	double fscy = 100.0;
	double frz = 0.0;
	double frx = 0.0;
	double fry = 0.0;
	double fax = 0.0;
	double fay = 0.0;

	int align = 2; ///< ASS \an1..9 alignment
};

/// Unscaled local text/vector bounding box relative to alignment anchor (in script pixels at fscx=100, fscy=100).
struct LocalBounds {
	double min_x = -100.0;
	double min_y = -30.0;
	double max_x = 100.0;
	double max_y = 30.0;

	double Width() const noexcept { return max_x - min_x; }
	double Height() const noexcept { return max_y - min_y; }
};

/// Four corners in clockwise order: 0=UpperLeft, 1=UpperRight, 2=LowerRight, 3=LowerLeft.
using Quad2d = std::array<Vec2d, 4>;

enum class OrgSolveMode : int {
	KeepCustom = 0, ///< Keep caller-specified `preferred_org`
	QuadCenter = 1, ///< Place \org at projective diagonal intersection of the quad
	MinimizeFax = 2 ///< Find closest \org on zero-shear circle/line (matching VSFilter/libass perspective)
};

/// Forward-project a point from local unscaled ASS text/drawing space into script screen space
/// matching libass / VSFilter projection rules (`screen_z = 312.5 * PlayResY / LayoutResY`).
Vec2d ProjectAssLocalPoint(
	Vec2d local_pt,
	AssTransformParams const& params,
	double screen_z = 312.5) noexcept;

/// Compute the 4 projected screen-space corners (UL, UR, LR, LL) of `local_bounds` under `params`.
Quad2d ProjectAssQuad(
	LocalBounds const& local_bounds,
	AssTransformParams const& params,
	double screen_z = 312.5) noexcept;

/// Compute intersection of quad diagonals (projective center).
Vec2d QuadProjectiveCenter(Quad2d const& quad) noexcept;

/// Compute exact 3x3 homography mapping `src[0..3]` -> `dst[0..3]` via Gaussian elimination DLT.
std::optional<Matrix3x3> SolveHomography(Quad2d const& src, Quad2d const& dst) noexcept;

/// Decompose a screen-space target quad (UL, UR, LR, LL) into exact ASS override parameters
/// (`\pos`, `\org`, `\fscx`, `\fscy`, `\frz`, `\frx`, `\fry`, `\fax`) for a given `local_bounds`
/// and alignment `align` (1..9). Works seamlessly for pure 2D affine (yields frx=fry=0) AND
/// full 3D perspective / Corner Pin distortion!
std::optional<AssTransformParams> SolveAssParamsFromQuad(
	Quad2d const& target_quad,
	LocalBounds const& local_bounds,
	int align,
	double screen_z = 312.5,
	OrgSolveMode org_mode = OrgSolveMode::QuadCenter,
	std::optional<Vec2d> preferred_org = std::nullopt) noexcept;

/// Estimate unscaled local bounding box for an alignment anchor given explicit pixel width/height.
LocalBounds MakeLocalBoundsForAlignment(double width, double height, int align) noexcept;

/// Compute the alignment anchor point inside `local_bounds` for ASS `\an` 1..9.
Vec2d AlignmentAnchorOffset(double width, double height, int align) noexcept;

/// Build a 2D affine matrix (stored in Matrix3x3) for PS-style free transform around `pivot`:
/// translate(delta) * translate(pivot) * rotate(deg) * shear(shx, shy) * scale(sx, sy) * translate(-pivot).
Matrix3x3 MakeAffineTransform2D(
	Vec2d pivot,
	Vec2d translate,
	double scale_x,
	double scale_y,
	double rotate_deg,
	double shear_x = 0.0,
	double shear_y = 0.0) noexcept;

// ---------------------------------------------------------------------------
// \p1 ASS Vector Drawing Parser, Bounding Box & Direct Vertex Transformer
// ---------------------------------------------------------------------------

struct AssDrawingCommand {
	char cmd = 'm'; ///< 'm', 'n', 'l', 'b', 's', 'p', 'c'
	std::vector<Vec2d> points;
};

struct AssDrawingPath {
	std::vector<AssDrawingCommand> commands;

	bool Empty() const noexcept { return commands.empty(); }
	std::optional<LocalBounds> ComputeBounds() const noexcept;
	void TransformInPlace(Matrix3x3 const& mat) noexcept;
	std::string Serialize(int precision = 2) const;
};

/// Parse raw ASS drawing body (the text after `{\p1}...`) into structured vector commands.
AssDrawingPath ParseAssDrawing(std::string_view drawing_text);

/// Detect whether a subtitle line text contains a non-zero `\p<N>` drawing tag, and if so
/// extract the drawing scale `p_scale` (1, 2, 4...) and byte range of the drawing payload.
struct AssDrawingSpan {
	int p_scale = 0;
	size_t payload_start = 0;
	size_t payload_len = 0;
};

std::optional<AssDrawingSpan> FindAssDrawingSpan(std::string_view full_line_text) noexcept;

} // namespace hibiki
