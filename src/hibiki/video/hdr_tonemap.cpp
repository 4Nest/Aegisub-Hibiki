// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/hdr_tonemap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>

namespace hibiki {

namespace {

constexpr float kPqM1 = 2610.0f / 16384.0f;
constexpr float kPqM2 = 2523.0f / 32.0f;
constexpr float kPqC1 = 3424.0f / 4096.0f;
constexpr float kPqC2 = 2413.0f / 128.0f;
constexpr float kPqC3 = 2392.0f / 128.0f;
constexpr float kPqPeakNits = 10000.0f;

constexpr float kHlgA = 0.17883277f;
constexpr float kHlgB = 0.28466892f;
constexpr float kHlgC = 0.55991073f;

inline float Clamp01(float x) noexcept {
	return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

// ST.2084 PQ EOTF: signal [0..1] -> linear display luminance in nits [0..10000].
inline float PqEotfNits(float e) noexcept {
	e = Clamp01(e);
	if (e <= 0.0f) return 0.0f;
	float const ep = std::pow(e, 1.0f / kPqM2);
	float const num = std::max(ep - kPqC1, 0.0f);
	float const den = std::max(kPqC2 - kPqC3 * ep, 1e-6f);
	return std::pow(num / den, 1.0f / kPqM1) * kPqPeakNits;
}

// ST.2084 Inverse EOTF: linear nits [0..10000] -> PQ signal [0..1].
inline float PqOetfFromNits(float nits) noexcept {
	float const y = Clamp01(nits / kPqPeakNits);
	if (y <= 0.0f) return 0.0f;
	float const ym = std::pow(y, kPqM1);
	return std::pow((kPqC1 + kPqC2 * ym) / (1.0f + kPqC3 * ym), kPqM2);
}

// ARIB STD-B67 HLG inverse OETF: signal [0..1] -> scene-referred linear [0..1].
inline float HlgInverseOetf(float e) noexcept {
	e = Clamp01(e);
	if (e <= 0.5f) {
		return (e * e) / 3.0f;
	}
	return (std::exp((e - kHlgC) / kHlgA) + kHlgB) / 12.0f;
}

// BT.709 / sRGB display OETF (gamma ~2.4 / sRGB piecewise for crisp desktop monitor match).
inline float LinearToSrgb(float l) noexcept {
	l = Clamp01(l);
	if (l <= 0.0031308f) {
		return 12.92f * l;
	}
	return 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
}

inline float SrgbToLinear(float s) noexcept {
	s = Clamp01(s);
	if (s <= 0.04045f) {
		return s / 12.92f;
	}
	return std::pow((s + 0.055f) / 1.055f, 2.4f);
}

// ITU-R BT.2390 EETF in PQ domain, returning mapped linear luminance in nits.
inline float Bt2390RollOffNits(float lum_nits, float src_peak_nits, float dst_peak_nits) noexcept {
	if (lum_nits <= 0.0f) return 0.0f;
	if (src_peak_nits <= dst_peak_nits) return std::min(lum_nits, dst_peak_nits);

	float const max_lum_pq = PqOetfFromNits(src_peak_nits);
	float const dst_max_pq = PqOetfFromNits(dst_peak_nits);
	if (max_lum_pq <= 1e-6f) return std::min(lum_nits, dst_peak_nits);

	float const e1 = PqOetfFromNits(lum_nits) / max_lum_pq;
	float const max_lum_norm = dst_max_pq / max_lum_pq;
	float const ks = 1.5f * max_lum_norm - 0.5f;

	float e2 = e1;
	if (e1 >= ks && ks < 1.0f) {
		float const t = (e1 - ks) / std::max(1.0f - ks, 1e-6f);
		float const t2 = t * t;
		float const t3 = t2 * t;
		float const h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
		float const h10 = t3 - 2.0f * t2 + t;
		float const h01 = -2.0f * t3 + 3.0f * t2;
		e2 = h00 * ks + h10 * (1.0f - ks) + h01 * max_lum_norm;
	}

	return PqEotfNits(e2 * max_lum_pq);
}

inline float HablePartial(float x) noexcept {
	constexpr float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
	return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

inline float ApplyToneMapLuminance(float lum_nits, float src_peak_nits, float dst_peak_nits, ToneMapMode mode) noexcept {
	if (lum_nits <= 0.0f) return 0.0f;
	switch (mode) {
		case ToneMapMode::BT2390:
			return Bt2390RollOffNits(lum_nits, src_peak_nits, dst_peak_nits);
		case ToneMapMode::Reinhard: {
			float const x = lum_nits / std::max(dst_peak_nits, 1.0f);
			float const peak_x = std::max(src_peak_nits / std::max(dst_peak_nits, 1.0f), 1.0f);
			float const mapped = (x * (1.0f + x / (peak_x * peak_x))) / (1.0f + x);
			return mapped * dst_peak_nits;
		}
		case ToneMapMode::Hable: {
			float const x = lum_nits / std::max(dst_peak_nits, 1.0f);
			float const w = std::max(src_peak_nits / std::max(dst_peak_nits, 1.0f), 1.0f);
			float const mapped = HablePartial(x) / std::max(HablePartial(w), 1e-6f);
			return mapped * dst_peak_nits;
		}
		case ToneMapMode::Clip:
		default:
			return std::min(lum_nits, dst_peak_nits);
	}
}

// Convert linear RGB from source gamut to linear BT.709 RGB.
inline void ConvertGamutToBt709(float &r, float &g, float &b, ColorPrimaries primaries) noexcept {
	if (primaries == ColorPrimaries::BT2020) {
		// Exact ITU-R BT.2020 -> BT.709 linear RGB matrix (D65)
		float const nr =  1.6604910f * r - 0.5876411f * g - 0.0728499f * b;
		float const ng = -0.1245505f * r + 1.1328999f * g - 0.0083494f * b;
		float const nb = -0.0181508f * r - 0.1005789f * g + 1.1187297f * b;
		r = nr; g = ng; b = nb;
	} else if (primaries == ColorPrimaries::SMPTE432_DisplayP3 || primaries == ColorPrimaries::SMPTE431_DCIP3) {
		// Display P3 (D65) -> BT.709 linear RGB matrix
		float const nr =  1.2249401f * r - 0.2249401f * g + 0.0000000f * b;
		float const ng = -0.0420569f * r + 1.0420569f * g + 0.0000000f * b;
		float const nb = -0.0196376f * r - 0.0786361f * g + 1.0982737f * b;
		r = nr; g = ng; b = nb;
	}

	// Soft desaturation toward luminance when wide-gamut colors fall slightly below 0 in BT.709
	float const min_c = std::min({r, g, b});
	if (min_c < 0.0f) {
		float const luma = std::max(0.2126f * r + 0.7152f * g + 0.0722f * b, 0.0f);
		float const denom = luma - min_c;
		if (denom > 1e-6f) {
			float const alpha = luma / denom;
			r = luma + alpha * (r - luma);
			g = luma + alpha * (g - luma);
			b = luma + alpha * (b - luma);
		}
	}
}

struct ToneMapLuts {
	// 12-bit EOTF LUT (4096 entries) for PQ and HLG -> fast O(1) per-channel decode
	std::array<float, 4096> pq_eotf_nits{};
	std::array<float, 4096> hlg_inv_oetf{};
	std::array<float, 4096> srgb_eotf{};
	// 12-bit linear [0..1] -> 8-bit sRGB [0..255]
	std::array<uint8_t, 4096> linear_to_srgb8{};

	ToneMapLuts() {
		for (int i = 0; i < 4096; ++i) {
			float const x = static_cast<float>(i) / 4095.0f;
			pq_eotf_nits[i] = PqEotfNits(x);
			hlg_inv_oetf[i] = HlgInverseOetf(x);
			srgb_eotf[i] = SrgbToLinear(x);
			linear_to_srgb8[i] = static_cast<uint8_t>(std::lround(LinearToSrgb(x) * 255.0f));
		}
	}
};

ToneMapLuts const& GetLuts() {
	static ToneMapLuts const instance;
	return instance;
}

float ResolveSourcePeakNits(VideoColorInfo const& info) noexcept {
	if (info.transfer == ColorTransfer::HLG_ARIB_STD_B67) {
		return 1000.0f;
	}
	double peak = info.max_cll > 100.0 ? info.max_cll : info.mastering_max_luminance;
	if (peak < 250.0 || peak > 10000.0) {
		peak = 1000.0;
	}
	return static_cast<float>(peak);
}

float ResolveTargetSdrNits(VideoColorInfo const& info) noexcept {
	double target = info.sdr_target_nits;
	if (target < 80.0 || target > 500.0) target = 203.0;
	return static_cast<float>(target);
}

} // namespace

std::array<float, 3> ToneMapHdrRgbToSdr(
	float r_norm,
	float g_norm,
	float b_norm,
	VideoColorInfo const& info) noexcept
{
	float r = Clamp01(r_norm);
	float g = Clamp01(g_norm);
	float b = Clamp01(b_norm);

	if (!info.NeedsHdrToneMapping() && !info.NeedsGamutMapping()) {
		return {r, g, b};
	}

	float const target_nits = ResolveTargetSdrNits(info);
	float const src_peak = ResolveSourcePeakNits(info);

	// 1. EOTF to linear luminance in nits
	if (info.transfer == ColorTransfer::PQ_ST2084) {
		r = PqEotfNits(r);
		g = PqEotfNits(g);
		b = PqEotfNits(b);
	} else if (info.transfer == ColorTransfer::HLG_ARIB_STD_B67) {
		r = HlgInverseOetf(r);
		g = HlgInverseOetf(g);
		b = HlgInverseOetf(b);
		// HLG system gamma (BT.2100 OOTF for 1000 nit nominal peak: gamma = 1.2)
		float const ys = 0.2627f * r + 0.6780f * g + 0.0593f * b;
		float const ootf_gain = (ys > 1e-6f) ? (1000.0f * std::pow(ys, 0.2f)) : 0.0f;
		r *= ootf_gain;
		g *= ootf_gain;
		b *= ootf_gain;
	} else {
		// WCG SDR (e.g. BT.2020 10-bit SDR)
		r = SrgbToLinear(r) * target_nits;
		g = SrgbToLinear(g) * target_nits;
		b = SrgbToLinear(b) * target_nits;
	}

	// 2. Luminance-preserving tone mapping (keeps hue steady on bright highlights)
	if (info.NeedsHdrToneMapping()) {
		float const lum = (info.primaries == ColorPrimaries::BT2020)
			? (0.2627f * r + 0.6780f * g + 0.0593f * b)
			: (0.2126f * r + 0.7152f * g + 0.0722f * b);
		if (lum > 1e-5f) {
			float const mapped_lum = ApplyToneMapLuminance(lum, src_peak, target_nits, info.tone_map_mode);
			float const scale = mapped_lum / lum;
			r *= scale;
			g *= scale;
			b *= scale;
		}
	}

	// Normalize to [0..1] SDR linear domain
	float const inv_target = 1.0f / target_nits;
	r *= inv_target;
	g *= inv_target;
	b *= inv_target;

	// 3. Wide gamut -> BT.709 gamut compression
	ConvertGamutToBt709(r, g, b, info.primaries);

	// 4. OETF to sRGB/BT.709 display encoding
	return { LinearToSrgb(r), LinearToSrgb(g), LinearToSrgb(b) };
}

void ConvertRgba64HdrToBgra8Sdr(
	uint8_t const* src_rgba64,
	int src_stride,
	uint8_t *dst_bgra8,
	int dst_stride,
	int width,
	int height,
	bool flip_vertical,
	VideoColorInfo const& info) noexcept
{
	if (!src_rgba64 || !dst_bgra8 || width <= 0 || height <= 0) return;

	auto const& luts = GetLuts();
	bool const is_pq = (info.transfer == ColorTransfer::PQ_ST2084);
	bool const is_hlg = (info.transfer == ColorTransfer::HLG_ARIB_STD_B67);
	bool const do_tm = info.NeedsHdrToneMapping();
	bool const is_2020 = (info.primaries == ColorPrimaries::BT2020);
	float const src_peak = ResolveSourcePeakNits(info);
	float const target_nits = ResolveTargetSdrNits(info);
	float const inv_target = 1.0f / target_nits;

	// Precompute 1D luminance scale LUT for the frame's peak/target parameters (4096 entries in PQ space)
	std::array<float, 4096> tm_scale_lut{};
	if (do_tm) {
		for (int i = 0; i < 4096; ++i) {
			float const lum = luts.pq_eotf_nits[i];
			if (lum > 1e-5f) {
				float const mapped = ApplyToneMapLuminance(lum, src_peak, target_nits, info.tone_map_mode);
				tm_scale_lut[i] = (mapped / lum) * inv_target;
			} else {
				tm_scale_lut[i] = inv_target;
			}
		}
	}

	for (int y = 0; y < height; ++y) {
		int const src_y = flip_vertical ? (height - 1 - y) : y;
		auto const* src_row = reinterpret_cast<uint16_t const*>(src_rgba64 + static_cast<size_t>(src_y) * src_stride);
		uint8_t *dst_row = dst_bgra8 + static_cast<size_t>(y) * dst_stride;

		for (int x = 0; x < width; ++x) {
			// Take top 12 bits of 16-bit channel for LUT lookup
			int const ri = src_row[x * 4 + 0] >> 4;
			int const gi = src_row[x * 4 + 1] >> 4;
			int const bi = src_row[x * 4 + 2] >> 4;

			float r = 0.0f, g = 0.0f, b = 0.0f;
			if (is_pq) {
				r = luts.pq_eotf_nits[ri];
				g = luts.pq_eotf_nits[gi];
				b = luts.pq_eotf_nits[bi];
			} else if (is_hlg) {
				r = luts.hlg_inv_oetf[ri];
				g = luts.hlg_inv_oetf[gi];
				b = luts.hlg_inv_oetf[bi];
				float const ys = 0.2627f * r + 0.6780f * g + 0.0593f * b;
				float const gain = (ys > 1e-6f) ? (1000.0f * std::pow(ys, 0.2f)) : 0.0f;
				r *= gain; g *= gain; b *= gain;
			} else {
				r = luts.srgb_eotf[ri] * target_nits;
				g = luts.srgb_eotf[gi] * target_nits;
				b = luts.srgb_eotf[bi] * target_nits;
			}

			if (do_tm) {
				float const lum = is_2020
					? (0.2627f * r + 0.6780f * g + 0.0593f * b)
					: (0.2126f * r + 0.7152f * g + 0.0722f * b);
				// Fast approximate index into PQ luminance LUT
				int const pq_idx = std::clamp(static_cast<int>(PqOetfFromNits(lum) * 4095.0f + 0.5f), 0, 4095);
				float const sc = tm_scale_lut[pq_idx];
				r *= sc; g *= sc; b *= sc;
			} else {
				r *= inv_target; g *= inv_target; b *= inv_target;
			}

			ConvertGamutToBt709(r, g, b, info.primaries);

			int const r_out = std::clamp(static_cast<int>(r * 4095.0f + 0.5f), 0, 4095);
			int const g_out = std::clamp(static_cast<int>(g * 4095.0f + 0.5f), 0, 4095);
			int const b_out = std::clamp(static_cast<int>(b * 4095.0f + 0.5f), 0, 4095);

			dst_row[x * 4 + 0] = luts.linear_to_srgb8[b_out];
			dst_row[x * 4 + 1] = luts.linear_to_srgb8[g_out];
			dst_row[x * 4 + 2] = luts.linear_to_srgb8[r_out];
			dst_row[x * 4 + 3] = 255;
		}
	}
}

ToneMapMode ParseToneMapMode(std::string_view name) noexcept {
	if (name == "reinhard") return ToneMapMode::Reinhard;
	if (name == "hable") return ToneMapMode::Hable;
	if (name == "clip") return ToneMapMode::Clip;
	return ToneMapMode::BT2390;
}

} // namespace hibiki
