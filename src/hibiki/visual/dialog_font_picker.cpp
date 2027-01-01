// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/dialog_font_picker.h"

#include "compat.h"
#include "options.h"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/dcbuffer.h>
#include <wx/dialog.h>
#include <wx/font.h>
#include <wx/fontdlg.h>
#include <wx/fontenum.h>
#include <wx/listbox.h>
#include <wx/panel.h>
#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/srchctrl.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/tglbtn.h>
#include <wx/timer.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwrite.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace hibiki {

namespace {

constexpr char const *kOptRecent = "Hibiki/Font/Recent";
constexpr char const *kOptFavorites = "Hibiki/Font/Favorites";
constexpr int kMaxRecent = 24;
constexpr int kLivePreviewMs = 16;

struct CatalogFontEntry {
	std::string primary_name;         ///< Name written to ASS (\fn) — matches GDI/libass family name
	std::vector<std::string> aliases; ///< Alternate locale names (e.g. English <-> Chinese)
	bool supports_vertical = false;   ///< True if GDI exposes "@<primary_name>"
};

std::string StripVerticalPrefix(std::string const& name) {
	if (!name.empty() && name[0] == '@') return name.substr(1);
	return name;
}

bool HasVerticalPrefix(std::string const& name) {
	return !name.empty() && name[0] == '@';
}

std::string ApplyVerticalPrefix(std::string const& name, bool want_vertical) {
	std::string bare = StripVerticalPrefix(name);
	if (bare.empty()) return {};
	return want_vertical ? ("@" + bare) : bare;
}

size_t Utf16Length(std::string const& utf8) {
#ifdef _WIN32
	if (utf8.empty()) return 0;
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	return n > 0 ? static_cast<size_t>(n) : utf8.size();
#else
	return utf8.size();
#endif
}

std::string ToLowerAsciiAndWx(std::string const& s) {
	wxString ws = wxString::FromUTF8(s.data(), s.size());
	ws.MakeLower();
	return from_wx(ws);
}

#ifdef _WIN32
std::string WideToUtf8(wchar_t const *ws, int len = -1) {
	if (!ws || (len == 0)) return {};
	int const needed = WideCharToMultiByte(CP_UTF8, 0, ws, len, nullptr, 0, nullptr, nullptr);
	if (needed <= 0) return {};
	std::string out(static_cast<size_t>(needed), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws, len, out.data(), needed, nullptr, nullptr);
	if (!out.empty() && out.back() == '\0') out.pop_back();
	return out;
}

struct GdiEnumCollector {
	std::set<std::string> horizontal_names;
	std::unordered_set<std::string> vertical_bare_names;
};

int CALLBACK EnumFontProcW(LOGFONTW const *lf, TEXTMETRICW const *, DWORD, LPARAM lp) {
	if (!lf || !lf->lfFaceName[0]) return 1;
	auto *col = reinterpret_cast<GdiEnumCollector *>(lp);
	if (lf->lfFaceName[0] == L'@') {
		std::string bare = WideToUtf8(lf->lfFaceName + 1);
		if (!bare.empty()) col->vertical_bare_names.insert(std::move(bare));
	} else {
		std::string name = WideToUtf8(lf->lfFaceName);
		if (!name.empty()) col->horizontal_names.insert(std::move(name));
	}
	return 1;
}

void EnrichAliasesWithDirectWrite(std::unordered_map<std::string, std::vector<std::string>> &alias_map) {
	using CreateFactoryFn = HRESULT(WINAPI *)(DWRITE_FACTORY_TYPE, REFIID, IUnknown **);
	HMODULE dll = LoadLibraryW(L"dwrite.dll");
	if (!dll) return;
	auto create_fn = reinterpret_cast<CreateFactoryFn>(GetProcAddress(dll, "DWriteCreateFactory"));
	if (!create_fn) {
		FreeLibrary(dll);
		return;
	}

	IDWriteFactory *factory = nullptr;
	if (SUCCEEDED(create_fn(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(&factory))) && factory) {
		IDWriteFontCollection *collection = nullptr;
		if (SUCCEEDED(factory->GetSystemFontCollection(&collection, FALSE)) && collection) {
			UINT32 const count = collection->GetFontFamilyCount();
			for (UINT32 i = 0; i < count; ++i) {
				IDWriteFontFamily *family = nullptr;
				if (FAILED(collection->GetFontFamily(i, &family)) || !family) continue;
				IDWriteLocalizedStrings *names = nullptr;
				if (SUCCEEDED(family->GetFamilyNames(&names)) && names) {
					UINT32 const ncount = names->GetCount();
					std::vector<std::string> group;
					group.reserve(ncount);
					for (UINT32 j = 0; j < ncount; ++j) {
						UINT32 slen = 0;
						if (FAILED(names->GetStringLength(j, &slen)) || slen == 0) continue;
						std::wstring buf(slen + 1, L'\0');
						if (SUCCEEDED(names->GetString(j, buf.data(), slen + 1))) {
							std::string u8 = WideToUtf8(buf.c_str(), static_cast<int>(slen));
							if (!u8.empty() && std::find(group.begin(), group.end(), u8) == group.end()) {
								group.push_back(std::move(u8));
							}
						}
					}
					if (group.size() > 1) {
						for (auto const& k : group) {
							auto &dst = alias_map[ToLowerAsciiAndWx(k)];
							for (auto const& other : group) {
								if (other != k && std::find(dst.begin(), dst.end(), other) == dst.end()) {
									dst.push_back(other);
								}
							}
						}
					}
					names->Release();
				}
				family->Release();
			}
			collection->Release();
		}
		factory->Release();
	}
	FreeLibrary(dll);
}
#endif

std::vector<CatalogFontEntry> BuildSystemFontCatalog() {
	std::vector<CatalogFontEntry> entries;
#ifdef _WIN32
	GdiEnumCollector col;
	HDC hdc = GetDC(nullptr);
	if (hdc) {
		LOGFONTW lf{};
		lf.lfCharSet = DEFAULT_CHARSET;
		EnumFontFamiliesExW(hdc, &lf, EnumFontProcW, reinterpret_cast<LPARAM>(&col), 0);
		ReleaseDC(nullptr, hdc);
	}

	std::unordered_map<std::string, std::vector<std::string>> dwrite_aliases;
	EnrichAliasesWithDirectWrite(dwrite_aliases);

	entries.reserve(col.horizontal_names.size());
	for (auto const& name : col.horizontal_names) {
		CatalogFontEntry e;
		e.primary_name = name;
		e.supports_vertical = col.vertical_bare_names.count(name) > 0;
		auto it = dwrite_aliases.find(ToLowerAsciiAndWx(name));
		if (it != dwrite_aliases.end()) {
			e.aliases = it->second;
		}
		entries.push_back(std::move(e));
	}
#else
	wxArrayString names = wxFontEnumerator::GetFacenames();
	names.Sort();
	entries.reserve(names.size());
	for (auto const& wn : names) {
		std::string s = from_wx(wn);
		if (s.empty() || s[0] == '@') continue;
		entries.push_back({std::move(s), {}, false});
	}
#endif

	std::sort(entries.begin(), entries.end(), [](CatalogFontEntry const& a, CatalogFontEntry const& b) {
		return ToLowerAsciiAndWx(a.primary_name) < ToLowerAsciiAndWx(b.primary_name);
	});
	return entries;
}

std::mutex g_catalog_mutex;
std::vector<CatalogFontEntry> g_cached_catalog;

std::vector<CatalogFontEntry> const& GetCachedFontCatalog(bool force_refresh = false) {
	std::lock_guard<std::mutex> lock(g_catalog_mutex);
	if (force_refresh || g_cached_catalog.empty()) {
		g_cached_catalog = BuildSystemFontCatalog();
	}
	return g_cached_catalog;
}

std::vector<std::string> ReadConfigList(char const *key) {
	std::vector<std::string> out;
	try {
		std::string const raw = OPT_GET(key)->GetString();
		std::istringstream iss(raw);
		std::string line;
		while (std::getline(iss, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (!line.empty() && std::find(out.begin(), out.end(), line) == out.end()) {
				out.push_back(std::move(line));
			}
		}
	} catch (...) {
	}
	return out;
}

void WriteConfigList(char const *key, std::vector<std::string> list) {
	try {
		std::string joined;
		for (size_t i = 0; i < list.size(); ++i) {
			if (i > 0) joined.push_back('\n');
			joined += list[i];
		}
		auto *opt = OPT_SET(key);
		if (opt->GetString() == joined) return;
		opt->SetString(std::move(joined));
		if (config::opt) config::opt->Flush();
	} catch (...) {
	}
}

void RecordRecentFontName(std::string const& face_name) {
	std::string bare = StripVerticalPrefix(face_name);
	if (bare.empty()) return;
	auto list = ReadConfigList(kOptRecent);
	list.erase(std::remove(list.begin(), list.end(), bare), list.end());
	list.insert(list.begin(), bare);
	if (static_cast<int>(list.size()) > kMaxRecent) {
		list.resize(kMaxRecent);
	}
	WriteConfigList(kOptRecent, std::move(list));
}

/// Self-painted live sample strip so users can judge glyph style even without video loaded.
class FontPreviewCanvas final : public wxPanel {
	std::string face_name;
	double font_size = 24.0;
	int weight = 400;
	bool italic = false;
	bool underline = false;
	wxString sample_text;

public:
	FontPreviewCanvas(wxWindow *parent)
		: wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 68), wxBORDER_SIMPLE)
	{
		SetBackgroundStyle(wxBG_STYLE_PAINT);
		Bind(wxEVT_PAINT, &FontPreviewCanvas::OnPaint, this);
	}

