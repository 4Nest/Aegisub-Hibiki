// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file timing_commands.cpp
/// @brief M2 Audio monitoring, pitch-preserving playback speed, vocal filters, and spectrum commands.

#include "hibiki/commands.h"
#include "hibiki/scene_detector.h"

#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "dialog_progress.h"
#include "frame_main.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"

#include <libaegisub/exception.h>
#include <libaegisub/log.h>
#include <libaegisub/path.h>

#include <wx/msgdlg.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>

namespace hibiki {
namespace {

// ---------------------------------------------------------------------------
// 1. Audio Playback Speed (0.5x - 2.0x pitch-preserving via Signalsmith Stretch)
// ---------------------------------------------------------------------------

struct AudioSpeedPresetCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)
	virtual double TargetSpeed() const = 0;

	bool IsActive(const agi::Context *) override {
		return std::fabs(OPT_GET("Hibiki/Audio/Playback Speed")->GetDouble() - TargetSpeed()) < 0.03;
	}

	void operator()(agi::Context *) override {
		OPT_SET("Hibiki/Audio/Playback Speed")->SetDouble(TargetSpeed());
	}
};

#define DEFINE_SPEED_CMD(CLS, NAME, MENU, VAL) \
struct CLS final : public AudioSpeedPresetCommand { \
	CMD_NAME(NAME) \
	STR_MENU(MENU) \
	STR_DISP(MENU) \
	STR_HELP("Set pitch-preserving audio playback speed") \
	double TargetSpeed() const override { return VAL; } \
};

DEFINE_SPEED_CMD(hibiki_speed_050, "hibiki/audio/speed/050", "0.50x", 0.50)
DEFINE_SPEED_CMD(hibiki_speed_075, "hibiki/audio/speed/075", "0.75x", 0.75)
DEFINE_SPEED_CMD(hibiki_speed_100, "hibiki/audio/speed/100", "1.00x (Normal)", 1.00)
DEFINE_SPEED_CMD(hibiki_speed_125, "hibiki/audio/speed/125", "1.25x", 1.25)
DEFINE_SPEED_CMD(hibiki_speed_150, "hibiki/audio/speed/150", "1.50x", 1.50)
DEFINE_SPEED_CMD(hibiki_speed_175, "hibiki/audio/speed/175", "1.75x", 1.75)
DEFINE_SPEED_CMD(hibiki_speed_200, "hibiki/audio/speed/200", "2.00x", 2.00)

struct hibiki_speed_step_up final : public cmd::Command {
	CMD_NAME("hibiki/audio/speed/up")
	STR_MENU("Increase Speed (+0.25x)")
	STR_DISP("Increase Audio Speed")
	STR_HELP("Increase pitch-preserving playback speed by 0.25x (up to 2.0x)")
	void operator()(agi::Context *) override {
		double const cur = OPT_GET("Hibiki/Audio/Playback Speed")->GetDouble();
		OPT_SET("Hibiki/Audio/Playback Speed")->SetDouble(std::clamp(cur + 0.25, 0.5, 2.0));
	}
};

struct hibiki_speed_step_down final : public cmd::Command {
	CMD_NAME("hibiki/audio/speed/down")
	STR_MENU("Decrease Speed (-0.25x)")
	STR_DISP("Decrease Audio Speed")
	STR_HELP("Decrease pitch-preserving playback speed by 0.25x (down to 0.5x)")
	void operator()(agi::Context *) override {
		double const cur = OPT_GET("Hibiki/Audio/Playback Speed")->GetDouble();
		OPT_SET("Hibiki/Audio/Playback Speed")->SetDouble(std::clamp(cur - 0.25, 0.5, 2.0));
	}
};

// ---------------------------------------------------------------------------
// 2. Multi-channel Monitoring Matrix (Dual-View Tap: purifies playback + spectrum)
// ---------------------------------------------------------------------------

struct ChannelModeCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)
	virtual const char *ModeKey() const = 0;

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Audio/Channel Mode")->GetString() == ModeKey();
	}

	void operator()(agi::Context *) override {
		OPT_SET("Hibiki/Audio/Channel Mode")->SetString(ModeKey());
	}
};

struct hibiki_ch_stereo final : public ChannelModeCommand {
	CMD_NAME("hibiki/audio/channel/stereo")
	STR_MENU("&Stereo Downmix")
	STR_DISP("Channel: Stereo Downmix")
	STR_HELP("Standard stereo / ITU 5.1 downmix")
	const char *ModeKey() const override { return "stereo"; }
};

