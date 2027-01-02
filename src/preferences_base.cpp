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

/// @file preferences_base.cpp
/// @brief Base preferences dialogue classes
/// @ingroup configuration_ui

#include "preferences_base.h"

#include "colour_button.h"
#include "compat.h"
#include "dpi.h"
#include "options.h"
#include "preferences.h"

#include <libaegisub/exception.h>
#include <libaegisub/path.h>

#include <algorithm>

#include <wx/checkbox.h>
#include <wx/combobox.h>
#include <wx/dataview.h>
#include <wx/dirdlg.h>
#include <wx/event.h>
#include <wx/fontdlg.h>
#include <wx/listctrl.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/treectrl.h>
#include <wx/treebook.h>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

#undef Bool

#define OPTION_UPDATER(type, evttype, opt, body)                            \
	class type {                                                            \
		std::string name;                                                   \
		Preferences *parent;                                                \
	public:                                                                 \
		type(std::string const& n, Preferences *p) : name(n), parent(p) { } \
		void operator()(evttype& evt) {                                     \
			evt.Skip();                                                     \
			parent->SetOption(std::make_unique<agi::opt>(name, body));      \
		}                                                                   \
	}

OPTION_UPDATER(StringUpdater, wxCommandEvent, OptionValueString, from_wx(evt.GetString()));
OPTION_UPDATER(IntUpdater, wxSpinEvent, OptionValueInt, evt.GetInt());
OPTION_UPDATER(IntCBUpdater, wxCommandEvent, OptionValueInt, evt.GetInt());
OPTION_UPDATER(DoubleUpdater, wxSpinDoubleEvent, OptionValueDouble, evt.GetValue());
OPTION_UPDATER(BoolUpdater, wxCommandEvent, OptionValueBool, !!evt.GetInt());
OPTION_UPDATER(ColourUpdater, ValueEvent<agi::Color>, OptionValueColor, evt.Get());

class StringChoiceUpdater {
	std::string name;
	Preferences *parent;
	wxArrayString values;

public:
	StringChoiceUpdater(std::string const& n, Preferences *p, const wxArrayString &values) : name(n), parent(p), values(values) { }
	void operator()(wxCommandEvent& evt) {
		evt.Skip();
		parent->SetOption(std::make_unique<agi::OptionValueString>(name, from_wx(values[evt.GetInt()])));
	}
};

static void browse_button(wxTextCtrl *ctrl) {
	wxDirDialog dlg(nullptr, _("Please choose the folder:"), config::path->Decode(from_wx(ctrl->GetValue())).wstring());
	if (dlg.ShowModal() == wxID_OK) {
		wxString dir = dlg.GetPath();
		if (!dir.empty())
			ctrl->SetValue(dir);
	}
}

static void font_button(Preferences *parent, wxTextCtrl *name, wxSpinCtrl *size) {
	wxFont font = *wxNORMAL_FONT;
	wxString fontname = name->GetValue();
	if (!fontname.empty()) font.SetFaceName(fontname);
	font.SetPointSize(size->GetValue());
	font = wxGetFontFromUser(parent, font);
	if (font.IsOk()) {
		name->SetValue(font.GetFaceName());
		size->SetValue(font.GetPointSize());
		// wxGTK doesn't generate wxEVT_SPINCTRL from SetValue
		wxSpinEvent evt(wxEVT_SPINCTRL);
		evt.SetInt(font.GetPointSize());
		size->ProcessWindowEvent(evt);
	}
}

namespace {
bool is_self_scrolling_control(wxWindow const *win) {
	if (!win) return false;
	if (dynamic_cast<wxDataViewCtrl const *>(win)) return true;
	if (dynamic_cast<wxListCtrl const *>(win)) return true;
	if (dynamic_cast<wxTreeCtrl const *>(win)) return true;
	if (auto const *tc = dynamic_cast<wxTextCtrl const *>(win)) {
		if (tc->IsMultiLine()) return true;
	}
	return false;
}

bool should_let_control_handle_wheel(wxWindow *win) {
	if (!win) return false;

	// 下拉框仅在列表实际展开时自行响应滚轮，未展开时优先滚动设置页防止误改选项
	if (auto *cb = dynamic_cast<wxComboBox *>(win)) {
#ifdef __WXMSW__
		if (cb->GetHWND() && ::SendMessage(static_cast<HWND>(cb->GetHWND()), CB_GETDROPPEDSTATE, 0, 0))
			return true;
#else
		if (cb->IsPopupShown())
			return true;
#endif
		return false;
	}

	// 数值微调框仅在明确获得键盘焦点时响应滚轮，防止路过滚动时误改数值
	if (dynamic_cast<wxSpinCtrl *>(win) || dynamic_cast<wxSpinCtrlDouble *>(win)) {
		wxWindow *focused = wxWindow::FindFocus();
		return focused && (focused == win || focused->GetParent() == win);
	}

	// Windows 下 wxSpinCtrl 的内部编辑框子控件
	if (win->GetParent() && (dynamic_cast<wxSpinCtrl *>(win->GetParent()) || dynamic_cast<wxSpinCtrlDouble *>(win->GetParent()))) {
		wxWindow *focused = wxWindow::FindFocus();
		return focused && (focused == win || focused == win->GetParent());
	}

	return false;
}
}

