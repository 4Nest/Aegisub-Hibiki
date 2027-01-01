// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/commands.h"
#include "hibiki/logical_canvas.h"

#include "async_video_provider.h"
#include "command/command.h"
#include "compat.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "video_controller.h"

#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>

namespace hibiki {
namespace {

struct PaddingModeCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)

	virtual PaddingMode TargetMode() const = 0;

	bool IsActive(const agi::Context *c) override {
		return c->videoController->GetVirtualPadding().mode == TargetMode();
	}

	void operator()(agi::Context *c) override {
		auto spec = c->videoController->GetVirtualPadding();
		spec.mode = TargetMode();
		if (spec.mode != PaddingMode::Custom) {
			spec.top = spec.bottom = spec.left = spec.right = 0;
		}
		c->videoController->SetVirtualPadding(spec);
	}
};

struct hibiki_padding_none final : public PaddingModeCommand {
	CMD_NAME("hibiki/video/padding/none")
	STR_MENU("&Off (Original Frame)")
	STR_DISP("Virtual Padding: Off")
	STR_HELP("Disable virtual letterbox/pillarbox padding")
	PaddingMode TargetMode() const override { return PaddingMode::None; }
};

struct hibiki_padding_16x9 final : public PaddingModeCommand {
	CMD_NAME("hibiki/video/padding/auto_16x9")
	STR_MENU("Auto &16:9 (Standard HD/PGS)")
	STR_DISP("Virtual Padding: Auto 16:9")
	STR_HELP("Center cropped video inside a 16:9 virtual canvas with black bars")
	PaddingMode TargetMode() const override { return PaddingMode::Auto16x9; }
};

struct hibiki_padding_4x3 final : public PaddingModeCommand {
	CMD_NAME("hibiki/video/padding/auto_4x3")
	STR_MENU("Auto &4:3")
	STR_DISP("Virtual Padding: Auto 4:3")
	STR_HELP("Center video inside a 4:3 virtual canvas with black bars")
	PaddingMode TargetMode() const override { return PaddingMode::Auto4x3; }
};

struct hibiki_padding_239 final : public PaddingModeCommand {
	CMD_NAME("hibiki/video/padding/auto_239")
	STR_MENU("Auto &2.39:1 (Scope)")
	STR_DISP("Virtual Padding: Auto 2.39:1")
	STR_HELP("Center video inside a 2.39:1 virtual canvas with black bars")
	PaddingMode TargetMode() const override { return PaddingMode::Auto239; }
};

struct hibiki_padding_custom final : public cmd::Command {
	CMD_NAME("hibiki/video/padding/custom")
	STR_MENU("&Custom Pixels...")
	STR_DISP("Virtual Padding: Custom...")
	STR_HELP("Configure custom top/bottom/left/right virtual black bar pixels")
	CMD_TYPE(COMMAND_RADIO)

	bool IsActive(const agi::Context *c) override {
		return c->videoController->GetVirtualPadding().mode == PaddingMode::Custom;
	}