struct hibiki_ch_fc final : public ChannelModeCommand {
	CMD_NAME("hibiki/audio/channel/center_fc")
	STR_MENU("5.1 &Center Channel Only (FC Dialogue)")
	STR_DISP("Channel: Center FC Only")
	STR_HELP("Isolate 5.1/7.1 front center dialogue channel in both playback and spectrogram")
	const char *ModeKey() const override { return "center_fc"; }
};

struct hibiki_ch_diff final : public ChannelModeCommand {
	CMD_NAME("hibiki/audio/channel/diff_lr")
	STR_MENU("L - R &Difference (Side / Vocal Cancel)")
	STR_DISP("Channel: L-R Diff")
	STR_HELP("Monitor L-R difference signal in playback and spectrogram")
	const char *ModeKey() const override { return "diff_lr"; }
};

struct hibiki_ch_left final : public ChannelModeCommand {
	CMD_NAME("hibiki/audio/channel/left")
	STR_MENU("&Left Channel Only")
	STR_DISP("Channel: Left Only")
	STR_HELP("Monitor left channel only")
	const char *ModeKey() const override { return "left"; }
};

struct hibiki_ch_right final : public ChannelModeCommand {
	CMD_NAME("hibiki/audio/channel/right")
	STR_MENU("&Right Channel Only")
	STR_DISP("Channel: Right Only")
	STR_HELP("Monitor right channel only")
	const char *ModeKey() const override { return "right"; }
};

// ---------------------------------------------------------------------------
// 3. Vocal Filters, Spectrum Scale (Linear/Log/Mel) & Waveform Overlay
// ---------------------------------------------------------------------------

struct VocalFilterCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)
	virtual int FilterId() const = 0;

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Audio/Vocal Filter Mode")->GetInt() == FilterId();
	}

	void operator()(agi::Context *) override {
		OPT_SET("Hibiki/Audio/Vocal Filter Mode")->SetInt(FilterId());
		OPT_SET("Hibiki/Audio/Vocal Filter")->SetBool(FilterId() == 2);
	}
};

struct hibiki_filter_off final : public VocalFilterCommand {
	CMD_NAME("hibiki/audio/filter/off")
	STR_MENU("Filter: &Off")
	STR_DISP("Vocal Filter: Off")
	STR_HELP("Disable audio monitoring filter")
	int FilterId() const override { return 0; }
};

struct hibiki_filter_hp80 final : public VocalFilterCommand {
	CMD_NAME("hibiki/audio/filter/hp80")
	STR_MENU("Filter: &High-Pass 80 Hz (De-rumble)")
	STR_DISP("Vocal Filter: High-Pass 80 Hz")
	STR_HELP("Cut low-frequency rumble below 80 Hz during playback")
	int FilterId() const override { return 1; }
};

struct hibiki_filter_vocal final : public VocalFilterCommand {
	CMD_NAME("hibiki/audio/filter/vocal")
	STR_MENU("Filter: &Vocal Band-Pass (300 Hz - 3.4 kHz)")
	STR_DISP("Vocal Filter: Vocal Band-Pass")
	STR_HELP("Isolate speech frequencies with soft peak limiting for noisy BGM timing")
	int FilterId() const override { return 2; }
};

struct SpectrumScaleCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)
	virtual const char *ScaleKey() const = 0;

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Audio/Spectrum Scale")->GetString() == ScaleKey();
	}

	void operator()(agi::Context *) override {
		OPT_SET("Hibiki/Audio/Spectrum Scale")->SetString(ScaleKey());
	}
};

struct hibiki_spec_linear final : public SpectrumScaleCommand {
	CMD_NAME("hibiki/audio/spectrum/scale/linear")
	STR_MENU("Spectrum Scale: &Linear")
	STR_DISP("Spectrum Scale: Linear")
	STR_HELP("Use linear frequency axis for spectrogram")
	const char *ScaleKey() const override { return "linear"; }
};

struct hibiki_spec_log final : public SpectrumScaleCommand {
	CMD_NAME("hibiki/audio/spectrum/scale/log")
	STR_MENU("Spectrum Scale: L&ogarithmic")
	STR_DISP("Spectrum Scale: Log")
	STR_HELP("Use logarithmic frequency axis for spectrogram")
	const char *ScaleKey() const override { return "log"; }
};

struct hibiki_spec_mel final : public SpectrumScaleCommand {
	CMD_NAME("hibiki/audio/spectrum/scale/mel")
	STR_MENU("Spectrum Scale: &Mel (Perceptual Speech)")
	STR_DISP("Spectrum Scale: Mel")
	STR_HELP("Use perceptual Mel scale optimized for human speech formants")
	const char *ScaleKey() const override { return "mel"; }
};

