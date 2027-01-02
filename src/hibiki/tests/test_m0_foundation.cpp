// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/ass_transform_solver.h"
#include "hibiki/audio_dsp.h"
#include "hibiki/color_click_sequencer.h"
#include "hibiki/context_ext.h"
#include "hibiki/frame_padding.h"
#include "hibiki/gif_exporter.h"
#include "hibiki/hdr_tonemap.h"
#include "hibiki/host_bridge_manager.h"
#include "hibiki/logical_canvas.h"
#include "hibiki/mocha_tracker.h"
#include "hibiki/png_overlay_pgs.h"
#include "hibiki/priority_audio_cache.h"
#include "hibiki/profile_isolation.h"
#include "hibiki/runtime_caps.h"
#include "hibiki/scene_detector.h"
#include "hibiki/service_gateway.h"
#include "hibiki/simd_fft.h"
#include "hibiki/smart_timing.h"
#include "hibiki/text_outline_extractor.h"
#include "hibiki/warp_mesh.h"

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>

#include "libresrc.h"

#include <libaegisub/audio/provider.h>
#include <libaegisub/dispatch.h>
#include <libaegisub/log.h>
#include <libaegisub/option.h>
#include <libaegisub/option_value.h>
#include <libaegisub/path.h>
#include <libaegisub/util.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace stdfs = std::filesystem;

stdfs::path MakeTempDir(std::string const& tag) {
	auto const stamp = std::chrono::steady_clock::now().time_since_epoch().count();
	auto dir = stdfs::temp_directory_path() / ("aegisub_hibiki_test_" + tag + "_" + std::to_string(stamp));
	stdfs::create_directories(dir);
	return dir;
}

TEST(HibikiLogicalCanvas, Auto16x9LetterboxForCroppedCinema) {
	hibiki::SourceGeometry src{ .width = 1920, .height = 800 };
	hibiki::VirtualPaddingSpec spec{ .mode = hibiki::PaddingMode::Auto16x9 };

	auto const m = hibiki::ComputeLogicalCanvas(src, spec);
	EXPECT_EQ(m.oriented_w, 1920);
	EXPECT_EQ(m.oriented_h, 800);
	EXPECT_EQ(m.pad_top, 140);
	EXPECT_EQ(m.pad_bottom, 140);
	EXPECT_EQ(m.pad_left, 0);
	EXPECT_EQ(m.pad_right, 0);
	EXPECT_EQ(m.canvas_w, 1920);
	EXPECT_EQ(m.canvas_h, 1080);
	EXPECT_TRUE(m.HasPadding());

	// Point inside bottom letterbox should report out of source bounds.
	bool in_bounds = true;
	auto const src_pt = hibiki::CanvasToOrientedSource({960.0, 1050.0}, m, &in_bounds);
	EXPECT_FALSE(in_bounds);
	EXPECT_DOUBLE_EQ(src_pt.y, 910.0);

	// Center point of canvas maps to center of source frame.
	auto const center_pt = hibiki::CanvasToOrientedSource({960.0, 540.0}, m, &in_bounds);
	EXPECT_TRUE(in_bounds);
	EXPECT_DOUBLE_EQ(center_pt.x, 960.0);
	EXPECT_DOUBLE_EQ(center_pt.y, 400.0);
}

TEST(HibikiLogicalCanvas, Auto16x9PillarboxFor4x3) {
	hibiki::SourceGeometry src{ .width = 1440, .height = 1080 };
	hibiki::VirtualPaddingSpec spec{ .mode = hibiki::PaddingMode::Auto16x9 };

	auto const m = hibiki::ComputeLogicalCanvas(src, spec);
	EXPECT_EQ(m.pad_left, 240);
	EXPECT_EQ(m.pad_right, 240);
	EXPECT_EQ(m.pad_top, 0);
	EXPECT_EQ(m.pad_bottom, 0);
	EXPECT_EQ(m.canvas_w, 1920);
	EXPECT_EQ(m.canvas_h, 1080);
}

TEST(HibikiLogicalCanvas, ClientCanvasSourceRawRoundTripAllOrientations) {
	hibiki::ViewportRect const vp{ .x = 50.0, .y = 30.0, .width = 960.0, .height = 540.0 };
	hibiki::VirtualPaddingSpec const spec{
		.mode = hibiki::PaddingMode::Custom,
		.top = 100, .bottom = 60, .left = 40, .right = 80
	};

	for (int rot : {0, 90, 180, 270}) {
		for (bool fh : {false, true}) {
			for (bool fv : {false, true}) {
				hibiki::SourceGeometry const src{ 1280, 720, rot, fh, fv };
				auto const m = hibiki::ComputeLogicalCanvas(src, spec);

				hibiki::Point2D const raw_in{ 317.25, 489.75 };
				auto const oriented = hibiki::RawPixelToOrientedSource(raw_in, src);
				auto const canvas = hibiki::OrientedSourceToCanvas(oriented, m);
				auto const client = hibiki::CanvasToClient(canvas, vp, m);

				auto const canvas_back = hibiki::ClientToCanvas(client, vp, m);
				bool in_bounds = false;
				auto const oriented_back = hibiki::CanvasToOrientedSource(canvas_back, m, &in_bounds);
				auto const raw_back = hibiki::OrientedSourceToRawPixel(oriented_back, src);

				EXPECT_TRUE(in_bounds);
				EXPECT_NEAR(raw_back.x, raw_in.x, 1e-6) << "rot=" << rot << " fh=" << fh << " fv=" << fv;
				EXPECT_NEAR(raw_back.y, raw_in.y, 1e-6) << "rot=" << rot << " fh=" << fh << " fv=" << fv;
			}
		}
	}
}

TEST(HibikiLogicalCanvas, PaddingSpecSerializationRoundTrip) {
	hibiki::VirtualPaddingSpec const orig{
		.mode = hibiki::PaddingMode::Custom,
		.coord_mode = hibiki::PaddingCoordMode::MarginPreserving,
		.top = 136, .bottom = 140, .left = 0, .right = 12
	};
	auto const encoded = hibiki::SerializePaddingSpec(orig);
	auto const decoded = hibiki::DeserializePaddingSpec(encoded);
	ASSERT_TRUE(decoded.has_value());
	EXPECT_EQ(*decoded, orig);
	EXPECT_FALSE(hibiki::DeserializePaddingSpec("corrupt-data").has_value());

	EXPECT_EQ(hibiki::PaddingModeFromString(hibiki::PaddingModeToString(hibiki::PaddingMode::Auto16x9)), hibiki::PaddingMode::Auto16x9);
	EXPECT_EQ(hibiki::PaddingModeFromString("auto_16x9"), hibiki::PaddingMode::Auto16x9);
	EXPECT_EQ(hibiki::PaddingCoordModeFromString(hibiki::PaddingCoordModeToString(hibiki::PaddingCoordMode::MarginPreserving)),
		hibiki::PaddingCoordMode::MarginPreserving);
}

TEST(HibikiContextExt, ReverseShutdownHooksAndCanvasGeneration) {
	std::vector<int> order;
	{
		hibiki::ContextExt ext(nullptr);
		EXPECT_EQ(ext.CanvasGeneration(), 1u);

		ext.RegisterShutdownHook([&] { order.push_back(1); });
		ext.RegisterShutdownHook([&] { order.push_back(2); });
		ext.RegisterShutdownHook([&] { order.push_back(3); });

		hibiki::VirtualPaddingSpec spec{ .mode = hibiki::PaddingMode::Auto16x9 };
		ext.SetPaddingSpec(spec);
		EXPECT_EQ(ext.CanvasGeneration(), 2u);
		// Identical spec should not bump generation.
		ext.SetPaddingSpec(spec);
		EXPECT_EQ(ext.CanvasGeneration(), 2u);
	}
	EXPECT_EQ(order, (std::vector<int>{3, 2, 1}));
}

TEST(HibikiProfileIsolation, ResolvesAndMigratesWithoutMutatingLegacy) {
	auto const root = MakeTempDir("profile");
	auto const legacy_user = root / "Roaming" / "Aegisub";
	auto const legacy_cache = root / "Local" / "Aegisub";
	stdfs::create_directories(legacy_user / "catalog");
	{
		std::ofstream f(legacy_user / "config.json");
		f << "{\"App\":{\"Language\":\"zh_CN\"}}";
	}
	{
		std::ofstream f(legacy_user / "catalog" / "Default.sty");
		f << "Style: Default";
	}

	auto [iso_user, iso_cache] = hibiki::ResolveIsolatedProfileDirs(legacy_user, legacy_cache);
	EXPECT_EQ(iso_user.filename().string(), "Aegisub-Hibiki");
	EXPECT_EQ(iso_cache.filename().string(), "Aegisub-Hibiki");

	EXPECT_TRUE(hibiki::MigrateLegacyProfileIfNeeded(legacy_user, iso_user));
	EXPECT_TRUE(stdfs::exists(iso_user / "config.json"));
	EXPECT_TRUE(stdfs::exists(iso_user / "catalog" / "Default.sty"));
	EXPECT_TRUE(stdfs::exists(iso_user / ".hibiki_migrated"));

	// Second call must be a no-op.
	EXPECT_FALSE(hibiki::MigrateLegacyProfileIfNeeded(legacy_user, iso_user));
	// Legacy directory remains untouched.
	EXPECT_TRUE(stdfs::exists(legacy_user / "config.json"));

	std::error_code ec;
	stdfs::remove_all(root, ec);
}