	void UpdatePreview(
		std::string const& face,
		double size,
		int w,
		bool it,
		bool ul,
		wxString const& sample)
	{
		face_name = face;
		font_size = size;
		weight = w;
		italic = it;
		underline = ul;
		sample_text = sample.empty() ? wxString::FromUTF8("字幕字体预览 AaBbCc 123") : sample;
		Refresh(false);
	}

private:
	void OnPaint(wxPaintEvent&) {
		wxAutoBufferedPaintDC dc(this);
		wxSize const sz = GetClientSize();
		bool const dark = OPT_GET("App/Dark Mode")->GetBool();
		wxColour const bg = dark ? wxColour(32, 34, 38) : wxColour(248, 249, 251);
		wxColour const fg = dark ? wxColour(238, 240, 244) : wxColour(24, 28, 34);
		dc.SetBackground(wxBrush(bg));
		dc.Clear();

		// Draw display-friendly preview size clamped to fit the preview bar cleanly
		int const pt = std::clamp(static_cast<int>(std::lround(font_size * 0.55)), 14, 28);
		wxFontWeight const fw = (weight >= 650) ? wxFONTWEIGHT_BOLD
			: (weight <= 320 ? wxFONTWEIGHT_LIGHT : wxFONTWEIGHT_NORMAL);
		std::string bare = StripVerticalPrefix(face_name);
		wxFont f(
			pt,
			wxFONTFAMILY_DEFAULT,
			italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL,
			fw,
			underline,
			to_wx(bare));
		if (f.IsOk()) {
			dc.SetFont(f);
		}
		dc.SetTextForeground(fg);

		wxString draw_text = sample_text;
		draw_text.Replace("\r", " ");
		draw_text.Replace("\n", " ");
		if (draw_text.Length() > 48) {
			draw_text = draw_text.Left(48) + wxS("…");
		}
		wxCoord tw = 0, th = 0;
		dc.GetTextExtent(draw_text, &tw, &th);
		int const x = std::max(8, (sz.x - tw) / 2);
		int const y = std::max(4, (sz.y - th) / 2);
		dc.DrawText(draw_text, x, y);
	}
};