struct hibiki_waveform_overlay final : public cmd::Command {
	CMD_NAME("hibiki/audio/waveform_overlay/toggle")
	STR_MENU("&Waveform Overlay on Spectrum")
	STR_DISP("Toggle Waveform Overlay")
	STR_HELP("Draw semi-transparent peak waveform envelope directly over the spectrogram")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Audio/Waveform Overlay")->GetBool();
	}

	void operator()(agi::Context *) override {
		auto *opt = OPT_SET("Hibiki/Audio/Waveform Overlay");
		opt->SetBool(!opt->GetBool());
	}
};

// ---------------------------------------------------------------------------
// 4. High-Precision Dual-Engine Scene-Cut Keyframe Generator
// ---------------------------------------------------------------------------

struct hibiki_generate_keyframes final : public cmd::Command {
	CMD_NAME("hibiki/video/generate_keyframes")
	STR_MENU("Generate Scene-Cut &Keyframes")
	STR_DISP("Generate Scene-Cut Keyframes")
	STR_HELP("Detect accurate scene-cut keyframes using TransNetV2 AI or Built-in WWXD+MC (configurable in Preferences -> Video)")
	CMD_TYPE(COMMAND_VALIDATE)

	bool Validate(const agi::Context *c) override {
		return c && c->project && c->project->VideoProvider() != nullptr
			&& !c->project->VideoName().empty()
			&& c->project->VideoName().string()[0] != '?';
	}

	void operator()(agi::Context *c) override {
		if (!Validate(c)) return;

		std::string const video_path = c->project->VideoName().string();
		std::string const cache_dir = c->path ? c->path->Decode("?cache").string() : std::string{};
		std::string const data_dir = c->path ? c->path->Decode("?data").string() : std::string{};

		SceneDetectConfig cfg{};
		int const eng_i = std::clamp<int>(static_cast<int>(OPT_GET("Hibiki/Video/Keyframes/Engine")->GetInt()), 0, 2);
		int const sens_i = std::clamp<int>(static_cast<int>(OPT_GET("Hibiki/Video/Keyframes/Sensitivity")->GetInt()), 0, 2);
		cfg.engine = static_cast<KeyframeEngine>(eng_i);
		cfg.sensitivity = static_cast<KeyframeSensitivity>(sens_i);
		cfg.python_path = OPT_GET("Hibiki/Video/Keyframes/Python Path")->GetString();
		cfg.weights_path = OPT_GET("Hibiki/Video/Keyframes/TransNetV2 Weights")->GetString();
		cfg.script_search_dir = data_dir;
		if (!cache_dir.empty()) {
			cfg.model_cache_dir = (std::filesystem::path(cache_dir) / "models").string();
		}

		auto format_stage = [](std::string const& raw) -> std::string {
			if (raw.empty()) return {};
			// Extract optional trailing "|fps=1234"
			std::string base = raw;
			int fps_val = 0;
			if (auto pos = base.rfind("|fps="); pos != std::string::npos) {
				fps_val = std::atoi(base.c_str() + pos + 5);
				base.erase(pos);
			}

			wxString label;
			if (base == "downloading_weights") {
				label = _("Downloading TransNetV2 weights...");
			} else if (base.rfind("loading_model", 0) == 0) {
				std::string dev = (base.size() > 14 && base[13] == '|') ? base.substr(14) : "CUDA";
				label = wxString::Format(_("Loading TransNetV2 model (%s)..."), to_wx(dev));
			} else if (base.rfind("running", 0) == 0) {
				// running|<DEVICE>|<BACKEND>
				std::string detail = "CUDA";
				if (auto p1 = base.find('|'); p1 != std::string::npos) {
					std::string rest = base.substr(p1 + 1);
					if (auto p2 = rest.find('|'); p2 != std::string::npos) {
						detail = rest.substr(p2 + 1);
					} else if (!rest.empty()) {
						detail = rest;
					}
				}
				if (fps_val > 0) {
					label = wxString::Format(_("TransNetV2 AI (%s) - %d fps"), to_wx(detail), fps_val);
				} else {
					label = wxString::Format(_("TransNetV2 AI (%s)..."), to_wx(detail));
				}
			} else if (base == "wwxd" || base == "WWXD+MC") {
				if (fps_val > 0) {
					label = wxString::Format(_("Built-in WWXD+MC - %d fps"), fps_val);
				} else {
					label = _("Built-in WWXD+MC");
				}
			} else {
				label = to_wx(base);
			}
			return from_wx(label);
		};

		auto const t0 = std::chrono::steady_clock::now();
		SceneDetectResult res{};
		bool user_cancelled = false;
		DialogProgress progress(c->parent, _("Generating Scene-Cut Keyframes"), _("Initializing detector..."));
		try {
			progress.Run([&](agi::ProgressSink *ps) {
				res = DetectSceneCutsDualEngine(video_path, cfg, [&](int cur, int tot, std::string const& stage) -> bool {
					if (ps->IsCancelled()) return false;
					if (!stage.empty()) {
						ps->SetMessage(format_stage(stage));
					}
					if (cur >= 0 && tot > 0) {
						ps->SetProgress(cur, tot);
					} else if (cur < 0 && !stage.empty()) {
						ps->SetIndeterminate();
					}
					return true;
				});
			});
		}
		catch (agi::UserCancelException const&) {
			user_cancelled = true;
		}

		if (user_cancelled || res.cancelled) return;
		if (res.used_fallback && !res.status_message.empty()) {
			LOG_W("hibiki/keyframes") << "TransNetV2 fallback to WWXD+MC: " << res.status_message;
		}
		if (res.keyframes.empty()) {
			wxMessageBox(
				_("Failed to generate keyframes: ") + to_wx(res.status_message),
				_("Generate Scene-Cut Keyframes"),
				wxOK | wxICON_WARNING,
				c->parent);
			return;
		}

		double const elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		double const fps = c->project->Timecodes().IsLoaded() ? c->project->Timecodes().FPS() : 0.0;

		c->project->SetKeyframes(res.keyframes);

		// Persist to local cache for instant reload next time
		if (!cache_dir.empty()) {
			std::string const cache_file = GetKeyframeCachePath(cache_dir, video_path, res.used_engine, cfg.sensitivity);
			SaveKeyframesV1File(cache_file, res.keyframes, fps);
		}

		// Optionally save standard sidecar .keyframes.txt next to video
		if (OPT_GET("Hibiki/Video/Keyframes/Save Sidecar")->GetBool()) {
			std::filesystem::path side = c->project->VideoName();
			side.replace_extension(".keyframes.txt");
			SaveKeyframesV1File(side.string(), res.keyframes, fps);
		}

		wxString const eng_label = (res.used_engine == KeyframeEngine::TransNetV2)
			? _("TransNetV2 AI")
			: (res.used_fallback ? _("Built-in WWXD+MC (fallback)") : _("Built-in WWXD+MC"));

		wxString const msg = wxString::Format(
			_("Generated %zu keyframes via %s in %.1fs."),
			res.keyframes.size(), eng_label, elapsed_s);
		LOG_I("hibiki/keyframes") << from_wx(msg);
		if (c->frame) {
			c->frame->StatusTimeout(msg, 12000);
		}
	}
};

} // namespace