	void operator()(agi::Context *c) override {
		auto spec = c->videoController->GetVirtualPadding();
		LogicalCanvasMetrics cur_metrics{};
		if (auto *vp = c->project->VideoProvider()) {
			cur_metrics = vp->GetCanvasMetrics();
		}
		int init_t = spec.mode == PaddingMode::Custom ? spec.top : cur_metrics.pad_top;
		int init_b = spec.mode == PaddingMode::Custom ? spec.bottom : cur_metrics.pad_bottom;
		int init_l = spec.mode == PaddingMode::Custom ? spec.left : cur_metrics.pad_left;
		int init_r = spec.mode == PaddingMode::Custom ? spec.right : cur_metrics.pad_right;

		wxDialog dlg(c->parent, -1, _("Custom Virtual Padding"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE);
		auto *root = new wxBoxSizer(wxVERTICAL);
		auto *grid = new wxFlexGridSizer(2, 6, 10);
		grid->AddGrowableCol(1, 1);

		auto add_spin = [&](wxString const& label, int val) {
			grid->Add(new wxStaticText(&dlg, -1, label), 0, wxALIGN_CENTER_VERTICAL);
			auto *sc = new wxSpinCtrl(&dlg, -1, wxEmptyString, wxDefaultPosition, wxSize(110, -1), wxSP_ARROW_KEYS, 0, 2160, val);
			grid->Add(sc, 1, wxEXPAND);
			return sc;
		};

		auto *sp_top = add_spin(_("Top (px):"), init_t);
		auto *sp_bot = add_spin(_("Bottom (px):"), init_b);
		auto *sp_left = add_spin(_("Left (px):"), init_l);
		auto *sp_right = add_spin(_("Right (px):"), init_r);

		grid->Add(new wxStaticText(&dlg, -1, _("Coordinates:")), 0, wxALIGN_CENTER_VERTICAL);
		wxArrayString coord_choices;
		coord_choices.Add(_("Expanded Canvas (16:9 / PGS)"));
		coord_choices.Add(_("Preserve Source Origin (Margins)"));
		auto *ch_coord = new wxChoice(&dlg, -1, wxDefaultPosition, wxDefaultSize, coord_choices);
		ch_coord->SetSelection(spec.coord_mode == PaddingCoordMode::MarginPreserving ? 1 : 0);
		grid->Add(ch_coord, 1, wxEXPAND);

		root->Add(grid, 1, wxALL | wxEXPAND, 12);
		root->Add(dlg.CreateButtonSizer(wxOK | wxCANCEL), 0, wxALL | wxEXPAND, 8);
		dlg.SetSizerAndFit(root);
		dlg.CentreOnParent();

		if (dlg.ShowModal() == wxID_OK) {
			spec.mode = PaddingMode::Custom;
			spec.top = sp_top->GetValue();
			spec.bottom = sp_bot->GetValue();
			spec.left = sp_left->GetValue();
			spec.right = sp_right->GetValue();
			spec.coord_mode = ch_coord->GetSelection() == 1
				? PaddingCoordMode::MarginPreserving
				: PaddingCoordMode::ExpandedCanvas;
			c->videoController->SetVirtualPadding(spec);
		}
	}
};

struct PaddingCoordCommand : public cmd::Command {
	CMD_TYPE(COMMAND_RADIO)
	virtual PaddingCoordMode TargetCoord() const = 0;

	bool IsActive(const agi::Context *c) override {
		return c->videoController->GetVirtualPadding().coord_mode == TargetCoord();
	}
	void operator()(agi::Context *c) override {
		auto spec = c->videoController->GetVirtualPadding();
		spec.coord_mode = TargetCoord();
		c->videoController->SetVirtualPadding(spec);
	}
};

struct hibiki_padding_coord_expanded final : public PaddingCoordCommand {
	CMD_NAME("hibiki/video/padding/coord_expanded")
	STR_MENU("Coords: &Expanded Canvas (PGS)")
	STR_DISP("Padding Coords: Expanded Canvas")
	STR_HELP("Render subtitles against the full padded canvas resolution")
	PaddingCoordMode TargetCoord() const override { return PaddingCoordMode::ExpandedCanvas; }
};

struct hibiki_padding_coord_margin final : public PaddingCoordCommand {
	CMD_NAME("hibiki/video/padding/coord_margin")
	STR_MENU("Coords: &Source Origin + Margins")
	STR_DISP("Padding Coords: Source Origin")
	STR_HELP("Keep subtitle origin on the source frame and extend margins into bars")
	PaddingCoordMode TargetCoord() const override { return PaddingCoordMode::MarginPreserving; }
};

struct hibiki_hdr_tonemap_toggle final : public cmd::Command {
	CMD_NAME("hibiki/video/hdr_tonemap/toggle")
	STR_MENU("&HDR Tone Mapping")
	STR_DISP("Toggle HDR Tone Mapping")
	STR_HELP("Toggle PQ/HLG/BT.2020 to SDR BT.709 tone mapping for HDR video preview")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *) override {
		return OPT_GET("Hibiki/Video/HDR Tone Mapping")->GetBool();
	}

	void operator()(agi::Context *) override {
		auto *opt = OPT_SET("Hibiki/Video/HDR Tone Mapping");
		opt->SetBool(!opt->GetBool());
	}
};

} // namespace

void InitVideoCommands() {
	cmd::reg(std::make_unique<hibiki_padding_none>());
	cmd::reg(std::make_unique<hibiki_padding_16x9>());
	cmd::reg(std::make_unique<hibiki_padding_4x3>());
	cmd::reg(std::make_unique<hibiki_padding_239>());
	cmd::reg(std::make_unique<hibiki_padding_custom>());
	cmd::reg(std::make_unique<hibiki_padding_coord_expanded>());
	cmd::reg(std::make_unique<hibiki_padding_coord_margin>());
	cmd::reg(std::make_unique<hibiki_hdr_tonemap_toggle>());
}

} // namespace hibiki
