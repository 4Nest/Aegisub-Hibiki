// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/video_color_picker.h"

#include "hibiki/frame_padding.h"
#include "hibiki/video_input_interceptor.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_style.h"
#include "colorspace.h"
#include "command/command.h"
#include "compat.h"
#include "format.h"
#include "frame_main.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "text_selection_controller.h"
#include "utils.h"
#include "video_display.h"
#include "video_frame.h"

#include <libaegisub/ass/dialogue_parser.h>
#include <libaegisub/color.h>
#include <libaegisub/format.h>

#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/frame.h>
#include <wx/settings.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hibiki {
namespace {

struct TargetSpec {
	const char *tag;
	const char *alt_tag;
	const char *label;
	agi::Color AssStyle::*field;
};

TargetSpec GetTargetSpec(ColorPickTarget target) {
	switch (target) {
		case ColorPickTarget::Primary:   return {"\\c", "\\1c", "Primary (\\c)", &AssStyle::primary};
		case ColorPickTarget::Secondary: return {"\\2c", "", "Secondary (\\2c)", &AssStyle::secondary};
		case ColorPickTarget::Outline:   return {"\\3c", "", "Outline (\\3c)", &AssStyle::outline};
		case ColorPickTarget::Shadow:    return {"\\4c", "", "Shadow (\\4c)", &AssStyle::shadow};
	}
	return {"\\c", "\\1c", "Primary (\\c)", &AssStyle::primary};
}

wxString LocalizedTargetLabel(ColorPickTarget target) {
	switch (target) {
		case ColorPickTarget::Primary:   return _("Primary (\\c)");
		case ColorPickTarget::Secondary: return _("Secondary (\\2c)");
		case ColorPickTarget::Outline:   return _("Outline (\\3c)");
		case ColorPickTarget::Shadow:    return _("Shadow (\\4c)");
	}
	return _("Primary (\\c)");
}

// Rewrites an override color tag in a single dialogue line at byte position pos,
// preserving existing alpha tags and override block structure.
int RewriteColorTagInLine(AssDialogue *line, std::string const& tag, std::string const& alt_tag, std::string const& value, int cursor_pos) {
	std::string text = line->Text.get();
	int pos = std::clamp(cursor_pos, 0, static_cast<int>(text.size()));

	// Check if cursor sits inside or right after an override block { ... }
	// Use Aegisub's dialogue parser to find blocks accurately.
	auto blocks = line->ParseTags();
	int block_idx = 0;
	int char_accum = 0;
	bool found_plain = false;

	for (size_t i = 0; i < blocks.size(); ++i) {
		auto const type = blocks[i]->GetType();
		if (type == AssBlockType::OVERRIDE) {
			if (!found_plain) block_idx = static_cast<int>(i);
			auto const block_str = blocks[i]->GetText();
			if (pos >= char_accum && pos <= char_accum + static_cast<int>(block_str.size())) {
				block_idx = static_cast<int>(i);
				break;
			}
			char_accum += static_cast<int>(block_str.size());
		} else {
			auto const block_str = blocks[i]->GetText();
			if (pos <= char_accum + static_cast<int>(block_str.size())) {
				break;
			}
			char_accum += static_cast<int>(block_str.size());
			found_plain = true;
		}
	}

	// Find or create override block at block_idx (or prepend at line start if cursor is at 0)
	std::string const stripped_tag = (!tag.empty() && tag[0] == '\\') ? tag.substr(1) : tag;
	std::string const stripped_alt = (!alt_tag.empty() && alt_tag[0] == '\\') ? alt_tag.substr(1) : alt_tag;

	AssDialogueBlockOverride *ovr = nullptr;
	if (!blocks.empty() && block_idx < static_cast<int>(blocks.size()) &&
	    blocks[block_idx]->GetType() == AssBlockType::OVERRIDE) {
		ovr = static_cast<AssDialogueBlockOverride *>(blocks[block_idx].get());
	} else if (pos == 0) {
		blocks.insert(blocks.begin(), std::make_unique<AssDialogueBlockOverride>(""));
		ovr = static_cast<AssDialogueBlockOverride *>(blocks.front().get());
	} else {
		// Insert new override block at start of line if no override block precedes cursor
		blocks.insert(blocks.begin(), std::make_unique<AssDialogueBlockOverride>(""));
		ovr = static_cast<AssDialogueBlockOverride *>(blocks.front().get());
	}

	// Update existing matching tag or append a new one (preserving all alpha tags untouched)
	bool replaced = false;
	for (auto it = ovr->Tags.begin(); it != ovr->Tags.end(); ) {
		std::string name = it->Name;
		if (!name.empty() && name[0] == '\\') name.erase(0, 1);
		if (name == stripped_tag || (!stripped_alt.empty() && name == stripped_alt)) {
			if (!replaced) {
				it->Name = tag;
				it->Params.clear();
				AssOverrideParameter p(VariableDataType::TEXT, AssParameterClass::NORMAL);
				p.Set(value);
				it->Params.push_back(std::move(p));
				replaced = true;
				++it;
			} else {
				it = ovr->Tags.erase(it);
			}
		} else {
			++it;
		}
	}

	if (!replaced) {
		ovr->AddTag(tag + value);
	}

	std::string rebuilt;
	rebuilt.reserve(text.size() + 24);
	for (auto const& b : blocks) {
		rebuilt += b->GetText();
	}
	int const delta = static_cast<int>(rebuilt.size()) - static_cast<int>(text.size());
	line->Text = std::move(rebuilt);
	return delta;
}

wxCursor CreateEyedropperCursor() {
#ifdef _WIN32
	wxCursor cur("eyedropper_cursor");
	if (cur.IsOk()) return cur;
#endif
	return wxCursor(wxCURSOR_CROSS);
}

/// High-DPI floating pixel magnifier window that never steals focus from VideoDisplay.
class ColorMagnifierPopup final : public wxFrame {
	static constexpr int kGridCells = 11; // 11x11 magnified pixel viewport

