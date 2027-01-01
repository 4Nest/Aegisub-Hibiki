// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/host_bridge_manager.h"
#include "hibiki/png_overlay_pgs.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <numbers>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace hibiki {

namespace fs = std::filesystem;

namespace {

std::string ToLowerAscii(std::string_view sv) {
	std::string out(sv);
	for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

bool FileExistsUtf8(std::string const& path_utf8) {
	if (path_utf8.empty()) return false;
	std::error_code ec;
	return fs::is_regular_file(fs::u8path(path_utf8), ec);
}

bool DirExistsUtf8(std::string const& path_utf8) {
	if (path_utf8.empty()) return false;
	std::error_code ec;
	return fs::is_directory(fs::u8path(path_utf8), ec);
}

std::string PathToUtf8(fs::path const& p) {
	auto u8 = p.u8string();
	return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view s) {
	if (s.empty()) return {};
	int const len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0) return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
	return out;
}

std::string WideToUtf8(std::wstring_view ws) {
	if (ws.empty()) return {};
	int const len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
	if (len <= 0) return {};
	std::string out(static_cast<size_t>(len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
	return out;
}

std::string GetEnvUtf8(wchar_t const* name) {
	DWORD const sz = GetEnvironmentVariableW(name, nullptr, 0);
	if (sz == 0) return {};
	std::wstring buf(sz, L'\0');
	DWORD const written = GetEnvironmentVariableW(name, buf.data(), sz);
	if (written == 0) return {};
	buf.resize(written);
	return WideToUtf8(buf);
}

std::string SearchPathExe(wchar_t const* exe_name) {
	wchar_t buf[MAX_PATH * 4]{};
	DWORD const n = SearchPathW(nullptr, exe_name, nullptr, static_cast<DWORD>(std::size(buf)), buf, nullptr);
	if (n > 0 && n < std::size(buf)) {
		return WideToUtf8(std::wstring_view(buf, n));
	}
	return {};
}

std::string QueryRegString(HKEY hkey, wchar_t const* value_name) {
	DWORD type = 0;
	DWORD bytes = 0;
	if (RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS) return {};
	if ((type != REG_SZ && type != REG_EXPAND_SZ) || bytes < 2) return {};
	std::wstring buf(bytes / sizeof(wchar_t), L'\0');
	if (RegQueryValueExW(hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &bytes) != ERROR_SUCCESS) {
		return {};
	}
	while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
	return WideToUtf8(buf);
}

struct RegAppMatch {
	std::string display_name;
	std::string install_location;
	std::string display_icon;
};

std::vector<RegAppMatch> QueryUninstallRegistry(std::string_view keyword_lower) {
	std::vector<RegAppMatch> out;
	struct RootSpec { HKEY root; wchar_t const* subkey; };
	RootSpec const specs[] = {
		{HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
		{HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
		{HKEY_CURRENT_USER,  L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
	};

	for (auto const& sp : specs) {
		HKEY parent = nullptr;
		if (RegOpenKeyExW(sp.root, sp.subkey, 0, KEY_READ, &parent) != ERROR_SUCCESS) continue;
		DWORD idx = 0;
		wchar_t name_buf[256];
		while (true) {
			DWORD name_len = static_cast<DWORD>(std::size(name_buf));
			LONG const rc = RegEnumKeyExW(parent, idx++, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
			if (rc != ERROR_SUCCESS) break;
			HKEY sub = nullptr;
			if (RegOpenKeyExW(parent, name_buf, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;
			std::string const disp = QueryRegString(sub, L"DisplayName");
			if (!disp.empty() && ToLowerAscii(disp).find(keyword_lower) != std::string::npos) {
				RegAppMatch m{};
				m.display_name = disp;
				m.install_location = QueryRegString(sub, L"InstallLocation");
				m.display_icon = QueryRegString(sub, L"DisplayIcon");
				out.push_back(std::move(m));
			}
			RegCloseKey(sub);
		}
		RegCloseKey(parent);
	}
	return out;
}

std::string CleanDisplayIconExe(std::string s) {
	if (s.empty()) return {};
	// Strip surrounding quotes and trailing ",0" icon index
	size_t const comma = s.rfind(',');
	if (comma != std::string::npos && comma + 1 < s.size()) {
		bool all_digits = true;
		for (size_t i = comma + 1; i < s.size(); ++i) {
			if (!std::isdigit(static_cast<unsigned char>(s[i])) && s[i] != '-') { all_digits = false; break; }
		}
		if (all_digits) s.resize(comma);
	}
	while (!s.empty() && (s.front() == '"' || s.front() == ' ')) s.erase(s.begin());
	while (!s.empty() && (s.back() == '"' || s.back() == ' ')) s.pop_back();
	if (ToLowerAscii(s).ends_with(".exe") && FileExistsUtf8(s)) return s;
	return {};
}

std::string GetExecutableDirUtf8() {
	wchar_t buf[MAX_PATH * 4]{};
	DWORD const n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
	if (n == 0 || n >= std::size(buf)) return {};
	fs::path p(std::wstring(buf, n));
	return PathToUtf8(p.parent_path());
}

std::wstring BuildEnvBlockWithOverride(std::wstring const& key, std::wstring const& val) {
	std::wstring block;
	LPWCH raw = GetEnvironmentStringsW();
	if (raw) {
		std::wstring key_upper = key;
		for (auto &ch : key_upper) ch = static_cast<wchar_t>(towupper(ch));
		for (wchar_t const* p = raw; *p; ) {
			size_t const len = wcslen(p);
			std::wstring_view entry(p, len);
			size_t const eq = entry.find(L'=');
			bool skip = false;
			if (eq != std::wstring_view::npos && eq > 0) {
				std::wstring k(entry.substr(0, eq));
				for (auto &ch : k) ch = static_cast<wchar_t>(towupper(ch));
				if (k == key_upper) skip = true;
			}
			if (!skip) {
				block.append(entry);
				block.push_back(L'\0');
			}
			p += len + 1;
		}
		FreeEnvironmentStringsW(raw);
	}
	block.append(key);
	block.push_back(L'=');
	block.append(val);
	block.push_back(L'\0');
	block.push_back(L'\0');
	return block;
}

/// Run a hidden console process synchronously and capture exit code + stderr/stdout tail.
bool RunProcessSyncHidden(
	std::wstring const& cmdline,
	DWORD &exit_code,
	std::string &output_tail,
	bool skip_third_party_aex = false,
	DWORD timeout_ms = 120000)
{
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE read_pipe = nullptr, write_pipe = nullptr;
	if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) return false;
	SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdOutput = write_pipe;
	si.hStdError = write_pipe;

	std::wstring env_block;
	LPVOID env_ptr = nullptr;
	DWORD creation_flags = CREATE_NO_WINDOW;
	if (skip_third_party_aex) {
		env_block = BuildEnvBlockWithOverride(L"BAE_AEX_ONLY_PLUGIN_PATH", L"1");
		env_ptr = env_block.data();
		creation_flags |= CREATE_UNICODE_ENVIRONMENT;
	}

	PROCESS_INFORMATION pi{};
	std::wstring mutable_cmd = cmdline;
	BOOL const ok = CreateProcessW(
		nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
		creation_flags, env_ptr, nullptr, &si, &pi);

	CloseHandle(write_pipe);
	if (!ok) {
		CloseHandle(read_pipe);
		return false;
	}

	std::string acc;
	char buf[4096];
	DWORD got = 0;
	while (ReadFile(read_pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
		acc.append(buf, got);
		if (acc.size() > 65536) acc.erase(0, acc.size() - 32768);
	}
	CloseHandle(read_pipe);

	if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
		TerminateProcess(pi.hProcess, 1);
		exit_code = 1;
	} else {
		GetExitCodeProcess(pi.hProcess, &exit_code);
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	output_tail = std::move(acc);
	return true;
}

/// Run a hidden console process synchronously, feeding UTF-8 stdin payload and capturing stdout/stderr.
bool RunProcessSyncHiddenWithStdin(
	std::wstring const& cmdline,
	std::string const& stdin_data,
	DWORD &exit_code,
	std::string &output_out,
	DWORD timeout_ms = 25000,
	bool skip_third_party_aex = false)
{
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE out_read = nullptr, out_write = nullptr;
	HANDLE in_read = nullptr, in_write = nullptr;
	if (!CreatePipe(&out_read, &out_write, &sa, 0)) return false;
	if (!CreatePipe(&in_read, &in_write, &sa, 0)) {
		CloseHandle(out_read);
		CloseHandle(out_write);
		return false;
	}
	SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdInput = in_read;
	si.hStdOutput = out_write;
	si.hStdError = out_write;

	std::wstring env_block;
	LPVOID env_ptr = nullptr;
	DWORD creation_flags = CREATE_NO_WINDOW;
	if (skip_third_party_aex) {
		env_block = BuildEnvBlockWithOverride(L"BAE_AEX_ONLY_PLUGIN_PATH", L"1");
		env_ptr = env_block.data();
		creation_flags |= CREATE_UNICODE_ENVIRONMENT;
	}

	PROCESS_INFORMATION pi{};
	std::wstring mutable_cmd = cmdline;
	BOOL const ok = CreateProcessW(
		nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
		creation_flags, env_ptr, nullptr, &si, &pi);

	CloseHandle(in_read);
	CloseHandle(out_write);
	if (!ok) {
		CloseHandle(in_write);
		CloseHandle(out_read);
		return false;
	}

	if (!stdin_data.empty()) {
		size_t written_total = 0;
		while (written_total < stdin_data.size()) {
			DWORD chunk = 0;
			DWORD const remain = static_cast<DWORD>(std::min<size_t>(stdin_data.size() - written_total, 4096));
			if (!WriteFile(in_write, stdin_data.data() + written_total, remain, &chunk, nullptr) || chunk == 0) break;
			written_total += chunk;
		}
	}
	CloseHandle(in_write); // Send EOF so MCP stdin loop terminates cleanly after processing queued RPCs

	std::string acc;
	char buf[4096];
	DWORD got = 0;
	while (ReadFile(out_read, buf, sizeof(buf), &got, nullptr) && got > 0) {
		acc.append(buf, got);
		if (acc.size() > 65536) acc.erase(0, acc.size() - 32768);
	}
	CloseHandle(out_read);

	if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
		TerminateProcess(pi.hProcess, 1);
		exit_code = 1;
	} else {
		GetExitCodeProcess(pi.hProcess, &exit_code);
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	output_out = std::move(acc);
	return true;
}

std::string QueryExeFromShellCommand(HKEY root, wchar_t const* subkey) {
	HKEY hk = nullptr;
	if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
	std::string cmd = QueryRegString(hk, nullptr);
	RegCloseKey(hk);
	if (cmd.empty()) return {};
	std::string exe;
	size_t i = 0;
	while (i < cmd.size() && cmd[i] == ' ') ++i;
	if (i < cmd.size() && cmd[i] == '"') {
		size_t const end = cmd.find('"', i + 1);
		if (end != std::string::npos) exe = cmd.substr(i + 1, end - i - 1);
	} else {
		size_t const end = cmd.find(' ', i);
		exe = (end == std::string::npos) ? cmd.substr(i) : cmd.substr(i, end - i);
	}
	return FileExistsUtf8(exe) ? exe : std::string{};
}

bool LaunchProcessDetached(std::wstring const& exe_path, std::wstring const& args) {
	std::wstring cmd = L"\"" + exe_path + L"\"";
	if (!args.empty()) {
		cmd += L" ";
		cmd += args;
	}
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	BOOL const ok = CreateProcessW(
		nullptr, cmd.data(), nullptr, nullptr, FALSE,
		DETACHED_PROCESS, nullptr, nullptr, &si, &pi);
	if (!ok) return false;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
}
#endif

std::vector<fs::path> ListBlenderUserAddonDirs() {
	std::vector<fs::path> dirs;
#ifdef _WIN32
	std::string const appdata = GetEnvUtf8(L"APPDATA");
	if (appdata.empty()) return dirs;
	fs::path base = fs::u8path(appdata) / "Blender Foundation" / "Blender";
	std::error_code ec;
	if (fs::is_directory(base, ec)) {
		for (auto const& entry : fs::directory_iterator(base, ec)) {
			if (!entry.is_directory(ec)) continue;
			std::string const fn = PathToUtf8(entry.path().filename());
			if (!fn.empty() && std::isdigit(static_cast<unsigned char>(fn[0]))) {
				dirs.push_back(entry.path() / "scripts" / "addons");
			}
		}
	}
	std::sort(dirs.begin(), dirs.end(), [](fs::path const& a, fs::path const& b) {
		return PathToUtf8(a) > PathToUtf8(b);
	});
#endif
	return dirs;
}

std::string EscapeForPyRaw(std::string const& s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (char c : s) {
		if (c == '\\') out += "\\\\";
		else if (c == '"') out += "\\\"";
		else out.push_back(c);
	}
	return out;
}

std::string EscapeForJson(std::string_view sv) {
	std::string out;
	out.reserve(sv.size() + 16);
	for (unsigned char c : sv) {
		switch (c) {
			case '\\': out += "\\\\"; break;
			case '"':  out += "\\\""; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (c >= 0x20) out.push_back(static_cast<char>(c));
				break;
		}
	}
	return out;
}

std::string ToForwardSlashes(std::string s) {
	for (char &c : s) {
		if (c == '\\') c = '/';
	}
	return s;
}

} // namespace

std::string DefaultTrackingClipDir() {
#ifdef _WIN32
	std::string tmp = GetEnvUtf8(L"TEMP");
	if (tmp.empty()) tmp = GetEnvUtf8(L"TMP");
	if (tmp.empty()) tmp = ".";
	return PathToUtf8(fs::u8path(tmp) / "Aegisub-Hibiki" / "clips");
#else
	return "/tmp/aegisub-hibiki/clips";
#endif
}

std::string DefaultBaeRenderOutputDir() {
#ifdef _WIN32
	std::string tmp = GetEnvUtf8(L"TEMP");
	if (tmp.empty()) tmp = GetEnvUtf8(L"TMP");
	if (tmp.empty()) tmp = ".";
	return PathToUtf8(fs::u8path(tmp) / "Aegisub-Hibiki" / "bae_renders");
#else
	return "/tmp/aegisub-hibiki/bae_renders";
#endif
}

std::string FindBridgeAssetsDir() {
	std::vector<fs::path> candidates;
	auto push_ancestors = [&](fs::path start) {
		fs::path cur = std::move(start);
		for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
			candidates.push_back(cur / "tools" / "hibiki-bridges");
			candidates.push_back(cur / "bridges");
			fs::path const parent = cur.parent_path();
			if (parent == cur) break;
			cur = parent;
		}
	};
#ifdef _WIN32
	std::string const exe_dir = GetExecutableDirUtf8();
	if (!exe_dir.empty()) push_ancestors(fs::u8path(exe_dir));
#endif
	std::error_code ec;
	push_ancestors(fs::current_path(ec));

	for (auto const& c : candidates) {
		if (fs::is_directory(c, ec) &&
			(fs::is_regular_file(c / "blender" / "hibiki_blender_bridge.py", ec) ||
			 fs::is_regular_file(c / "ae" / "HibikiBridge_AE.jsx", ec))) {
			return PathToUtf8(fs::weakly_canonical(c, ec));
		}
	}
	return {};
}

std::string DetectFfmpegPath(std::string const& override_path) {
	if (FileExistsUtf8(override_path)) return override_path;
#ifdef _WIN32
	if (std::string p = SearchPathExe(L"ffmpeg.exe"); !p.empty()) return p;
	char const* const kKnown[] = {
		"C:/Program Files/ffmpeg/bin/ffmpeg.exe",
		"C:/ffmpeg/bin/ffmpeg.exe",
		"D:/ffmpeg/bin/ffmpeg.exe",
	};
	for (char const* k : kKnown) {
		if (FileExistsUtf8(k)) return k;
	}
#else
	return "ffmpeg";
#endif
	return {};
}

HostInfo DetectHost(HostKind kind, std::string const& override_path) {
	HostInfo info{};
	info.kind = kind;

	switch (kind) {
		case HostKind::MochaPro:
			info.id = "mocha";
			info.detected_name = "Mocha Pro";
			info.plugin_required = false;
			info.plugin_installed = true;
			break;
		case HostKind::Blender:
			info.id = "blender";
			info.detected_name = "Blender";
			info.plugin_required = true;
			break;
		case HostKind::AfterEffects:
			info.id = "ae";
			info.detected_name = "Adobe After Effects";
			info.plugin_required = true;
			break;
		case HostKind::BetterAfterEffects:
			info.id = "bae";
			info.detected_name = "BetterAfterEffects (BAE)";
			info.plugin_required = true;
			break;
	}

	if (FileExistsUtf8(override_path)) {
		info.executable_path = override_path;
	}

#ifdef _WIN32
	if (info.executable_path.empty()) {
		std::error_code ec;
		if (kind == HostKind::MochaPro) {
			if (std::string p = SearchPathExe(L"mochapro.exe"); !p.empty()) {
				info.executable_path = p;
			} else {
				std::vector<std::pair<std::string, std::string>> found;
				for (char const* base : {"C:/Program Files/BorisFX", "C:/Program Files/Imagineer Systems Ltd"}) {
					if (!DirExistsUtf8(base)) continue;
					for (auto const& e : fs::directory_iterator(fs::u8path(base), ec)) {
						if (!e.is_directory(ec)) continue;
						std::string const fn = PathToUtf8(e.path().filename());
						if (ToLowerAscii(fn).find("mocha") == std::string::npos) continue;
						fs::path exe = e.path() / "bin" / "mochapro.exe";
						if (fs::is_regular_file(exe, ec)) {
							found.push_back({fn, PathToUtf8(exe)});
						}
					}
				}
				std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
				if (!found.empty()) {
					info.detected_name = found.front().first;
					info.executable_path = found.front().second;
				}
			}
		} else if (kind == HostKind::Blender) {
			if (std::string p = SearchPathExe(L"blender.exe"); !p.empty()) {
				info.executable_path = p;
			}
			if (info.executable_path.empty()) {
				auto regs = QueryUninstallRegistry("blender");
				for (auto const& m : regs) {
					if (!m.install_location.empty()) {
						fs::path exe = fs::u8path(m.install_location) / "blender.exe";
						if (fs::is_regular_file(exe, ec)) {
							info.executable_path = PathToUtf8(exe);
							info.detected_name = m.display_name;
							break;
						}
					}
					if (std::string ic = CleanDisplayIconExe(m.display_icon); !ic.empty()) {
						info.executable_path = ic;
						info.detected_name = m.display_name;
						break;
					}
				}
			}
			if (info.executable_path.empty() && DirExistsUtf8("C:/Program Files/Blender Foundation")) {
				std::vector<std::pair<std::string, std::string>> found;
				for (auto const& e : fs::directory_iterator(fs::u8path("C:/Program Files/Blender Foundation"), ec)) {
					if (!e.is_directory(ec)) continue;
					fs::path exe = e.path() / "blender.exe";
					if (fs::is_regular_file(exe, ec)) {
						found.push_back({PathToUtf8(e.path().filename()), PathToUtf8(exe)});
					}
				}
				std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
				if (!found.empty()) {
					info.detected_name = found.front().first;
					info.executable_path = found.front().second;
				}
			}
		} else if (kind == HostKind::AfterEffects) {
			if (std::string p = SearchPathExe(L"AfterFX.exe"); !p.empty()) {
				info.executable_path = p;
			}
			if (info.executable_path.empty()) {
				HKEY ae_key = nullptr;
				if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Adobe\\After Effects", 0, KEY_READ, &ae_key) == ERROR_SUCCESS) {
					std::vector<std::pair<std::string, std::string>> found;
					DWORD idx = 0;
					wchar_t ver_buf[128];
					while (true) {
						DWORD n = static_cast<DWORD>(std::size(ver_buf));
						if (RegEnumKeyExW(ae_key, idx++, ver_buf, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
						HKEY sub = nullptr;
						if (RegOpenKeyExW(ae_key, ver_buf, 0, KEY_READ, &sub) == ERROR_SUCCESS) {
							std::string const ip = QueryRegString(sub, L"InstallPath");
							if (!ip.empty()) {
								fs::path exe = fs::u8path(ip) / "AfterFX.exe";
								if (fs::is_regular_file(exe, ec)) {
									found.push_back({WideToUtf8(ver_buf), PathToUtf8(exe)});
								}
							}
							RegCloseKey(sub);
						}
					}
					RegCloseKey(ae_key);
					std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
					if (!found.empty()) {
						info.detected_name = "Adobe After Effects " + found.front().first;
						info.executable_path = found.front().second;
					}
				}
			}
			if (info.executable_path.empty() && DirExistsUtf8("C:/Program Files/Adobe")) {
				std::vector<std::pair<std::string, std::string>> found;
				for (auto const& e : fs::directory_iterator(fs::u8path("C:/Program Files/Adobe"), ec)) {
					if (!e.is_directory(ec)) continue;
					std::string const fn = PathToUtf8(e.path().filename());
					if (ToLowerAscii(fn).find("after effects") == std::string::npos) continue;
					fs::path exe = e.path() / "Support Files" / "AfterFX.exe";
					if (fs::is_regular_file(exe, ec)) {
						found.push_back({fn, PathToUtf8(exe)});
					}
				}
				std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
				if (!found.empty()) {
					info.detected_name = found.front().first;
					info.executable_path = found.front().second;
				}
			}
		} else if (kind == HostKind::BetterAfterEffects) {
			for (wchar_t const* cand : {L"bae.exe", L"BetterAfterEffects.exe", L"BetterEffects.exe"}) {
				if (std::string p = SearchPathExe(cand); !p.empty()) {
					info.executable_path = p;
					break;
				}
			}
			// 1. 查询 Windows .bae 文件关联与注册表应用命令（适配任意自定义盘符如 D:\Application\BetterEffects）
			if (info.executable_path.empty()) {
				for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, HKEY_CLASSES_ROOT}) {
					wchar_t const* const kAppCmds[] = {
						L"Software\\Classes\\Applications\\bae.exe\\shell\\open\\command",
						L"Applications\\bae.exe\\shell\\open\\command",
					};
					for (auto const* sub : kAppCmds) {
						if (std::string exe = QueryExeFromShellCommand(root, sub); !exe.empty()) {
							info.executable_path = exe;
							break;
						}
					}
					if (!info.executable_path.empty()) break;

					HKEY ext = nullptr;
					wchar_t const* ext_key = (root == HKEY_CLASSES_ROOT) ? L".bae" : L"Software\\Classes\\.bae";
					if (RegOpenKeyExW(root, ext_key, 0, KEY_READ, &ext) == ERROR_SUCCESS) {
						std::string const prog_id = QueryRegString(ext, nullptr);
						RegCloseKey(ext);
						if (!prog_id.empty()) {
							std::wstring cmd_sub = (root == HKEY_CLASSES_ROOT ? L"" : L"Software\\Classes\\")
								+ Utf8ToWide(prog_id) + L"\\shell\\open\\command";
							if (std::string exe = QueryExeFromShellCommand(root, cmd_sub.c_str()); !exe.empty()) {
								info.executable_path = exe;
								break;
							}
						}
					}
				}
			}
			// 2. 查询 Uninstall 注册表
			if (info.executable_path.empty()) {
				for (char const* kw : {"bettereffects", "betteraftereffects", "bae"}) {
					auto regs = QueryUninstallRegistry(kw);
					for (auto const& m : regs) {
						if (std::string ic = CleanDisplayIconExe(m.display_icon); !ic.empty()) {
							std::string const low_ic = ToLowerAscii(ic);
							if (low_ic.find("bae.exe") != std::string::npos || low_ic.find("better") != std::string::npos) {
								info.executable_path = ic;
								info.detected_name = m.display_name;
								break;
							}
						}
						if (!m.install_location.empty()) {
							for (char const* exe_n : {"bae.exe", "BetterAfterEffects.exe", "BetterEffects.exe"}) {
								fs::path p = fs::u8path(m.install_location) / exe_n;
								if (fs::is_regular_file(p, ec)) {
									info.executable_path = PathToUtf8(p);
									info.detected_name = m.display_name;
									break;
								}
							}
						}
						if (!info.executable_path.empty()) break;
					}
					if (!info.executable_path.empty()) break;
				}
			}
			// 3. 常见本地与自定义盘符安装位置
			if (info.executable_path.empty()) {
				std::vector<fs::path> probe_dirs = {
					fs::u8path("C:/Program Files/BetterEffects"),
					fs::u8path("C:/Program Files/BAE"),
					fs::u8path("D:/Application/BetterEffects"),
					fs::u8path("D:/BetterEffects"),
					fs::u8path("D:/BAE"),
				};
				if (std::string const lad = GetEnvUtf8(L"LOCALAPPDATA"); !lad.empty()) {
					for (char const* sub : {"Programs/BetterEffects", "BetterEffects", "Programs/BAE", "BAE", "Programs/BetterAfterEffects", "BetterAfterEffects"}) {
						probe_dirs.push_back(fs::u8path(lad) / sub);
					}
				}
				for (auto const& dir : probe_dirs) {
					for (char const* exe_n : {"bae.exe", "BetterEffects.exe", "BetterAfterEffects.exe"}) {
						fs::path p = dir / exe_n;
						if (fs::is_regular_file(p, ec)) {
							info.executable_path = PathToUtf8(p);
							break;
						}
					}
					if (!info.executable_path.empty()) break;
				}
			}
		}
	}

	// Probe plugin install status
	std::error_code ec;
	if (kind == HostKind::Blender) {
		auto dirs = ListBlenderUserAddonDirs();
		if (!dirs.empty()) {
			info.plugin_target_dir = PathToUtf8(dirs.front());
			for (auto const& d : dirs) {
				if (fs::is_regular_file(d / "hibiki_blender_bridge.py", ec)) {
					info.plugin_installed = true;
					info.plugin_target_dir = PathToUtf8(d);
					break;
				}
			}
		}
	} else if (kind == HostKind::AfterEffects) {
		if (!info.executable_path.empty()) {
			fs::path p = fs::u8path(info.executable_path).parent_path() / "Scripts" / "ScriptUI Panels";
			info.plugin_target_dir = PathToUtf8(p);
			info.plugin_installed = fs::is_regular_file(p / "HibikiBridge_AE.jsx", ec);
		}
	} else if (kind == HostKind::BetterAfterEffects) {
		// BAE 官方推荐的用户永久脚本目录：%LOCALAPPDATA%\BAE\Scripts\ScriptUI Panels（升级 BAE 不会丢失）
		std::string const lad = GetEnvUtf8(L"LOCALAPPDATA");
		if (!lad.empty()) {
			fs::path user_dir = fs::u8path(lad) / "BAE" / "Scripts" / "ScriptUI Panels";
			info.plugin_target_dir = PathToUtf8(user_dir);
			if (fs::is_regular_file(user_dir / "HibikiBridge_AE.jsx", ec)) {
				info.plugin_installed = true;
			}
		}
		if (!info.plugin_installed && !info.executable_path.empty()) {
			fs::path p = fs::u8path(info.executable_path).parent_path() / "Scripts" / "ScriptUI Panels";
			if (info.plugin_target_dir.empty()) info.plugin_target_dir = PathToUtf8(p);
			info.plugin_installed = fs::is_regular_file(p / "HibikiBridge_AE.jsx", ec);
		}
	}
#endif

	return info;
}

std::vector<HostInfo> DetectAllHosts(
	std::string const& mocha_override,
	std::string const& blender_override,
	std::string const& ae_override,
	std::string const& bae_override)
{
	return {
		DetectHost(HostKind::MochaPro, mocha_override),
		DetectHost(HostKind::Blender, blender_override),
		DetectHost(HostKind::AfterEffects, ae_override),
		DetectHost(HostKind::BetterAfterEffects, bae_override),
	};
}

ActionStatus InstallHostPlugin(HostKind kind, HostInfo const& info) {
	if (kind == HostKind::MochaPro) {
		return {true, "Mocha Pro works directly via clip launch & clipboard — no plugin installation needed."};
	}

	std::string const assets = FindBridgeAssetsDir();
	if (assets.empty()) {
		return {false, "Bridge plugin templates (tools/hibiki-bridges) were not found next to Aegisub-Hibiki."};
	}

	std::error_code ec;
	if (kind == HostKind::Blender) {
		fs::path const src = fs::u8path(assets) / "blender" / "hibiki_blender_bridge.py";
		if (!fs::is_regular_file(src, ec)) {
			return {false, "Missing template: " + PathToUtf8(src)};
		}
		auto dirs = ListBlenderUserAddonDirs();
#ifdef _WIN32
		if (dirs.empty()) {
			std::string const appdata = GetEnvUtf8(L"APPDATA");
			if (!appdata.empty()) {
				dirs.push_back(fs::u8path(appdata) / "Blender Foundation" / "Blender" / "4.3" / "scripts" / "addons");
			}
		}
#endif
		if (dirs.empty()) return {false, "Could not locate Blender user addons directory."};

		int installed_cnt = 0;
		for (auto const& d : dirs) {
			fs::create_directories(d, ec);
			fs::copy_file(src, d / "hibiki_blender_bridge.py", fs::copy_options::overwrite_existing, ec);
			if (!ec) ++installed_cnt;
		}
		if (installed_cnt == 0) {
			return {false, "Failed to copy hibiki_blender_bridge.py into Blender addons folder."};
		}

		// Best-effort headless addon enable so the Hibiki N-panel appears immediately on next launch
#ifdef _WIN32
		if (FileExistsUtf8(info.executable_path)) {
			DWORD rc = 0;
			std::string tail;
			std::wstring cmd = L"\"" + Utf8ToWide(info.executable_path) +
				L"\" --background --python-expr \"import bpy; bpy.ops.preferences.addon_enable(module='hibiki_blender_bridge'); bpy.ops.wm.save_userpref()\"";
			RunProcessSyncHidden(cmd, rc, tail);
		}
#endif
		return {true, "Installed Blender plugin to " + PathToUtf8(dirs.front())};
	}

	if (kind == HostKind::AfterEffects || kind == HostKind::BetterAfterEffects) {
		fs::path const src_jsx = fs::u8path(assets) / "ae" / "HibikiBridge_AE.jsx";
		fs::path const src_bae = fs::u8path(assets) / "bae" / "hibiki_bae_connector.js";
		if (!fs::is_regular_file(src_jsx, ec)) {
			return {false, "Missing template: " + PathToUtf8(src_jsx)};
		}

		std::vector<fs::path> target_dirs;
		if (kind == HostKind::BetterAfterEffects) {
#ifdef _WIN32
			// 优先写入 BAE 官方用户永久脚本目录 %LOCALAPPDATA%\BAE\Scripts\ScriptUI Panels
			std::string const lad = GetEnvUtf8(L"LOCALAPPDATA");
			if (!lad.empty()) {
				target_dirs.push_back(fs::u8path(lad) / "BAE" / "Scripts" / "ScriptUI Panels");
			}
#endif
			if (!info.executable_path.empty()) {
				target_dirs.push_back(fs::u8path(info.executable_path).parent_path() / "Scripts" / "ScriptUI Panels");
			}
		} else {
			if (!info.plugin_target_dir.empty()) {
				target_dirs.push_back(fs::u8path(info.plugin_target_dir));
			} else if (!info.executable_path.empty()) {
				target_dirs.push_back(fs::u8path(info.executable_path).parent_path() / "Scripts" / "ScriptUI Panels");
			}
		}

		if (target_dirs.empty()) {
			return {false, "Please set the host executable path first so the ScriptUI Panels directory can be resolved."};
		}

		fs::path first_ok_dir;
		for (auto const& td : target_dirs) {
			std::error_code copy_ec;
			fs::create_directories(td, copy_ec);
			fs::copy_file(src_jsx, td / "HibikiBridge_AE.jsx", fs::copy_options::overwrite_existing, copy_ec);
			if (!copy_ec) {
				if (first_ok_dir.empty()) first_ok_dir = td;
				if (kind == HostKind::BetterAfterEffects && fs::is_regular_file(src_bae, ec)) {
					std::error_code bae_ec;
					fs::copy_file(src_bae, td / "hibiki_bae_connector.js", fs::copy_options::overwrite_existing, bae_ec);
				}
			}
		}
		if (first_ok_dir.empty()) {
			return {false, "Permission denied writing to " + PathToUtf8(target_dirs.front()) + " (try running as Administrator or copy HibikiBridge_AE.jsx manually)."};
		}
		return {true, "Installed HibikiBridge_AE.jsx to " + PathToUtf8(first_ok_dir)};
	}

	return {false, "Unsupported host."};
}

TrimClipResult TrimClipForTracking(TrimClipRequest const& req) {
	TrimClipResult res{};
	res.start_frame = std::max(0, req.start_frame);
	res.end_frame = std::max(res.start_frame, req.end_frame);
	res.frame_count = res.end_frame - res.start_frame + 1;
	res.fps = req.fps > 0.1 ? req.fps : 23.976;

	if (!FileExistsUtf8(req.source_video_path)) {
		res.error = "Source video file does not exist on disk (dummy video cannot be trimmed).";
		return res;
	}

	std::string const ffmpeg = DetectFfmpegPath(req.ffmpeg_path);
	if (ffmpeg.empty()) {
		res.error = "FFmpeg executable not found. Please install FFmpeg or configure its path.";
		return res;
	}

	std::string const out_dir_str = req.output_dir.empty() ? DefaultTrackingClipDir() : req.output_dir;
	fs::path const out_dir = fs::u8path(out_dir_str);
	std::error_code ec;
	fs::create_directories(out_dir, ec);

	std::string stem = PathToUtf8(fs::u8path(req.source_video_path).stem());
	if (stem.empty()) stem = "clip";
	// Sanitize filename characters
	for (char &ch : stem) {
		if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
			ch = '_';
		}
	}
	if (stem.size() > 48) stem.resize(48);

	res.pad_left = std::max(0, req.pad_left);
	res.pad_top = std::max(0, req.pad_top);
	res.pad_right = std::max(0, req.pad_right);
	res.pad_bottom = std::max(0, req.pad_bottom);
	bool const has_pad = (res.pad_left > 0 || res.pad_top > 0 || res.pad_right > 0 || res.pad_bottom > 0);
	if (has_pad && req.target_canvas_w > 0 && req.target_canvas_h > 0) {
		res.padded_width = (req.target_canvas_w + 1) & ~1;
		res.padded_height = (req.target_canvas_h + 1) & ~1;
	}

	char name_buf[160];
	if (has_pad) {
		std::snprintf(name_buf, sizeof(name_buf), "_f%d-%d_pad%dx%dx%dx%d.mp4",
			res.start_frame, res.end_frame, res.pad_left, res.pad_top, res.pad_right, res.pad_bottom);
	} else {
		std::snprintf(name_buf, sizeof(name_buf), "_f%d-%d.mp4", res.start_frame, res.end_frame);
	}
	fs::path const out_path = out_dir / fs::u8path(stem + name_buf);
	res.clip_path = PathToUtf8(out_path);

#ifdef _WIN32
	char ss_buf[64];
	std::snprintf(ss_buf, sizeof(ss_buf), "%.6f", std::max(0.0, req.start_sec));

	std::wstring vf_arg;
	if (has_pad) {
		int const add_w = res.pad_left + res.pad_right;
		int const add_h = res.pad_top + res.pad_bottom;
		char vf_buf[256];
		// 使用 2px 偶数对齐的 pad 滤镜，100% 同步虚拟黑边并确保 yuv420p H.264 编码成功
		std::snprintf(vf_buf, sizeof(vf_buf),
			"pad=2*ceil((iw+%d)/2):2*ceil((ih+%d)/2):%d:%d:black",
			add_w, add_h, res.pad_left, res.pad_top);
		vf_arg = L" -vf \"" + Utf8ToWide(vf_buf) + L"\"";
	}

	// All-intra (I-frame only, -g 1) H.264 clip: ultra-fast frame-exact scrubbing in Mocha/Blender/AE/BAE
	std::wstring cmd =
		L"\"" + Utf8ToWide(ffmpeg) + L"\" -y -hide_banner -loglevel error"
		L" -ss " + Utf8ToWide(ss_buf) +
		L" -i \"" + Utf8ToWide(req.source_video_path) + L"\""
		L" -frames:v " + std::to_wstring(res.frame_count) +
		vf_arg +
		L" -c:v libx264 -preset ultrafast -crf 12 -g 1 -keyint_min 1 -pix_fmt yuv420p -an"
		L" \"" + Utf8ToWide(res.clip_path) + L"\"";

	DWORD exit_code = 1;
	std::string err_tail;
	if (!RunProcessSyncHidden(cmd, exit_code, err_tail)) {
		res.error = "Failed to start FFmpeg process.";
		return res;
	}
	if (exit_code != 0 || !FileExistsUtf8(res.clip_path)) {
		res.error = "FFmpeg trim failed (code " + std::to_string(exit_code) + "): " + err_tail;
		return res;
	}
	res.ok = true;
#else
	res.error = "Clip trimming via FFmpeg is currently implemented on Windows.";
#endif
	return res;
}

ActionStatus LaunchHostWithClip(
	HostInfo const& info,
	TrimClipResult const& clip,
	int bridge_port)
{
	if (!FileExistsUtf8(info.executable_path)) {
		return {false, info.detected_name + " executable path is not configured or does not exist."};
	}
	if (!FileExistsUtf8(clip.clip_path)) {
		return {false, "Trimmed clip file does not exist: " + clip.clip_path};
	}

#ifdef _WIN32
	fs::path const clip_p = fs::u8path(clip.clip_path);
	fs::path const work_dir = clip_p.parent_path();

	if (info.kind == HostKind::MochaPro) {
		bool const ok = LaunchProcessDetached(Utf8ToWide(info.executable_path), L"\"" + Utf8ToWide(clip.clip_path) + L"\"");
		return ok
			? ActionStatus{true, "Launched " + info.detected_name + " with clip"}
			: ActionStatus{false, "Failed to launch " + info.detected_name};
	}

	if (info.kind == HostKind::Blender) {
		// Write startup Python script to auto-open Movie Clip Editor, load trimmed clip, and prefill frame_offset!
		fs::path const py_path = work_dir / (clip_p.stem().wstring() + L"_blender_init.py");
		std::ofstream ofs(py_path, std::ios::binary | std::ios::trunc);
		if (!ofs) return {false, "Failed to write Blender startup script."};

		ofs << "import bpy\n"
		    << "clip_path = \"" << EscapeForPyRaw(clip.clip_path) << "\"\n"
		    << "start_video_frame = " << clip.start_frame << "\n"
		    << "frame_count = " << std::max(1, clip.frame_count) << "\n"
		    << "fps_val = " << clip.fps << "\n"
		    << "bridge_port = " << bridge_port << "\n"
		    << "def _hibiki_init():\n"
		    << "    try:\n"
		    << "        bpy.ops.preferences.addon_enable(module='hibiki_blender_bridge')\n"
		    << "    except Exception:\n"
		    << "        pass\n"
		    << "    scene = bpy.context.scene\n"
		    << "    scene.frame_start = 1\n"
		    << "    scene.frame_end = frame_count\n"
		    << "    scene.frame_current = 1\n"
		    << "    scene.render.fps = int(round(fps_val))\n"
		    << "    scene.render.fps_base = round(fps_val) / max(0.001, fps_val)\n"
		    << "    clip = bpy.data.movieclips.load(clip_path, check_existing=True)\n"
		    << "    for ws in bpy.data.workspaces:\n"
		    << "        if 'tracking' in ws.name.lower() or 'vfx' in ws.name.lower():\n"
		    << "            bpy.context.window.workspace = ws\n"
		    << "            break\n"
		    << "    clip_area = None\n"
		    << "    for area in bpy.context.screen.areas:\n"
		    << "        if area.type == 'CLIP_EDITOR':\n"
		    << "            clip_area = area\n"
		    << "            break\n"
		    << "    if clip_area is None:\n"
		    << "        for area in bpy.context.screen.areas:\n"
		    << "            if area.type == 'VIEW_3D':\n"
		    << "                area.type = 'CLIP_EDITOR'\n"
		    << "                clip_area = area\n"
		    << "                break\n"
		    << "    if clip_area is not None:\n"
		    << "        clip_area.spaces.active.clip = clip\n"
		    << "    if hasattr(scene, 'hibiki_bridge'):\n"
		    << "        scene.hibiki_bridge.port = bridge_port\n"
		    << "        scene.hibiki_bridge.frame_offset = start_video_frame - 1\n"
		    << "    return None\n"
		    << "bpy.app.timers.register(_hibiki_init, first_interval=0.25)\n";
		ofs.close();

		bool const ok = LaunchProcessDetached(
			Utf8ToWide(info.executable_path),
			L"--python \"" + py_path.wstring() + L"\"");
		return ok
			? ActionStatus{true, "Launched Blender with preloaded Movie Clip & frame offset"}
			: ActionStatus{false, "Failed to launch Blender"};
	}

	if (info.kind == HostKind::AfterEffects) {
		fs::path const jsx_path = work_dir / (clip_p.stem().wstring() + L"_ae_init.jsx");
		std::ofstream ofs(jsx_path, std::ios::binary | std::ios::trunc);
		if (!ofs) return {false, "Failed to write AE startup script."};

		ofs << "(function(){\n"
		    << "  if (!app.project) app.newProject();\n"
		    << "  var f = new File(\"" << EscapeForPyRaw(clip.clip_path) << "\");\n"
		    << "  if (!f.exists) return;\n"
		    << "  var io = new ImportOptions(f);\n"
		    << "  var item = app.project.importFile(io);\n"
		    << "  var comp = app.project.items.addComp(\"Hibiki_f" << clip.start_frame << "_" << clip.end_frame
		    << "\", item.width, item.height, item.pixelAspect, item.duration, " << clip.fps << ");\n"
		    << "  comp.layers.add(item);\n"
		    << "  comp.openInViewer();\n"
		    << "})();\n";
		ofs.close();

		bool const ok = LaunchProcessDetached(
			Utf8ToWide(info.executable_path),
			L"-r \"" + jsx_path.wstring() + L"\"");
		return ok
			? ActionStatus{true, "Launched After Effects with new tracking composition"}
			: ActionStatus{false, "Failed to launch After Effects"};
	}

	if (info.kind == HostKind::BetterAfterEffects) {
		// 1. 写入 sidecar 元数据（含虚拟黑边像素信息）供脚本查阅
		fs::path const meta_path = work_dir / (clip_p.stem().wstring() + L".hibiki.json");
		{
			std::ofstream ofs(meta_path, std::ios::binary | std::ios::trunc);
			if (ofs) {
				ofs << "{\n"
				    << "  \"clip_path\": \"" << EscapeForJson(clip.clip_path) << "\",\n"
				    << "  \"start_frame\": " << clip.start_frame << ",\n"
				    << "  \"end_frame\": " << clip.end_frame << ",\n"
				    << "  \"frame_count\": " << clip.frame_count << ",\n"
				    << "  \"fps\": " << clip.fps << ",\n"
				    << "  \"pad_left\": " << clip.pad_left << ",\n"
				    << "  \"pad_top\": " << clip.pad_top << ",\n"
				    << "  \"pad_right\": " << clip.pad_right << ",\n"
				    << "  \"pad_bottom\": " << clip.pad_bottom << ",\n"
				    << "  \"padded_width\": " << clip.padded_width << ",\n"
				    << "  \"padded_height\": " << clip.padded_height << ",\n"
				    << "  \"bridge_port\": " << bridge_port << "\n"
				    << "}\n";
			}
		}

		// 2. 构造标准 ExtendScript：由 BAE 官方脚本引擎导入切片并自动建同规格合成与图层
		int const fallback_w = clip.padded_width > 0 ? clip.padded_width : 1920;
		int const fallback_h = clip.padded_height > 0 ? clip.padded_height : 1080;
		double const fallback_dur = std::max(0.1, clip.frame_count / std::max(1.0, clip.fps));
		std::ostringstream jsx;
		jsx << "var f = new File(\"" << EscapeForJson(ToForwardSlashes(clip.clip_path)) << "\");\n"
		    << "var item = app.project.importFile(new ImportOptions(f));\n"
		    << "var comp = app.project.items.addComp(\"Hibiki_f" << clip.start_frame << "_" << clip.end_frame << "\", "
		    << "item.width || " << fallback_w << ", "
		    << "item.height || " << fallback_h << ", "
		    << "item.pixelAspect || 1.0, "
		    << "item.duration || " << fallback_dur << ", "
		    << "item.frameRate || " << clip.fps << ");\n"
		    << "comp.layers.add(item);\n"
		    << "if (typeof comp.openInViewer === 'function') { comp.openInViewer(); }\n";

		std::ostringstream rpc_payload;
		rpc_payload
			<< "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"Aegisub-Hibiki\",\"version\":\"1.0\"}}}\n"
			<< "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
			<< "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"sublayer_set_edit_target\",\"arguments\":{\"id\":\"root\"}}}\n"
			<< "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"script_run\",\"arguments\":{\"source\":\""
			<< EscapeForJson(jsx.str()) << "\"}}}\n";
		std::string const rpc_str = rpc_payload.str();

		// 3. 优先热接入当前已经在运行的 BAE 窗口（无需重复开新窗口）
		{
			DWORD attach_rc = 1;
			std::string attach_out;
			std::wstring const attach_cmd =
				L"\"" + Utf8ToWide(info.executable_path) + L"\" mcp --attach --permission any-layer";
			if (RunProcessSyncHiddenWithStdin(attach_cmd, rpc_str, attach_rc, attach_out, 10000) &&
			    attach_rc == 0 &&
			    attach_out.find("\"id\":3") != std::string::npos &&
			    attach_out.find("\"isError\":false") != std::string::npos &&
			    attach_out.find("\"ok\":true") != std::string::npos) {
				return {true, "Imported tracking clip into running BAE window"};
			}
		}

		// 4. 若 BAE 未运行，调用官方 `bae.exe mcp --create` 生成原生 .bae 工程并用 bae.exe 打开
		fs::path const bae_proj = work_dir / (clip_p.stem().wstring() + L".bae");
		std::error_code rm_ec;
		fs::remove(bae_proj, rm_ec);

		DWORD create_rc = 1;
		std::string create_out;
		std::wstring const create_cmd =
			L"\"" + Utf8ToWide(info.executable_path) + L"\" mcp --create --permission any-layer \"" + bae_proj.wstring() + L"\"";
		bool const ran_create = RunProcessSyncHiddenWithStdin(create_cmd, rpc_str, create_rc, create_out, 25000);
		if (!ran_create || create_rc != 0 || !fs::is_regular_file(bae_proj, rm_ec)) {
			return {false, "Failed to generate native .bae project via BAE MCP (code " + std::to_string(create_rc) + ")."};
		}

		bool const ok = LaunchProcessDetached(Utf8ToWide(info.executable_path), L"\"" + bae_proj.wstring() + L"\"");
		return ok
			? ActionStatus{true, "Launched BAE with native .bae project & tracking composition"}
			: ActionStatus{false, "Failed to launch BetterEffects (BAE)"};
	}
#else
	(void)bridge_port;
#endif
	return {false, "Unsupported platform or host."};
}

namespace {

int ParseStartFrameFromCompName(std::string const& comp_name, int fallback) noexcept {
	static std::regex const re(R"((?:^|[^A-Za-z0-9])f(\d+)(?:[_-]\d+)?(?:[^A-Za-z0-9]|$))", std::regex::icase);
	std::smatch m;
	if (std::regex_search(comp_name, m, re) && m.size() >= 2) {
		try { return std::stoi(m[1].str()); } catch (...) {}
	}
	return fallback;
}

std::string SanitizeDirToken(std::string s) {
	if (s.empty()) return "comp";
	for (char &c : s) {
		if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) c = '_';
	}
	if (s.size() > 48) s.resize(48);
	return s;
}

/// Extract JSON-RPC response line matching `id` from multi-line stdout of `bae.exe mcp`.
std::optional<nlohmann::json> FindJsonRpcResponseById(std::string const& raw, int target_id) {
	std::istringstream iss(raw);
	std::string line;
	while (std::getline(iss, line)) {
		if (line.find('{') == std::string::npos) continue;
		try {
			auto j = nlohmann::json::parse(line);
			if (j.is_object() && j.contains("id") && j["id"].is_number_integer() && j["id"].get<int>() == target_id) {
				return j;
			}
		} catch (...) {}
	}
	return std::nullopt;
}

std::string FmtAssNum(double v) {
	if (std::fabs(v) < 0.05) v = 0.0;
	char buf[48];
	std::snprintf(buf, sizeof(buf), "%.1f", v);
	std::string s(buf);
	if (s.size() >= 2 && s.substr(s.size() - 2) == ".0") s.resize(s.size() - 2);
	if (s == "-0") s = "0";
	return s;
}

} // namespace

BaePngPullResult PullBaePngSequence(BaePngPullRequest const& req) {
	BaePngPullResult res{};
	res.start_video_frame = req.fallback_start_frame;

	if (!FileExistsUtf8(req.bae_executable_path)) {
		res.error = "BAE executable not configured or not found.";
		return res;
	}

#ifdef _WIN32
	std::string const root_str = req.output_root_dir.empty() ? DefaultBaeRenderOutputDir() : req.output_root_dir;
	auto const ts = std::chrono::duration_cast<std::chrono::seconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
	fs::path const job_dir = fs::u8path(root_str) / ("render_" + std::to_string(ts));
	fs::path const snap_bae = job_dir / "snapshot.bae";
	fs::path const frames_dir = job_dir / "frames";
	std::error_code ec;
	fs::create_directories(frames_dir, ec);

	// Step 1: 读取正在运行的 BAE 当前活动合成（selection_get），并无损克隆工程内存快照
	std::string active_comp_prim;
	std::string active_comp_hint;
	{
		std::ostringstream rpc;
		rpc << "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"Aegisub-Hibiki\",\"version\":\"1.0\"}}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"selection_get\",\"arguments\":{}}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"package_collect\",\"arguments\":{\"output\":\""
		    << EscapeForJson(PathToUtf8(snap_bae)) << "\",\"project_only\":true}}}\n";

		DWORD rc = 1;
		std::string out;
		std::wstring const cmd = L"\"" + Utf8ToWide(req.bae_executable_path) + L"\" --safe-mode mcp --attach";
		if (!RunProcessSyncHiddenWithStdin(cmd, rpc.str(), rc, out, 25000, true) || rc != 0 || !fs::is_regular_file(snap_bae, ec)) {
			res.error = "Cannot attach to running BAE (ensure BAE is open and Window -> Agent Activity -> MCP is enabled).";
			return res;
		}
		if (auto r2 = FindJsonRpcResponseById(out, 2); r2 && r2->contains("result")) {
			try {
				auto txt = (*r2)["result"]["content"][0]["text"].get<std::string>();
				auto sel_j = nlohmann::json::parse(txt);
				if (sel_j.contains("comp") && sel_j["comp"].is_string()) {
					std::string cp = sel_j["comp"].get<std::string>();
					active_comp_prim = cp;
					if (auto slash = cp.rfind('/'); slash != std::string::npos) {
						cp = cp.substr(slash + 1);
					}
					active_comp_hint = std::move(cp);
				}
			} catch (...) {
			}
		}
	}

	// Step 2: 在离线快照上精确匹配目标合成、检测非 Normal 混合模式（如 Multiply/Overlay/Screen），并按需关闭底片视频层
	bool has_non_normal_blend = false;
	bool has_bg_footage = false;
	{
		std::ostringstream jsx;
		jsx << "(function(){\n"
		    << "  var targetHint = \"" << EscapeForJson(active_comp_hint) << "\";\n"
		    << "  var fallbackFrame = " << req.fallback_start_frame << ";\n"
		    << "  function norm(s) { return String(s || '').replace(/[^A-Za-z0-9\\u4e00-\\u9fff]+/g, '_').replace(/^_+|_+$/g, '').toLowerCase(); }\n"
		    << "  var comps = [];\n"
		    << "  for (var i = 1; i <= app.project.numItems; i++) {\n"
		    << "    var it = app.project.item(i);\n"
		    << "    if (it instanceof CompItem) comps.push(it);\n"
		    << "  }\n"
		    << "  if (comps.length === 0) throw new Error('No composition found in BAE project');\n"
		    << "  var comp = null;\n"
		    << "  if (fallbackFrame > 0) {\n"
		    << "    var fRe = new RegExp('(?:^|[^A-Za-z0-9])f' + String(fallbackFrame) + '(?:[_-]\\\\d+)?(?:[^A-Za-z0-9]|$)', 'i');\n"
		    << "    for (var i = comps.length - 1; i >= 0; i--) {\n"
		    << "      if (fRe.test(comps[i].name)) { comp = comps[i]; break; }\n"
		    << "    }\n"
		    << "  }\n"
		    << "  if (!comp && targetHint) {\n"
		    << "    for (var i = 0; i < comps.length; i++) {\n"
		    << "      if (comps[i].name === targetHint) { comp = comps[i]; break; }\n"
		    << "    }\n"
		    << "    if (!comp) {\n"
		    << "      var nh = norm(targetHint);\n"
		    << "      for (var i = 0; i < comps.length; i++) {\n"
		    << "        if (norm(comps[i].name) === nh) { comp = comps[i]; break; }\n"
		    << "      }\n"
		    << "    }\n"
		    << "  }\n"
		    << "  if (!comp && app.project.activeItem && (app.project.activeItem instanceof CompItem)) {\n"
		    << "    comp = app.project.activeItem;\n"
		    << "  }\n"
		    << "  if (!comp) comp = comps[comps.length - 1];\n"
		    << "  var normalBm = (typeof BlendingMode !== 'undefined') ? BlendingMode.NORMAL : 5212;\n"
		    << "  var hasNonNormalBlend = false;\n"
		    << "  var hasBgFootage = false;\n"
		    << "  var hideFootage = " << (req.hide_background_footage ? "true" : "false") << ";\n"
		    << "  for (var i = 1; i <= comp.numLayers; i++) {\n"
		    << "    var l = comp.layer(i);\n"
		    << "    var isBg = !!(l.source && (l.source instanceof FootageItem) && l.hasVideo && !l.nullLayer);\n"
		    << "    if (isBg) {\n"
		    << "      if (l.enabled) hasBgFootage = true;\n"
		    << "      if (hideFootage) l.enabled = false;\n"
		    << "    } else if (l.enabled && (typeof l.blendingMode !== 'undefined') && (l.blendingMode !== normalBm)) {\n"
		    << "      hasNonNormalBlend = true;\n"
		    << "    }\n"
		    << "  }\n"
		    << "  return JSON.stringify({comp: comp.name, width: comp.width, height: comp.height, fps: comp.frameRate, frames: Math.max(1, Math.round(comp.duration * comp.frameRate)), hasNonNormalBlend: hasNonNormalBlend, hasBgFootage: hasBgFootage});\n"
		    << "})();\n";

		std::ostringstream rpc;
		rpc << "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"Aegisub-Hibiki\",\"version\":\"1.0\"}}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"sublayer_set_edit_target\",\"arguments\":{\"id\":\"root\"}}}\n"
		    << "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"script_run\",\"arguments\":{\"source\":\""
		    << EscapeForJson(jsx.str()) << "\"}}}\n";

		DWORD rc = 1;
		std::string out;
		std::wstring const cmd = L"\"" + Utf8ToWide(req.bae_executable_path) + L"\" --safe-mode mcp --permission any-layer \"" + snap_bae.wstring() + L"\"";
		if (!RunProcessSyncHiddenWithStdin(cmd, rpc.str(), rc, out, 25000, true) || rc != 0) {
			res.error = "Failed to inspect cloned BAE snapshot.";
			return res;
		}
		auto r3 = FindJsonRpcResponseById(out, 3);
		if (!r3 || !r3->contains("result")) {
			res.error = "Failed to parse BAE composition info.";
			return res;
		}
		try {
			auto content_txt = (*r3)["result"]["content"][0]["text"].get<std::string>();
			auto inner = nlohmann::json::parse(content_txt);
			auto meta = nlohmann::json::parse(inner["output"]["result"].get<std::string>());
			res.comp_name = meta.value("comp", "Comp");
			res.width = meta.value("width", 1920);
			res.height = meta.value("height", 1080);
			res.fps = meta.value("fps", 23.976023976);
			has_non_normal_blend = meta.value("hasNonNormalBlend", false);
			has_bg_footage = meta.value("hasBgFootage", false);
		} catch (std::exception const& e) {
			res.error = std::string("Invalid BAE metadata JSON: ") + e.what();
			return res;
		}
	}

	res.start_video_frame = ParseStartFrameFromCompName(res.comp_name, req.fallback_start_frame);

	// Helper: render a BAE snapshot comp to PNGs (fast --safe-mode first, auto-fallback to full plugins on failed_effects)
	auto render_snapshot_to_dir = [&](fs::path const& bae_file, fs::path const& out_dir, std::string &err_msg) -> bool {
		fs::create_directories(out_dir, ec);
		fs::path const out_pattern = out_dir / "frame_####.png";
		std::wstring const fast_render_cmd =
			L"\"" + Utf8ToWide(req.bae_executable_path) + L"\" --safe-mode render"
			L" --comp \"" + Utf8ToWide(res.comp_name) + L"\""
			L" --frames all --format png --alpha straight --compression fastest --json"
			L" -o \"" + out_pattern.wstring() + L"\" \"" + bae_file.wstring() + L"\"";

		DWORD ren_rc = 1;
		std::string ren_out;
		bool const fast_ok = RunProcessSyncHidden(fast_render_cmd, ren_rc, ren_out, true, 120000);
		bool need_full_plugins = false;
		if (!fast_ok || (ren_rc != 0 && ren_rc != 2)) {
			need_full_plugins = true;
		} else if (ren_rc == 2 && ren_out.find("\"failed_effects\": []") == std::string::npos &&
		           ren_out.find("\"failed_effects\":[]") == std::string::npos) {
			need_full_plugins = true;
		}

		if (need_full_plugins) {
			for (auto const& entry : fs::directory_iterator(out_dir, ec)) {
				if (entry.is_regular_file(ec)) fs::remove(entry.path(), ec);
			}
			std::wstring const full_render_cmd =
				L"\"" + Utf8ToWide(req.bae_executable_path) + L"\" render"
				L" --comp \"" + Utf8ToWide(res.comp_name) + L"\""
				L" --frames all --format png --alpha straight --compression fastest"
				L" -o \"" + out_pattern.wstring() + L"\" \"" + bae_file.wstring() + L"\"";
			if (!RunProcessSyncHidden(full_render_cmd, ren_rc, ren_out, false, 300000) || (ren_rc != 0 && ren_rc != 2)) {
				err_msg = "BAE render failed (code " + std::to_string(ren_rc) + "): " + ren_out;
				return false;
			}
		}
		return true;
	};

	// Step 3: Render PNG sequence.
	// When enabled foreground layers use non-Normal blend modes (Multiply, Overlay, Screen, etc.) over
	// background footage, collect the target comp WITH its background footage (`project_only: false,
	// reduce: true` so footage never turns into missing-media SMPTE color bars!) and run a dual-pass bake:
	//   Pass A (snap_bae, footage hidden)        -> exact foreground Alpha mask
	//   Pass B (comp_pkg_bae, footage collected) -> true blended RGB colors over real video
	//   Composite -> RGB=Pass B, Alpha=Pass A (100% WYSIWYG color fidelity in VSFilterMod/PGS!)
	bool const dual_pass_blend = req.hide_background_footage && has_non_normal_blend && has_bg_footage;
	if (!dual_pass_blend) {
		if (!render_snapshot_to_dir(snap_bae, frames_dir, res.error)) {
			return res;
		}
	} else {
		fs::path const comp_pkg_dir = job_dir / "comp_pkg";
		fs::path const comp_pkg_bae = comp_pkg_dir / "snapshot_comp.bae";
		fs::create_directories(comp_pkg_dir, ec);

		// Determine prim path for reduced collection of ONLY the target comp's footage (~15-30 MB, ~20ms copy)
		std::string target_prim = (!active_comp_prim.empty() && active_comp_hint == res.comp_name)
			? active_comp_prim
			: ("/comps/" + res.comp_name);

		auto collect_with_footage = [&](std::string const& root_prim) -> bool {
			fs::remove_all(comp_pkg_dir, ec);
			fs::create_directories(comp_pkg_dir, ec);
			std::ostringstream rpc;
			rpc << "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"Aegisub-Hibiki\",\"version\":\"1.0\"}}}\n"
			    << "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
			    << "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"package_collect\",\"arguments\":{\"output\":\""
			    << EscapeForJson(PathToUtf8(comp_pkg_bae)) << "\",\"project_only\":false,\"include_unused\":false";
			if (!root_prim.empty()) {
				rpc << ",\"reduce\":true,\"roots\":[\"" << EscapeForJson(root_prim) << "\"]";
			}
			rpc << "}}}\n";
			DWORD rc = 1;
			std::string out;
			std::wstring const cmd = L"\"" + Utf8ToWide(req.bae_executable_path) + L"\" --safe-mode mcp --attach";
			return RunProcessSyncHiddenWithStdin(cmd, rpc.str(), rc, out, 45000, true) && rc == 0 && fs::is_regular_file(comp_pkg_bae, ec);
		};

		if (!collect_with_footage(target_prim) && !collect_with_footage("")) {
			fs::remove_all(comp_pkg_dir, ec);
			res.error = "Failed to collect BAE comp with background footage for blend-mode baking.";
			return res;
		}

		fs::path const alpha_dir = job_dir / "frames_alpha";
		fs::path const comp_dir = job_dir / "frames_comp";
		if (!render_snapshot_to_dir(snap_bae, alpha_dir, res.error)) {
			fs::remove_all(comp_pkg_dir, ec);
			return res;
		}
		if (!render_snapshot_to_dir(comp_pkg_bae, comp_dir, res.error)) {
			fs::remove_all(comp_pkg_dir, ec);
			fs::remove_all(alpha_dir, ec);
			return res;
		}

		std::vector<fs::path> alpha_files;
		std::vector<fs::path> comp_files;
		for (auto const& e : fs::directory_iterator(alpha_dir, ec)) {
			if (e.is_regular_file(ec) && ToLowerAscii(PathToUtf8(e.path().extension())) == ".png") {
				alpha_files.push_back(e.path());
			}
		}
		for (auto const& e : fs::directory_iterator(comp_dir, ec)) {
			if (e.is_regular_file(ec) && ToLowerAscii(PathToUtf8(e.path().extension())) == ".png") {
				comp_files.push_back(e.path());
			}
		}
		std::sort(alpha_files.begin(), alpha_files.end());
		std::sort(comp_files.begin(), comp_files.end());

		size_t const n_pair = std::min(alpha_files.size(), comp_files.size());
		if (n_pair == 0) {
			fs::remove_all(comp_pkg_dir, ec);
			fs::remove_all(alpha_dir, ec);
			fs::remove_all(comp_dir, ec);
			res.error = "BAE dual-pass blend render produced no PNG frames.";
			return res;
		}

		std::atomic<size_t> next_i{0};
		std::mutex err_mtx;
		std::string comp_err;
		unsigned const nw = static_cast<unsigned>(std::min<size_t>(std::max(1u, std::min(std::thread::hardware_concurrency(), 8u)), n_pair));
		std::vector<std::thread> workers;
		workers.reserve(nw);
		for (unsigned t = 0; t < nw; ++t) {
			workers.emplace_back([&]() {
				while (true) {
					size_t const k = next_i.fetch_add(1);
					if (k >= n_pair) break;
					fs::path const dst = frames_dir / alpha_files[k].filename();
					std::string eerr;
					if (!CompositeBakedRgbWithAlphaMaskPng(
							PathToUtf8(comp_files[k]), PathToUtf8(alpha_files[k]), PathToUtf8(dst), &eerr)) {
						std::lock_guard lk(err_mtx);
						if (comp_err.empty()) comp_err = eerr;
					}
				}
			});
		}
		for (auto &w : workers) w.join();

		fs::remove_all(alpha_dir, ec);
		fs::remove_all(comp_dir, ec);
		fs::remove_all(comp_pkg_dir, ec);
		if (!comp_err.empty()) {
			res.error = "Failed to composite BAE blend RGB+Alpha frames: " + comp_err;
			return res;
		}
	}

	for (auto const& entry : fs::directory_iterator(frames_dir, ec)) {
		if (!entry.is_regular_file(ec)) continue;
		if (ToLowerAscii(PathToUtf8(entry.path().extension())) == ".png") {
			res.frame_files.push_back(PathToUtf8(entry.path()));
		}
	}
	std::sort(res.frame_files.begin(), res.frame_files.end());
	if (res.frame_files.empty()) {
		res.error = "BAE render succeeded but produced no PNG frames.";
		return res;
	}
	res.png_dir = PathToUtf8(frames_dir);
	res.ok = true;
#else
	res.error = "BAE PNG pull is currently implemented on Windows.";
#endif
	return res;
}

} // namespace hibiki
