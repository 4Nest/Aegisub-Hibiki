// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/dialog_font_picker.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_override.h"
#include "ass_style.h"
#include "compat.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "selection_controller.h"
#include "text_selection_controller.h"

#include <libaegisub/of_type_adaptor.h>
#include <libaegisub/signal.h>
#include <libaegisub/string.h>

#include <boost/algorithm/string/replace.hpp>
#include <boost/range/adaptor/reversed.hpp>
#include <boost/range/adaptor/sliced.hpp>

#include <wx/bitmap.h>
#include <wx/bmpbndl.h>
#include <wx/bmpbuttn.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/dcbuffer.h>
#include <wx/dcmemory.h>
#include <wx/dialog.h>
#include <wx/font.h>
#include <wx/fontdlg.h>
#include <wx/fontenum.h>
#include <wx/graphics.h>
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
#include <wx/weakref.h>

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
#include <memory>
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

struct FontState {
	std::string face_name;
	double font_size = 20.0;
	int weight = 400;
	bool italic = false;
	bool underline = false;
	double scale_x = 100.0;
	double scale_y = 100.0;
	double spacing = 0.0;

	bool face_modified = false;
	bool size_modified = false;
	bool weight_modified = false;
	bool italic_modified = false;
	bool underline_modified = false;
	bool scale_x_modified = false;
	bool scale_y_modified = false;
	bool spacing_modified = false;
};

struct CatalogFontEntry {
	std::string primary_name;
	std::vector<std::string> aliases;
	bool supports_vertical = false;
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

std::string ToLowerStr(std::string const& s) {
	wxString ws = wxString::FromUTF8(s.data(), s.size());
	ws.MakeLower();
	return from_wx(ws);
}

// ---------------------------------------------------------------------------
// HiDPI Crisp Vector Icons (Star & Refresh) via wxGraphicsContext
// ---------------------------------------------------------------------------

wxBitmap RenderStarIcon(int px, bool filled, bool dark) {
	wxBitmap bmp(px, px, 32);
	bmp.UseAlpha();
	wxMemoryDC mdc(bmp);
	mdc.SetBackground(*wxTRANSPARENT_BRUSH);
	mdc.Clear();

	std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(mdc));
	if (!gc) return bmp;
	gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

	double const cx = px * 0.5;
	double const cy = px * 0.52;
	double const r_out = px * 0.41;
	double const r_in = r_out * 0.43;
	constexpr double kPi = 3.14159265358979323846;

	wxGraphicsPath path = gc->CreatePath();
	for (int i = 0; i < 10; ++i) {
		double const angle = -kPi * 0.5 + i * (kPi / 5.0);
		double const r = (i % 2 == 0) ? r_out : r_in;
		double const x = cx + r * std::cos(angle);
		double const y = cy + r * std::sin(angle);
		if (i == 0) path.MoveToPoint(x, y);
		else path.AddLineToPoint(x, y);
	}
	path.CloseSubpath();

	if (filled) {
		gc->SetBrush(wxBrush(wxColour(245, 176, 36)));
		gc->SetPen(wxPen(wxColour(206, 134, 12), std::max(1.0, px * 0.075)));
		gc->DrawPath(path);
	} else {
		wxColour stroke = dark ? wxColour(210, 214, 222) : wxColour(78, 86, 98);
		gc->SetBrush(*wxTRANSPARENT_BRUSH);
		gc->SetPen(wxPen(stroke, std::max(1.2, px * 0.095)));
		gc->StrokePath(path);
	}
	return bmp;
}

