// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file profile_isolation.h
/// @brief Isolates Hibiki user/cache directories from other installed Aegisub forks,
///        with lossless one-way first-run migration.

#pragma once

#include <filesystem>
#include <utility>

namespace agi { class Path; }

namespace hibiki {

struct ProfileIsolationResult {
	bool isolated = false;
	bool migrated_from_legacy = false;
	std::filesystem::path user_dir;
	std::filesystem::path cache_dir;
};

/// Compute isolated user & cache directories by replacing trailing "Aegisub"/"aegisub" with "Aegisub-Hibiki".
std::pair<std::filesystem::path, std::filesystem::path> ResolveIsolatedProfileDirs(
	std::filesystem::path const& legacy_user,
	std::filesystem::path const& legacy_cache);

/// One-way non-destructive copy of legacy profile files (config/hotkey/mru/catalog/automation)
/// into hibiki_user on first launch. Never modifies or deletes anything in legacy_user.
bool MigrateLegacyProfileIfNeeded(
	std::filesystem::path const& legacy_user,
	std::filesystem::path const& hibiki_user);

/// Apply Hibiki profile isolation to agi::Path unless bypassed by AEGISUB_USER_DIR,
/// portable mode, build flag, or AEGISUB_HIBIKI_NO_ISOLATE=1.
ProfileIsolationResult InitIsolatedUserProfile(
	agi::Path &path_manager,
	bool has_explicit_user_dir,
	bool is_portable_mode);

} // namespace hibiki