	std::shared_ptr<VideoFrame> frame_;
	SampledColor sample_{};
	int zoom_px_ = 12;
	int sample_radius_ = 0;
	bool include_subs_ = false;
	bool fine_mode_ = false;
	SampleKernelMode kernel_mode_ = SampleKernelMode::Mean;
	wxString target_label_;

	int GridPixelSize() const { return kGridCells * zoom_px_; }

	void ResizeForZoom() {
		int const info_h = FromDIP(98);
		int const min_w = FromDIP(260);
		int const side = std::clamp(FromDIP(GridPixelSize()), FromDIP(132), FromDIP(252));
		int const w = std::max(side + FromDIP(12), min_w);
		int const h = side + info_h + FromDIP(8);
		SetClientSize(wxSize(w, h));
	}

	void OnPaint(wxPaintEvent &) {
		wxAutoBufferedPaintDC dc(this);
		wxSize const sz = GetClientSize();
		dc.SetBackground(wxBrush(wxColour(24, 24, 28)));
		dc.Clear();

		int const side = std::clamp(FromDIP(GridPixelSize()), FromDIP(132), FromDIP(252));
		int const grid_y0 = FromDIP(5);
		int const cell_px = std::max(4, side / kGridCells);
		int const actual_side = cell_px * kGridCells;
		int const gx = (sz.GetWidth() - actual_side) / 2;
		int const gy = grid_y0;
		int const half = kGridCells / 2;

		// 1. Draw magnified source pixels
		if (frame_ && !frame_->data.empty() && sample_.valid) {
			for (int dy = -half; dy <= half; ++dy) {
				int const py = std::clamp(sample_.pixel_y + dy, 0, frame_->height - 1);
				int const row = frame_->flipped ? (frame_->height - 1 - py) : py;
				uint8_t const* row_ptr = frame_->data.data() + static_cast<size_t>(row) * static_cast<size_t>(frame_->pitch);
				for (int dx = -half; dx <= half; ++dx) {
					int const px = std::clamp(sample_.pixel_x + dx, 0, frame_->width - 1);
					uint8_t const* p = row_ptr + static_cast<size_t>(px) * 4;
					dc.SetPen(*wxTRANSPARENT_PEN);
					dc.SetBrush(wxBrush(wxColour(p[2], p[1], p[0])));
					dc.DrawRectangle(gx + (dx + half) * cell_px, gy + (dy + half) * cell_px, cell_px, cell_px);
				}
			}
		}

		// 2. Subtle pixel grid lines
		dc.SetPen(wxPen(wxColour(55, 55, 62), 1));
		for (int i = 0; i <= kGridCells; ++i) {
			dc.DrawLine(gx + i * cell_px, gy, gx + i * cell_px, gy + actual_side);
			dc.DrawLine(gx, gy + i * cell_px, gx + actual_side, gy + i * cell_px);
		}

		// 3. Highlight active sampling kernel box (1x1 / 3x3 / 5x5)
		int const kspan = 2 * sample_radius_ + 1;
		int const kx = gx + (half - sample_radius_) * cell_px;
		int const ky = gy + (half - sample_radius_) * cell_px;
		int const kw = kspan * cell_px;
		dc.SetBrush(*wxTRANSPARENT_BRUSH);
		dc.SetPen(wxPen(wxColour(0, 0, 0), 3));
		dc.DrawRectangle(kx, ky, kw, kw);
		dc.SetPen(wxPen(wxColour(255, 68, 68), 1));
		dc.DrawRectangle(kx, ky, kw, kw);

		// Outer border around grid
		dc.SetPen(wxPen(wxColour(110, 110, 120), 1));
		dc.DrawRectangle(gx, gy, actual_side, actual_side);

		// 4. Info panel
		int const info_y = gy + actual_side + FromDIP(6);
		int const swatch_sz = FromDIP(34);
		int const pad_x = FromDIP(8);
		dc.SetBrush(wxBrush(wxColour(sample_.r, sample_.g, sample_.b)));
		dc.SetPen(wxPen(wxColour(210, 210, 215), 1));
		dc.DrawRectangle(pad_x, info_y, swatch_sz, swatch_sz);

		agi::Color const col(sample_.r, sample_.g, sample_.b, 0);
		unsigned char h = 0, s = 0, v = 0;
		rgb_to_hsv(sample_.r, sample_.g, sample_.b, &h, &s, &v);

		wxFont font = wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
		font.SetPointSize(8);
		dc.SetFont(font);
		dc.SetTextForeground(wxColour(240, 240, 245));

		int const tx = pad_x + swatch_sz + FromDIP(8);
		dc.DrawText(to_wx(agi::format("ASS %s  (%d,%d)", col.GetAssOverrideFormatted(), sample_.pixel_x, sample_.pixel_y)), tx, info_y);
		dc.SetTextForeground(wxColour(190, 195, 205));
		dc.DrawText(to_wx(agi::format("RGB %d,%d,%d  HSV %d,%d,%d", (int)sample_.r, (int)sample_.g, (int)sample_.b, (int)h, (int)s, (int)v)), tx, info_y + FromDIP(17));

		// Status & shortcut bar
		wxString const mode_str = include_subs_ ? _("SUBS") : _("RAW");
		wxString const kern_str = (kernel_mode_ == SampleKernelMode::Median) ? _("MED") : _("AVG");
		int const ksize = 2 * sample_radius_ + 1;
		wxString status_line = wxString::Format("[%s] %dx%d %s | %s", mode_str, ksize, ksize, kern_str, target_label_);
		if (fine_mode_) status_line += _(" [FINE]");
		dc.SetTextForeground(fine_mode_ ? wxColour(102, 224, 255) : (include_subs_ ? wxColour(255, 204, 102) : wxColour(122, 224, 160)));
		dc.DrawText(status_line, pad_x, info_y + FromDIP(40));
		dc.SetTextForeground(wxColour(155, 160, 174));
		dc.DrawText(_("Arrows:1px  Ctrl:Slow  Enter/Click:Pick"), pad_x, info_y + FromDIP(58));
		dc.SetTextForeground(wxColour(135, 140, 152));
		dc.DrawText(_("Tab:Raw/Subs  1/3/5:Size  M:Avg/Med  C:Copy"), pad_x, info_y + FromDIP(74));

		// Outer window border
		dc.SetBrush(*wxTRANSPARENT_BRUSH);
		dc.SetPen(wxPen(fine_mode_ ? wxColour(255, 210, 72) : wxColour(48, 210, 255), 1));
		dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());
	}

public:
	ColorMagnifierPopup(wxWindow *parent, wxString target_label)
	: wxFrame(parent, wxID_ANY, "", wxDefaultPosition, wxSize(260, 248),
	          wxFRAME_NO_TASKBAR | wxSTAY_ON_TOP | wxBORDER_NONE | wxFRAME_FLOAT_ON_PARENT)
	, target_label_(std::move(target_label))
	{
		SetBackgroundStyle(wxBG_STYLE_PAINT);
		Bind(wxEVT_PAINT, &ColorMagnifierPopup::OnPaint, this);
		ResizeForZoom();
	}