TEST(HibikiProfileIsolation, AppliesToAgiPathAndRespectsBypassFlags) {
	auto const root = MakeTempDir("agipath");
	auto const legacy_user = root / "Roaming" / "Aegisub";
	auto const legacy_cache = root / "Local" / "Aegisub";
	stdfs::create_directories(legacy_user);
	{
		std::ofstream f(legacy_user / "config.json");
		f << "{}";
	}

	// Explicit AEGISUB_USER_DIR or portable mode must bypass isolation.
	{
		agi::Path p;
		p.SetToken("?user", agi::fs::path(legacy_user));
		p.SetToken("?state", agi::fs::path(legacy_user));
		p.SetToken("?cache", agi::fs::path(legacy_cache));
		auto const res = hibiki::InitIsolatedUserProfile(p, /*has_explicit_user_dir=*/true, false);
		EXPECT_FALSE(res.isolated);
		EXPECT_EQ(p.Decode("?user"), agi::fs::path(legacy_user));
	}

	// Normal mode isolates to Aegisub-Hibiki and migrates once.
	{
		agi::Path p;
		p.SetToken("?user", agi::fs::path(legacy_user));
		p.SetToken("?state", agi::fs::path(legacy_user));
		p.SetToken("?cache", agi::fs::path(legacy_cache));
		auto const res = hibiki::InitIsolatedUserProfile(p, false, false);
		EXPECT_TRUE(res.isolated);
		EXPECT_TRUE(res.migrated_from_legacy);
		EXPECT_EQ(p.Decode("?user").filename().string(), "Aegisub-Hibiki");
		EXPECT_EQ(p.Decode("?state").filename().string(), "Aegisub-Hibiki");
		EXPECT_EQ(p.Decode("?cache").filename().string(), "Aegisub-Hibiki");
	}

	std::error_code ec;
	stdfs::remove_all(root, ec);
}

TEST(HibikiOverlayResources, DefaultConfigContainsHibikiNamespace) {
	auto const tmp = MakeTempDir("opts");
	agi::Options opts(agi::fs::path(tmp / "config.json"), GET_DEFAULT_CONFIG(default_config), agi::Options::FLUSH_SKIP);

	EXPECT_TRUE(opts.Get("Hibiki/Profile/Isolated")->GetBool());
	EXPECT_EQ(opts.Get("Hibiki/Video/Padding/Mode")->GetString(), "none");
	EXPECT_EQ(opts.Get("Hibiki/MCP/Port")->GetInt(), 42062);
	EXPECT_FALSE(opts.Get("Hibiki/MCP/Enabled")->GetBool());
	EXPECT_DOUBLE_EQ(opts.Get("Hibiki/Audio/Playback Speed")->GetDouble(), 1.0);

	std::error_code ec;
	stdfs::remove_all(tmp, ec);
}

TEST(HibikiRuntimeCaps, ThirdPartyEnginesCompileAndExecuteCleanly) {
	auto const caps = hibiki::ProbeRuntimeCapabilities();
	EXPECT_FALSE(caps.json_library.empty());
	EXPECT_FALSE(caps.http_library.empty());
	EXPECT_TRUE(caps.has_signalsmith_stretch);
	EXPECT_TRUE(caps.has_pffft);
#ifdef _WIN32
	EXPECT_TRUE(caps.has_win32_media_stack);
	EXPECT_TRUE(caps.ffmpeg_d3d11va);
#endif

	EXPECT_TRUE(hibiki::SelfTestJsonAndHttp());

	double const rms = hibiki::SelfTestAudioStretchRms(1.5f);
	EXPECT_GT(rms, 0.15);
	EXPECT_LT(rms, 0.60);

	double const peak_hz = hibiki::SelfTestSimdFftPeakHz(1024, 48000.0f, 1500.0f);
	// Exact bin 32 * 48000 / 1024 = 1500 Hz
	EXPECT_NEAR(peak_hz, 1500.0, 50.0);
}

TEST(HibikiHdrToneMap, PqBt2020MonotonicRollOffAndSdrConversion) {
	hibiki::VideoColorInfo hdr{};
	hdr.primaries = hibiki::ColorPrimaries::BT2020;
	hdr.transfer = hibiki::ColorTransfer::PQ_ST2084;
	hdr.is_hdr = true;
	hdr.mastering_max_luminance = 1000.0;
	hdr.sdr_target_nits = 203.0;
	hdr.tone_map_mode = hibiki::ToneMapMode::BT2390;

	// PQ signal values: 0.0 (black), ~0.508 (100 nits), ~0.580 (203 nits), ~0.752 (1000 nits)
	auto const c0 = hibiki::ToneMapHdrRgbToSdr(0.0f, 0.0f, 0.0f, hdr);
	auto const c100 = hibiki::ToneMapHdrRgbToSdr(0.508f, 0.508f, 0.508f, hdr);
	auto const c203 = hibiki::ToneMapHdrRgbToSdr(0.580f, 0.580f, 0.580f, hdr);
	auto const c1000 = hibiki::ToneMapHdrRgbToSdr(0.752f, 0.752f, 0.752f, hdr);

	EXPECT_NEAR(c0[0], 0.0f, 1e-4f);
	EXPECT_GT(c100[0], 0.55f);
	EXPECT_LT(c100[0], 0.85f);
	EXPECT_GT(c203[0], c100[0]);
	EXPECT_GT(c1000[0], c203[0]);
	EXPECT_LE(c1000[0], 1.0f);

	// Batch RGBA64LE -> BGRA8 conversion test (2x2 pixels)
	std::vector<uint16_t> rgba64 = {
		0, 0, 0, 65535,
		33292, 33292, 33292, 65535,
		49280, 49280, 49280, 65535,
		65535, 65535, 65535, 65535,
	};
	std::vector<uint8_t> bgra8(2 * 2 * 4, 0);
	hibiki::ConvertRgba64HdrToBgra8Sdr(
		reinterpret_cast<uint8_t const*>(rgba64.data()), 2 * 8,
		bgra8.data(), 2 * 4, 2, 2, false, hdr);

	EXPECT_EQ(bgra8[0], 0);
	EXPECT_EQ(bgra8[3], 255);
	EXPECT_GT(bgra8[4], 150);  // ~100 nits should not look dim/washed-out
	EXPECT_GT(bgra8[8], bgra8[4]);
	EXPECT_GE(bgra8[12], bgra8[8]);
}

TEST(HibikiFramePaddingAndSampler, VirtualLetterboxAndKernelSampling) {
	// 4x2 pure source image: RGB(100, 150, 200)
	std::vector<uint8_t> src(4 * 2 * 4);
	for (size_t i = 0; i < src.size(); i += 4) {
		src[i + 0] = 200; // B
		src[i + 1] = 150; // G
		src[i + 2] = 100; // R
		src[i + 3] = 255;
	}
	// Inject a single hot outlier pixel at (1, 1) to test median resistance
	src[(1 * 4 + 1) * 4 + 0] = 10;
	src[(1 * 4 + 1) * 4 + 1] = 20;
	src[(1 * 4 + 1) * 4 + 2] = 250;

	hibiki::SourceGeometry const geom{ .width = 4, .height = 2 };
	hibiki::VirtualPaddingSpec const spec{ .mode = hibiki::PaddingMode::Custom, .top = 2, .bottom = 2, .left = 1, .right = 1 };
	auto const m = hibiki::ComputeLogicalCanvas(geom, spec);

	std::vector<uint8_t> padded;
	int pw = 0, ph = 0, pp = 0;
	hibiki::ApplyVirtualPaddingBgra8(src.data(), 4, 2, 4 * 4, false, m, padded, pw, ph, pp);
	EXPECT_EQ(pw, 6);
	EXPECT_EQ(ph, 6);
	EXPECT_EQ(pp, 24);

	// Top black bar pixel (2, 0) -> pure opaque black
	auto const bar_col = hibiki::SampleBgra8Pixel(padded.data(), pw, ph, pp, false, 2.5, 0.5, 0);
	EXPECT_TRUE(bar_col.valid);
	EXPECT_EQ(bar_col.r, 0);
	EXPECT_EQ(bar_col.g, 0);
	EXPECT_EQ(bar_col.b, 0);

	// Source pixel at (0, 0) shifted to canvas (1, 2) -> exact RGB(100, 150, 200)
	auto const exact_col = hibiki::SampleBgra8Pixel(padded.data(), pw, ph, pp, false, 1.2, 2.2, 0);
	EXPECT_EQ(exact_col.r, 100);
	EXPECT_EQ(exact_col.g, 150);
	EXPECT_EQ(exact_col.b, 200);

	// 3x3 Median centered on outlier pixel (2, 3) rejects outlier back to clean (100, 150, 200)
	auto const med_col = hibiki::SampleBgra8Pixel(padded.data(), pw, ph, pp, false, 2.1, 3.1, 1, hibiki::SampleKernelMode::Median);
	EXPECT_EQ(med_col.r, 100);
	EXPECT_EQ(med_col.g, 150);
	EXPECT_EQ(med_col.b, 200);
}

