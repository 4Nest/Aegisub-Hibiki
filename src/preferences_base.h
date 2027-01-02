// Copyright (c) 2010, Amar Takhar <verm@aegisub.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

/// @file preferences_base.h
/// @brief Base preferences dialogue classes
/// @see preferences_base.cpp
/// @ingroup configuration_ui

#pragma once

#include <wx/panel.h>
#include <wx/scrolwin.h>

class Preferences;
class wxControl;
class wxFlexGridSizer;
class wxSizer;
class wxString;
class wxTreebook;

struct PageSection {
	// Create controls in a section with the box as a parent and add them to the sizer.
	wxFlexGridSizer *sizer;
	wxWindow *box;
};

struct OptionAddArgs {
	double min = 0;
	double max = INT_MAX;
	double inc = 1;
	bool alpha = false;
};

class OptionPage : public wxScrolled<wxPanel> {
	int page_style = PAGE_DEFAULT;
	int wheel_accum = 0;
	bool in_size_layout = false;

	template<class T>
	void Add(PageSection section, wxString const& label, T *control);
	void InitScrolling(int style);
	void BindWheelRecursive(wxWindow *win);
	void OnSizeLayout(wxSizeEvent &evt);
public:
	enum Style {
		PAGE_DEFAULT    =   0x00000000,
		PAGE_SCROLL     =   0x00000001,
		PAGE_SUB        =   0x00000002,
		PAGE_NO_SCROLL  =   0x00000004
	};

	wxSizer *sizer;
	Preferences *parent;
	PageSection PageSizer(wxString name);

	void CellSkip(PageSection section);

	wxControl *OptionAdd(PageSection section, const wxString &name, const char *opt_name, OptionAddArgs kwargs = {});
	void OptionChoice(PageSection section, const wxString &name, const wxArrayString &choices, const char *opt_name, bool translate = false);
	void OptionBrowse(PageSection section, const wxString &name, const char *opt_name, wxControl *enabler = nullptr, bool do_enable = false);
	void OptionFont(PageSection section, std::string opt_prefix);

	/// Enable ctrl only when cbx is checked
	void EnableIfChecked(wxControl *cbx, wxControl *ctrl);
	/// Enable ctrl only when cbx is not checked
	void DisableIfChecked(wxControl *cbx, wxControl *ctrl);

	/// Finalize scrollable layout and attach mouse wheel routing for child controls
	void FinalizeLayout();
	/// Recalculate virtual size and scrollbar geometry against current client size
	void UpdateScrollLayout();
	/// Handle a mouse wheel event routed from this page, a child control, or the host dialog
	bool HandleMouseWheel(wxMouseEvent &evt);

	OptionPage(wxTreebook *book, Preferences *parent, wxString name, int style = PAGE_DEFAULT);
	OptionPage(wxWindow *host, Preferences *parent, int style = PAGE_DEFAULT);
};