	bool AcceptsFocus() const override { return false; }
	bool AcceptsFocusFromKeyboard() const override { return false; }

	void UpdateSample(
		std::shared_ptr<VideoFrame> frame,
		SampledColor const& sample,
		wxPoint screen_cursor,
		int zoom_px,
		int sample_radius,
		bool include_subs,
		SampleKernelMode kernel_mode,
		bool fine_mode)
	{
		bool const zoom_changed = (zoom_px_ != zoom_px);
		frame_ = std::move(frame);
		sample_ = sample;
		zoom_px_ = zoom_px;
		sample_radius_ = sample_radius;
		include_subs_ = include_subs;
		kernel_mode_ = kernel_mode;
		fine_mode_ = fine_mode;
		if (zoom_changed) ResizeForZoom();

		wxSize const sz = GetSize();
		wxPoint pos(screen_cursor.x + 22, screen_cursor.y + 22);

		int const disp_idx = wxDisplay::GetFromPoint(screen_cursor);
		wxRect const bounds = (disp_idx != wxNOT_FOUND)
			? wxDisplay(disp_idx).GetClientArea()
			: wxGetClientDisplayRect();

		if (pos.x + sz.GetWidth() > bounds.GetRight())
			pos.x = screen_cursor.x - sz.GetWidth() - 18;
		if (pos.y + sz.GetHeight() > bounds.GetBottom())
			pos.y = screen_cursor.y - sz.GetHeight() - 18;
		pos.x = std::max(bounds.GetLeft(), pos.x);
		pos.y = std::max(bounds.GetTop(), pos.y);

		SetPosition(pos);
		if (!IsShown()) ShowWithoutActivating();
		Refresh(false);
	}
};