TEST(HibikiColorClickSequencer, SingleDoubleAndWxMswSwallowDebt) {
	hibiki::ColorClickSequencer seq;
	int const btn_a = 1;
	int const btn_b = 2;

	// Plain single click: DeferOpen -> timeout -> OpenDialog
	seq.OnPlainPress();
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::DeferOpen);
	EXPECT_TRUE(seq.IsPending());
	EXPECT_EQ(seq.OnWindowExpired(), hibiki::ColorClickAction::OpenDialog);
	EXPECT_FALSE(seq.IsPending());

	// Double click on wxMSW: first click defers, WM_LBUTTONDBLCLK runs pick & sets swallow debt,
	// subsequent native wxEVT_BUTTON release is swallowed cleanly without re-opening dialog.
	seq.OnPlainPress();
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::DeferOpen);
	EXPECT_EQ(seq.OnDoublePress(&btn_a), hibiki::ColorClickAction::RunPick);
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::SwallowEvent);
	EXPECT_EQ(seq.OnWindowExpired(), hibiki::ColorClickAction::None);

	// Double press on a different button does not steal pending cycle
	seq.OnPlainPress();
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::DeferOpen);
	EXPECT_EQ(seq.OnDoublePress(&btn_b), hibiki::ColorClickAction::PassEvent);

	// Rapid second BN_CLICKED on same button without WM_LBUTTONDBLCLK also triggers RunPick
	seq.Reset();
	seq.OnPlainPress();
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::DeferOpen);
	seq.OnPlainPress();
	EXPECT_EQ(seq.OnButtonClick(&btn_a), hibiki::ColorClickAction::RunPick);
	EXPECT_FALSE(seq.IsPending());
}

TEST(HibikiAssHexAlpha, ParsesAndFormatsAllNotations) {
	EXPECT_EQ(hibiki::ParseAssHexAlpha("&H00&"), std::optional<uint8_t>(0x00));
	EXPECT_EQ(hibiki::ParseAssHexAlpha("&H80&"), std::optional<uint8_t>(0x80));
	EXPECT_EQ(hibiki::ParseAssHexAlpha("&hff"), std::optional<uint8_t>(0xFF));
	EXPECT_EQ(hibiki::ParseAssHexAlpha("H4A"), std::optional<uint8_t>(0x4A));
	EXPECT_EQ(hibiki::ParseAssHexAlpha("7F"), std::optional<uint8_t>(0x7F));
	EXPECT_EQ(hibiki::ParseAssHexAlpha("0xC0"), std::optional<uint8_t>(0xC0));
	EXPECT_FALSE(hibiki::ParseAssHexAlpha("XYZ").has_value());
	EXPECT_FALSE(hibiki::ParseAssHexAlpha("&H100&").has_value());
	EXPECT_EQ(hibiki::FormatAssHexAlpha(0x5A), "&H5A&");
}

TEST(HibikiAudioDsp, ChannelMatrixExtracts51FrontCenterAndLrDiff) {
	// 6-channel 5.1 layout: FL=10000, FR=-4000, FC=24000, LFE=8000, SL=2000, SR=-2000
	std::vector<int16_t> interleaved = {
		10000, -4000, 24000, 8000, 2000, -2000,
		10000, -4000, -16000, 0, 0, 0,
	};
	int16_t mono[2]{};
	hibiki::MixInterleavedS16ToMono(interleaved.data(), 6, 2, hibiki::AudioChannelMode::CenterFC, mono);
	EXPECT_NEAR(mono[0], 24000, 2);
	EXPECT_NEAR(mono[1], -16000, 2);

	hibiki::MixInterleavedS16ToMono(interleaved.data(), 6, 2, hibiki::AudioChannelMode::DiffLR, mono);
	// 0.5 * (10000 - (-4000)) = 7000
	EXPECT_NEAR(mono[0], 7000, 2);

	float l[2]{}, r[2]{};
	hibiki::MixInterleavedS16ToStereoFloat(interleaved.data(), 6, 2, hibiki::AudioChannelMode::CenterFC, l, r);
	EXPECT_NEAR(l[0], 24000.0f / 32768.0f, 1e-3f);
	EXPECT_NEAR(r[0], l[0], 1e-6f);
}

TEST(HibikiAudioDsp, StretchAndVocalFilterProduceBoundedFiniteOutput) {
	constexpr int kSR = 48000;
	hibiki::AudioDspProcessor dsp;
	hibiki::AudioDspConfig cfg;
	cfg.playback_speed = 1.5;
	cfg.vocal_filter = hibiki::VocalFilterMode::VocalBandPass;
	cfg.normalize_limiter = true;
	dsp.Configure(kSR, 2, cfg);

	constexpr size_t kIn = 1536;
	constexpr size_t kOut = 1024;
	std::vector<float> in_l(kIn), in_r(kIn);
	for (size_t i = 0; i < kIn; ++i) {
		// 1000 Hz vocal-band carrier + 40 Hz sub-rumble
		double const t = static_cast<double>(i) / kSR;
		float const v = static_cast<float>(0.6 * std::sin(2.0 * std::numbers::pi * 1000.0 * t)
		                                 + 0.4 * std::sin(2.0 * std::numbers::pi * 40.0 * t));
		in_l[i] = in_r[i] = v;
	}

	std::vector<float> out(kOut * 2, 0.0f);
	// Run a few blocks to flush stretcher latency
	double energy = 0.0;
	for (int iter = 0; iter < 6; ++iter) {
		dsp.ProcessBlock(in_l.data(), in_r.data(), kIn, out.data(), kOut);
		for (float s : out) {
			ASSERT_TRUE(std::isfinite(s));
			ASSERT_LE(std::fabs(s), 1.001f);
			energy += static_cast<double>(s) * static_cast<double>(s);
		}
	}
	EXPECT_GT(energy, 10.0);
}

TEST(HibikiSimdFft, PowerPeakAndMonotonicSpectrumScales) {
	constexpr int kN = 1024;
	constexpr double kSR = 48000.0;
	std::vector<int16_t> tone(kN);
	for (int i = 0; i < kN; ++i) {
		// Exact bin 64 -> 3000 Hz
		tone[i] = static_cast<int16_t>(20000.0 * std::sin(2.0 * std::numbers::pi * 3000.0 * i / kSR));
	}
	hibiki::SimdRealFft fft(kN);
	std::vector<float> power(static_cast<size_t>(fft.NumBins()), 0.0f);
	fft.ComputePowerSpectrum(tone.data(), power.data());

	int peak_bin = 0;
	for (int k = 1; k < fft.NumBins(); ++k) {
		if (power[k] > power[peak_bin]) peak_bin = k;
	}
	EXPECT_EQ(peak_bin, 64);

	for (auto scale : {hibiki::SpectrumScale::Linear, hibiki::SpectrumScale::Log, hibiki::SpectrumScale::Mel}) {
		double prev = -1.0;
		for (int i = 0; i <= 10; ++i) {
			double const b = hibiki::MapSpectrumRowToBin(i / 10.0, 512, kSR, scale);
			EXPECT_GE(b, prev);
			prev = b;
		}
	}
	// Mel & Log scales should allocate significantly more vertical space to speech (<4 kHz) than Linear
	double const lin_mid = hibiki::MapSpectrumRowToBin(0.5, 512, kSR, hibiki::SpectrumScale::Linear);
	double const mel_mid = hibiki::MapSpectrumRowToBin(0.5, 512, kSR, hibiki::SpectrumScale::Mel);
	double const log_mid = hibiki::MapSpectrumRowToBin(0.5, 512, kSR, hibiki::SpectrumScale::Log);
	EXPECT_LT(mel_mid, lin_mid);
	EXPECT_LT(log_mid, mel_mid);
}

