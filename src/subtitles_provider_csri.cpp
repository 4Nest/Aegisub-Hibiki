// Copyright (c) 2007, Rodrigo Braz Monteiro
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
//   * Redistributions of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//   * Redistributions in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//   * Neither the name of the Aegisub Group nor the names of its contributors
//     may be used to endorse or promote products derived from this software
//     without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Aegisub Project http://www.aegisub.org/

/// @file subtitles_provider_csri.cpp
/// @brief Wrapper for CSRI-based subtitle renderers
/// @ingroup subtitle_rendering
///

#ifdef WITH_CSRI
#include "subtitles_provider_csri.h"

#include "include/aegisub/subtitles_provider.h"
#include "subtitle_format_ass.h"
#include "video_frame.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

#ifdef WIN32
#define CSRIAPI
#endif

#include <csri/csri.h>

namespace {
// CSRI renderers are not required to be thread safe (and VSFilter very much
// is not)
std::mutex csri_mutex;
std::string active_script_dir;

bool IsAbsoluteImgPath(std::string_view p) {
	if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') return true;
	if (!p.empty() && (p[0] == '/' || p[0] == '\\')) return true;
	return false;
}

std::string PathToForwardUtf8(std::filesystem::path const& p) {
	auto u8 = p.u8string();
	std::string s(reinterpret_cast<char const*>(u8.data()), u8.size());
	std::replace(s.begin(), s.end(), '\\', '/');
	return s;
}

// Resolve relative \$img(...) / \~vmoe~$img(...) paths in memory buffer before passing to csri_open_mem,
// because csri_open_mem has no file path context for VSFilterMod to locate script-relative PNG assets.
bool RewriteVsModImgPathsForMem(const char *data, size_t len, std::string const& base_dir, std::string &out) {
	std::string_view const src(data, len);
	if (src.find("img(") == std::string_view::npos) return false;

	out.clear();
	out.reserve(len + 1024);
	size_t pos = 0;
	bool modified = false;

	while (pos < src.size()) {
		size_t hit = src.find("img(", pos);
		if (hit == std::string_view::npos) {
			out.append(src.substr(pos));
			break;
		}
		// Match \[1-4]img( or \~vmoe~[1-4]img(
		bool is_vsmod_img = false;
		if (hit >= 2 && src[hit - 1] >= '1' && src[hit - 1] <= '4') {
			if (src[hit - 2] == '\\') {
				is_vsmod_img = true;
			} else if (hit >= 8 && src.substr(hit - 8, 7) == "\\~vmoe~") {
				is_vsmod_img = true;
			}
		}
		if (!is_vsmod_img) {
			out.append(src.substr(pos, hit + 4 - pos));
			pos = hit + 4;
			continue;
		}

		size_t const arg_start = hit + 4;
		size_t arg_end = arg_start;
		while (arg_end < src.size() && src[arg_end] != ',' && src[arg_end] != ')' && src[arg_end] != '\n' && src[arg_end] != '\r') {
			++arg_end;
		}
		out.append(src.substr(pos, arg_start - pos));

		std::string_view raw_arg = src.substr(arg_start, arg_end - arg_start);
		while (!raw_arg.empty() && (raw_arg.front() == ' ' || raw_arg.front() == '\t')) raw_arg.remove_prefix(1);
		while (!raw_arg.empty() && (raw_arg.back() == ' ' || raw_arg.back() == '\t')) raw_arg.remove_suffix(1);

		if (!raw_arg.empty()) {
			if (IsAbsoluteImgPath(raw_arg)) {
				std::string fixed(raw_arg);
				std::replace(fixed.begin(), fixed.end(), '\\', '/');
				if (fixed != raw_arg) modified = true;
				out.append(fixed);
			} else if (!base_dir.empty()) {
				std::error_code ec;
				std::filesystem::path full = std::filesystem::u8path(base_dir) / std::filesystem::u8path(std::string(raw_arg));
				std::filesystem::path norm = std::filesystem::weakly_canonical(full, ec);
				std::string const resolved = PathToForwardUtf8(ec ? full.lexically_normal() : norm);
				out.append(resolved);
				modified = true;
			} else {
				out.append(raw_arg);
			}
		}
		pos = arg_end;
	}
	return modified;
}

struct closer {
	void operator()(csri_inst *inst) { if (inst) csri_close(inst); }
};

class CSRISubtitlesProvider final : public SubtitlesProvider {
	std::unique_ptr<csri_inst, closer> instance;
	csri_rend *renderer = nullptr;

	void LoadSubtitles(const char *data, size_t len) override {
		std::lock_guard<std::mutex> lock(csri_mutex);
		std::string rewritten;
		if (RewriteVsModImgPathsForMem(data, len, active_script_dir, rewritten)) {
			instance.reset(csri_open_mem(renderer, rewritten.data(), rewritten.size(), nullptr));
		} else {
			instance.reset(csri_open_mem(renderer, data, len, nullptr));
		}
	}

public:
	CSRISubtitlesProvider(std::string subType);

	void DrawSubtitles(VideoFrame &dst, double time) override;
};

CSRISubtitlesProvider::CSRISubtitlesProvider(std::string type) {
	std::lock_guard<std::mutex> lock(csri_mutex);
	for (csri_rend *cur = csri_renderer_default(); cur; cur = csri_renderer_next(cur)) {
		if (type == csri_renderer_info(cur)->name) {
			renderer = cur;
			break;
		}
	}

	if (!renderer)
		throw agi::InternalError("CSRI renderer vanished between initial list and creation?");
}

void CSRISubtitlesProvider::DrawSubtitles(VideoFrame &dst, double time) {
	if (!instance) return;

	csri_frame frame;
	if (dst.flipped) {
		frame.planes[0] = dst.data.data() + (dst.height-1) * dst.width * 4;
		frame.strides[0] = -(signed)dst.width * 4;
	}
	else {
		frame.planes[0] = dst.data.data();
		frame.strides[0] = dst.width * 4;
	}
	frame.pixfmt = CSRI_F_BGR_;

	csri_fmt format = { frame.pixfmt, static_cast<unsigned>(dst.width), static_cast<unsigned>(dst.height) };

	std::lock_guard<std::mutex> lock(csri_mutex);
	if (!csri_request_fmt(instance.get(), &format))
		// Add 1e-9 to guard against floating point imprecision errors on int -> float -> *1000 -> int round trips
		csri_render(instance.get(), &frame, time + 1e-9);
}
}

namespace csri {
std::vector<std::string> List() {
	std::vector<std::string> final;
	for (csri_rend *cur = csri_renderer_default(); cur; cur = csri_renderer_next(cur)) {
		std::string name(csri_renderer_info(cur)->name);
		if (name.find("aegisub") != name.npos)
			final.insert(final.begin(), name);
		else
			final.push_back(name);
	}
	return final;
}

std::unique_ptr<SubtitlesProvider> Create(std::string const& name, agi::BackgroundRunner *) {
	return std::make_unique<CSRISubtitlesProvider>(name);
}

void SetActiveScriptDir(std::string dir_utf8) {
	std::lock_guard<std::mutex> lock(csri_mutex);
	active_script_dir = std::move(dir_utf8);
}
}
#endif // WITH_CSRI
