// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/frame_padding.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hibiki {

void ApplyVirtualPaddingBgra8(
	uint8_t const* src_data,
	int src_width,
	int src_height,
	int src_pitch,
	bool src_flipped,
	LogicalCanvasMetrics const& metrics,
	std::vector<uint8_t> &dst_data,
	int &dst_width,
	int &dst_height,
	int &dst_pitch) noexcept
{
	dst_width = metrics.canvas_w > 0 ? metrics.canvas_w : src_width;
	dst_height = metrics.canvas_h > 0 ? metrics.canvas_h : src_height;
	dst_pitch = dst_width * 4;

	size_t const total_bytes = static_cast<size_t>(dst_pitch) * static_cast<size_t>(dst_height);
	dst_data.assign(total_bytes, 0);

	// Set opaque alpha = 255 on black bars so screenshots/shaders see opaque black.
	for (size_t i = 3; i < total_bytes; i += 4) {
		dst_data[i] = 255;
	}

	if (!src_data || src_width <= 0 || src_height <= 0) return;

	int const copy_w = std::min(src_width, std::max(0, dst_width - metrics.pad_left));
	int const copy_h = std::min(src_height, std::max(0, dst_height - metrics.pad_top));
	if (copy_w <= 0 || copy_h <= 0) return;

	size_t const row_bytes = static_cast<size_t>(copy_w) * 4;
	size_t const dst_x_off = static_cast<size_t>(metrics.pad_left) * 4;

	for (int y = 0; y < copy_h; ++y) {
		int const sy = src_flipped ? (src_height - 1 - y) : y;
		int const dy = metrics.pad_top + y;
		uint8_t const* srow = src_data + static_cast<size_t>(sy) * static_cast<size_t>(src_pitch);
		uint8_t *drow = dst_data.data() + static_cast<size_t>(dy) * static_cast<size_t>(dst_pitch) + dst_x_off;
		std::memcpy(drow, srow, row_bytes);
	}
}

SampledColor SampleBgra8Pixel(
	uint8_t const* bgra_data,
	int width,
	int height,
	int pitch,
	bool flipped,
	double cx,
	double cy,
	int sample_radius,
	SampleKernelMode kernel_mode) noexcept
{
	SampledColor out;
	if (!bgra_data || width <= 0 || height <= 0 || pitch < width * 4) {
		return out;
	}

	int const px = std::clamp(static_cast<int>(std::floor(cx)), 0, width - 1);
	int const py = std::clamp(static_cast<int>(std::floor(cy)), 0, height - 1);
	out.pixel_x = px;
	out.pixel_y = py;
	out.valid = true;

	int const r = std::clamp(sample_radius, 0, 4);
	if (r == 0) {
		int const row = flipped ? (height - 1 - py) : py;
		uint8_t const* p = bgra_data + static_cast<size_t>(row) * static_cast<size_t>(pitch) + static_cast<size_t>(px) * 4;
		out.b = p[0];
		out.g = p[1];
		out.r = p[2];
		return out;
	}

	if (kernel_mode == SampleKernelMode::Mean) {
		uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
		uint64_t count = 0;
		for (int dy = -r; dy <= r; ++dy) {
			int const y = std::clamp(py + dy, 0, height - 1);
			int const row = flipped ? (height - 1 - y) : y;
			uint8_t const* row_ptr = bgra_data + static_cast<size_t>(row) * static_cast<size_t>(pitch);
			for (int dx = -r; dx <= r; ++dx) {
				int const x = std::clamp(px + dx, 0, width - 1);
				uint8_t const* p = row_ptr + static_cast<size_t>(x) * 4;
				sum_b += p[0];
				sum_g += p[1];
				sum_r += p[2];
				++count;
			}
		}
		if (count > 0) {
			out.r = static_cast<uint8_t>((sum_r + count / 2) / count);
			out.g = static_cast<uint8_t>((sum_g + count / 2) / count);
			out.b = static_cast<uint8_t>((sum_b + count / 2) / count);
		}
		return out;
	}

	// Median kernel (max 9x9 = 81 samples)
	std::array<uint8_t, 81> rs{}, gs{}, bs{};
	size_t n = 0;
	for (int dy = -r; dy <= r; ++dy) {
		int const y = std::clamp(py + dy, 0, height - 1);
		int const row = flipped ? (height - 1 - y) : y;
		uint8_t const* row_ptr = bgra_data + static_cast<size_t>(row) * static_cast<size_t>(pitch);
		for (int dx = -r; dx <= r; ++dx) {
			int const x = std::clamp(px + dx, 0, width - 1);
			uint8_t const* p = row_ptr + static_cast<size_t>(x) * 4;
			bs[n] = p[0];
			gs[n] = p[1];
			rs[n] = p[2];
			++n;
		}
	}
	if (n > 0) {
		size_t const mid = n / 2;
		std::nth_element(rs.begin(), rs.begin() + mid, rs.begin() + n);
		std::nth_element(gs.begin(), gs.begin() + mid, gs.begin() + n);
		std::nth_element(bs.begin(), bs.begin() + mid, bs.begin() + n);
		out.r = rs[mid];
		out.g = gs[mid];
		out.b = bs[mid];
	}
	return out;
}

} // namespace hibiki