constexpr int kWeightPresets[] = { 400, 700, 100, 200, 300, 500, 600, 800, 900 };

class HibikiFontPickerDialog final : public wxDialog {
	enum class TabMode { All, Script, Recent, Favorites };

	FontPickerState initial;
	FontPickerState current;
	std::vector<std::string> script_fonts;
	FontPickerHooks hooks;

	std::vector<CatalogFontEntry> catalog;
	std::unordered_map<std::string, size_t> bare_to_catalog;
	std::unordered_set<std::string> favorites_set;

	TabMode active_tab = TabMode::All;
	std::vector<std::string> visible_names; ///< Bare names currently shown in list_box

	// Controls
	wxSearchCtrl *search_ctrl = nullptr;
	wxToggleButton *tab_all = nullptr;
	wxToggleButton *tab_script = nullptr;
	wxToggleButton *tab_recent = nullptr;
	wxToggleButton *tab_fav = nullptr;
	wxButton *btn_star = nullptr;
	wxButton *btn_refresh = nullptr;
	wxListBox *list_box = nullptr;
	wxStaticText *status_label = nullptr;

	wxTextCtrl *face_edit = nullptr;
	wxSpinCtrlDouble *size_spin = nullptr;
	wxChoice *weight_choice = nullptr;
	wxCheckBox *chk_bold = nullptr;
	wxCheckBox *chk_italic = nullptr;
	wxCheckBox *chk_underline = nullptr;
	wxCheckBox *chk_vertical = nullptr;
	wxSpinCtrlDouble *scx_spin = nullptr;
	wxSpinCtrlDouble *scy_spin = nullptr;
	wxSpinCtrlDouble *fsp_spin = nullptr;
	wxStaticText *meta_label = nullptr;
	FontPreviewCanvas *preview_canvas = nullptr;
	wxTextCtrl *sample_edit = nullptr;

	wxTimer live_timer;
	bool ready = false;
	bool syncing = false;
	bool live_dirty = false;
	std::optional<FontPickerState> sealed;

	void RebuildCatalogIndex(bool force_refresh) {
		catalog = GetCachedFontCatalog(force_refresh);
		bare_to_catalog.clear();
		for (size_t i = 0; i < catalog.size(); ++i) {
			bare_to_catalog[ToLowerAsciiAndWx(catalog[i].primary_name)] = i;
		}
	}

	void ReloadFavorites() {
		favorites_set.clear();
		for (auto const& f : ReadConfigList(kOptFavorites)) {
			if (!f.empty()) favorites_set.insert(StripVerticalPrefix(f));
		}
	}

	CatalogFontEntry const *FindCatalogEntry(std::string const& face) const {
		auto it = bare_to_catalog.find(ToLowerAsciiAndWx(StripVerticalPrefix(face)));
		if (it != bare_to_catalog.end()) return &catalog[it->second];
		return nullptr;
	}