void OptionPage::InitScrolling(int style) {
	page_style = style;
	if (style & PAGE_NO_SCROLL) {
		SetScrollbars(0, 0, 0, 0);
	}
	else if (style & PAGE_SCROLL) {
		int const scroll_step = dpi::FromDIP(this, 20);
		SetScrollRate(scroll_step, scroll_step);
	}
	else {
		// 默认所有表单设置页开启垂直滚动，避免配置项增多后被窗口高度截断
		int const scroll_step = dpi::FromDIP(this, 20);
		SetScrollRate(0, scroll_step);
	}
	DisableKeyboardScrolling();
	Bind(wxEVT_SIZE, &OptionPage::OnSizeLayout, this);
}

void OptionPage::BindWheelRecursive(wxWindow *win) {
	if (!win) return;
	if (win != this && is_self_scrolling_control(win)) return;

	win->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent &evt) {
		auto *src = dynamic_cast<wxWindow *>(evt.GetEventObject());
		if (should_let_control_handle_wheel(src)) {
			evt.Skip();
			return;
		}
		if (!HandleMouseWheel(evt))
			evt.Skip();
	});

	for (wxWindow *child : win->GetChildren())
		BindWheelRecursive(child);
}

void OptionPage::UpdateScrollLayout() {
	if (in_size_layout || (page_style & PAGE_NO_SCROLL) || !GetSizer())
		return;

	in_size_layout = true;
	if (!(page_style & PAGE_SCROLL)) {
		// 仅垂直滚动时让内容宽度严格跟随客户区（扣减垂直滚动条宽度），防止遮挡右侧控件
		int const client_w = GetClientSize().x;
		if (client_w > 0) {
			wxSize const min_sz = GetSizer()->CalcMin();
			SetVirtualSize(client_w, std::max(GetClientSize().y, min_sz.y));
			AdjustScrollbars();
			Layout();
			// 若首次排布导致垂直滚动条显隐，客户区宽度可能变化，再同步一次
			int const updated_w = GetClientSize().x;
			if (updated_w > 0 && updated_w != client_w) {
				wxSize const updated_min = GetSizer()->CalcMin();
				SetVirtualSize(updated_w, std::max(GetClientSize().y, updated_min.y));
				AdjustScrollbars();
				Layout();
			}
		}
	}
	else {
		FitInside();
		AdjustScrollbars();
		Layout();
	}
	in_size_layout = false;
}

void OptionPage::OnSizeLayout(wxSizeEvent &evt) {
	evt.Skip();
	UpdateScrollLayout();
}

void OptionPage::FinalizeLayout() {
	// 解除各页面末尾 SetSizerAndFit 锁死的最小尺寸，否则会被 host 撑大裁切而无法出现滚动条
	SetMinSize(wxSize(0, 0));

	if (!(page_style & PAGE_NO_SCROLL)) {
		FitInside();
		BindWheelRecursive(this);
	}
	Layout();
}

bool OptionPage::HandleMouseWheel(wxMouseEvent &evt) {
	if (page_style & PAGE_NO_SCROLL)
		return false;

	int ux = 0, uy = 0;
	GetScrollPixelsPerUnit(&ux, &uy);
	if (uy <= 0)
		return false;

	int vw = 0, vh = 0;
	GetVirtualSize(&vw, &vh);
	int cw = 0, ch = 0;
	GetClientSize(&cw, &ch);
	int const max_y = (vh > ch) ? ((vh - ch + uy - 1) / uy) : 0;
	if (max_y <= 0)
		return false;

	int const delta = evt.GetWheelDelta() > 0 ? evt.GetWheelDelta() : 120;
	wheel_accum += evt.GetWheelRotation();
	int const notches = wheel_accum / delta;
	if (notches == 0)
		return true;
	wheel_accum -= notches * delta;

	int const lines = std::max(1, evt.GetLinesPerAction());
	int vx = 0, vy = 0;
	GetViewStart(&vx, &vy);
	int const next_y = std::clamp(vy - notches * lines, 0, max_y);
	if (next_y != vy)
		Scroll(vx, next_y);
	return true;
}