class VideoColorPickInterceptor final : public VideoInputInterceptor {
	agi::Context *c_;
	ColorPickTarget target_;
	TargetSpec spec_;
	wxCursor cursor_;
	ColorMagnifierPopup *magnifier_ = nullptr;

	int sample_radius_ = 0;
	bool include_subs_ = false;
	int zoom_px_ = 12;
	SampleKernelMode kernel_mode_ = SampleKernelMode::Mean;
	wxPoint last_client_pos_{-1, -1};
	wxPoint last_mouse_client_{-1, -1};
	Point2D canvas_pos_{0.0, 0.0};
	bool has_canvas_pos_ = false;
	bool keyboard_nudge_active_ = false;
	wxPoint nudge_anchor_mouse_{-1, -1};
	SampledColor last_sampled_{};
	int commit_id_ = -1;
	bool parent_hook_bound_ = false;

	void SetStatusHint(wxString const& msg) {
		if (c_ && c_->frame) {
			c_->frame->StatusTimeout(msg, 8000);
		}
	}

	void UnbindGlobalEscape() {
		if (parent_hook_bound_ && c_ && c_->parent) {
			c_->parent->Unbind(wxEVT_CHAR_HOOK, &VideoColorPickInterceptor::OnGlobalCharHook, this);
			parent_hook_bound_ = false;
		}
	}