TEST(HibikiPriorityAudioCache, DecodesHintedViewportBeforeSequentialTail) {
	class SlowSynthAudioProvider final : public agi::AudioProvider {
		void FillBuffer(void *buf, int64_t start, int64_t count) const override {
			std::this_thread::sleep_for(std::chrono::milliseconds(4));
			auto *dst = static_cast<int16_t *>(buf);
			for (int64_t i = 0; i < count; ++i) {
				dst[i] = static_cast<int16_t>((start + i) & 0x7FFF);
			}
		}
	public:
		SlowSynthAudioProvider() {
			channels = 1;
			bytes_per_sample = 2;
			float_samples = false;
			sample_rate = 48000;
			// ~12 blocks of 2 MiB (1M mono int16 frames/block => 12M frames)
			num_sample_frames = 12 * 1048576;
			decoded_sample_frames = num_sample_frames;
		}
	};

	auto cached = hibiki::CreatePriorityRAMAudioProvider(std::make_unique<SlowSynthAudioProvider>());
	int64_t const target_frame = 10 * 1048576 + 1000;
	cached->HintDecodeWindow(target_frame, target_frame + 48000);

	bool ready = false;
	for (int retry = 0; retry < 100; ++retry) {
		if (cached->IsRangeDecoded(target_frame, 4096)) {
			ready = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	EXPECT_TRUE(ready);

	int16_t sample = 0;
	cached->GetAudio(&sample, target_frame, 1);
	EXPECT_EQ(sample, static_cast<int16_t>(target_frame & 0x7FFF));
}

TEST(HibikiSmartTiming, DetectsVocalSpeechBoundsAndSnapsToKeyframe) {
	constexpr int kSR = 48000;
	// 2.0s clip starting at 10000 ms; speech burst between 10600 ms and 11300 ms
	std::vector<int16_t> pcm(kSR * 2, 0);
	for (int i = 0; i < kSR * 2; ++i) {
		int const ms = i * 1000 / kSR;
		// Low background hum throughout
		double v = 80.0 * std::sin(2.0 * std::numbers::pi * 60.0 * i / kSR);
		if (ms >= 600 && ms <= 1300) {
			// Speech-band 700 Hz + 1400 Hz formants
			v += 12000.0 * std::sin(2.0 * std::numbers::pi * 700.0 * i / kSR);
			v += 6000.0 * std::sin(2.0 * std::numbers::pi * 1400.0 * i / kSR);
		}
		pcm[i] = static_cast<int16_t>(std::clamp(v, -32767.0, 32767.0));
	}

	// 1. Raw boundary accuracy with zero lead-in/lead-out
	hibiki::OnsetSnapConfig raw_cfg;
	raw_cfg.lead_in_ms = 0;
	raw_cfg.lead_out_ms = 0;
	auto const raw_res = hibiki::DetectVocalSpeechBounds(pcm.data(), pcm.size(), kSR, 10000, 10500, 11400, raw_cfg);
	EXPECT_TRUE(raw_res.found);
	EXPECT_NEAR(raw_res.onset_ms, 10600, 25);
	EXPECT_NEAR(raw_res.offset_ms, 11300, 25);

	// 2. Default protective lead-in (80ms) and lead-out (220ms)
	auto const res = hibiki::DetectVocalSpeechBounds(pcm.data(), pcm.size(), kSR, 10000, 10500, 11400);
	EXPECT_TRUE(res.found);
	EXPECT_NEAR(res.onset_ms, 10520, 25);
	EXPECT_NEAR(res.offset_ms, 11520, 25);

	std::vector<int> kfs = { 10000, 10520, 11500 };
	EXPECT_EQ(hibiki::SnapToNearestKeyframeMs(10600, kfs, 180), 10520);
	EXPECT_EQ(hibiki::SnapToNearestKeyframeMs(10900, kfs, 180), 10900);
}

TEST(HibikiSceneDetector, SeparatesStaticFrameFromHardCut) {
	constexpr int kW = 160, kH = 90;
	std::vector<uint8_t> y1(kW * kH), u1((kW / 2) * (kH / 2), 120), v1((kW / 2) * (kH / 2), 130);
	std::vector<uint8_t> y_pan(kW * kH);
	std::vector<uint8_t> y_cut(kW * kH);
	std::vector<uint8_t> u_cut((kW / 2) * (kH / 2), 40), v_cut((kW / 2) * (kH / 2), 210);

	// Textured frame + smooth 5px horizontal pan (must stay LOW score thanks to block motion compensation)
	for (int y = 0; y < kH; ++y) {
		for (int x = 0; x < kW; ++x) {
			uint8_t const pat = static_cast<uint8_t>(40 + ((x * 7 + y * 5) % 140));
			y1[y * kW + x] = pat;
			int const sx = std::clamp(x - 5, 0, kW - 1);
			y_pan[y * kW + x] = static_cast<uint8_t>(40 + ((sx * 7 + y * 5) % 140));
			y_cut[y * kW + x] = static_cast<uint8_t>((x > kW / 2) ? 235 : 20);
		}
	}

	auto const f1 = hibiki::ExtractSceneFeaturesYuv420(y1.data(), kW, u1.data(), kW / 2, v1.data(), kW / 2, kW, kH);
	auto const f_pan = hibiki::ExtractSceneFeaturesYuv420(y_pan.data(), kW, u1.data(), kW / 2, v1.data(), kW / 2, kW, kH);
	auto const f_cut = hibiki::ExtractSceneFeaturesYuv420(y_cut.data(), kW, u_cut.data(), kW / 2, v_cut.data(), kW / 2, kW, kH);

	double const pan_score = hibiki::ComputeSceneCutScore(f1, f_pan);
	double const cut_score = hibiki::ComputeSceneCutScore(f1, f_cut);
	EXPECT_LT(pan_score, 0.12);
	EXPECT_GT(cut_score, 0.45);

	// Keyframe v1 file save/load & cache round-trip
	auto const tmp_dir = MakeTempDir("kf_cache");
	auto const kf_path = (tmp_dir / "sample.keyframes.txt").string();
	std::vector<int> const expected = { 0, 48, 125, 390 };
	ASSERT_TRUE(hibiki::SaveKeyframesV1File(kf_path, expected, 23.976));
	auto const loaded = hibiki::LoadKeyframesV1File(kf_path);
	ASSERT_TRUE(loaded.has_value());
	EXPECT_EQ(*loaded, expected);
	std::error_code ec;
	std::filesystem::remove_all(tmp_dir, ec);
}

TEST(HibikiAssTransformSolver, ProjectAndSolveQuadRoundTrip2DAnd3D) {
	hibiki::LocalBounds const bounds = hibiki::MakeLocalBoundsForAlignment(320.0, 90.0, 5);

	// 1. Pure 2D affine with rotation, non-uniform scale & shear
	hibiki::AssTransformParams p2d{};
	p2d.pos = {960.0, 540.0};
	p2d.org = {820.0, 490.0};
	p2d.has_org = true;
	p2d.fscx = 135.0;
	p2d.fscy = 82.0;
	p2d.frz = 27.5;
	p2d.fax = 0.18;
	p2d.align = 5;

	auto const q2d = hibiki::ProjectAssQuad(bounds, p2d, 312.5);
	auto const solved2d = hibiki::SolveAssParamsFromQuad(q2d, bounds, 5, 312.5, hibiki::OrgSolveMode::KeepCustom, p2d.org);
	ASSERT_TRUE(solved2d.has_value());
	EXPECT_NEAR(solved2d->frx, 0.0, 0.05);
	EXPECT_NEAR(solved2d->fry, 0.0, 0.05);
	auto const reproj2d = hibiki::ProjectAssQuad(bounds, *solved2d, 312.5);
	for (int i = 0; i < 4; ++i) {
		EXPECT_NEAR(reproj2d[i].x, q2d[i].x, 0.05);
		EXPECT_NEAR(reproj2d[i].y, q2d[i].y, 0.05);
	}

	// 2. Full 3D perspective (frx, fry, frz, fax) round-trip
	hibiki::AssTransformParams p3d = p2d;
	p3d.frx = 18.0;
	p3d.fry = -22.0;
	p3d.frz = -12.0;
	p3d.fax = 0.05;
	auto const q3d = hibiki::ProjectAssQuad(bounds, p3d, 312.5);
	auto const solved3d = hibiki::SolveAssParamsFromQuad(q3d, bounds, 5, 312.5, hibiki::OrgSolveMode::QuadCenter);
	ASSERT_TRUE(solved3d.has_value());
	auto const reproj3d = hibiki::ProjectAssQuad(bounds, *solved3d, 312.5);
	for (int i = 0; i < 4; ++i) {
		EXPECT_NEAR(reproj3d[i].x, q3d[i].x, 0.1);
		EXPECT_NEAR(reproj3d[i].y, q3d[i].y, 0.1);
	}
}

TEST(HibikiAssTransformSolver, VectorDrawingParseBoundsAndHomographyBake) {
	std::string const line = "{\\an7\\pos(100,200)\\p1}m 0 0 l 100 0 100 50 0 50";
	auto const span = hibiki::FindAssDrawingSpan(line);
	ASSERT_TRUE(span.has_value());
	EXPECT_EQ(span->p_scale, 1);

	auto path = hibiki::ParseAssDrawing(std::string_view(line).substr(span->payload_start, span->payload_len));
	auto const bounds = path.ComputeBounds();
	ASSERT_TRUE(bounds.has_value());
	EXPECT_DOUBLE_EQ(bounds->min_x, 0.0);
	EXPECT_DOUBLE_EQ(bounds->max_x, 100.0);
	EXPECT_DOUBLE_EQ(bounds->max_y, 50.0);

	hibiki::Quad2d const src{{{0.0, 0.0}, {100.0, 0.0}, {100.0, 50.0}, {0.0, 50.0}}};
	hibiki::Quad2d const dst{{{10.0, 5.0}, {210.0, 15.0}, {190.0, 115.0}, {-10.0, 95.0}}};
	auto const H = hibiki::SolveHomography(src, dst);
	ASSERT_TRUE(H.has_value());

	path.TransformInPlace(*H);
	auto const reparsed = hibiki::ParseAssDrawing(path.Serialize(2));
	ASSERT_EQ(reparsed.commands.size(), 2u);
	EXPECT_NEAR(reparsed.commands[0].points[0].x, 10.0, 0.05);
	EXPECT_NEAR(reparsed.commands[0].points[0].y, 5.0, 0.05);
	EXPECT_NEAR(reparsed.commands[1].points[1].x, 190.0, 0.05);
	EXPECT_NEAR(reparsed.commands[1].points[1].y, 115.0, 0.05);
}

TEST(HibikiMochaTracker, ParsesAeTransformAndCornerPinAndRoundTripsExport) {
	// 1. Mocha Pro Corner Pin 4-point clipboard sample
	const char *cp_clip =
		"Adobe After Effects 6.0 Keyframe Data\n\n"
		"\tUnits Per Second\t23.976\n"
		"\tSource Width\t1920\n"
		"\tSource Height\t1080\n"
		"\tSource Pixel Aspect Ratio\t1\n"
		"\tComp Pixel Aspect Ratio\t1\n\n"
		"Effects\tCorner Pin #1\tUpper Left #2\n"
		"\tFrame\tX pixels\tY pixels\n"
		"\t0\t500\t300\n"
		"\t1\t520\t310\n"
		"Effects\tCorner Pin #1\tUpper Right #3\n"
		"\tFrame\tX pixels\tY pixels\n"
		"\t0\t900\t300\n"
		"\t1\t940\t305\n"
		"Effects\tCorner Pin #1\tLower Left #4\n"
		"\tFrame\tX pixels\tY pixels\n"
		"\t0\t500\t500\n"
		"\t1\t510\t520\n"
		"Effects\tCorner Pin #1\tLower Right #5\n"
		"\tFrame\tX pixels\tY pixels\n"
		"\t0\t900\t500\n"
		"\t1\t950\t530\n\n"
		"End of Keyframe Data\n";

	auto const parsed_cp = hibiki::ParseAeKeyframeData(cp_clip);
	ASSERT_TRUE(parsed_cp.has_value());
	EXPECT_TRUE(parsed_cp->HasCornerPin());
	EXPECT_EQ(parsed_cp->corner_pins.size(), 2u);

	hibiki::AssTransformParams base{};
	base.pos = {700.0, 400.0};
	base.align = 5;
	auto const local_b = hibiki::MakeLocalBoundsForAlignment(200.0, 80.0, 5);
	hibiki::MochaApplyOptions opts{};
	opts.frame_offset = 100;
	opts.reference_frame = 0;
	opts.relative_mode = true;

	auto const solved = hibiki::SolveMochaTrackForAss(*parsed_cp, base, local_b, opts);
	ASSERT_EQ(solved.size(), 2u);
	EXPECT_EQ(solved[0].video_frame, 100);
	EXPECT_EQ(solved[1].video_frame, 101);
	EXPECT_TRUE(solved[1].homography.has_value());

	// Frame 1 exported as AE Keyframe Data -> re-parsed cleanly
	std::string const exported = hibiki::ExportAssTrackToAeKeyframeData(solved, 23.976, 1920, 1080, 100);
	auto const reparsed = hibiki::ParseAeKeyframeData(exported);
	ASSERT_TRUE(reparsed.has_value());
	EXPECT_TRUE(reparsed->HasTransform());
	ASSERT_EQ(reparsed->transforms.size(), 2u);
	EXPECT_NEAR(reparsed->transforms.at(1).position->x, solved[1].params.pos.x, 0.01);
	EXPECT_NEAR(reparsed->transforms.at(1).rotation_deg.value(), -solved[1].params.frz, 0.01);
}

TEST(HibikiServiceGateway, McpJsonRpcPermissionsHttpBearerAndMultiInstanceFallback) {
	using json = nlohmann::json;
	auto const state_dir = MakeTempDir("gateway");

	std::atomic<bool> allow_edit{false};
	hibiki::ServiceGateway gw1;
	gw1.SetPermissionProvider([&]() {
		return hibiki::ServicePermissions{allow_edit.load(), false};
	});
	gw1.RegisterTool(
		{"echo_ro", "Read-only echo", R"({"type":"object"})", hibiki::PermissionTier::ReadOnly},
		[](std::string_view args) { return hibiki::ActionResult::Ok(std::string(args)); });
	gw1.RegisterTool(
		{"mutate_sub", "Mutating tool", R"({"type":"object"})", hibiki::PermissionTier::EditSubtitles},
		[](std::string_view) { return hibiki::ActionResult::Ok(R"({"mutated":true})"); });
	gw1.RegisterResource(
		{"hibiki://test/state", "Test State", "Unit test resource", "application/json"},
		[](std::string_view) { return hibiki::ActionResult::Ok(R"({"ready":true})"); });
	gw1.SetBridgeHandler([](std::string_view method, std::string_view path, std::string_view) {
		if (method == "GET" && path == "/bridge/v1/health") {
			return hibiki::ActionResult::Ok(R"({"ok":true,"bridge":"v1"})");
		}
		return hibiki::ActionResult::Fail("not found", 404);
	});

	// 1. Direct JSON-RPC protocol & tiered permission gate
	auto init_resp = gw1.HandleMcpJsonRpc(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
	ASSERT_TRUE(init_resp.has_value());
	auto init_j = json::parse(*init_resp);
	EXPECT_EQ(init_j["result"]["serverInfo"]["name"], "aegisub-hibiki");

	auto ro_resp = gw1.HandleMcpJsonRpc(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"echo_ro","arguments":{"k":42}}})");
	ASSERT_TRUE(ro_resp.has_value());
	EXPECT_FALSE(json::parse(*ro_resp)["result"]["isError"].get<bool>());

	auto denied_resp = gw1.HandleMcpJsonRpc(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"mutate_sub","arguments":{}}})");
	ASSERT_TRUE(denied_resp.has_value());
	EXPECT_TRUE(json::parse(*denied_resp)["result"]["isError"].get<bool>());

	allow_edit.store(true);
	auto allowed_resp = gw1.HandleMcpJsonRpc(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"mutate_sub","arguments":{}}})");
	ASSERT_TRUE(allowed_resp.has_value());
	EXPECT_FALSE(json::parse(*allowed_resp)["result"]["isError"].get<bool>());

	auto res_resp = gw1.HandleMcpJsonRpc(R"({"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"hibiki://test/state"}})");
	ASSERT_TRUE(res_resp.has_value());
	EXPECT_EQ(json::parse(*res_resp)["result"]["contents"][0]["uri"], "hibiki://test/state");

	// 2. Live HTTP server + Bearer auth + multi-instance anti-collision port fallback + Named Pipe RPC
	std::string const token = hibiki::LoadOrCreateBearerToken(state_dir);
	ASSERT_GE(token.size(), 32u);
	ASSERT_TRUE(gw1.Start(state_dir, 42162, token, true, true));
	uint16_t const p1 = gw1.BoundPort();
	ASSERT_GT(p1, 0u);

	hibiki::ServiceGateway gw2;
	ASSERT_TRUE(gw2.Start(state_dir, p1, token, true, true));
	uint16_t const p2 = gw2.BoundPort();
	EXPECT_NE(p1, p2); // Dynamic port fallback prevents multi-instance collision!

	auto live = hibiki::ListLiveInstances(state_dir);
	EXPECT_GE(live.size(), 2u);

	// Unauthorized HTTP call must be rejected with 401
	httplib::Client cli("127.0.0.1", static_cast<int>(p1));
	auto unauth = cli.Get("/bridge/v1/health");
	ASSERT_TRUE(unauth != nullptr);
	EXPECT_EQ(unauth->status, 401);

	// Authorized HTTP calls to /bridge/v1/health & /mcp must succeed
	httplib::Headers hdrs{{"Authorization", "Bearer " + token}};
	auto auth_bridge = cli.Get("/bridge/v1/health", hdrs);
	ASSERT_TRUE(auth_bridge != nullptr);
	EXPECT_EQ(auth_bridge->status, 200);
	EXPECT_TRUE(json::parse(auth_bridge->body)["ok"].get<bool>());

	auto auth_mcp = cli.Post("/mcp", hdrs, R"({"jsonrpc":"2.0","id":9,"method":"tools/list"})", "application/json");
	ASSERT_TRUE(auth_mcp != nullptr);
	EXPECT_EQ(auth_mcp->status, 200);
	EXPECT_EQ(json::parse(auth_mcp->body)["result"]["tools"].size(), 2u);

	// Forward via Windows Named Pipe (or HTTP fallback)
	hibiki::InstanceRecord target_rec{};
	target_rec.port = p1;
	target_rec.pipe_name = gw1.PipeName();
	auto piped = hibiki::ForwardMcpJsonRpcToInstance(target_rec, token, R"({"jsonrpc":"2.0","id":10,"method":"ping"})");
	ASSERT_TRUE(piped.has_value());
	EXPECT_EQ(json::parse(*piped)["id"], 10);

	gw2.Stop();
	gw1.Stop();
	EXPECT_TRUE(hibiki::ListLiveInstances(state_dir).empty());

	std::error_code ec;
	std::filesystem::remove_all(state_dir, ec);
}

