// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file color_click_sequencer.h
/// @brief Pure single-vs-double-click state machine for edit-box color buttons (AmusementClub pattern)
///        plus ASS hexadecimal alpha parsing utilities.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hibiki {

enum class ColorClickAction : uint8_t {
	None,
	PassEvent,
	SwallowEvent,
	DeferOpen,
	OpenDialog,
	RunPick,
};

/// Resolves single click (open color dialog after double-click window) vs double click
/// (reroute straight into video eyedropper pick) while accounting for wxMSW's button message
/// sequence (both WM_LBUTTONDBLCLK and rapid second WM_LBUTTONDOWN/BN_CLICKED).
class ColorClickSequencer {
public:
	void OnPlainPress() noexcept {
		// Only reset swallow debt when starting a fresh click outside an active double-click window.
		if (!pending_) {
			swallow_debt_ = 0;
		}
	}

	ColorClickAction OnDoublePress(void const* button) noexcept {
		if (!pending_ || button != pending_button_) {
			return ColorClickAction::PassEvent;
		}
		pending_ = false;
		pending_button_ = nullptr;
		++swallow_debt_;
		return ColorClickAction::RunPick;
	}

	ColorClickAction OnButtonClick(void const* button) noexcept {
		if (swallow_debt_ > 0) {
			--swallow_debt_;
			return ColorClickAction::SwallowEvent;
		}
		// Fallback for platforms / high-DPI micro-jitter where a rapid second click arrives
		// as a second BN_CLICKED without WM_LBUTTONDBLCLK while the first click is still pending.
		if (pending_ && button == pending_button_) {
			pending_ = false;
			pending_button_ = nullptr;
			return ColorClickAction::RunPick;
		}
		pending_ = true;
		pending_button_ = button;
		return ColorClickAction::DeferOpen;
	}

	ColorClickAction OnWindowExpired() noexcept {
		if (!pending_) {
			return ColorClickAction::None;
		}
		pending_ = false;
		pending_button_ = nullptr;
		return ColorClickAction::OpenDialog;
	}

	void Reset() noexcept {
		pending_ = false;
		pending_button_ = nullptr;
		swallow_debt_ = 0;
	}

	bool IsPending() const noexcept { return pending_; }

private:
	bool pending_ = false;
	void const* pending_button_ = nullptr;
	int swallow_debt_ = 0;
};

/// Parse ASS-style or bare hexadecimal alpha strings: "&H80&", "&H80", "H80", "0x80", "80".
inline std::optional<uint8_t> ParseAssHexAlpha(std::string_view input) noexcept {
	while (!input.empty() && (input.front() == ' ' || input.front() == '\t')) input.remove_prefix(1);
	while (!input.empty() && (input.back() == ' ' || input.back() == '\t')) input.remove_suffix(1);
	if (input.empty()) return std::nullopt;

	if (input.front() == '&') input.remove_prefix(1);
	if (!input.empty() && (input.front() == 'H' || input.front() == 'h')) {
		input.remove_prefix(1);
	} else if (input.size() >= 2 && input[0] == '0' && (input[1] == 'x' || input[1] == 'X')) {
		input.remove_prefix(2);
	}
	if (!input.empty() && input.back() == '&') input.remove_suffix(1);
	if (input.empty() || input.size() > 2) return std::nullopt;

	unsigned int val = 0;
	for (char ch : input) {
		unsigned int digit = 0;
		if (ch >= '0' && ch <= '9') digit = static_cast<unsigned int>(ch - '0');
		else if (ch >= 'a' && ch <= 'f') digit = static_cast<unsigned int>(ch - 'a' + 10);
		else if (ch >= 'A' && ch <= 'F') digit = static_cast<unsigned int>(ch - 'A' + 10);
		else return std::nullopt;
		val = (val << 4) | digit;
	}
	return static_cast<uint8_t>(val);
}

inline std::string FormatAssHexAlpha(uint8_t alpha) {
	static constexpr char kHex[] = "0123456789ABCDEF";
	std::string out = "&H00&";
	out[2] = kHex[(alpha >> 4) & 0xF];
	out[3] = kHex[alpha & 0xF];
	return out;
}

} // namespace hibiki
