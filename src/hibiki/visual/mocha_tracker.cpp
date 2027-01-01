// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/mocha_tracker.h"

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

std::string Trim(std::string_view sv) {
	size_t s = 0;
	while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s]))) ++s;
	size_t e = sv.size();
	while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
	return std::string(sv.substr(s, e - s));
}

std::string ToLowerAscii(std::string_view sv) {
	std::string out(sv);
	for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

std::vector<std::string> SplitTabsOrSpaces(std::string_view line) {
	std::vector<std::string> cols;
	size_t i = 0;
	size_t const n = line.size();
	while (i < n) {
		while (i < n && (line[i] == '\t' || line[i] == ' ' || line[i] == '\r')) ++i;
		if (i >= n) break;
		size_t const start = i;
		while (i < n && line[i] != '\t' && line[i] != '\r') ++i;
		std::string tok = Trim(line.substr(start, i - start));
		if (!tok.empty()) cols.push_back(std::move(tok));
	}
	return cols;
}

bool TryParseDouble(std::string const& s, double &out) noexcept {
	if (s.empty()) return false;
	char *end = nullptr;
	out = std::strtod(s.c_str(), &end);
	return end != s.c_str() && std::isfinite(out);
}

enum class SectionKind {
	None,
	AnchorPoint,
	Position,
	Scale,
	Rotation,
	CornerUL,
	CornerUR,
	CornerLL,
	CornerLR,
};

Vec2d MapSourcePointToScript(
	Vec2d src_pt,
	MochaTrackData const& data,
	MochaApplyOptions const& opts) noexcept
{
	double const src_w = std::max(1.0, data.source_width);
	double const src_h = std::max(1.0, data.source_height);

	double cx = src_pt.x;
	double cy = src_pt.y;
	double canvas_w = src_w;
	double canvas_h = src_h;

	if (opts.canvas_metrics.canvas_w > 0 && opts.canvas_metrics.canvas_h > 0 && opts.canvas_metrics.HasPadding()) {
		double const cw = static_cast<double>(opts.canvas_metrics.canvas_w);
		double const ch = static_cast<double>(opts.canvas_metrics.canvas_h);
		double const ow = std::max(1.0, static_cast<double>(opts.canvas_metrics.oriented_w));
		double const oh = std::max(1.0, static_cast<double>(opts.canvas_metrics.oriented_h));

		// 自动识别外部宿主追踪源是否已经包含补齐的黑边，避免重复叠加黑边偏移
		bool track_already_padded = false;
		if (std::fabs(src_w - cw) <= 2.0 && std::fabs(src_h - ch) <= 2.0) {
			track_already_padded = true;
		} else if (std::fabs(src_w - ow) <= 2.0 && std::fabs(src_h - oh) <= 2.0) {
			track_already_padded = false;
		} else {
			double const src_ar = src_w / src_h;
			double const pad_ar = cw / ch;
			double const raw_ar = ow / oh;
			if (std::fabs(src_ar - pad_ar) + 1e-4 < std::fabs(src_ar - raw_ar)) {
				track_already_padded = true;
			}
		}

		if (opts.canvas_metrics.coord_mode == PaddingCoordMode::MarginPreserving) {
			if (track_already_padded) {
				double const sx = cw / src_w;
				double const sy = ch / src_h;
				cx = cx * sx - static_cast<double>(opts.canvas_metrics.pad_left);
				cy = cy * sy - static_cast<double>(opts.canvas_metrics.pad_top);
				canvas_w = ow;
				canvas_h = oh;
			}
		} else {
			if (!track_already_padded) {
				double const sx = ow / src_w;
				double const sy = oh / src_h;
				cx = cx * sx + static_cast<double>(opts.canvas_metrics.pad_left);
				cy = cy * sy + static_cast<double>(opts.canvas_metrics.pad_top);
				canvas_w = cw;
				canvas_h = ch;
			}
		}
	}

	return {
		cx * (static_cast<double>(opts.script_res_x) / canvas_w),
		cy * (static_cast<double>(opts.script_res_y) / canvas_h),
	};
}

} // namespace