TEST(HibikiWarpMesh, CoonsPatchIdentityBendLocateAndInteriorDrag) {
	hibiki::OrientedBox box{};
	box.centre = {500.0, 300.0};
	box.angle_deg = 0.0;
	box.half = {150.0, 50.0};

	hibiki::WarpNet net{};
	hibiki::WarpReset(box, net);

	std::array<hibiki::Vec2d, 16> ctrl{};
	hibiki::WarpControls(net, ctrl);

	// 1. Untouched net must be an exact identity map over the box
	auto const id_map = hibiki::MakeWarpPointMap(box, net);
	for (double x : {350.0, 425.0, 500.0, 650.0}) {
		for (double y : {250.0, 275.0, 300.0, 350.0}) {
			auto const p = id_map({x, y});
			EXPECT_NEAR(p.x, x, 1e-6);
			EXPECT_NEAR(p.y, y, 1e-6);
		}
	}

	// 2. Pull top-edge Bezier tangents downward (Nyaa Arch bend) -> top center dips down while corners stay pinned
	net.tangent[0].y += 60.0;
	net.tangent[1].y += 60.0;
	auto const arch_map = hibiki::MakeWarpPointMap(box, net);
	auto const top_mid = arch_map({500.0, 250.0});
	auto const ul_corner = arch_map({350.0, 250.0});
	EXPECT_NEAR(ul_corner.x, 350.0, 1e-6);
	EXPECT_NEAR(ul_corner.y, 250.0, 1e-6);
	// For cubic Bezier with P0=P3=250, P1=P2=310 at t=0.5: 250 + 0.75 * 60 = 295
	EXPECT_NEAR(top_mid.y, 295.0, 1e-4);

	// 3. WarpLocate finds exact (u, v) on bent surface and WarpDragInside moves middle keeping corners pinned
	hibiki::WarpControls(net, ctrl);
	double lu = 0.0, lv = 0.0;
	ASSERT_TRUE(hibiki::WarpLocate(ctrl, top_mid, 2.0, lu, lv));
	EXPECT_NEAR(lu, 0.5, 0.01);
	EXPECT_NEAR(lv, 0.0, 0.01);

	auto const before_center = hibiki::WarpPoint(ctrl, 0.5, 0.5);
	hibiki::WarpDragInside(net, 0.5, 0.5, {0.0, -30.0});
	hibiki::WarpControls(net, ctrl);
	auto const after_center = hibiki::WarpPoint(ctrl, 0.5, 0.5);
	EXPECT_LT(after_center.y, before_center.y - 10.0);
	EXPECT_NEAR(net.corner[0].y, 250.0, 1e-6);
	EXPECT_NEAR(net.corner[2].y, 350.0, 1e-6);
}