OptionPage::OptionPage(wxTreebook *book, Preferences *parent, wxString name, int style)
: wxScrolled<wxPanel>(book, -1, wxDefaultPosition, wxDefaultSize, wxVSCROLL)
, sizer(new wxBoxSizer(wxVERTICAL))
, parent(parent)
{
	if (style & PAGE_SUB)
		book->AddSubPage(this, name, false);
	else
		book->AddPage(this, name, false);

	InitScrolling(style);
}

OptionPage::OptionPage(wxWindow *host, Preferences *parent, int style)
: wxScrolled<wxPanel>(host, -1, wxDefaultPosition, wxDefaultSize, wxVSCROLL)
, sizer(new wxBoxSizer(wxVERTICAL))
, parent(parent)
{
	InitScrolling(style);
}

template<class T>
void OptionPage::Add(PageSection section, wxString const& label, T *control) {
	section.sizer->Add(new wxStaticText(section.box, -1, label), 1, wxALIGN_CENTRE_VERTICAL);
	section.sizer->Add(control, wxSizerFlags().Expand());
}

void OptionPage::CellSkip(PageSection section) {
	section.sizer->AddStretchSpacer();
}

wxControl *OptionPage::OptionAdd(PageSection section, const wxString &name, const char *opt_name, OptionAddArgs kwargs) {
	parent->AddChangeableOption(opt_name);
	const auto opt = OPT_GET(opt_name);

	switch (opt->GetType()) {
		case agi::OptionType::Bool: {
			auto cb = new wxCheckBox(section.box, -1, name);
			section.sizer->Add(cb, 1, wxEXPAND, 0);
			cb->SetValue(opt->GetBool());
			cb->Bind(wxEVT_CHECKBOX, BoolUpdater(opt_name, parent));
			return cb;
		}

		case agi::OptionType::Int: {
			auto sc = new wxSpinCtrl(section.box, -1, std::to_wstring((int)opt->GetInt()), wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, kwargs.min, kwargs.max, opt->GetInt());
			sc->Bind(wxEVT_SPINCTRL, IntUpdater(opt_name, parent));
			Add(section, name, sc);
			return sc;
		}

		case agi::OptionType::Double: {
			auto scd = new wxSpinCtrlDouble(section.box, -1, std::to_wstring(opt->GetDouble()), wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, kwargs.min, kwargs.max, opt->GetDouble(), kwargs.inc);
			scd->Bind(wxEVT_SPINCTRLDOUBLE, DoubleUpdater(opt_name, parent));
			Add(section, name, scd);
			return scd;
		}

		case agi::OptionType::String: {
			auto text = new wxTextCtrl(section.box, -1 , to_wx(opt->GetString()));
			text->Bind(wxEVT_TEXT, StringUpdater(opt_name, parent));
			Add(section, name, text);
			return text;
		}

		case agi::OptionType::Color: {
			auto cb = new ColourButton(section.box, dpi::FromDIP(this, wxSize(40, 10)), kwargs.alpha, opt->GetColor());
			cb->Bind(EVT_COLOR, ColourUpdater(opt_name, parent));
			Add(section, name, cb);
			return cb;
		}

		default:
			throw agi::InternalError("Unsupported type");
	}
}

void OptionPage::OptionChoice(PageSection section, const wxString &name, const wxArrayString &choices, const char *opt_name, bool translate) {
	parent->AddChangeableOption(opt_name);
	const auto opt = OPT_GET(opt_name);

	wxArrayString choices_translated;
	if (translate) {
		choices_translated.reserve(choices.size());
		std::transform(choices.begin(), choices.end(), std::back_inserter(choices_translated), [](const wxString &s) { return wxGetTranslation(s); });
	}

	auto cb = new wxComboBox(section.box, -1, wxEmptyString, wxDefaultPosition, wxDefaultSize, translate ? choices_translated : choices, wxCB_READONLY | wxCB_DROPDOWN);
	Add(section, name, cb);

	switch (opt->GetType()) {
		case agi::OptionType::Int: {
			int val = opt->GetInt();
			cb->Select(val < (int)choices.size() ? val : 0);
			cb->Bind(wxEVT_COMBOBOX, IntCBUpdater(opt_name, parent));
			break;
		}
		case agi::OptionType::String: {
			wxString val(to_wx(opt->GetString()));
			if (translate)
				val = wxGetTranslation(val);

			if (cb->FindString(val) != wxNOT_FOUND)
				cb->SetStringSelection(val);
			else if (!choices.empty())
				cb->SetSelection(0);
			cb->Bind(wxEVT_COMBOBOX, StringChoiceUpdater(opt_name, parent, choices));
			break;
		}

		default:
			throw agi::InternalError("Unsupported type");
	}
}