	void SetTab(TabMode mode) {
		active_tab = mode;
		tab_all->SetValue(mode == TabMode::All);
		tab_script->SetValue(mode == TabMode::Script);
		tab_recent->SetValue(mode == TabMode::Recent);
		tab_fav->SetValue(mode == TabMode::Favorites);
		RefreshFontList();
	}

	void RefreshFontList() {
		std::string const query = from_wx(search_ctrl->GetValue());
		std::string const current_bare = StripVerticalPrefix(current.face_name);
		std::string const current_lower = ToLowerAsciiAndWx(current_bare);

		visible_names.clear();
		auto push_if_match = [&](std::string const& bare) {
			if (bare.empty()) return;
			auto const *entry = FindCatalogEntry(bare);
			std::vector<std::string> const empty_aliases;
			auto const& aliases = entry ? entry->aliases : empty_aliases;
			if (MatchesFontQuery(query, bare, aliases)) {
				visible_names.push_back(bare);
			}
		};

		if (active_tab == TabMode::All) {
			for (auto const& e : catalog) {
				if (MatchesFontQuery(query, e.primary_name, e.aliases)) {
					visible_names.push_back(e.primary_name);
				}
			}
		} else if (active_tab == TabMode::Script) {
			for (auto const& f : script_fonts) push_if_match(StripVerticalPrefix(f));
		} else if (active_tab == TabMode::Recent) {
			for (auto const& f : ReadConfigList(kOptRecent)) push_if_match(StripVerticalPrefix(f));
		} else if (active_tab == TabMode::Favorites) {
			for (auto const& f : ReadConfigList(kOptFavorites)) push_if_match(StripVerticalPrefix(f));
		}

		wxArrayString labels;
		labels.reserve(visible_names.size());
		int sel_idx = wxNOT_FOUND;
		for (size_t i = 0; i < visible_names.size(); ++i) {
			bool const is_fav = favorites_set.count(visible_names[i]) > 0;
			wxString lbl = is_fav ? (wxS("\u2605 ") + to_wx(visible_names[i])) : to_wx(visible_names[i]);
			labels.Add(lbl);
			if (sel_idx == wxNOT_FOUND && ToLowerAsciiAndWx(visible_names[i]) == current_lower) {
				sel_idx = static_cast<int>(i);
			}
		}

		list_box->Freeze();
		list_box->Set(labels);
		if (sel_idx != wxNOT_FOUND) {
			list_box->SetSelection(sel_idx);
			list_box->EnsureVisible(sel_idx);
		}
		list_box->Thaw();

		status_label->SetLabel(wxString::Format(_("%zu fonts"), visible_names.size()));
		UpdateMetaAndStar();
	}

	void UpdateMetaAndStar() {
		std::string const bare = StripVerticalPrefix(current.face_name);
		bool const is_fav = !bare.empty() && favorites_set.count(bare) > 0;
		btn_star->SetLabel(is_fav ? wxS("\u2605") : wxS("\u2606"));
		btn_star->SetToolTip(is_fav ? _("Remove from Favorites") : _("Add to Favorites"));
		btn_star->Enable(!bare.empty());

		auto const *entry = FindCatalogEntry(current.face_name);
		bool const has_at = HasVerticalPrefix(current.face_name);
		bool const can_vert = has_at || (entry && entry->supports_vertical);
		chk_vertical->Enable(can_vert || !bare.empty());
		syncing = true;
		chk_vertical->SetValue(has_at);
		syncing = false;

		wxString meta;
		bool warn = false;
		if (Utf16Length(current.face_name) > 31) {
			meta = _("Exceeds GDI 31-char limit (VSFilter may truncate)");
			warn = true;
		} else if (entry && !entry->aliases.empty()) {
			wxString joined;
			for (size_t i = 0; i < std::min<size_t>(entry->aliases.size(), 2); ++i) {
				if (i > 0) joined += wxS(" / ");
				joined += to_wx(entry->aliases[i]);
			}
			meta = wxString::Format(_("Alias: %s"), joined);
		} else if (!bare.empty() && !entry) {
			meta = _("Not installed locally (literal ASS name)");
		} else if (entry && entry->supports_vertical) {
			meta = _("Supports @ vertical writing");
		}
		meta_label->SetLabel(meta);
		meta_label->SetForegroundColour(warn ? wxColour(210, 90, 35) : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));