TEST(HibikiWarpMesh, SubdividesStraightLinesAndDeformsRectangularClip) {
	hibiki::OrientedBox box{};
	box.centre = {100.0, 30.0};
	box.half = {100.0, 30.0};
	hibiki::WarpNet net{};
	hibiki::WarpReset(box, net);
	net.tangent[0].y -= 40.0;
	net.tangent[1].y -= 40.0;
	auto const map = hibiki::MakeWarpPointMap(box, net);

	// Long horizontal straight segment should subdivide into smooth curved segments whose midpoint arches upward
	auto const raw_path = hibiki::ParseAssDrawing("m 0 0 l 200 0");
	auto const bent_path = hibiki::MapDrawingPathNonlinear(raw_path, map, true, 10.0);
	ASSERT_EQ(bent_path.commands.size(), 2u);
	EXPECT_GE(bent_path.commands[1].points.size(), 10u);
	auto const& mid_pt = bent_path.commands[1].points[bent_path.commands[1].points.size() / 2];
	EXPECT_LT(mid_pt.y, -20.0);

	// Rectangular \clip(0,0,200,60) must be converted into a curved vector \clip(m ...)
	std::string const line = "{\\pos(100,30)\\clip(0,0,200,60)}test";
	std::string const deformed = hibiki::TransformClipsInAssText(line, map, true, 16.0);
	EXPECT_NE(deformed.find("\\clip(m "), std::string::npos);
	EXPECT_NE(deformed.find("}test"), std::string::npos);
}

TEST(HibikiTextOutline, ExtractsLatinAndCjkGlyphsAndBendsIntoArch) {
#ifdef _WIN32
	hibiki::TextOutlineStyle st{};
	st.font_name = "Arial";
	st.font_size = 64.0;
	st.alignment = 5;

	hibiki::AssTransformParams tf{};
	tf.pos = {960.0, 540.0};
	tf.align = 5;

	auto const res = hibiki::ExtractTextOutlineToScriptSpace("test", st, tf, 312.5);
	ASSERT_TRUE(res.ok);
	EXPECT_FALSE(res.path.Empty());
	EXPECT_GT(res.ink_bounds.Width(), 40.0);
	EXPECT_GT(res.ink_bounds.Height(), 20.0);
	EXPECT_NEAR((res.ink_bounds.min_x + res.ink_bounds.max_x) * 0.5, 960.0, 20.0);

	// Bend the extracted "test" outline into an upward arch and verify vertical shift
	hibiki::OrientedBox box{};
	box.centre = {
		0.5 * (res.ink_bounds.min_x + res.ink_bounds.max_x),
		0.5 * (res.ink_bounds.min_y + res.ink_bounds.max_y),
	};
	box.half = {0.5 * res.ink_bounds.Width(), 0.5 * res.ink_bounds.Height()};
	hibiki::WarpNet net{};
	hibiki::WarpReset(box, net);
	net.tangent[0].y -= 50.0;
	net.tangent[1].y -= 50.0;
	auto const bent = hibiki::MapDrawingPathNonlinear(res.path, hibiki::MakeWarpPointMap(box, net), true, 6.0);
	auto const bent_b = bent.ComputeBounds();
	ASSERT_TRUE(bent_b.has_value());
	EXPECT_LT(bent_b->min_y, res.ink_bounds.min_y - 15.0);
#endif
}

TEST(HibikiHostBridgeManager, DetectsBundledAssetsAndHostMetadata) {
	std::string const assets = hibiki::FindBridgeAssetsDir();
	EXPECT_FALSE(assets.empty());

	auto const hosts = hibiki::DetectAllHosts();
	ASSERT_EQ(hosts.size(), 4u);
	EXPECT_EQ(hosts[0].id, "mocha");
	EXPECT_FALSE(hosts[0].plugin_required);
	EXPECT_EQ(hosts[1].id, "blender");
	EXPECT_TRUE(hosts[1].plugin_required);
	EXPECT_EQ(hosts[2].id, "ae");
	EXPECT_EQ(hosts[3].id, "bae");

	std::string const clip_dir = hibiki::DefaultTrackingClipDir();
	EXPECT_FALSE(clip_dir.empty());
}

TEST(HibikiMochaTracker, TransformProducesExactHomographyForClipSync) {
	hibiki::MochaTrackData data{};
	data.fps = 24.0;
	data.source_width = 1920.0;
	data.source_height = 1080.0;
	data.transforms[0] = {0, std::nullopt, hibiki::Vec2d{500.0, 400.0}, hibiki::Vec2d{100.0, 100.0}, 0.0};
	data.transforms[1] = {1, std::nullopt, hibiki::Vec2d{620.0, 450.0}, hibiki::Vec2d{120.0, 120.0}, 0.0};

	hibiki::AssTransformParams base{};
	base.pos = {500.0, 400.0};
	base.align = 5;
	auto const lb = hibiki::MakeLocalBoundsForAlignment(200.0, 60.0, 5);

	hibiki::MochaApplyOptions opts{};
	opts.frame_offset = 100;
	opts.reference_frame = 0;
	opts.relative_mode = true;
	opts.target_mode = hibiki::TrackTargetMode::TextAndClip;

	auto const solved = hibiki::SolveMochaTrackForAss(data, base, lb, opts);
	ASSERT_EQ(solved.size(), 2u);
	ASSERT_TRUE(solved[1].homography.has_value());
	EXPECT_EQ(solved[1].video_frame, 101);
	EXPECT_NEAR(solved[1].params.pos.x, 620.0, 1e-4);
	EXPECT_NEAR(solved[1].params.pos.y, 450.0, 1e-4);
	EXPECT_NEAR(solved[1].params.fscx, 120.0, 1e-4);

	// Verify homography maps anchor point identically to solved position and transforms \clip cleanly
	bool ok = false;
	auto const mapped = solved[1].homography->Apply({500.0, 400.0}, &ok);
	ASSERT_TRUE(ok);
	EXPECT_NEAR(mapped.x, 620.0, 1e-4);
	EXPECT_NEAR(mapped.y, 450.0, 1e-4);

	auto const H = *solved[1].homography;
	std::string const transformed = hibiki::TransformClipsInAssText(
		"{\\pos(500,400)\\clip(450,380,550,420)}Hello",
		[H](hibiki::Vec2d p) { return H.Apply(p); },
		false,
		8.0);
	EXPECT_NE(transformed.find("\\clip(m "), std::string::npos);
	EXPECT_NE(transformed.find("}Hello"), std::string::npos);
}