PageSection OptionPage::PageSizer(wxString name) {
	auto tmp_sizer = new wxStaticBoxSizer(wxHORIZONTAL, this, name);
	sizer->Add(tmp_sizer, 0, wxEXPAND | wxRIGHT, dpi::FromDIP(this, 6));
	int const gap = dpi::FromDIP(this, 5);
	auto flex = new wxFlexGridSizer(2, gap, gap);
	flex->AddGrowableCol(0, 1);
	tmp_sizer->Add(flex, 1, wxEXPAND, 5);
	sizer->AddSpacer(dpi::FromDIP(this, 8));
	return {flex, tmp_sizer->GetStaticBox()};
}

void OptionPage::OptionBrowse(PageSection section, const wxString &name, const char *opt_name, wxControl *enabler, bool do_enable) {
	parent->AddChangeableOption(opt_name);
	const auto opt = OPT_GET(opt_name);

	if (opt->GetType() != agi::OptionType::String)
		throw agi::InternalError("Option must be agi::OptionType::String for BrowseButton.");

	auto text = new wxTextCtrl(section.box, -1 , to_wx(opt->GetString()));
	text->SetMinSize(dpi::FromDIP(this, wxSize(160, -1)));
	text->Bind(wxEVT_TEXT, StringUpdater(opt_name, parent));

	auto browse = new wxButton(section.box, -1, _("Browse..."));
	browse->Bind(wxEVT_BUTTON, std::bind(browse_button, text));

	auto button_sizer = new wxBoxSizer(wxHORIZONTAL);
	button_sizer->Add(text, wxSizerFlags(1).CenterVertical());
	button_sizer->Add(browse, wxSizerFlags().CenterVertical());

	Add(section, name, button_sizer);

	if (enabler) {
		if (do_enable) {
			EnableIfChecked(enabler, text);
			EnableIfChecked(enabler, browse);
		}
		else {
			DisableIfChecked(enabler, text);
			DisableIfChecked(enabler, browse);
		}
	}
}

void OptionPage::OptionFont(PageSection section, std::string opt_prefix) {
	const auto face_opt = OPT_GET(opt_prefix + "Font Face");
	const auto size_opt = OPT_GET(opt_prefix + "Font Size");

	parent->AddChangeableOption(face_opt->GetName());
	parent->AddChangeableOption(size_opt->GetName());

	auto font_name = new wxTextCtrl(section.box, -1, to_wx(face_opt->GetString()));
	font_name->SetMinSize(dpi::FromDIP(this, wxSize(160, -1)));
	font_name->Bind(wxEVT_TEXT, StringUpdater(face_opt->GetName().c_str(), parent));
	font_name->SetHint(wxNORMAL_FONT->GetFaceName());

	auto font_size = new wxSpinCtrl(section.box, -1, std::to_wstring((int)size_opt->GetInt()), wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 3, 42, size_opt->GetInt());
	font_size->Bind(wxEVT_SPINCTRL, IntUpdater(size_opt->GetName().c_str(), parent));

	auto pick_btn = new wxButton(section.box, -1, _("Choose..."));
	pick_btn->Bind(wxEVT_BUTTON, std::bind(font_button, parent, font_name, font_size));

	auto button_sizer = new wxBoxSizer(wxHORIZONTAL);
	button_sizer->Add(font_name, wxSizerFlags(1).CenterVertical());
	button_sizer->Add(pick_btn, wxSizerFlags().CenterVertical());

	Add(section, _("Font Face"), button_sizer);
	Add(section, _("Font Size"), font_size);
}

void OptionPage::EnableIfChecked(wxControl *cbx, wxControl *ctrl) {
	auto cb = dynamic_cast<wxCheckBox*>(cbx);
	if (!cb) return;

	ctrl->Enable(cb->IsChecked());
	cb->Bind(wxEVT_CHECKBOX, [=](wxCommandEvent& evt) { ctrl->Enable(!!evt.GetInt()); evt.Skip(); });
}

void OptionPage::DisableIfChecked(wxControl *cbx, wxControl *ctrl) {
	auto cb = dynamic_cast<wxCheckBox*>(cbx);
	if (!cb) return;

	ctrl->Enable(!cb->IsChecked());
	cb->Bind(wxEVT_CHECKBOX, [=](wxCommandEvent& evt) { ctrl->Enable(!evt.GetInt()); evt.Skip(); });
}