	void OnGlobalCharHook(wxKeyEvent &event) {
		int const code = event.GetKeyCode();
		if (code == WXK_ESCAPE) {
			if (commit_id_ != -1) {
				c_->subsController->Undo();
				commit_id_ = -1;
			}
			if (c_ && c_->videoDisplay) {
				c_->videoDisplay->ClearInputInterceptor();
			}
			return;
		}
		// Forward precision nudging / confirm keys even if focus drifted briefly from VideoDisplay.
		if (code == WXK_LEFT || code == WXK_RIGHT || code == WXK_UP || code == WXK_DOWN ||
		    code == WXK_RETURN || code == WXK_NUMPAD_ENTER || code == WXK_SPACE ||
		    code == WXK_TAB || code == '1' || code == '3' || code == '5' ||
		    code == 'M' || code == 'm' || code == 'C' || code == 'c') {
			if (OnKeyDown(event)) return;
		}
		event.Skip();
	}

	void DestroyMagnifier() {
		if (magnifier_) {
			magnifier_->Hide();
			magnifier_->Destroy();
			magnifier_ = nullptr;
		}
	}

	std::shared_ptr<VideoFrame> ActiveFrame() const {
		if (!c_ || !c_->videoDisplay) return nullptr;
		auto frame = include_subs_ ? c_->videoDisplay->GetCurrentFrame() : c_->videoDisplay->GetCurrentRawFrame();
		if (!frame) frame = c_->videoDisplay->GetCurrentFrame();
		return frame;
	}

	void RefreshMagnifierAtCanvas(Point2D canvas_pt, bool fine_mode) {
		if (!c_ || !c_->videoDisplay) return;
		auto frame = ActiveFrame();
		if (!frame || frame->width <= 0 || frame->height <= 0) return;

		canvas_pt.x = std::clamp(canvas_pt.x, 0.0, static_cast<double>(frame->width - 1));
		canvas_pt.y = std::clamp(canvas_pt.y, 0.0, static_cast<double>(frame->height - 1));
		canvas_pos_ = canvas_pt;
		has_canvas_pos_ = true;

		auto const sampled = c_->videoDisplay->SampleColorAtCanvasPoint(canvas_pt, include_subs_, sample_radius_, kernel_mode_);
		if (!sampled.valid) return;
		last_sampled_ = sampled;

		if (!magnifier_) {
			magnifier_ = new ColorMagnifierPopup(c_->videoDisplay, LocalizedTargetLabel(target_));
		}
		wxPoint const anchor_client = c_->videoDisplay->MapCanvasToClientPoint(canvas_pt);
		last_client_pos_ = anchor_client;
		wxPoint const screen_pt = c_->videoDisplay->ClientToScreen(anchor_client);
		magnifier_->UpdateSample(std::move(frame), sampled, screen_pt, zoom_px_, sample_radius_, include_subs_, kernel_mode_, fine_mode);
		c_->videoDisplay->Render();
	}

	void RefreshMagnifierAt(wxPoint client_pos, bool ctrl_down = false) {
		if (!c_ || !c_->videoDisplay) return;
		if (keyboard_nudge_active_ && has_canvas_pos_) {
			int const mdx = client_pos.x - nudge_anchor_mouse_.x;
			int const mdy = client_pos.y - nudge_anchor_mouse_.y;
			// Ignore small hand micro-jitter (< 5px) right after arrow-key precision nudging.
			if (mdx * mdx + mdy * mdy < 25) {
				return;
			}
			keyboard_nudge_active_ = false;
		}

		Point2D target_canvas{};
		if (ctrl_down && has_canvas_pos_ && last_mouse_client_.x >= 0) {
			// Fine precision damping mode (0.25x speed in source pixel space).
			constexpr double kFineSpeed = 0.25;
			target_canvas.x = canvas_pos_.x + static_cast<double>(client_pos.x - last_mouse_client_.x) * kFineSpeed;
			target_canvas.y = canvas_pos_.y + static_cast<double>(client_pos.y - last_mouse_client_.y) * kFineSpeed;
		} else {
			target_canvas = c_->videoDisplay->MapClientToCanvasPoint(client_pos);
		}
		last_mouse_client_ = client_pos;
		RefreshMagnifierAtCanvas(target_canvas, ctrl_down);
	}