wxBitmap RenderRefreshIcon(int px, bool dark) {
	wxBitmap bmp(px, px, 32);
	bmp.UseAlpha();
	wxMemoryDC mdc(bmp);
	mdc.SetBackground(*wxTRANSPARENT_BRUSH);
	mdc.Clear();

	std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(mdc));
	if (!gc) return bmp;
	gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

	wxColour stroke = dark ? wxColour(212, 216, 224) : wxColour(64, 72, 84);
	double const lw = std::max(1.4, px * 0.115);
	wxPen pen(stroke, lw);
	pen.SetCap(wxCAP_ROUND);
	pen.SetJoin(wxJOIN_ROUND);
	gc->SetPen(pen);
	gc->SetBrush(*wxTRANSPARENT_BRUSH);

	double const cx = px * 0.5;
	double const cy = px * 0.5;
	double const r = px * 0.33;
	constexpr double kPi = 3.14159265358979323846;

	// Upper-right arc + arrowhead
	wxGraphicsPath arc1 = gc->CreatePath();
	arc1.AddArc(cx, cy, r, -kPi * 0.85, -kPi * 0.08, true);
	gc->StrokePath(arc1);
	{
		double const ex = cx + r * std::cos(-kPi * 0.08);
		double const ey = cy + r * std::sin(-kPi * 0.08);
		wxGraphicsPath head = gc->CreatePath();
		head.MoveToPoint(ex - px * 0.18, ey - px * 0.04);
		head.AddLineToPoint(ex, ey);
		head.AddLineToPoint(ex + px * 0.02, ey - px * 0.19);
		gc->StrokePath(head);
	}

	// Lower-left arc + arrowhead
	wxGraphicsPath arc2 = gc->CreatePath();
	arc2.AddArc(cx, cy, r, kPi * 0.15, kPi * 0.92, true);
	gc->StrokePath(arc2);
	{
		double const ex = cx + r * std::cos(kPi * 0.92);
		double const ey = cy + r * std::sin(kPi * 0.92);
		wxGraphicsPath head = gc->CreatePath();
		head.MoveToPoint(ex + px * 0.18, ey + px * 0.04);
		head.AddLineToPoint(ex, ey);
		head.AddLineToPoint(ex - px * 0.02, ey + px * 0.19);
		gc->StrokePath(head);
	}
	return bmp;
}

wxBitmapBundle MakeStarBundle(bool filled, bool dark) {
	wxVector<wxBitmap> bmps;
	bmps.push_back(RenderStarIcon(16, filled, dark));
	bmps.push_back(RenderStarIcon(24, filled, dark));
	bmps.push_back(RenderStarIcon(32, filled, dark));
	return wxBitmapBundle::FromBitmaps(bmps);
}

wxBitmapBundle MakeRefreshBundle(bool dark) {
	wxVector<wxBitmap> bmps;
	bmps.push_back(RenderRefreshIcon(16, dark));
	bmps.push_back(RenderRefreshIcon(24, dark));
	bmps.push_back(RenderRefreshIcon(32, dark));
	return wxBitmapBundle::FromBitmaps(bmps);
}

// ---------------------------------------------------------------------------
// ASS Override Tag Helper (matches src/command/edit.cpp semantics)
// ---------------------------------------------------------------------------

int NormalizePlainPos(std::string const& text, int pos) {
	int plain_length = 0;
	bool in_tag = false;
	for (int i = 0; i < pos && i < static_cast<int>(text.size()); ++i) {
		if (text[i] == '{') in_tag = true;
		if (!in_tag) ++plain_length;
		if (text[i] == '}' && in_tag) in_tag = false;
	}
	return plain_length;
}

struct ParsedAssLine {
	AssDialogue *line;
	std::vector<std::unique_ptr<AssDialogueBlock>> blocks;

	explicit ParsedAssLine(AssDialogue *l) : line(l), blocks(l->ParseTags()) {}

	const AssOverrideTag *FindTag(int blockn, std::string const& tag_name) const {
		using namespace boost::adaptors;
		if (blockn < 0 || blocks.empty()) return nullptr;
		int const lim = std::min<int>(blockn + 1, static_cast<int>(blocks.size()));
		for (auto ovr : blocks | sliced(0, lim) | reversed | agi::of_type<AssDialogueBlockOverride>()) {
			for (auto const& tag : ovr->Tags | reversed) {
				if (tag.Name == tag_name) return &tag;
			}
		}
		return nullptr;
	}

	template<typename T>
	T GetValue(int blockn, T initial, std::string const& tag_name) const {
		if (auto const *tag = FindTag(blockn, tag_name)) {
			if (!tag->Params.empty()) return tag->Params[0].template Get<T>(initial);
		}
		return initial;
	}

	int BlockAtPos(int pos) const {
		auto const& text = line->Text.get();
		int n = 0;
		int const max_i = static_cast<int>(text.size()) - 1;
		bool in_block = false;
		for (int i = 0; i <= max_i; ++i) {
			if (text[i] == '{') {
				if (!in_block && i > 0 && pos >= 0) ++n;
				in_block = true;
			} else if (text[i] == '}' && in_block) {
				in_block = false;
				if (pos > 0 && (i + 1 == max_i || text[i + 1] != '{')) ++n;
			} else if (!in_block) {
				if (--pos == 0) return n + (i < max_i && text[i + 1] == '{');
			}
		}
		return std::max(0, n - (in_block ? 1 : 0));
	}