int MochaTrackData::MinFrame() const noexcept {
	int best = std::numeric_limits<int>::max();
	if (!transforms.empty()) best = std::min(best, transforms.begin()->first);
	if (!corner_pins.empty()) best = std::min(best, corner_pins.begin()->first);
	return best == std::numeric_limits<int>::max() ? 0 : best;
}

int MochaTrackData::MaxFrame() const noexcept {
	int best = std::numeric_limits<int>::min();
	if (!transforms.empty()) best = std::max(best, transforms.rbegin()->first);
	if (!corner_pins.empty()) best = std::max(best, corner_pins.rbegin()->first);
	return best == std::numeric_limits<int>::min() ? 0 : best;
}

std::optional<MochaTrackData> ParseAeKeyframeData(std::string_view clipboard_text) {
	if (clipboard_text.empty()) return std::nullopt;

	// Quick header validation: Adobe After Effects Keyframe Data (version 6.0 / 7.0 / 8.0 / etc.)
	std::string const lower_head = ToLowerAscii(clipboard_text.substr(0, std::min<size_t>(512, clipboard_text.size())));
	if (lower_head.find("after effects") == std::string::npos &&
	    lower_head.find("keyframe data") == std::string::npos) {
		return std::nullopt;
	}

	MochaTrackData data{};
	SectionKind section = SectionKind::None;

	std::istringstream iss{std::string(clipboard_text)};
	std::string raw_line;
	while (std::getline(iss, raw_line)) {
		std::string const trimmed = Trim(raw_line);
		if (trimmed.empty()) continue;

		std::string const low = ToLowerAscii(trimmed);
		if (low.find("end of keyframe data") != std::string::npos) break;

		auto cols = SplitTabsOrSpaces(raw_line);
		if (cols.empty()) continue;

		// Header metadata
		std::string const col0_low = ToLowerAscii(cols[0]);
		if (col0_low == "units per second" && cols.size() >= 2) {
			TryParseDouble(cols[1], data.fps);
			continue;
		}
		if (col0_low == "source width" && cols.size() >= 2) {
			TryParseDouble(cols[1], data.source_width);
			continue;
		}
		if (col0_low == "source height" && cols.size() >= 2) {
			TryParseDouble(cols[1], data.source_height);
			continue;
		}
		if (col0_low == "source pixel aspect ratio" && cols.size() >= 2) {
			TryParseDouble(cols[1], data.source_par);
			continue;
		}
		if (col0_low == "comp pixel aspect ratio" && cols.size() >= 2) {
			TryParseDouble(cols[1], data.comp_par);
			continue;
		}

		// Section switches
		if (low.find("transform") == 0 || low.find("effects") == 0) {
			if (low.find("anchor point") != std::string::npos) section = SectionKind::AnchorPoint;
			else if (low.find("position") != std::string::npos) section = SectionKind::Position;
			else if (low.find("scale") != std::string::npos) section = SectionKind::Scale;
			else if (low.find("rotation") != std::string::npos) section = SectionKind::Rotation;
			else if (low.find("upper left") != std::string::npos || low.find("top left") != std::string::npos) section = SectionKind::CornerUL;
			else if (low.find("upper right") != std::string::npos || low.find("top right") != std::string::npos) section = SectionKind::CornerUR;
			else if (low.find("lower left") != std::string::npos || low.find("bottom left") != std::string::npos) section = SectionKind::CornerLL;
			else if (low.find("lower right") != std::string::npos || low.find("bottom right") != std::string::npos) section = SectionKind::CornerLR;
			else section = SectionKind::None;
			continue;
		}

		// Column header line ("Frame\tX pixels\tY pixels" etc.)
		if (col0_low == "frame") continue;

		// Parse data rows (when columns are whitespace/tab separated; also handle space-separated fallback)
		double frame_d = 0.0;
		if (!TryParseDouble(cols[0], frame_d)) {
			// Fallback: split by arbitrary whitespace if single tab wasn't present
			std::istringstream ls(trimmed);
			cols.clear();
			std::string tok;
			while (ls >> tok) cols.push_back(tok);
			if (cols.empty() || !TryParseDouble(cols[0], frame_d)) continue;
		}
		int const f = static_cast<int>(std::llround(frame_d));

		double v1 = 0.0, v2 = 0.0;
		switch (section) {
			case SectionKind::AnchorPoint:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &t = data.transforms[f];
					t.frame = f;
					t.anchor = Vec2d{v1, v2};
				}
				break;
			case SectionKind::Position:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &t = data.transforms[f];
					t.frame = f;
					t.position = Vec2d{v1, v2};
				}
				break;
			case SectionKind::Scale:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &t = data.transforms[f];
					t.frame = f;
					t.scale_pct = Vec2d{v1, v2};
				}
				break;
			case SectionKind::Rotation:
				if (cols.size() >= 2 && TryParseDouble(cols[1], v1)) {
					auto &t = data.transforms[f];
					t.frame = f;
					t.rotation_deg = v1;
				}
				break;
			case SectionKind::CornerUL:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &cp = data.corner_pins[f];
					cp.frame = f;
					cp.ul = Vec2d{v1, v2};
				}
				break;
			case SectionKind::CornerUR:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &cp = data.corner_pins[f];
					cp.frame = f;
					cp.ur = Vec2d{v1, v2};
				}
				break;
			case SectionKind::CornerLL:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &cp = data.corner_pins[f];
					cp.frame = f;
					cp.ll = Vec2d{v1, v2};
				}
				break;
			case SectionKind::CornerLR:
				if (cols.size() >= 3 && TryParseDouble(cols[1], v1) && TryParseDouble(cols[2], v2)) {
					auto &cp = data.corner_pins[f];
					cp.frame = f;
					cp.lr = Vec2d{v1, v2};
				}
				break;
			case SectionKind::None:
			default:
				break;
		}
	}

	if (!data.HasTransform() && !data.HasCornerPin()) return std::nullopt;
	return data;
}