	void CommitSampledColor(SampledColor const& sampled) {
		if (!sampled.valid || !c_ || !c_->selectionController) return;
		auto const& sel = c_->selectionController->GetSelectedSet();
		if (sel.empty()) return;

		auto *active_line = c_->selectionController->GetActiveLine();
		int const sel_start = c_->textSelectionController ? c_->textSelectionController->GetSelectionStart() : 0;

		agi::Color const picked(sampled.r, sampled.g, sampled.b, 0);
		std::string const ass_val = picked.GetAssOverrideFormatted();

		int active_delta = 0;
		for (auto *line : sel) {
			int const delta = RewriteColorTagInLine(line, spec_.tag, spec_.alt_tag, ass_val, sel_start);
			if (line == active_line) active_delta = delta;
		}

		commit_id_ = c_->ass->Commit(
			_("pick color from video"),
			AssFile::COMMIT_DIAG_TEXT,
			commit_id_,
			sel.size() == 1 ? *sel.begin() : nullptr);

		if (active_delta && c_->textSelectionController) {
			c_->textSelectionController->SetSelection(sel_start + active_delta, sel_start + active_delta);
		}
	}

public:
	VideoColorPickInterceptor(agi::Context *c, ColorPickTarget target)
	: c_(c)
	, target_(target)
	, spec_(GetTargetSpec(target))
	, cursor_(CreateEyedropperCursor())
	{
		sample_radius_ = std::clamp<int>(OPT_GET("Hibiki/Video/Color Picker/Sample Radius")->GetInt(), 0, 2);
		include_subs_ = OPT_GET("Hibiki/Video/Color Picker/Include Subtitles")->GetBool();
		zoom_px_ = std::clamp<int>(OPT_GET("Hibiki/Video/Color Picker/Magnifier Zoom")->GetInt(), 6, 24);
		if (c_ && c_->parent) {
			c_->parent->Bind(wxEVT_CHAR_HOOK, &VideoColorPickInterceptor::OnGlobalCharHook, this);
			parent_hook_bound_ = true;
		}
		SetStatusHint(wxString::Format(
			_("Eyedropper [%s]: Click/Enter to pick | Arrows: 1px nudge | Ctrl: Slow fine aim | Tab: Raw/Subs | 1/3/5: Size | C: Copy | Esc: Cancel"),
			LocalizedTargetLabel(target_)));
		if (c_ && c_->videoDisplay) {
			wxPoint const cur_client = c_->videoDisplay->ScreenToClient(wxGetMousePosition());
			if (c_->videoDisplay->GetClientRect().Contains(cur_client)) {
				RefreshMagnifierAt(cur_client, wxGetKeyState(WXK_CONTROL));
			}
		}
	}

	~VideoColorPickInterceptor() override {
		UnbindGlobalEscape();
		DestroyMagnifier();
	}

	wxCursor GetCursor() const override {
		return cursor_;
	}

	std::optional<Point2D> GetCrosshairCanvasPoint() const override {
		if (!has_canvas_pos_) return std::nullopt;
		return canvas_pos_;
	}

	bool OnMouseEvent(wxMouseEvent &event) override {
		if (!c_ || !c_->videoDisplay) return false;
		wxPoint const pt = event.GetPosition();

		if (event.RightDown()) {
			if (commit_id_ != -1) {
				c_->subsController->Undo();
				commit_id_ = -1;
			}
			c_->videoDisplay->ClearInputInterceptor();
			return true;
		}

		if (event.LeftDown()) {
			// WYSIWYG: commit the exact pixel currently locked in the magnifier crosshair
			// (prevents accidental 1-pixel click jitter when pressing the mouse button).
			SampledColor sampled = last_sampled_;
			if (!sampled.valid) {
				sampled = c_->videoDisplay->SampleColorAtClientPoint(pt, include_subs_, sample_radius_, kernel_mode_);
			}
			if (sampled.valid) {
				CommitSampledColor(sampled);
			}
			// Shift+Click allows continuous live tweaking; normal click finishes immediately.
			if (!event.ShiftDown()) {
				c_->videoDisplay->ClearInputInterceptor();
			} else if (has_canvas_pos_) {
				RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown());
			} else {
				RefreshMagnifierAt(pt, event.ControlDown());
			}
			return true;
		}