		if (auto *ok = FindWindow(wxID_OK)) {
			ok->Enable(!bare.empty());
		}
		preview_canvas->UpdatePreview(
			current.face_name, current.font_size, current.weight,
			current.italic, current.underline, sample_edit->GetValue());
	}

	void ScheduleLivePreview() {
		UpdateMetaAndStar();
		if (!ready || !hooks.on_preview) return;
		if (!live_timer.IsRunning()) {
			live_timer.StartOnce(kLivePreviewMs);
		}
	}

	void EmitLivePreview() {
		if (!hooks.on_preview) return;
		hooks.on_preview(current);
		live_dirty = true;
	}

	void SelectWeightInChoice(int w) {
		int idx = 0;
		for (size_t i = 0; i < std::size(kWeightPresets); ++i) {
			if (kWeightPresets[i] == w) {
				idx = static_cast<int>(i);
				break;
			}
		}
		weight_choice->SetSelection(idx);
	}

	void ConfirmAndClose() {
		if (StripVerticalPrefix(current.face_name).empty()) return;
		live_timer.Stop();
		if (hooks.on_commit) {
			hooks.on_commit(current);
		}
		if (current.face_modified) {
			RecordRecentFontName(current.face_name);
		}
		sealed = current;
		live_dirty = false;
		EndModal(wxID_OK);
	}

	void OnOpenNativeFallback() {
		wxFont init_f(
			std::max(1, static_cast<int>(std::lround(current.font_size))),
			wxFONTFAMILY_DEFAULT,
			current.italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL,
			current.weight >= 650 ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL,
			current.underline,
			to_wx(current.face_name));
		wxFont chosen = wxGetFontFromUser(this, init_f);
		if (!chosen.IsOk()) return;

		syncing = true;
		std::string new_face = from_wx(chosen.GetFaceName());
		if (!new_face.empty() && new_face != current.face_name) {
			current.face_name = new_face;
			current.face_modified = true;
			face_edit->ChangeValue(to_wx(new_face));
		}
		if (chosen.GetPointSize() > 0 && std::fabs(chosen.GetPointSize() - current.font_size) > 1e-4) {
			current.font_size = chosen.GetPointSize();
			current.size_modified = true;
			size_spin->SetValue(current.font_size);
		}
		int new_w = (chosen.GetWeight() == wxFONTWEIGHT_BOLD) ? 700 : 400;
		if (new_w != current.weight) {
			current.weight = new_w;
			current.weight_modified = true;
			chk_bold->SetValue(new_w >= 650);
			SelectWeightInChoice(new_w);
		}
		bool new_it = (chosen.GetStyle() == wxFONTSTYLE_ITALIC);
		if (new_it != current.italic) {
			current.italic = new_it;
			current.italic_modified = true;
			chk_italic->SetValue(new_it);
		}
		bool new_ul = chosen.GetUnderlined();
		if (new_ul != current.underline) {
			current.underline = new_ul;
			current.underline_modified = true;
			chk_underline->SetValue(new_ul);
		}
		syncing = false;
		RefreshFontList();
		ScheduleLivePreview();
	}