	int SetTag(std::string const& tag, std::string const& value, int norm_pos, int orig_pos) {
		int blockn = blocks.empty() ? -1 : std::min<int>(BlockAtPos(norm_pos), static_cast<int>(blocks.size()) - 1);
		AssDialogueBlockPlain *plain = nullptr;
		AssDialogueBlockOverride *ovr = nullptr;
		while (blockn >= 0 && !plain && !ovr) {
			AssDialogueBlock *blk = blocks[static_cast<size_t>(blockn)].get();
			switch (blk->GetType()) {
				case AssBlockType::PLAIN:
					plain = static_cast<AssDialogueBlockPlain *>(blk);
					break;
				case AssBlockType::DRAWING:
					--blockn;
					break;
				case AssBlockType::COMMENT:
					--blockn;
					if (auto p = line->Text.get().rfind('{', static_cast<size_t>(orig_pos)); p != std::string::npos) {
						orig_pos = static_cast<int>(p);
					}
					break;
				case AssBlockType::OVERRIDE:
					ovr = static_cast<AssDialogueBlockOverride *>(blk);
					break;
			}
		}

		if (blockn < 0) orig_pos = 0;
		orig_pos = std::clamp(orig_pos, 0, static_cast<int>(line->Text.get().size()));

		std::string insert(tag + value);
		int shift = static_cast<int>(insert.size());
		if (plain || blockn < 0) {
			std::string_view text = line->Text.get();
			line->Text = agi::Str(text.substr(0, static_cast<size_t>(orig_pos)), "{", insert, "}", text.substr(static_cast<size_t>(orig_pos)));
			shift += 2;
			blocks = line->ParseTags();
		} else if (ovr) {
			bool found = false;
			for (size_t i = 0; i < ovr->Tags.size(); ++i) {
				if (ovr->Tags[i].Name == tag) {
					shift -= static_cast<int>(static_cast<std::string>(ovr->Tags[i]).size());
					if (found) {
						ovr->Tags.erase(ovr->Tags.begin() + static_cast<ptrdiff_t>(i));
						--i;
					} else {
						ovr->Tags[i].Params[0].Set(value);
						found = true;
					}
				}
			}
			if (!found) ovr->AddTag(insert);
			line->UpdateText(blocks);
		}
		return shift;
	}
};

// ---------------------------------------------------------------------------
// System Font Catalog (GDI + DirectWrite CJK/English Aliases)
// ---------------------------------------------------------------------------

#ifdef _WIN32
std::string WideToUtf8(wchar_t const *ws, int len = -1) {
	if (!ws || len == 0) return {};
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
							auto &dst = alias_map[ToLowerStr(k)];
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
		if (auto it = dwrite_aliases.find(ToLowerStr(name)); it != dwrite_aliases.end()) {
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
		return ToLowerStr(a.primary_name) < ToLowerStr(b.primary_name);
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
	if (static_cast<int>(list.size()) > kMaxRecent) list.resize(kMaxRecent);
	WriteConfigList(kOptRecent, std::move(list));
}

class FontPreviewCanvas final : public wxPanel {
	std::string face_name;
	double font_size = 24.0;
	int weight = 400;
	bool italic = false;
	bool underline = false;
	wxString sample_text;

public:
	explicit FontPreviewCanvas(wxWindow *parent)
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

		int const pt = std::clamp(static_cast<int>(std::lround(font_size * 0.55)), 14, 28);
		wxFontWeight const fw = (weight >= 650) ? wxFONTWEIGHT_BOLD
			: (weight <= 320 ? wxFONTWEIGHT_LIGHT : wxFONTWEIGHT_NORMAL);
		wxFont f(
			pt, wxFONTFAMILY_DEFAULT,
			italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL,
			fw, underline, to_wx(StripVerticalPrefix(face_name)));
		if (f.IsOk()) dc.SetFont(f);
		dc.SetTextForeground(fg);

		wxString draw_text = sample_text;
		draw_text.Replace("\r", " ");
		draw_text.Replace("\n", " ");
		if (draw_text.Length() > 48) draw_text = draw_text.Left(48) + wxS("…");
		wxCoord tw = 0, th = 0;
		dc.GetTextExtent(draw_text, &tw, &th);
		dc.DrawText(draw_text, std::max(8, (sz.x - tw) / 2), std::max(4, (sz.y - th) / 2));
	}
};

constexpr int kWeightPresets[] = { 400, 700, 100, 200, 300, 500, 600, 800, 900 };

/// Modeless floating Font Picker dialog bound live to agi::Context.
class HibikiFontPickerDialog final : public wxDialog {
	enum class TabMode { All, Script, Recent, Favorites };

	struct LineSnapshot {
		AssDialogue *line = nullptr;
		std::string pristine_text;
		int line_sel_start = 0;
		int line_norm_start = 0;
		FontState start_state;
	};

	agi::Context *c;
	std::vector<agi::signal::Connection> connections;

	std::vector<LineSnapshot> snapshots;
	AssDialogue *bound_active_line = nullptr;
	int bound_sel_start = 0;
	int bound_sel_end = 0;
	int live_commit_id = -1;
	bool session_dirty = false;
	bool applying_self = false;

