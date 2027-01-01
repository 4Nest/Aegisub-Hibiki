// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file host_bridge_manager.h
/// @brief Unified external VFX host auto-discovery (Mocha Pro, Blender, After Effects, BAE),
///        one-click host plugin installer, frame-accurate all-intra FFmpeg clip trimmer,
///        and automated host launcher with preloaded clip & frame-offset sync.

#pragma once

#include <string>
#include <vector>

namespace hibiki {

enum class HostKind : int {
	MochaPro = 0,
	Blender = 1,
	AfterEffects = 2,
	BetterAfterEffects = 3,
};

struct HostInfo {
	HostKind kind = HostKind::MochaPro;
	std::string id;              ///< "mocha" | "blender" | "ae" | "bae"
	std::string executable_path; ///< Full path to executable, empty if not found
	std::string detected_name;   ///< Friendly detected name/version (e.g. "Mocha Pro 2026.5")
	bool plugin_required = false;
	bool plugin_installed = false;
	std::string plugin_target_dir;
};

struct TrimClipRequest {
	std::string source_video_path;
	int start_frame = 0;
	int end_frame = 0;
	double start_sec = 0.0;
	double fps = 23.976;
	int pad_left = 0;
	int pad_top = 0;
	int pad_right = 0;
	int pad_bottom = 0;
	int target_canvas_w = 0;
	int target_canvas_h = 0;
	std::string ffmpeg_path;
	std::string output_dir; ///< Optional; defaults to %TEMP%/Aegisub-Hibiki/clips
};

struct TrimClipResult {
	bool ok = false;
	std::string clip_path;
	int start_frame = 0;
	int end_frame = 0;
	int frame_count = 0;
	double fps = 23.976;
	int pad_left = 0;
	int pad_top = 0;
	int pad_right = 0;
	int pad_bottom = 0;
	int padded_width = 0;
	int padded_height = 0;
	std::string error;
};

struct ActionStatus {
	bool ok = false;
	std::string message;
};

/// Detect FFmpeg executable path (override -> PATH -> common Windows locations).
std::string DetectFfmpegPath(std::string const& override_path = {});

/// Detect a specific VFX host executable, friendly version name, and plugin install status.
HostInfo DetectHost(HostKind kind, std::string const& override_path = {});

/// Detect all supported external VFX hosts.
std::vector<HostInfo> DetectAllHosts(
	std::string const& mocha_override = {},
	std::string const& blender_override = {},
	std::string const& ae_override = {},
	std::string const& bae_override = {});

/// Locate the bundled tools/hibiki-bridges directory next to the executable or workspace.
std::string FindBridgeAssetsDir();

/// Install (or update) the Hibiki bridge plugin/panel for Blender, AE, or BAE.
/// For Blender, installs into all discovered %APPDATA%/Blender Foundation/Blender/<ver>/scripts/addons
/// directories and attempts headless addon enable if blender.exe is present.
ActionStatus InstallHostPlugin(HostKind kind, HostInfo const& info);

/// Trim a frame-accurate, all-intra (I-frame only) tracking clip via FFmpeg.
/// Safe to run on a worker thread (no wxWidgets UI calls).
TrimClipResult TrimClipForTracking(TrimClipRequest const& req);

/// Launch the target VFX host with the trimmed clip preloaded (and for Blender/AE,
/// auto-generated startup script configuring clip editor / comp & frame offset).
ActionStatus LaunchHostWithClip(
	HostInfo const& info,
	TrimClipResult const& clip,
	int bridge_port = 42062);

/// Default directory for trimmed tracking clips.
std::string DefaultTrackingClipDir();

/// Default directory for BAE rendered transparent PNG sequences.
std::string DefaultBaeRenderOutputDir();

struct BaePngPullRequest {
	std::string bae_executable_path;
	bool hide_background_footage = true; ///< Automatically hide footage layers on cloned snapshot for clean Alpha
	int fallback_start_frame = 0;        ///< Used if comp name doesn't contain Hibiki_f<start>_<end>
	std::string output_root_dir;         ///< Optional; defaults to DefaultBaeRenderOutputDir()
};

struct BaePngPullResult {
	bool ok = false;
	std::string comp_name;
	std::string png_dir;
	std::vector<std::string> frame_files;
	int start_video_frame = 0;
	int width = 1920;
	int height = 1080;
	double fps = 23.976023976;
	std::string error;
};

/// Snapshot the currently open BAE project (without modifying or saving the user's open project),
/// hide background footage on the snapshot, and headless-render straight-alpha RGBA PNG sequence via BAE GPU.
/// Safe to run on a worker thread.
BaePngPullResult PullBaePngSequence(BaePngPullRequest const& req);

} // namespace hibiki