std::vector<SolvedTrackFrame> SolveMochaTrackForAss(
	MochaTrackData const& data,
	AssTransformParams const& base_params,
	LocalBounds const& local_bounds,
	MochaApplyOptions const& opts)
{
	std::vector<SolvedTrackFrame> out;

	// Mode A: 4-point Corner Pin (projective homography + full ASS 3D decomposition)
	if (opts.apply_corner_pin && data.HasCornerPin()) {
		// Pick reference frame quad
		auto ref_it = data.corner_pins.find(opts.reference_frame);
		if (ref_it == data.corner_pins.end() || !ref_it->second.IsComplete()) {
			for (auto it = data.corner_pins.begin(); it != data.corner_pins.end(); ++it) {
				if (it->second.IsComplete()) {
					ref_it = it;
					break;
				}
			}
		}
		if (ref_it == data.corner_pins.end() || !ref_it->second.IsComplete()) return out;

		auto map_quad = [&](TrackFrameCornerPin const& cp) -> Quad2d {
			Quad2d raw = cp.ToClockwiseQuad();
			for (auto &pt : raw) pt = MapSourcePointToScript(pt, data, opts);
			return raw;
		};

		Quad2d const ref_track_quad = map_quad(ref_it->second);
		Quad2d const base_sub_quad = ProjectAssQuad(local_bounds, base_params, opts.screen_z);
		OrgSolveMode const org_mode = opts.use_org_nofax ? OrgSolveMode::MinimizeFax : OrgSolveMode::QuadCenter;

		for (auto const& [f, cp] : data.corner_pins) {
			if (!cp.IsComplete()) continue;
			Quad2d const cur_track_quad = map_quad(cp);
			Quad2d target_sub_quad = cur_track_quad;
			std::optional<Matrix3x3> frame_h;

			if (opts.relative_mode) {
				frame_h = SolveHomography(ref_track_quad, cur_track_quad);
				if (!frame_h) continue;
				for (int i = 0; i < 4; ++i) {
					bool ok = false;
					target_sub_quad[i] = frame_h->Apply(base_sub_quad[i], &ok);
					if (!ok) {
						frame_h.reset();
						break;
					}
				}
				if (!frame_h) continue;
			} else {
				frame_h = SolveHomography(base_sub_quad, cur_track_quad);
			}

			auto solved = SolveAssParamsFromQuad(
				target_sub_quad, local_bounds, base_params.align, opts.screen_z, org_mode);
			if (!solved) continue;

			SolvedTrackFrame sf{};
			sf.video_frame = f + opts.frame_offset;
			sf.params = *solved;
			sf.quad = target_sub_quad;
			sf.homography = frame_h;
			out.push_back(std::move(sf));
		}
		return out;
	}

	// Mode B: 2D Transform (Position / Scale / Rotation)
	if (data.HasTransform()) {
		auto ref_it = data.transforms.find(opts.reference_frame);
		if (ref_it == data.transforms.end()) ref_it = data.transforms.begin();

		Vec2d const ref_pos = ref_it->second.position.has_value()
			? MapSourcePointToScript(*ref_it->second.position, data, opts)
			: base_params.pos;
		Vec2d const ref_scale = ref_it->second.scale_pct.value_or(Vec2d{100.0, 100.0});
		double const ref_rot = ref_it->second.rotation_deg.value_or(0.0);

		double const safe_rsx = std::fabs(ref_scale.x) > 1e-4 ? ref_scale.x : 100.0;
		double const safe_rsy = std::fabs(ref_scale.y) > 1e-4 ? ref_scale.y : 100.0;

		for (auto const& [f, tf] : data.transforms) {
			AssTransformParams p = base_params;

			Vec2d const cur_pos = tf.position.has_value()
				? MapSourcePointToScript(*tf.position, data, opts)
				: ref_pos;
			Vec2d const cur_scale = tf.scale_pct.value_or(ref_scale);
			double const cur_rot = tf.rotation_deg.value_or(ref_rot);

			if (opts.relative_mode) {
				double const sx_ratio = opts.apply_scale ? (cur_scale.x / safe_rsx) : 1.0;
				double const sy_ratio = opts.apply_scale ? (cur_scale.y / safe_rsy) : 1.0;
				// AE Rotation is clockwise positive; ASS \frz is counter-clockwise positive
				double const delta_frz = opts.apply_rotation ? -(cur_rot - ref_rot) : 0.0;
				Vec2d const delta_pos = opts.apply_position
					? Vec2d{cur_pos.x - ref_pos.x, cur_pos.y - ref_pos.y}
					: Vec2d{0.0, 0.0};

				// Rotate & scale the offset from tracking anchor (ref_pos) to subtitle pos so rigid motion stays locked!
				double const rad = -delta_frz * (std::numbers::pi / 180.0);
				double const c = std::cos(rad), s = std::sin(rad);
				double const ox = (base_params.pos.x - ref_pos.x) * sx_ratio;
				double const oy = (base_params.pos.y - ref_pos.y) * sy_ratio;
				double const rx = ox * c - oy * s;
				double const ry = ox * s + oy * c;

				p.pos = {ref_pos.x + rx + delta_pos.x, ref_pos.y + ry + delta_pos.y};
				if (base_params.has_org) {
					double const oox = (base_params.org.x - ref_pos.x) * sx_ratio;
					double const ooy = (base_params.org.y - ref_pos.y) * sy_ratio;
					p.org = {
						ref_pos.x + (oox * c - ooy * s) + delta_pos.x,
						ref_pos.y + (oox * s + ooy * c) + delta_pos.y,
					};
				}
				p.fscx = base_params.fscx * sx_ratio;
				p.fscy = base_params.fscy * sy_ratio;
				p.frz = base_params.frz + delta_frz;

				// Exact 2D similarity/affine matrix (row-major 3x3) for synchronized \clip/\iclip and \p1 tracking
				Matrix3x3 H{};
				H.m = {
					c * sx_ratio, -s * sy_ratio, ref_pos.x + delta_pos.x - c * sx_ratio * ref_pos.x + s * sy_ratio * ref_pos.y,
					s * sx_ratio,  c * sy_ratio, ref_pos.y + delta_pos.y - s * sx_ratio * ref_pos.x - c * sy_ratio * ref_pos.y,
					0.0,           0.0,          1.0
				};

				SolvedTrackFrame sf{};
				sf.video_frame = f + opts.frame_offset;
				sf.params = p;
				sf.homography = H;
				out.push_back(std::move(sf));
				continue;
			} else {
				if (opts.apply_position) p.pos = cur_pos;
				if (opts.apply_scale) {
					p.fscx = cur_scale.x;
					p.fscy = cur_scale.y;
				}
				if (opts.apply_rotation) {
					p.frz = -cur_rot;
				}
				double const sx_ratio = opts.apply_scale ? (cur_scale.x / std::max(1e-4, std::fabs(base_params.fscx))) : 1.0;
				double const sy_ratio = opts.apply_scale ? (cur_scale.y / std::max(1e-4, std::fabs(base_params.fscy))) : 1.0;
				double const rad = -(p.frz - base_params.frz) * (std::numbers::pi / 180.0);
				double const c = std::cos(rad), s = std::sin(rad);
				Vec2d const src_c = base_params.pos;
				Vec2d const dst_c = p.pos;
				Matrix3x3 H{};
				H.m = {
					c * sx_ratio, -s * sy_ratio, dst_c.x - c * sx_ratio * src_c.x + s * sy_ratio * src_c.y,
					s * sx_ratio,  c * sy_ratio, dst_c.y - s * sx_ratio * src_c.x - c * sy_ratio * src_c.y,
					0.0,           0.0,          1.0
				};

				SolvedTrackFrame sf{};
				sf.video_frame = f + opts.frame_offset;
				sf.params = p;
				sf.homography = H;
				out.push_back(std::move(sf));
				continue;
			}
		}
	}

	return out;
}