	FontState initial;
	FontState current;
	std::vector<std::string> script_fonts;
	std::vector<CatalogFontEntry> catalog;
	std::unordered_map<std::string, size_t> bare_to_catalog;
	std::unordered_set<std::string> favorites_set;

	TabMode active_tab = TabMode::All;
	std::vector<std::string> visible_names;

	wxSearchCtrl *search_ctrl = nullptr;
	wxToggleButton *tab_all = nullptr;
	wxToggleButton *tab_script = nullptr;
	wxToggleButton *tab_recent = nullptr;
	wxToggleButton *tab_fav = nullptr;
	wxBitmapButton *btn_star = nullptr;
	wxBitmapButton *btn_refresh = nullptr;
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
	wxButton *btn_revert = nullptr;

	// Default-constructed wxTimer delivers wxEVT_TIMER directly to live_timer.Bind(...)!
	wxTimer live_timer;
	bool ready = false;
	bool syncing = false;
	bool dark_mode = false;

	void RebuildCatalogIndex(bool force_refresh) {
		catalog = GetCachedFontCatalog(force_refresh);
		bare_to_catalog.clear();
		for (size_t i = 0; i < catalog.size(); ++i) {
			bare_to_catalog[ToLowerStr(catalog[i].primary_name)] = i;
		}
	}

	void ReloadFavorites() {
		favorites_set.clear();
		for (auto const& f : ReadConfigList(kOptFavorites)) {
			if (!f.empty()) favorites_set.insert(StripVerticalPrefix(f));
		}
	}

	void RefreshScriptFonts() {
		script_fonts.clear();
		if (!c || !c->ass) return;
		auto add = [&](std::string f) {
			f = StripVerticalPrefix(f);
			if (f.empty()) return;
			if (std::find(script_fonts.begin(), script_fonts.end(), f) == script_fonts.end()) {
				script_fonts.push_back(std::move(f));
			}
		};
		for (auto const& st : c->ass->Styles) add(st.font);
		for (auto const& ev : c->ass->Events) {
			auto const& txt = ev.Text.get();
			size_t p = 0;
			while ((p = txt.find("\\fn", p)) != std::string::npos) {
				p += 3;
				size_t endp = txt.find_first_of("\\}", p);
				if (endp == std::string::npos) endp = txt.size();
				add(txt.substr(p, endp - p));
				p = endp;
			}
		}
	}

	CatalogFontEntry const *FindCatalogEntry(std::string const& face) const {
		if (auto it = bare_to_catalog.find(ToLowerStr(StripVerticalPrefix(face))); it != bare_to_catalog.end()) {
			return &catalog[it->second];
		}
		return nullptr;
	}

	FontState ReadLineFontState(ParsedAssLine const& parsed, int blockn) const {
		AssStyle const *style = c->ass->GetStyle(parsed.line->Style);
		AssStyle const default_style;
		if (!style) style = &default_style;

		FontState st;
		st.face_name = parsed.GetValue(blockn, style->font, "\\fn");
		st.font_size = parsed.GetValue(blockn, style->fontsize, "\\fs");
		int const b_val = parsed.GetValue(blockn, style->bold ? 1 : 0, "\\b");
		if (b_val == 0) st.weight = 400;
		else if (b_val == 1) st.weight = 700;
		else st.weight = std::clamp(b_val, 100, 900);
		st.italic = parsed.GetValue(blockn, style->italic, "\\i");
		st.underline = parsed.GetValue(blockn, style->underline, "\\u");
		st.scale_x = parsed.GetValue(blockn, style->scalex, "\\fscx");
		st.scale_y = parsed.GetValue(blockn, style->scaley, "\\fscy");
		st.spacing = parsed.GetValue(blockn, style->spacing, "\\fsp");
		return st;
	}

	void FlushRecentIfModified() {
		if (session_dirty && current.face_modified && !StripVerticalPrefix(current.face_name).empty()) {
			RecordRecentFontName(current.face_name);
		}
	}