TEST(HibikiMochaTracker, AlreadyPaddedTrackDoesNotDoubleOffset) {
	hibiki::VirtualPaddingSpec spec{};
	spec.mode = hibiki::PaddingMode::Auto16x9;
	spec.coord_mode = hibiki::PaddingCoordMode::ExpandedCanvas;
	auto const cm = hibiki::ComputeLogicalCanvas(hibiki::SourceGeometry{1920, 800}, spec);
	ASSERT_EQ(cm.canvas_w, 1920);
	ASSERT_EQ(cm.canvas_h, 1080);
	ASSERT_EQ(cm.pad_top, 140);

	hibiki::AssTransformParams base{};
	base.pos = {960.0, 540.0};
	base.align = 5;
	auto const lb = hibiki::MakeLocalBoundsForAlignment(100.0, 40.0, 5);

	// Case 1: Host tracked a clip that ALREADY has 1920x1080 black bars padded -> must NOT add +140 again!
	hibiki::MochaTrackData padded_track{};
	padded_track.fps = 24.0;
	padded_track.source_width = 1920.0;
	padded_track.source_height = 1080.0;
	padded_track.transforms[0] = {0, std::nullopt, hibiki::Vec2d{960.0, 540.0}, hibiki::Vec2d{100.0, 100.0}, 0.0};

	hibiki::MochaApplyOptions opts{};
	opts.script_res_x = 1920;
	opts.script_res_y = 1080;
	opts.relative_mode = false;
	opts.canvas_metrics = cm;

	auto const s_padded = hibiki::SolveMochaTrackForAss(padded_track, base, lb, opts);
	ASSERT_EQ(s_padded.size(), 1u);
	EXPECT_NEAR(s_padded[0].params.pos.x, 960.0, 1e-4);
	EXPECT_NEAR(s_padded[0].params.pos.y, 540.0, 1e-4);

	// Case 2: Host tracked raw unpadded 1920x800 source -> MUST add +140 top padding!
	hibiki::MochaTrackData raw_track{};
	raw_track.fps = 24.0;
	raw_track.source_width = 1920.0;
	raw_track.source_height = 800.0;
	raw_track.transforms[0] = {0, std::nullopt, hibiki::Vec2d{960.0, 400.0}, hibiki::Vec2d{100.0, 100.0}, 0.0};

	auto const s_raw = hibiki::SolveMochaTrackForAss(raw_track, base, lb, opts);
	ASSERT_EQ(s_raw.size(), 1u);
	EXPECT_NEAR(s_raw[0].params.pos.x, 960.0, 1e-4);
	EXPECT_NEAR(s_raw[0].params.pos.y, 540.0, 1e-4);

	// Case 3: MarginPreserving mode with padded 1920x1080 track -> subtracts 140 to source-origin coords
	auto cm_margin = cm;
	cm_margin.coord_mode = hibiki::PaddingCoordMode::MarginPreserving;
	opts.canvas_metrics = cm_margin;
	opts.script_res_x = 1920;
	opts.script_res_y = 800;
	auto const s_margin = hibiki::SolveMochaTrackForAss(padded_track, base, lb, opts);
	ASSERT_EQ(s_margin.size(), 1u);
	EXPECT_NEAR(s_margin[0].params.pos.x, 960.0, 1e-4);
	EXPECT_NEAR(s_margin[0].params.pos.y, 400.0, 1e-4);
}

TEST(HibikiHostBridge, TrimClipSyncsVirtualPaddingFields) {
	// Even on non-existent input, error path preserves requested padding metadata cleanly
	hibiki::TrimClipRequest req{};
	req.source_video_path = "C:/nonexistent_hibiki_test_video_99999.mkv";
	req.start_frame = 10;
	req.end_frame = 20;
	req.pad_top = 140;
	req.pad_bottom = 140;
	req.target_canvas_w = 1920;
	req.target_canvas_h = 1080;
	auto const res = hibiki::TrimClipForTracking(req);
	EXPECT_FALSE(res.ok);
	EXPECT_EQ(res.frame_count, 11);
}

#ifdef _WIN32
TEST(HibikiVsModPngImport, AutoCropMergeDuplicatesAndEmit1Img) {
	auto const tmp_dir = MakeTempDir("vsmod_png");
	auto const in_dir = tmp_dir / "raw";
	auto const out_dir = tmp_dir / "vsmod_img" / "fx";
	std::filesystem::create_directories(in_dir);

	// Build 8x6 test frames:
	// f0: fully transparent (must be skipped)
	// f1: 2x2 opaque red block at (3,2)..(4,3)
	// f2: identical to f1 (must be merged into f1..f2 single line)
	// f3: 2x2 opaque blue block at (5,1)..(6,2)
	auto write_frame = [&](std::filesystem::path const& path, int bx, int by, uint8_t r, uint8_t b, bool empty) {
		hibiki::DecodedBgraImage img{};
		img.width = 8;
		img.height = 6;
		img.bgra.assign(8 * 6 * 4, 0);
		if (!empty) {
			for (int y = by; y < by + 2; ++y) {
				for (int x = bx; x < bx + 2; ++x) {
					size_t const idx = (static_cast<size_t>(y) * 8 + x) * 4;
					img.bgra[idx + 0] = b;
					img.bgra[idx + 1] = 0;
					img.bgra[idx + 2] = r;
					img.bgra[idx + 3] = 255;
				}
			}
		}
		std::string err;
		ASSERT_TRUE(hibiki::EncodeBgra8RectToPngFile(img, 0, 0, 8, 6, path.string(), &err)) << err;
	};

	write_frame(in_dir / "frame_0000.png", 0, 0, 0, 0, true);
	write_frame(in_dir / "frame_0001.png", 3, 2, 255, 0, false);
	write_frame(in_dir / "frame_0002.png", 3, 2, 255, 0, false);
	write_frame(in_dir / "frame_0003.png", 5, 1, 0, 255, false);

	hibiki::VsModPngImportOptions opts{};
	opts.input_png_dir = in_dir.string();
	opts.output_img_dir = out_dir.string();
	opts.ass_file_dir = tmp_dir.string();
	opts.start_video_frame = 100;
	opts.script_res_x = 8;
	opts.script_res_y = 6;
	opts.auto_crop = true;
	opts.lock_union_bbox = false; // Explicitly exercise per-frame tight crop + dedup path
	opts.merge_duplicates = true;
	opts.use_relative_path = true;

	auto const res = hibiki::BuildVsModPngAssLines(opts);
	ASSERT_TRUE(res.ok) << res.error;
	EXPECT_EQ(res.source_frame_count, 4);
	EXPECT_EQ(res.skipped_empty_frames, 1);
	EXPECT_EQ(res.merged_duplicate_frames, 1);
	ASSERT_EQ(res.lines.size(), 2u);

	// Line 0 spans merged frames 101..102 at pos(-1,-2) (3-4, 2-4 with 4px transparent safety margin),
	// cropped 10x10 PNG (2+8 x 2+8) with y=-2 compensation & relative path
	EXPECT_EQ(res.lines[0].start_video_frame, 101);
	EXPECT_EQ(res.lines[0].end_video_frame, 102);
	EXPECT_NE(res.lines[0].text.find("\\pos(-1,-2)"), std::string::npos);
	EXPECT_NE(res.lines[0].text.find("\\1img(vsmod_img/fx/f_0000.png,0,-2)"), std::string::npos);
	EXPECT_NE(res.lines[0].text.find("m 0 0 l 10 0 10 10 0 10"), std::string::npos);

	// Verify cropped PNG on disk is 10x10 with transparent corner (0,0) and opaque red at (4,4)
	hibiki::DecodedBgraImage cropped{};
	ASSERT_TRUE(hibiki::DecodePngFileToBgra8((out_dir / "f_0000.png").string(), cropped));
	EXPECT_EQ(cropped.width, 10);
	EXPECT_EQ(cropped.height, 10);
	EXPECT_EQ(cropped.bgra[3], 0); // top-left safety padding is fully transparent
	size_t const center_off = (4 * 10 + 4) * 4;
	EXPECT_EQ(cropped.bgra[center_off + 2], 255);
	EXPECT_EQ(cropped.bgra[center_off + 3], 255);

	// Line 1 is frame 103 at pos(1,-3) (5-4, 1-4)
	EXPECT_EQ(res.lines[1].start_video_frame, 103);
	EXPECT_EQ(res.lines[1].end_video_frame, 103);
	EXPECT_NE(res.lines[1].text.find("\\pos(1,-3)"), std::string::npos);
	EXPECT_NE(res.lines[1].text.find("\\1img(vsmod_img/fx/f_0001.png,0,-2)"), std::string::npos);

	std::error_code ec;
	std::filesystem::remove_all(tmp_dir, ec);
}