		if (event.Moving() || event.Dragging() || event.Entering()) {
			RefreshMagnifierAt(pt, event.ControlDown());
			return true;
		}

		return true;
	}

	bool OnMouseWheel(wxMouseEvent &event) override {
		int const rot = event.GetWheelRotation();
		if (rot == 0) return true;
		zoom_px_ = std::clamp(zoom_px_ + (rot > 0 ? 2 : -2), 6, 24);
		OPT_SET("Hibiki/Video/Color Picker/Magnifier Zoom")->SetInt(zoom_px_);
		if (has_canvas_pos_) {
			RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
		} else if (last_client_pos_.x >= 0) {
			RefreshMagnifierAt(last_client_pos_, event.ControlDown());
		}
		return true;
	}

	bool OnKeyDown(wxKeyEvent &event) override {
		int const code = event.GetKeyCode();
		if (code == WXK_ESCAPE) {
			if (commit_id_ != -1) {
				c_->subsController->Undo();
				commit_id_ = -1;
			}
			c_->videoDisplay->ClearInputInterceptor();
			return true;
		}
		if (code == WXK_LEFT || code == WXK_RIGHT || code == WXK_UP || code == WXK_DOWN) {
			if (!has_canvas_pos_ && c_ && c_->videoDisplay) {
				wxPoint const cur_client = c_->videoDisplay->ScreenToClient(wxGetMousePosition());
				if (c_->videoDisplay->GetClientRect().Contains(cur_client)) {
					canvas_pos_ = c_->videoDisplay->MapClientToCanvasPoint(cur_client);
				} else if (auto frame = ActiveFrame()) {
					canvas_pos_ = { frame->width * 0.5, frame->height * 0.5 };
				}
				has_canvas_pos_ = true;
			}
			double const step = event.ShiftDown() ? 5.0 : 1.0;
			Point2D next{ std::floor(canvas_pos_.x), std::floor(canvas_pos_.y) };
			if (code == WXK_LEFT)  next.x -= step;
			if (code == WXK_RIGHT) next.x += step;
			if (code == WXK_UP)    next.y -= step;
			if (code == WXK_DOWN)  next.y += step;
			keyboard_nudge_active_ = true;
			if (c_ && c_->videoDisplay) {
				nudge_anchor_mouse_ = c_->videoDisplay->ScreenToClient(wxGetMousePosition());
				last_mouse_client_ = nudge_anchor_mouse_;
			}
			RefreshMagnifierAtCanvas(next, true);
			return true;
		}
		if (code == WXK_RETURN || code == WXK_NUMPAD_ENTER || code == WXK_SPACE) {
			if (last_sampled_.valid) {
				CommitSampledColor(last_sampled_);
				if (!event.ShiftDown()) {
					c_->videoDisplay->ClearInputInterceptor();
				}
			}
			return true;
		}
		if (code == WXK_TAB) {
			include_subs_ = !include_subs_;
			OPT_SET("Hibiki/Video/Color Picker/Include Subtitles")->SetBool(include_subs_);
			if (has_canvas_pos_) RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
			return true;
		}
		if (code == '1') {
			sample_radius_ = 0;
			OPT_SET("Hibiki/Video/Color Picker/Sample Radius")->SetInt(sample_radius_);
			if (has_canvas_pos_) RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
			return true;
		}
		if (code == '3') {
			sample_radius_ = 1;
			OPT_SET("Hibiki/Video/Color Picker/Sample Radius")->SetInt(sample_radius_);
			if (has_canvas_pos_) RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
			return true;
		}
		if (code == '5') {
			sample_radius_ = 2;
			OPT_SET("Hibiki/Video/Color Picker/Sample Radius")->SetInt(sample_radius_);
			if (has_canvas_pos_) RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
			return true;
		}
		if (code == 'M' || code == 'm') {
			kernel_mode_ = (kernel_mode_ == SampleKernelMode::Mean)
				? SampleKernelMode::Median
				: SampleKernelMode::Mean;
			if (has_canvas_pos_) RefreshMagnifierAtCanvas(canvas_pos_, event.ControlDown() || keyboard_nudge_active_);
			return true;
		}
		if (code == 'C' || code == 'c') {
			if (last_sampled_.valid) {
				agi::Color const picked(last_sampled_.r, last_sampled_.g, last_sampled_.b, 0);
				std::string const ass_val = picked.GetAssOverrideFormatted();
				SetClipboard(ass_val);
				SetStatusHint(wxString::Format(_("Copied color %s to clipboard"), to_wx(ass_val)));
			}
			return true;
		}
		return false;
	}

	void OnMouseLeave() override {
		if (!keyboard_nudge_active_ && magnifier_) {
			magnifier_->Hide();
		}
	}

	void OnCancel() override {
		UnbindGlobalEscape();
		DestroyMagnifier();
	}
};