	void SyncFromContextSelection() {
		if (!c || !c->selectionController || !c->textSelectionController || !c->ass) return;
		live_timer.Stop();
		FlushRecentIfModified();

		snapshots.clear();
		live_commit_id = -1;
		session_dirty = false;
		bound_active_line = c->selectionController->GetActiveLine();
		auto const& sel = c->selectionController->GetSelectedSet();

		bound_sel_start = c->textSelectionController->GetSelectionStart();
		bound_sel_end = c->textSelectionController->GetSelectionEnd();
		int const norm_sel_start = bound_active_line ? NormalizePlainPos(bound_active_line->Text.get(), bound_sel_start) : 0;

		FontState init_st;
		std::string sample_txt;
		for (AssDialogue *line : sel) {
			ParsedAssLine parsed(line);
			int const l_sel = (line == bound_active_line) ? bound_sel_start : 0;
			int const l_norm = (line == bound_active_line) ? norm_sel_start : 0;
			int const blockn = parsed.BlockAtPos(l_norm);
			auto st = ReadLineFontState(parsed, blockn);
			if (line == bound_active_line) {
				init_st = st;
				sample_txt = line->GetStrippedText();
				boost::replace_all(sample_txt, "\\N", " ");
				boost::replace_all(sample_txt, "\\n", " ");
				boost::replace_all(sample_txt, "\\h", " ");
			}
			snapshots.push_back({line, line->Text.get(), l_sel, l_norm, std::move(st)});
		}

		initial = init_st;
		current = init_st;
		RefreshScriptFonts();

		syncing = true;
		face_edit->ChangeValue(to_wx(current.face_name));
		size_spin->SetValue(std::clamp(current.font_size, 1.0, 10000.0));
		SelectWeightInChoice(current.weight);
		chk_bold->SetValue(current.weight >= 650);
		chk_italic->SetValue(current.italic);
		chk_underline->SetValue(current.underline);
		chk_vertical->SetValue(HasVerticalPrefix(current.face_name));
		scx_spin->SetValue(std::clamp(current.scale_x, 0.0, 10000.0));
		scy_spin->SetValue(std::clamp(current.scale_y, 0.0, 10000.0));
		fsp_spin->SetValue(std::clamp(current.spacing, -500.0, 1000.0));
		sample_edit->ChangeValue(to_wx(sample_txt));
		if (btn_revert) btn_revert->Enable(false);
		syncing = false;

		RefreshFontList();
	}

	void ApplyLiveChanges() {
		if (!c || !c->ass || snapshots.empty()) return;

		applying_self = true;
		AssDialogue *single_line = (snapshots.size() == 1) ? snapshots.front().line : nullptr;
		int active_shift = 0;
		bool any_changed = false;

		for (auto const& snap : snapshots) {
			snap.line->Text = snap.pristine_text;
			ParsedAssLine parsed(snap.line);
			int shift = 0;
			auto do_set_tag = [&](const char *tag_name, std::string const& value) {
				shift += parsed.SetTag(tag_name, value, snap.line_norm_start, snap.line_sel_start + shift);
			};

			if (current.face_modified && current.face_name != snap.start_state.face_name) {
				do_set_tag("\\fn", current.face_name);
			}
			if (current.size_modified && std::fabs(current.font_size - snap.start_state.font_size) > 1e-4) {
				do_set_tag("\\fs", FormatAssNumber(current.font_size));
			}
			if (current.weight_modified && current.weight != snap.start_state.weight) {
				std::string b_str = (current.weight == 400) ? "0"
					: (current.weight == 700 ? "1" : std::to_string(current.weight));
				do_set_tag("\\b", b_str);
			}
			if (current.italic_modified && current.italic != snap.start_state.italic) {
				do_set_tag("\\i", current.italic ? "1" : "0");
			}
			if (current.underline_modified && current.underline != snap.start_state.underline) {
				do_set_tag("\\u", current.underline ? "1" : "0");
			}
			if (current.scale_x_modified && std::fabs(current.scale_x - snap.start_state.scale_x) > 1e-4) {
				do_set_tag("\\fscx", FormatAssNumber(current.scale_x));
			}
			if (current.scale_y_modified && std::fabs(current.scale_y - snap.start_state.scale_y) > 1e-4) {
				do_set_tag("\\fscy", FormatAssNumber(current.scale_y));
			}
			if (current.spacing_modified && std::fabs(current.spacing - snap.start_state.spacing) > 1e-4) {
				do_set_tag("\\fsp", FormatAssNumber(current.spacing));
			}

			if (snap.line == bound_active_line) active_shift = shift;
			if (snap.line->Text.get() != snap.pristine_text) any_changed = true;
		}

		// Coalesce all tweaks on the same selection into ONE clean Undo step while live-updating video!
		if (any_changed || live_commit_id != -1) {
			live_commit_id = c->ass->Commit(_("set font"), AssFile::COMMIT_DIAG_TEXT, live_commit_id, single_line);
			session_dirty = any_changed;
			if (c->textSelectionController && bound_active_line) {
				c->textSelectionController->SetSelection(bound_sel_start + active_shift, bound_sel_end + active_shift);
			}
		}
		if (btn_revert) btn_revert->Enable(any_changed);
		applying_self = false;
	}

