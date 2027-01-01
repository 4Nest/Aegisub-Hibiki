// Copyright (c) 2026, Aegisub contributors
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include <wx/window.h>

namespace dpi {
#ifdef __WXMSW__
	inline bool enabled = true;
#else
	inline constexpr bool enabled = false;
#endif

	template<typename T>
	T FromDIP(const wxWindow *window, T value) {
#ifdef __WXMSW__
		if (!enabled || !window) return value;
#endif
		return window ? window->FromDIP(value) : value;
	}

	inline int ToDIP(const wxWindow *window, int value) {
#ifdef __WXMSW__
		if (!enabled || !window) return value;
#endif
		return window ? window->ToDIP(value) : value;
	}
}