std::string ExportAssTrackToAeKeyframeData(
	std::vector<SolvedTrackFrame> const& frames,
	double fps,
	int comp_width,
	int comp_height,
	int start_video_frame)
{
	std::ostringstream oss;
	auto fmt = [](double v) {
		char buf[64];
		std::snprintf(buf, sizeof(buf), "%.3f", v);
		return std::string(buf);
	};

	oss << "Adobe After Effects 6.0 Keyframe Data\n\n";
	oss << "\tUnits Per Second\t" << fmt(fps > 0.1 ? fps : 23.976) << "\n";
	oss << "\tSource Width\t" << std::max(1, comp_width) << "\n";
	oss << "\tSource Height\t" << std::max(1, comp_height) << "\n";
	oss << "\tSource Pixel Aspect Ratio\t1\n";
	oss << "\tComp Pixel Aspect Ratio\t1\n\n";

	oss << "Transform\tPosition\n";
	oss << "\tFrame\tX pixels\tY pixels\tZ pixels\n";
	for (auto const& sf : frames) {
		oss << "\t" << (sf.video_frame - start_video_frame)
		    << "\t" << fmt(sf.params.pos.x)
		    << "\t" << fmt(sf.params.pos.y)
		    << "\t0\n";
	}
	oss << "\n";

	oss << "Transform\tScale\n";
	oss << "\tFrame\tX percent\tY percent\tZ percent\n";
	for (auto const& sf : frames) {
		oss << "\t" << (sf.video_frame - start_video_frame)
		    << "\t" << fmt(sf.params.fscx)
		    << "\t" << fmt(sf.params.fscy)
		    << "\t100\n";
	}
	oss << "\n";

	oss << "Transform\tRotation\n";
	oss << "\tFrame\tdegrees\n";
	for (auto const& sf : frames) {
		// Convert ASS CCW \frz back to AE CW Rotation
		oss << "\t" << (sf.video_frame - start_video_frame)
		    << "\t" << fmt(-sf.params.frz) << "\n";
	}
	oss << "\nEnd of Keyframe Data\n";
	return oss.str();
}

} // namespace hibiki