	void RevertSessionChanges() {
		live_timer.Stop();
		if (!c || !c->ass || snapshots.empty() || !session_dirty) return;

		applying_self = true;
		AssDialogue *single_line = (snapshots.size() == 1) ? snapshots.front().line : nullptr;
		for (auto const& snap : snapshots) {
			snap.line->Text = snap.pristine_text;
		}
		live_commit_id = c->ass->Commit(_("set font"), AssFile::COMMIT_DIAG_TEXT, live_commit_id, single_line);
		if (c->textSelectionController && bound_active_line) {
			c->textSelectionController->SetSelection(bound_sel_start, bound_sel_end);
		}
		session_dirty = false;
		applying_self = false;

		current = initial;
		syncing = true;
		face_edit->ChangeValue(to_wx(current.face_name));
		size_spin->SetValue(std::clamp(current.font_size, 1.0, 10000.0));
		SelectWeightInChoice(current.weight);
		chk_bold->SetValue(current.weight >= 650);
		chk_italic->SetValue(current.italic);
		chk_underline->SetValue(current.underline);
		chk_vertical->SetValue(HasVerticalPrefix(current.face_name));
		scx_spin->SetValue(std::clamp(current.scale_x, 0.0, 10000.0));
		scy_spin->SetValue(std::clamp(current.scale_y, 0.0, 10000.0));
		fsp_spin->SetValue(std::clamp(current.spacing, -500.0, 1000.0));
		if (btn_revert) btn_revert->Enable(false);
		syncing = false;
		RefreshFontList();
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
		std::string const current_lower = ToLowerStr(StripVerticalPrefix(current.face_name));

		visible_names.clear();
		auto push_if_match = [&](std::string const& bare) {
			if (bare.empty()) return;
			auto const *entry = FindCatalogEntry(bare);
			std::vector<std::string> const empty_aliases;
			if (MatchesFontQuery(query, bare, entry ? entry->aliases : empty_aliases)) {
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
			labels.Add(is_fav ? (wxS("\u2605 ") + to_wx(visible_names[i])) : to_wx(visible_names[i]));
			if (sel_idx == wxNOT_FOUND && ToLowerStr(visible_names[i]) == current_lower) {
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
		btn_star->SetBitmap(MakeStarBundle(is_fav, dark_mode));
		btn_star->SetToolTip(is_fav ? _("Remove from Favorites") : _("Add to Favorites"));
		btn_star->Enable(!bare.empty());

		auto const *entry = FindCatalogEntry(current.face_name);
		bool const has_at = HasVerticalPrefix(current.face_name);
		chk_vertical->Enable(has_at || (entry && entry->supports_vertical) || !bare.empty());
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

		preview_canvas->UpdatePreview(
			current.face_name, current.font_size, current.weight,
			current.italic, current.underline, sample_edit->GetValue());
	}

	void ScheduleLivePreview() {
		UpdateMetaAndStar();
		if (!ready) return;
		if (!live_timer.IsRunning()) {
			live_timer.StartOnce(kLivePreviewMs);
		}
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
	HibikiFontPickerDialog(wxWindow *parent, agi::Context *context)
		: wxDialog(parent, wxID_ANY, _("Select Font"), wxDefaultPosition, wxDefaultSize,
				   wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxFRAME_FLOAT_ON_PARENT)
		, c(context)
		, dark_mode(OPT_GET("App/Dark Mode")->GetBool())
	{
		RebuildCatalogIndex(false);
		ReloadFavorites();

		auto *root = new wxBoxSizer(wxVERTICAL);
		auto *body = new wxBoxSizer(wxHORIZONTAL);

		// ---------------- Left column: Search + Category Tabs + Font List ----------------
		auto *left = new wxBoxSizer(wxVERTICAL);

		search_ctrl = new wxSearchCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(285, -1)));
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
		tab_all = make_tab(_("All Fonts"), TabMode::All);
		tab_script = make_tab(_("Script"), TabMode::Script);
		tab_recent = make_tab(_("Recent"), TabMode::Recent);
		tab_fav = make_tab(_("Favorites"), TabMode::Favorites);

		wxSize const icon_btn_sz = FromDIP(wxSize(28, 26));
		btn_star = new wxBitmapButton(this, wxID_ANY, MakeStarBundle(false, dark_mode), wxDefaultPosition, icon_btn_sz);
		btn_refresh = new wxBitmapButton(this, wxID_ANY, MakeRefreshBundle(dark_mode), wxDefaultPosition, icon_btn_sz);
		btn_refresh->SetToolTip(_("Refresh system font list"));

		tab_row->Add(tab_all, wxSizerFlags().CenterVertical().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_script, wxSizerFlags().CenterVertical().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_recent, wxSizerFlags().CenterVertical().Border(wxRIGHT, FromDIP(3)));
		tab_row->Add(tab_fav, wxSizerFlags().CenterVertical());
		tab_row->AddStretchSpacer(1);
		tab_row->Add(btn_star, wxSizerFlags().CenterVertical().Border(wxRIGHT, FromDIP(4)));
		tab_row->Add(btn_refresh, wxSizerFlags().CenterVertical());
		left->Add(tab_row, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(6)));

		list_box = new wxListBox(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(305, 290)), 0, nullptr, wxLB_SINGLE);
		left->Add(list_box, wxSizerFlags(1).Expand());

		status_label = new wxStaticText(this, wxID_ANY, wxEmptyString);
		status_label->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
		left->Add(status_label, wxSizerFlags().Border(wxTOP, FromDIP(4)));

		// ---------------- Right column: ASS Name + Size/Style + Geometry + Live Sample ----------------
		auto *right = new wxBoxSizer(wxVERTICAL);

		auto *face_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Font && Style"));
		face_edit = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(250, -1)), wxTE_PROCESS_ENTER);
		face_edit->SetToolTip(_("Exact ASS \\fn face name"));
		face_box->Add(face_edit, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(6)));

		auto *sz_row = new wxBoxSizer(wxHORIZONTAL);
		auto *sz_col = new wxBoxSizer(wxVERTICAL);
		sz_col->Add(new wxStaticText(this, wxID_ANY, _("Size (\\fs)")));
		size_spin = new wxSpinCtrlDouble(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
			wxSP_ARROW_KEYS | wxTE_PROCESS_ENTER, 1.0, 10000.0, 20.0, 1.0);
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
				wxSP_ARROW_KEYS | wxTE_PROCESS_ENTER, min_v, max_v, val, step);
			sp->SetDigits(1);
			col->Add(sp, wxSizerFlags().Expand().Border(wxTOP, FromDIP(2)));
			geo_row->Add(col, wxSizerFlags(1).Expand().Border(wxRIGHT, FromDIP(6)));
			return sp;
		};
		scx_spin = add_geo(_("Scale X (\\fscx)"), 100.0, 0.0, 10000.0, 5.0);
		scy_spin = add_geo(_("Scale Y (\\fscy)"), 100.0, 0.0, 10000.0, 5.0);
		fsp_spin = add_geo(_("Spacing (\\fsp)"), 0.0, -500.0, 1000.0, 0.5);
		geo_box->Add(geo_row, wxSizerFlags().Expand());
		right->Add(geo_box, wxSizerFlags().Expand().Border(wxBOTTOM, FromDIP(8)));

		// Live glyph sample box
		auto *prev_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Preview"));
		preview_canvas = new FontPreviewCanvas(this);
		prev_box->Add(preview_canvas, wxSizerFlags(1).Expand().Border(wxBOTTOM, FromDIP(4)));
		sample_edit = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize);
		sample_edit->SetHint(_("Preview sample text..."));
		prev_box->Add(sample_edit, wxSizerFlags().Expand());
		right->Add(prev_box, wxSizerFlags(1).Expand());

		body->Add(left, wxSizerFlags(5).Expand().Border(wxRIGHT, FromDIP(10)));
		body->Add(right, wxSizerFlags(4).Expand());
		root->Add(body, wxSizerFlags(1).Expand().Border(wxALL, FromDIP(10)));

		// Bottom buttons (Modeless workflow: System Dialog | Revert | Close)
		auto *bottom = new wxBoxSizer(wxHORIZONTAL);
		auto *btn_native = new wxButton(this, wxID_ANY, _("System Dialog..."));
		bottom->Add(btn_native, wxSizerFlags().CenterVertical());
		bottom->AddStretchSpacer(1);
		btn_revert = new wxButton(this, wxID_ANY, _("Revert Changes"));
		btn_revert->Enable(false);
		auto *btn_close = new wxButton(this, wxID_CANCEL, _("Close"));
		bottom->Add(btn_revert, wxSizerFlags().Border(wxRIGHT, FromDIP(6)));
		bottom->Add(btn_close, wxSizerFlags());
		root->Add(bottom, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10)));

		SetSizerAndFit(root);
		SetMinSize(GetSize());

		// Place floating dialog near the right side of parent so video preview remains visible
		if (parent) {
			wxRect pr = parent->GetScreenRect();
			wxSize ds = GetSize();
			int const x = std::max(pr.GetLeft() + 20, pr.GetRight() - ds.x - 28);
			int const y = pr.GetTop() + std::max(40, (pr.GetHeight() - ds.y) / 3);
			SetPosition(wxPoint(x, y));
		} else {
			CenterOnParent();
		}

		// ---------------- Event Wiring ----------------
		live_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { ApplyLiveChanges(); });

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
			evt.Skip();
		});

		list_box->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) {
			int const sel = list_box->GetSelection();
			if (sel < 0 || static_cast<size_t>(sel) >= visible_names.size()) return;
			bool const want_v = HasVerticalPrefix(current.face_name);
			std::string chosen = ApplyVerticalPrefix(visible_names[static_cast<size_t>(sel)], want_v);
			if (chosen == current.face_name) return;
			current.face_name = std::move(chosen);
			current.face_modified = (current.face_name != initial.face_name);
			syncing = true;
			face_edit->ChangeValue(to_wx(current.face_name));
			syncing = false;
			ScheduleLivePreview();
		});
		list_box->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) {
			if (live_timer.IsRunning()) {
				live_timer.Stop();
				ApplyLiveChanges();
			}
			FlushRecentIfModified();
			Hide();
		});

		face_edit->Bind(wxEVT_TEXT, [this](wxCommandEvent&) {
			if (syncing) return;
			current.face_name = from_wx(face_edit->GetValue());
			current.face_modified = (current.face_name != initial.face_name);
			ScheduleLivePreview();
		});

		auto bind_spin = [&](wxSpinCtrlDouble *sp, double &target, bool &mod_flag, double const &init_ref) {
			auto handler = [this, sp, &target, &mod_flag, &init_ref]() {
				if (syncing) return;
				double const v = sp->GetValue();
				if (std::fabs(v - target) < 1e-5) return;
				target = v;
				mod_flag = (std::fabs(v - init_ref) > 1e-5);
				ScheduleLivePreview();
			};
			sp->Bind(wxEVT_SPINCTRLDOUBLE, [handler](wxSpinDoubleEvent&) { handler(); });
			sp->Bind(wxEVT_TEXT, [handler](wxCommandEvent&) { handler(); });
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
		btn_revert->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { RevertSessionChanges(); });

		auto close_action = [this]() {
			if (live_timer.IsRunning()) {
				live_timer.Stop();
				ApplyLiveChanges();
			}
			FlushRecentIfModified();
			Hide();
		};
		Bind(wxEVT_BUTTON, [close_action](wxCommandEvent&) { close_action(); }, wxID_CANCEL);
		Bind(wxEVT_CLOSE_WINDOW, [close_action](wxCloseEvent&) { close_action(); });
		Bind(wxEVT_CHAR_HOOK, [close_action](wxKeyEvent& evt) {
			if (evt.GetKeyCode() == WXK_ESCAPE) {
				close_action();
				return;
			}
			evt.Skip();
		});

		// Follow subtitle selection changes and external document edits automatically
		if (c && c->selectionController) {
			connections.push_back(c->selectionController->AddActiveLineListener([this](AssDialogue *) {
				if (IsShown() && !applying_self) SyncFromContextSelection();
			}));
			connections.push_back(c->selectionController->AddSelectionListener([this]() {
				if (IsShown() && !applying_self) SyncFromContextSelection();
			}));
		}
		if (c && c->ass) {
			connections.push_back(c->ass->AddCommitListener([this](int type, const AssDialogue *) {
				if (!IsShown() || applying_self) return;
				if (type == AssFile::COMMIT_NEW || (type & (AssFile::COMMIT_DIAG_TEXT | AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_STYLES))) {
					SyncFromContextSelection();
				}
			}));
		}

		SetTab(TabMode::All);
		SyncFromContextSelection();
		ready = true;
	}

	void ActivateForCurrentLine() {
		SyncFromContextSelection();
		if (!IsShown()) Show();
		Raise();
		search_ctrl->SetFocus();
		search_ctrl->SelectAll();
	}
};

wxWeakRef<HibikiFontPickerDialog> g_active_picker;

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

	std::string const q_low = ToLowerStr(query_utf8);
	std::istringstream iss(q_low);
	std::vector<std::string> tokens;
	std::string tok;
	while (iss >> tok) tokens.push_back(std::move(tok));
	if (tokens.empty()) return true;

	std::string haystack = ToLowerStr(primary_name);
	for (auto const& a : aliases) {
		haystack.push_back(' ');
		haystack += ToLowerStr(a);
	}

	for (auto const& t : tokens) {
		if (haystack.find(t) == std::string::npos) return false;
	}
	return true;
}

void ShowHibikiFontPicker(agi::Context *c) {
	if (!c || !c->parent) return;
	if (!g_active_picker) {
		g_active_picker = new HibikiFontPickerDialog(c->parent, c);
	}
	g_active_picker->ActivateForCurrentLine();
}

} // namespace hibiki