struct VideoColorPickCommand : public cmd::Command {
	CMD_TYPE(COMMAND_VALIDATE)
	virtual ColorPickTarget Target() const = 0;

	bool Validate(const agi::Context *c) override {
		return CanPickColorFromVideo(c);
	}

	void operator()(agi::Context *c) override {
		StartVideoColorPick(c, Target());
	}
};

struct edit_color_primary_pick_video final : public VideoColorPickCommand {
	CMD_NAME("edit/color/primary/pick/video")
	STR_MENU("&Primary Color (\\c)")
	STR_DISP("Pick Primary Color from Video")
	STR_HELP("Sample exact raw/composited frame pixel color into \\c (Tab: Raw/Subs, 1/3/5: Kernel, Wheel: Zoom)")
	ColorPickTarget Target() const override { return ColorPickTarget::Primary; }
};

struct edit_color_secondary_pick_video final : public VideoColorPickCommand {
	CMD_NAME("edit/color/secondary/pick/video")
	STR_MENU("&Secondary Color (\\2c)")
	STR_DISP("Pick Secondary Color from Video")
	STR_HELP("Sample exact raw/composited frame pixel color into \\2c")
	ColorPickTarget Target() const override { return ColorPickTarget::Secondary; }
};

struct edit_color_outline_pick_video final : public VideoColorPickCommand {
	CMD_NAME("edit/color/outline/pick/video")
	STR_MENU("&Outline Color (\\3c)")
	STR_DISP("Pick Outline Color from Video")
	STR_HELP("Sample exact raw/composited frame pixel color into \\3c")
	ColorPickTarget Target() const override { return ColorPickTarget::Outline; }
};

struct edit_color_shadow_pick_video final : public VideoColorPickCommand {
	CMD_NAME("edit/color/shadow/pick/video")
	STR_MENU("S&hadow Color (\\4c)")
	STR_DISP("Pick Shadow Color from Video")
	STR_HELP("Sample exact raw/composited frame pixel color into \\4c")
	ColorPickTarget Target() const override { return ColorPickTarget::Shadow; }
};

} // namespace

bool CanPickColorFromVideo(agi::Context const* c) {
	return c && c->videoDisplay && c->project && c->project->VideoProvider() &&
	       c->selectionController && !c->selectionController->GetSelectedSet().empty();
}

void StartVideoColorPick(agi::Context *c, ColorPickTarget target) {
	if (!CanPickColorFromVideo(c)) return;
	c->videoDisplay->SetFocus();
	c->videoDisplay->SetInputInterceptor(std::make_unique<VideoColorPickInterceptor>(c, target));
}

void InitColorPickCommands() {
	cmd::reg(std::make_unique<edit_color_primary_pick_video>());
	cmd::reg(std::make_unique<edit_color_secondary_pick_video>());
	cmd::reg(std::make_unique<edit_color_outline_pick_video>());
	cmd::reg(std::make_unique<edit_color_shadow_pick_video>());
}

} // namespace hibiki
