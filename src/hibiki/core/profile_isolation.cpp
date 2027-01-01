// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/profile_isolation.h"

#include <libaegisub/log.h>
#include <libaegisub/path.h>
#include <libaegisub/util.h>

#include <array>
#include <fstream>
#include <string>
#include <system_error>

namespace hibiki {

namespace {

namespace stdfs = std::filesystem;

stdfs::path MapToHibikiDir(stdfs::path const& p) {
	if (p.empty()) return p;
	auto normalized = p.lexically_normal();
	if (normalized.filename().empty() && normalized.has_parent_path()) {
		normalized = normalized.parent_path();
	}
	auto const leaf = normalized.filename().string();
	if (leaf == "Aegisub" || leaf == "aegisub") {
		return normalized.parent_path() / (leaf == "aegisub" ? "aegisub-hibiki" : "Aegisub-Hibiki");
	}
	if (leaf == ".aegisub") {
		return normalized.parent_path() / ".aegisub-hibiki";
	}
	if (leaf == "Aegisub-Hibiki" || leaf == "aegisub-hibiki" || leaf == ".aegisub-hibiki") {
		return normalized;
	}
	return normalized / "Hibiki";
}

bool IsIsolationDisabledByEnv() {
	auto val = agi::util::GetEnv("AEGISUB_HIBIKI_NO_ISOLATE");
	return val && (*val == "1" || *val == "true" || *val == "TRUE");
}

} // namespace

std::pair<stdfs::path, stdfs::path> ResolveIsolatedProfileDirs(
	stdfs::path const& legacy_user,
	stdfs::path const& legacy_cache)
{
	return { MapToHibikiDir(legacy_user), MapToHibikiDir(legacy_cache) };
}

bool MigrateLegacyProfileIfNeeded(stdfs::path const& legacy_user, stdfs::path const& hibiki_user) {
	std::error_code ec;
	if (legacy_user.empty() || hibiki_user.empty() || legacy_user == hibiki_user) {
		return false;
	}

	auto const marker = hibiki_user / ".hibiki_migrated";
	auto const target_config = hibiki_user / "config.json";
	if (stdfs::exists(marker, ec) || stdfs::exists(target_config, ec)) {
		return false;
	}

	if (!stdfs::exists(legacy_user, ec) || !stdfs::is_directory(legacy_user, ec)) {
		return false;
	}

	stdfs::create_directories(hibiki_user, ec);
	if (ec) return false;

	bool copied_any = false;
	constexpr std::array<char const*, 4> kFiles = {
		"config.json",
		"hotkey.json",
		"mru.json",
		"autosave.json",
	};
	for (auto const* fname : kFiles) {
		auto const src = legacy_user / fname;
		auto const dst = hibiki_user / fname;
		if (stdfs::is_regular_file(src, ec) && !stdfs::exists(dst, ec)) {
			stdfs::copy_file(src, dst, stdfs::copy_options::skip_existing, ec);
			if (!ec) copied_any = true;
		}
	}

	constexpr std::array<char const*, 3> kDirs = {
		"catalog",
		"automation",
		"dictionaries",
	};
	for (auto const* dname : kDirs) {
		auto const src = legacy_user / dname;
		auto const dst = hibiki_user / dname;
		if (stdfs::is_directory(src, ec) && !stdfs::exists(dst, ec)) {
			stdfs::copy(src, dst,
				stdfs::copy_options::recursive | stdfs::copy_options::skip_existing, ec);
			if (!ec) copied_any = true;
		}
	}

	// Write one-shot migration marker regardless of whether every optional file existed.
	std::ofstream ofs(marker, std::ios::binary | std::ios::trunc);
	if (ofs) {
		ofs << "migrated_from=" << legacy_user.string() << "\n";
	}
	return copied_any;
}

ProfileIsolationResult InitIsolatedUserProfile(
	agi::Path &path_manager,
	bool has_explicit_user_dir,
	bool is_portable_mode)
{
	ProfileIsolationResult result;
	stdfs::path const legacy_user = path_manager.Decode("?user");
	stdfs::path const legacy_cache = path_manager.Decode("?cache");
	result.user_dir = legacy_user;
	result.cache_dir = legacy_cache;

#ifdef WITH_HIBIKI_PROFILE_ISOLATION
	constexpr bool kBuildEnabled = (WITH_HIBIKI_PROFILE_ISOLATION != 0);
#else
	constexpr bool kBuildEnabled = true;
#endif

	if (!kBuildEnabled || has_explicit_user_dir || is_portable_mode || IsIsolationDisabledByEnv()) {
		return result;
	}

	auto [hibiki_user, hibiki_cache] = ResolveIsolatedProfileDirs(legacy_user, legacy_cache);
	result.migrated_from_legacy = MigrateLegacyProfileIfNeeded(legacy_user, hibiki_user);

	path_manager.SetToken("?user", agi::fs::path(hibiki_user));
	path_manager.SetToken("?state", agi::fs::path(hibiki_user));
	path_manager.SetToken("?cache", agi::fs::path(hibiki_cache));

	result.isolated = true;
	result.user_dir = hibiki_user;
	result.cache_dir = hibiki_cache;

	LOG_I("hibiki/profile") << "Isolated profile active: user=" << hibiki_user.string()
	                        << " cache=" << hibiki_cache.string()
	                        << (result.migrated_from_legacy ? " (migrated legacy settings)" : "");
	return result;
}

} // namespace hibiki