void InitAudioAndTimingCommands() {
	cmd::reg(std::make_unique<hibiki_speed_050>());
	cmd::reg(std::make_unique<hibiki_speed_075>());
	cmd::reg(std::make_unique<hibiki_speed_100>());
	cmd::reg(std::make_unique<hibiki_speed_125>());
	cmd::reg(std::make_unique<hibiki_speed_150>());
	cmd::reg(std::make_unique<hibiki_speed_175>());
	cmd::reg(std::make_unique<hibiki_speed_200>());
	cmd::reg(std::make_unique<hibiki_speed_step_up>());
	cmd::reg(std::make_unique<hibiki_speed_step_down>());

	cmd::reg(std::make_unique<hibiki_ch_stereo>());
	cmd::reg(std::make_unique<hibiki_ch_fc>());
	cmd::reg(std::make_unique<hibiki_ch_diff>());
	cmd::reg(std::make_unique<hibiki_ch_left>());
	cmd::reg(std::make_unique<hibiki_ch_right>());

	cmd::reg(std::make_unique<hibiki_filter_off>());
	cmd::reg(std::make_unique<hibiki_filter_hp80>());
	cmd::reg(std::make_unique<hibiki_filter_vocal>());

	cmd::reg(std::make_unique<hibiki_spec_linear>());
	cmd::reg(std::make_unique<hibiki_spec_log>());
	cmd::reg(std::make_unique<hibiki_spec_mel>());
	cmd::reg(std::make_unique<hibiki_waveform_overlay>());
	cmd::reg(std::make_unique<hibiki_generate_keyframes>());
}

} // namespace hibiki