TEST(HibikiVsModPngImport, LockedUnionBBoxEliminatesSubpixelJitterOn4kTo1080p) {
	auto const tmp_dir = MakeTempDir("vsmod_union_jitter");
	auto const in_dir = tmp_dir / "raw";
	auto const out_union = tmp_dir / "vsmod_img" / "union";
	auto const out_grid = tmp_dir / "vsmod_img" / "grid";
	std::filesystem::create_directories(in_dir);

	// Simulate 4K->1080p (sx=sy=0.5) where Glow/Blur edges jitter by odd 1px increments across frames:
	// Source canvas 40x24 -> PlayRes 20x12
	auto write_rect = [&](std::filesystem::path const& path, int x0, int y0, int w, int h) {
		hibiki::DecodedBgraImage img{};
		img.width = 40;
		img.height = 24;
		img.bgra.assign(40 * 24 * 4, 0);
		for (int y = y0; y < y0 + h; ++y) {
			for (int x = x0; x < x0 + w; ++x) {
				size_t const idx = (static_cast<size_t>(y) * 40 + x) * 4;
				img.bgra[idx + 2] = 255;
				img.bgra[idx + 3] = 255;
			}
		}
		std::string err;
		ASSERT_TRUE(hibiki::EncodeBgra8RectToPngFile(img, 0, 0, 40, 24, path.string(), &err)) << err;
	};

	write_rect(in_dir / "frame_0000.png", 10, 6, 8, 6); // even origin (10,6)..(18,12)
	write_rect(in_dir / "frame_0001.png", 9,  5, 9, 7); // odd 1px glow expansion (9,5)..(18,12)
	write_rect(in_dir / "frame_0002.png", 11, 6, 8, 6); // odd 1px shift (11,6)..(19,12)

	// 1) Locked Union BBox (default): all 3 frames share identical integer \pos and identical PNG dimensions
	hibiki::VsModPngImportOptions opts{};
	opts.input_png_dir = in_dir.string();
	opts.output_img_dir = out_union.string();
	opts.ass_file_dir = tmp_dir.string();
	opts.start_video_frame = 3047;
	opts.script_res_x = 20;
	opts.script_res_y = 12;
	opts.auto_crop = true;
	opts.lock_union_bbox = true;
	opts.merge_duplicates = true;

	auto const res_union = hibiki::BuildVsModPngAssLines(opts);
	ASSERT_TRUE(res_union.ok) << res_union.error;
	ASSERT_EQ(res_union.lines.size(), 3u);
	// Union raw is x:[9..18] (9..19), y:[5..11] (5..12) -> PlayRes floor(4.5)=4..ceil(9.5)=10 (w=6), floor(2.5)=2..ceil(6)=6 (h=4)
	// With 4px safety pad: pos(0,-2) and draw 14x12 across ALL 3 frames identically!
	for (auto const& ln : res_union.lines) {
		EXPECT_TRUE(ln.actor.empty());
		EXPECT_TRUE(ln.effect.empty());
		EXPECT_NE(ln.text.find("\\pos(0,-2)"), std::string::npos) << ln.text;
		EXPECT_NE(ln.text.find("m 0 0 l 14 0 14 12 0 12"), std::string::npos) << ln.text;
		EXPECT_EQ(ln.text.find(".5"), std::string::npos) << "Subpixel .5 pos must never appear: " << ln.text;
	}

	// 2) Grid-snapped per-frame mode (when lock_union_bbox=false): still strictly integer \pos (zero .5)
	opts.output_img_dir = out_grid.string();
	opts.lock_union_bbox = false;
	auto const res_grid = hibiki::BuildVsModPngAssLines(opts);
	ASSERT_TRUE(res_grid.ok) << res_grid.error;
	ASSERT_EQ(res_grid.lines.size(), 3u);
	for (auto const& ln : res_grid.lines) {
		EXPECT_EQ(ln.text.find(".5"), std::string::npos) << "Grid-snapped per-frame pos must be integer: " << ln.text;
	}

	std::error_code ec;
	std::filesystem::remove_all(tmp_dir, ec);
}

TEST(HibikiVsModPngImport, CompositeBakedRgbWithAlphaMaskPreservesMultiplyColors) {
	auto const tmp_dir = MakeTempDir("vsmod_blend_bake");
	auto const rgb_path = tmp_dir / "comp.png";
	auto const alpha_path = tmp_dir / "alpha.png";
	auto const out_path = tmp_dir / "out.png";

	// 4x2 comp frame: bright red background (255,0,0), dark-red multiplied glyph at x=1..2 (120,8,8)
	hibiki::DecodedBgraImage rgb_img{4, 2, std::vector<uint8_t>(4 * 2 * 4, 0)};
	hibiki::DecodedBgraImage alpha_img{4, 2, std::vector<uint8_t>(4 * 2 * 4, 0)};
	for (int y = 0; y < 2; ++y) {
		for (int x = 0; x < 4; ++x) {
			size_t const off = (static_cast<size_t>(y) * 4 + x) * 4;
			bool const in_glyph = (x == 1 || x == 2);
			rgb_img.bgra[off + 0] = in_glyph ? 8 : 0;     // B
			rgb_img.bgra[off + 1] = in_glyph ? 8 : 0;     // G
			rgb_img.bgra[off + 2] = in_glyph ? 120 : 255; // R
			rgb_img.bgra[off + 3] = 255;

			// Footage-hidden alpha render had cyan-grey unblended fill (160,150,150) with alpha 200 on glyph
			if (in_glyph) {
				alpha_img.bgra[off + 0] = 160;
				alpha_img.bgra[off + 1] = 150;
				alpha_img.bgra[off + 2] = 150;
				alpha_img.bgra[off + 3] = 200;
			}
		}
	}
	std::string err;
	ASSERT_TRUE(hibiki::EncodeBgra8RectToPngFile(rgb_img, 0, 0, 4, 2, rgb_path.string(), &err)) << err;
	ASSERT_TRUE(hibiki::EncodeBgra8RectToPngFile(alpha_img, 0, 0, 4, 2, alpha_path.string(), &err)) << err;
	ASSERT_TRUE(hibiki::CompositeBakedRgbWithAlphaMaskPng(rgb_path.string(), alpha_path.string(), out_path.string(), &err)) << err;

	hibiki::DecodedBgraImage out{};
	ASSERT_TRUE(hibiki::DecodePngFileToBgra8(out_path.string(), out, &err)) << err;
	// Background pixel (0,0) must be cleanly zeroed (0,0,0,0)
	EXPECT_EQ(out.bgra[0], 0);
	EXPECT_EQ(out.bgra[1], 0);
	EXPECT_EQ(out.bgra[2], 0);
	EXPECT_EQ(out.bgra[3], 0);
	// Glyph pixel (1,0) must keep dark-red multiplied RGB (120,8,8) with foreground alpha (200)
	EXPECT_EQ(out.bgra[4 + 0], 8);
	EXPECT_EQ(out.bgra[4 + 1], 8);
	EXPECT_EQ(out.bgra[4 + 2], 120);
	EXPECT_EQ(out.bgra[4 + 3], 200);

	std::error_code ec;
	std::filesystem::remove_all(tmp_dir, ec);
}

TEST(HibikiGifExporter, PresetsSamplingAndFfmpegGif89aSmoke) {
	auto const p_compact = hibiki::ResolveGifParams(hibiki::GifQualityPreset::Compact, 1920, 23.976);
	auto const p_high = hibiki::ResolveGifParams(hibiki::GifQualityPreset::High, 1920, 23.976);
	auto const p_ultra = hibiki::ResolveGifParams(hibiki::GifQualityPreset::Ultra, 1920, 23.976);
	auto const p_custom = hibiki::ResolveGifParams(hibiki::GifQualityPreset::Compact, 1920, 23.976, 640, 20);
	EXPECT_EQ(p_compact.max_width, 480);
	EXPECT_EQ(p_compact.max_colors, 128);
	EXPECT_EQ(p_high.max_width, 720);
	EXPECT_EQ(p_ultra.max_width, 960);
	EXPECT_EQ(p_custom.max_width, 640);
	EXPECT_NEAR(p_custom.target_fps, 20.0, 1e-4);

	auto const frames = hibiki::BuildGifSampledFrames(100, 123, 24.0, 12.0);
	ASSERT_GE(frames.size(), 11u);
	ASSERT_LE(frames.size(), 13u);
	EXPECT_EQ(frames.front(), 100);
	for (size_t i = 1; i < frames.size(); ++i) {
		EXPECT_GT(frames[i], frames[i - 1]);
	}

	// End-to-end FFmpeg pipe smoke test (skips gracefully if ffmpeg not in PATH)
	auto const tmp_dir = MakeTempDir("hibiki_gif_smoke");
	auto const gif_path = tmp_dir / "out.gif";
	hibiki::GifExportRequest req{};
	req.output_gif_path = gif_path.string();
	req.source_width = 64;
	req.source_height = 48;
	req.source_fps = 24.0;
	req.preset = hibiki::GifQualityPreset::Compact;
	auto const res = hibiki::EncodeGifFromBgraFrames(
		req, 6,
		[](int idx, std::vector<uint8_t> &buf, std::string &) {
			buf.assign(64 * 48 * 4, 0);
			for (size_t i = 0; i < 64 * 48; ++i) {
				buf[i * 4 + 0] = static_cast<uint8_t>((idx * 40) & 255);
				buf[i * 4 + 1] = 100;
				buf[i * 4 + 2] = static_cast<uint8_t>((255 - idx * 35) & 255);
				// Intentionally pass 0 in byte 3 (like CSRI BGRx frames) to verify bgr0 ignores it cleanly
				buf[i * 4 + 3] = 0;
			}
			return true;
		});
	if (res.error.find("FFmpeg executable not found") == std::string::npos) {
		ASSERT_TRUE(res.ok) << res.error;
		EXPECT_EQ(res.exported_frames, 6);
		EXPECT_GT(res.file_size_bytes, 100u);
		std::ifstream ifs(gif_path, std::ios::binary);
		char hdr[6]{};
		ifs.read(hdr, 6);
		EXPECT_EQ(std::string(hdr, 6), "GIF89a");
	}

	std::error_code ec;
	std::filesystem::remove_all(tmp_dir, ec);
}
#endif

} // namespace

int main(int argc, char **argv) {
	agi::dispatch::Init([](agi::dispatch::Thunk) { });
	agi::util::InitLocale();
	agi::log::log = new agi::log::LogSink;
	::testing::InitGoogleTest(&argc, argv);
	int const ret = RUN_ALL_TESTS();
	delete agi::log::log;
	agi::log::log = nullptr;
	return ret;
}
