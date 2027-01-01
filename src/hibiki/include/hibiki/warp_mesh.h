// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file warp_mesh.h
/// @brief Photoshop-style 3x3 Bicubic Bezier Coons Patch (Warp) & Nyaa-style Arch Bend engine,
///        nonlinear drawing path subdivision/mapping, and synchronized \clip/\iclip deformation.

#pragma once

#include "hibiki/ass_transform_solver.h"

#include <array>
#include <functional>
#include <string>
#include <string_view>

namespace hibiki {

using PointMapFn = std::function<Vec2d(Vec2d)>;

/// Oriented bounding rectangle in script coordinates.
struct OrientedBox {
	Vec2d centre{0.0, 0.0};
	double angle_deg = 0.0; ///< Clockwise angle of local +X axis on screen (Y-down)
	Vec2d half{100.0, 30.0};

	Vec2d ToScript(Vec2d local) const noexcept;
	Vec2d ToLocal(Vec2d script_pt) const noexcept;
	Quad2d Corners() const noexcept; ///< UL, UR, LR, LL
};

/// Build an OrientedBox tightly enclosing a screen quad (top edge determines orientation).
OrientedBox OrientedBoxFromQuad(Quad2d const& quad) noexcept;

/// Photoshop-style 3x3 Bicubic Bezier Coons Patch control net:
/// - 4 boundary corners: 0=UL, 1=UR, 2=LR, 3=LL
/// - 8 boundary edge handles (2 per edge in clockwise order):
///     edge 0 (Top: UL->UR):    tangent[0] (near UL), tangent[1] (near UR)
///     edge 1 (Right: UR->LR):  tangent[2] (near UR), tangent[3] (near LR)
///     edge 2 (Bottom: LR->LL): tangent[4] (near LR), tangent[5] (near LL)
///     edge 3 (Left: LL->UL):   tangent[6] (near LL), tangent[7] (near UL)
/// - 4 interior control point offsets (row-major for grid cells (1,1),(2,1),(1,2),(2,2)),
///   modified when directly dragging inside the mesh surface.
struct WarpNet {
	std::array<Vec2d, 4> corner{};
	std::array<Vec2d, 8> tangent{};
	std::array<Vec2d, 4> inner{};
};

/// Reset `net` to match an undeformed `box` (identity patch).
void WarpReset(OrientedBox const& box, WarpNet &net) noexcept;

/// Reset `net` to match an arbitrary screen quad (identity on quad).
void WarpResetFromQuad(Quad2d const& quad, WarpNet &net) noexcept;

/// Compute the full 16 (4x4 row-major) Bicubic Bezier patch control points from `net`
/// using Coons bilinear blending for the 4 interior points plus `net.inner`.
void WarpControls(WarpNet const& net, std::array<Vec2d, 16> &out) noexcept;

/// Evaluate the 4x4 bicubic Bezier patch at `(u, v)` in `[0, 1]^2` (extrapolates smoothly outside).
Vec2d WarpPoint(std::array<Vec2d, 16> const& ctrl, double u, double v) noexcept;

/// Return the two tangent handle indices adjacent to `corner_idx` (0..3).
void WarpCornerTangents(int corner_idx, int &t_prev, int &t_next) noexcept;

/// Move a corner together with its two adjacent boundary tangents (Photoshop feel).
void WarpMoveCorner(WarpNet &net, int corner_idx, Vec2d delta) noexcept;

/// Find `(u, v)` in `[0, 1]^2` on the patch closest to `script_pt`.
/// Returns true if within `tolerance_px`.
bool WarpLocate(
	std::array<Vec2d, 16> const& ctrl,
	Vec2d script_pt,
	double tolerance_px,
	double &out_u,
	double &out_v) noexcept;

/// Drag the interior surface of the patch at `(u, v)` by `delta` while keeping the 4 corners pinned.
void WarpDragInside(WarpNet &net, double u, double v, Vec2d delta) noexcept;

/// Build a continuous point mapping from source `box` (or quad via homography) through `net`.
PointMapFn MakeWarpPointMap(OrientedBox const& box, WarpNet const& net);

/// Build a projective 4-corner Distort point mapping from `src_quad` -> `dst_quad`.
PointMapFn MakeQuadDistortMap(Quad2d const& src_quad, Quad2d const& dst_quad);

/// Subdivide long straight segments/curves in `src` (so curves bend smoothly without faceting)
/// and map every vertex and cubic Bezier control point through `map`.
AssDrawingPath MapDrawingPathNonlinear(
	AssDrawingPath const& src,
	PointMapFn const& map,
	bool subdivide = true,
	double max_segment_len = 6.0);

/// Deform every `\clip(...)` and `\iclip(...)` tag (both 4-arg rectangular and vector path forms)
/// inside `ass_text` through `map`. Rectangular clips are automatically converted to subdivided
/// vector clips when `nonlinear` is true so gradients/masks bend cleanly with the text.
std::string TransformClipsInAssText(
	std::string_view ass_text,
	PointMapFn const& map,
	bool nonlinear = true,
	double max_segment_len = 8.0);

} // namespace hibiki