public:
	HibikiFontPickerDialog(
		wxWindow *parent,
		FontPickerState const& init_state,
		std::vector<std::string> const& used_script_fonts,
		std::string const& sample_text,
		FontPickerHooks dlg_hooks)
		: wxDialog(parent, wxID_ANY, _("Select Font"), wxDefaultPosition, wxDefaultSize,
				   wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
		, initial(init_state)
		, current(init_state)
		, script_fonts(used_script_fonts)
		, hooks(std::move(dlg_hooks))
		, live_timer(this)
	{
		RebuildCatalogIndex(false);
		ReloadFavorites();

		auto *root = new wxBoxSizer(wxVERTICAL);
		auto *body = new wxBoxSizer(wxHORIZONTAL);

		// ---------------- Left column: Search + Category Tabs + Font List ----------------
		auto *left = new wxBoxSizer(wxVERTICAL);

		search_ctrl = new wxSearchCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(280, -1)));
		search_ctrl->ShowSearchButton(true);
		search_ctrl->ShowCancelButton(true);
		search_ctrl->SetDescriptiveText(_("Search font (Chinese / English)..."));
		left->Add(search_ctrl, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(6)));

		auto *tab_row = new wxBoxSizer(wxHORIZONTAL);
		auto make_tab = [&](wxString const& label, TabMode mode) {
			auto *tb = new wxToggleButton(this, wxID_ANY, label, wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
			tb->Bind(wxEVT_TOGGLEBUTTON, [this, mode](wxCommandEvent&) { SetTab(mode); });
			return tb;
		};
		tab_all = make_tab(_("All"), TabMode::All);
		tab_script = make_tab(_("Script"), TabMode::Script);
		tab_recent = make_tab(_("Recent"), TabMode::Recent);
		tab_fav = make_tab(_("Favorites"), TabMode::Favorites);

		btn_star = new wxButton(this, wxID_ANY, wxS("\u2606"), wxDefaultPosition, FromDIP(wxSize(28, -1)), wxBU_EXACTFIT);
		btn_refresh = new wxButton(this, wxID_ANY, wxS("\u21BB"), wxDefaultPosition, FromDIP(wxSize(28, -1)), wxBU_EXACTFIT);
		btn_refresh->SetToolTip(_("Refresh system font list"));

		tab_row->Add(tab_all, wxSizerFlags().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_script, wxSizerFlags().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_recent, wxSizerFlags().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_fav, wxSizerFlags());
		tab_row->AddStretchSpacer(1);
		tab_row->Add(btn_star, wxSizerFlags().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(btn_refresh, wxSizerFlags());
		left->Add(tab_row, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(6)));

		list_box = new wxListBox(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(300, 290)), 0, nullptr, wxLB_SINGLE);
		left->Add(list_box, wxSizerFlags(1).Expand());

		status_label = new wxStaticText(this, wxID_ANY, wxEmptyString);
		status_label->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
		left->Add(status_label, wxSizerFlags().Border(wxTOP, FromDIP(4)));

		// ---------------- Right column: ASS Name + Size/Style + Geometry + Live Sample ----------------
		auto *right = new wxBoxSizer(wxVERTICAL);

		auto *face_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Font && Style"));
		face_edit = new wxTextCtrl(this, wxID_ANY, to_wx(current.face_name), wxDefaultPosition, FromDIP(wxSize(250, -1)), wxTE_PROCESS_ENTER);
		face_edit->SetToolTip(_("Exact ASS \\fn face name"));
		face_box->Add(face_edit, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(6)));

		auto *sz_row = new wxBoxSizer(wxHORIZONTAL);
		auto *sz_col = new wxBoxSizer(wxVERTICAL);
		sz_col->Add(new wxStaticText(this, wxID_ANY, _("Size (\\fs)")));
		size_spin = new wxSpinCtrlDouble(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
			wxSP_ARROW_KEYS | wxTE_PROCESS_ENTER, 1.0, 10000.0, std::clamp(current.font_size, 1.0, 10000.0), 1.0);
		size_spin->SetDigits(1);
		sz_col->Add(size_spin, wxSizerFlags().Expand().Border(wxTOP, FromDIP(2)));

		auto *wt_col = new wxBoxSizer(wxVERTICAL);
		wt_col->Add(new wxStaticText(this, wxID_ANY, _("Weight (\\b)")));
		wxArrayString weight_labels;
		weight_labels.Add(_("Normal (400)"));
		weight_labels.Add(_("Bold (700)"));
		weight_labels.Add(wxS("Thin (100)"));
		weight_labels.Add(wxS("ExtraLight (200)"));
		weight_labels.Add(wxS("Light (300)"));
		weight_labels.Add(wxS("Medium (500)"));
		weight_labels.Add(wxS("SemiBold (600)"));
		weight_labels.Add(wxS("ExtraBold (800)"));
		weight_labels.Add(wxS("Black (900)"));
		weight_choice = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, weight_labels);
		SelectWeightInChoice(current.weight);
		wt_col->Add(weight_choice, wxSizerFlags().Expand().Border(wxTOP, FromDIP(2)));

		sz_row->Add(sz_col, wxSizerFlags(1).Expand().Border(wxRIGHT, FromDIP(8)));
		sz_row->Add(wt_col, wxSizerFlags(1).Expand());
		face_box->Add(sz_row, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(8)));

		auto *flag_row = new wxBoxSizer(wxHORIZONTAL);
		chk_bold = new wxCheckBox(this, wxID_ANY, _("&Bold"));
		chk_italic = new wxCheckBox(this, wxID_ANY, _("&Italic"));
		chk_underline = new wxCheckBox(this, wxID_ANY, _("&Underline"));
		chk_vertical = new wxCheckBox(this, wxID_ANY, _("@ &Vertical"));
		chk_vertical->SetToolTip(_("Toggle '@' prefix for GDI vertical writing"));
		chk_bold->SetValue(current.weight >= 650);
		chk_italic->SetValue(current.italic);
		chk_underline->SetValue(current.underline);
		chk_vertical->SetValue(HasVerticalPrefix(current.face_name));
		flag_row->Add(chk_bold, wxSizerFlags().Border(wxRIGHT, FromDIP(8)));
		flag_row->Add(chk_italic, wxSizerFlags().Border(wxRIGHT, FromDIP(8)));
		flag_row->Add(chk_underline, wxSizerFlags().Border(wxRIGHT, FromDIP(8)));
		flag_row->Add(chk_vertical, wxSizerFlags());
		face_box->Add(flag_row, wxSizerFlags().Expand());

		meta_label = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
		face_box->Add(meta_label, wxSizerFlags().Expand().Border(wxTOP, FromDIP(6)));
		right->Add(face_box, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(8)));

		// Geometry: \fscx, \fscy, \fsp
		auto *geo_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Scale && Spacing"));
		auto *geo_row = new wxBoxSizer(wxHORIZONTAL);
		auto add_geo = [&](wxString const& lbl, double val, double min_v, double max_v, double step) {
			auto *col = new wxBoxSizer(wxVERTICAL);
			col->Add(new wxStaticText(this, wxID_ANY, lbl));
			auto *sp = new wxSpinCtrlDouble(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(76, -1)),
				wxSP_ARROW_KEYS | wxTE_PROCESS_ENTER, min_v, max_v, std::clamp(val, min_v, max_v), step);
			sp->SetDigits(1);
			col->Add(sp, wxSizerFlags().Expand().Border(wxTOP, FromDIP(2)));
			geo_row->Add(col, wxSizerFlags(1).Expand().Border(wxRIGHT, FromDIP(6)));
			return sp;
		};
		scx_spin = add_geo(_("Scale X (\\fscx)"), current.scale_x, 0.0, 10000.0, 5.0);
		scy_spin = add_geo(_("Scale Y (\\fscy)"), current.scale_y, 0.0, 10000.0, 5.0);
		fsp_spin = add_geo(_("Spacing (\\fsp)"), current.spacing, -500.0, 1000.0, 0.5);
		geo_box->Add(geo_row, wxSizerFlags().Expand());
		right->Add(geo_box, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(8)));

		// Live glyph sample box
		auto *prev_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Preview"));
		preview_canvas = new FontPreviewCanvas(this);
		prev_box->Add(preview_canvas, wxSizerFlags(1).Expand().Border(wxBOTTOM, FromDIP(4)));
		sample_edit = new wxTextCtrl(this, wxID_ANY, to_wx(sample_text), wxDefaultPosition, wxDefaultSize);
		sample_edit->SetHint(_("Preview sample text..."));
		prev_box->Add(sample_edit, wxSizerFlags().Expand());
		right->Add(prev_box, wxSizerFlags(1).Expand());

		body->Add(left, wxSizerFlags(5).Expand().Border(wxRIGHT, FromDIP(10)));
		body->Add(right, wxSizerFlags(4).Expand());
		root->Add(body, wxSizerFlags(1).Expand().Border(wxALL, FromDIP(10)));

		// Bottom buttons
		auto *bottom = new wxBoxSizer(wxHORIZONTAL);
		auto *btn_native = new wxButton(this, wxID_ANY, _("System Dialog..."));
		bottom->Add(btn_native, wxSizerFlags().CenterVertical());
		bottom->AddStretchSpacer(1);
		auto *btn_ok = new wxButton(this, wxID_OK, _("OK"));
		auto *btn_cancel = new wxButton(this, wxID_CANCEL, _("Cancel"));
		btn_ok->SetDefault();
		bottom->Add(btn_ok, wxSizerFlags().Border(wxRIGHT, FromDIP(6)));
		bottom->Add(btn_cancel, wxSizerFlags());
		root->Add(bottom, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10)));

		SetSizerAndFit(root);
		SetMinSize(GetSize());
		CenterOnParent();

		// ---------------- Event Wiring ----------------
		live_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { EmitLivePreview(); });

		search_ctrl->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { RefreshFontList(); });
		search_ctrl->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent& evt) {
			if (evt.GetKeyCode() == WXK_DOWN && list_box->GetCount() > 0) {
				list_box->SetFocus();
				if (list_box->GetSelection() == wxNOT_FOUND) {
					list_box->SetSelection(0);
					wxCommandEvent sel_evt(wxEVT_LISTBOX, list_box->GetId());
					list_box->ProcessWindowEvent(sel_evt);
				}
				return;
			}
			if (evt.GetKeyCode() == WXK_RETURN) {
				ConfirmAndClose();
				return;
			}
			evt.Skip();
		});

		list_box->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) {
			int const sel = list_box->GetSelection();
			if (sel < 0 || static_cast<size_t>(sel) >= visible_names.size()) return;
			bool const want_v = HasVerticalPrefix(current.face_name);
			std::string chosen = ApplyVerticalPrefix(visible_names[static_cast<size_t>(sel)], want_v);
			if (chosen == current.face_name) return;
			current.face_name = std::move(chosen);
			current.face_modified = true;
			syncing = true;
			face_edit->ChangeValue(to_wx(current.face_name));
			syncing = false;
			ScheduleLivePreview();
		});
		list_box->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { ConfirmAndClose(); });

		face_edit->Bind(wxEVT_TEXT, [this](wxCommandEvent&) {
			if (syncing) return;
			current.face_name = from_wx(face_edit->GetValue());
			current.face_modified = (current.face_name != initial.face_name);
			ScheduleLivePreview();
		});
		face_edit->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { ConfirmAndClose(); });

		auto bind_spin = [&](wxSpinCtrlDouble *sp, double &target, bool &mod_flag, double init_val) {
			auto handler = [this, sp, &target, &mod_flag, init_val]() {
				if (syncing) return;
				double const v = sp->GetValue();
				if (std::fabs(v - target) < 1e-5) return;
				target = v;
				mod_flag = (std::fabs(v - init_val) > 1e-5);
				ScheduleLivePreview();
			};
			sp->Bind(wxEVT_SPINCTRLDOUBLE, [handler](wxSpinDoubleEvent&) { handler(); });
			sp->Bind(wxEVT_TEXT, [handler](wxCommandEvent&) { handler(); });
			sp->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { ConfirmAndClose(); });
		};
		bind_spin(size_spin, current.font_size, current.size_modified, initial.font_size);
		bind_spin(scx_spin, current.scale_x, current.scale_x_modified, initial.scale_x);
		bind_spin(scy_spin, current.scale_y, current.scale_y_modified, initial.scale_y);
		bind_spin(fsp_spin, current.spacing, current.spacing_modified, initial.spacing);

		weight_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			if (syncing) return;
			int const sel = weight_choice->GetSelection();
			if (sel < 0 || static_cast<size_t>(sel) >= std::size(kWeightPresets)) return;
			current.weight = kWeightPresets[static_cast<size_t>(sel)];
			current.weight_modified = (current.weight != initial.weight);
			syncing = true;
			chk_bold->SetValue(current.weight >= 650);
			syncing = false;
			ScheduleLivePreview();
		});

		chk_bold->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
			if (syncing) return;
			current.weight = chk_bold->GetValue() ? 700 : 400;
			current.weight_modified = (current.weight != initial.weight);
			syncing = true;
			SelectWeightInChoice(current.weight);
			syncing = false;
			ScheduleLivePreview();
		});

		chk_italic->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
			if (syncing) return;
			current.italic = chk_italic->GetValue();
			current.italic_modified = (current.italic != initial.italic);
			ScheduleLivePreview();
		});

		chk_underline->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
			if (syncing) return;
			current.underline = chk_underline->GetValue();
			current.underline_modified = (current.underline != initial.underline);
			ScheduleLivePreview();
		});

		chk_vertical->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
			if (syncing) return;
			std::string next = ApplyVerticalPrefix(current.face_name, chk_vertical->GetValue());
			if (next == current.face_name) return;
			current.face_name = std::move(next);
			current.face_modified = (current.face_name != initial.face_name);
			syncing = true;
			face_edit->ChangeValue(to_wx(current.face_name));
			syncing = false;
			ScheduleLivePreview();
		});

		sample_edit->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { UpdateMetaAndStar(); });

		btn_star->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			std::string bare = StripVerticalPrefix(current.face_name);
			if (bare.empty()) return;
			auto favs = ReadConfigList(kOptFavorites);
			auto it = std::find(favs.begin(), favs.end(), bare);
			if (it != favs.end()) favs.erase(it);
			else favs.push_back(bare);
			WriteConfigList(kOptFavorites, std::move(favs));
			ReloadFavorites();
			RefreshFontList();
		});

		btn_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			RebuildCatalogIndex(true);
			RefreshFontList();
		});

		btn_native->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnOpenNativeFallback(); });
		Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ConfirmAndClose(); }, wxID_OK);

		SetTab(TabMode::All);
		search_ctrl->SetFocus();
		ready = true;
	}

	void RevertIfDirty() {
		live_timer.Stop();
		if (live_dirty) {
			live_dirty = false;
			if (hooks.on_revert) hooks.on_revert();
		}
	}

	std::optional<FontPickerState> const& SealedResult() const { return sealed; }
};

} // namespace

std::string FormatAssNumber(double v) {
	if (!std::isfinite(v)) return "0";
	double const rounded = std::round(v * 100.0) / 100.0;
	if (std::fabs(rounded) < 1e-6) return "0";
	if (std::fabs(rounded - std::round(rounded)) < 1e-5) {
		return std::to_string(static_cast<long long>(std::llround(rounded)));
	}
	char buf[48];
	std::snprintf(buf, sizeof(buf), "%.2f", rounded);
	std::string s(buf);
	while (!s.empty() && s.back() == '0') s.pop_back();
	if (!s.empty() && s.back() == '.') s.pop_back();
	return s;
}

bool MatchesFontQuery(
	std::string const& query_utf8,
	std::string const& primary_name,
	std::vector<std::string> const& aliases)
{
	if (query_utf8.empty()) return true;

	std::string const q_low = ToLowerAsciiAndWx(query_utf8);
	std::istringstream iss(q_low);
	std::vector<std::string> tokens;
	std::string tok;
	while (iss >> tok) tokens.push_back(std::move(tok));
	if (tokens.empty()) return true;

	// Build searchable haystack combining primary name and localized/English aliases
	std::string haystack = ToLowerAsciiAndWx(primary_name);
	for (auto const& a : aliases) {
		haystack.push_back(' ');
		haystack += ToLowerAsciiAndWx(a);
	}

	for (auto const& t : tokens) {
		if (haystack.find(t) == std::string::npos) return false;
	}
	return true;
}

std::optional<FontPickerState> ShowHibikiFontPickerDialog(
	wxWindow *parent,
	FontPickerState const& initial,
	std::vector<std::string> const& script_fonts,
	std::string const& sample_text,
	FontPickerHooks hooks)
{
	HibikiFontPickerDialog dlg(parent, initial, script_fonts, sample_text, std::move(hooks));
	if (dlg.ShowModal() != wxID_OK) {
		dlg.RevertIfDirty();
		return std::nullopt;
	}
	return dlg.SealedResult();
}

} // namespace hibiki
