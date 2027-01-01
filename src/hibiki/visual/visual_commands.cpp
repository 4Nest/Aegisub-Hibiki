// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file visual_commands.cpp
/// @brief M3 commands: Free Transform & Warp switcher and VFX Bridge Workbench toggle.

#include "hibiki/bridge_workbench.h"
#include "hibiki/commands.h"
#include "hibiki/visual_icons.h"
#include "hibiki/visual_tool_free_transform.h"

#include "command/command.h"
#include "include/aegisub/context.h"
#include "project.h"
#include "video_display.h"

#include <memory>

namespace hibiki {
namespace {

struct hibiki_tool_free_transform final : public cmd::Command {
	CMD_NAME("hibiki/video/tool/free_transform")
	STR_MENU("Free &Transform && Warp")
	STR_DISP("Free Transform & Warp")
	STR_HELP("Free Transform & Curve Warp")
	CMD_TYPE(COMMAND_VALIDATE | COMMAND_RADIO)

	wxBitmapBundle Icon(int size = 16, wxLayoutDirection = wxLayout_LeftToRight) const override {
		return MakeNativeStyleVisualIconBundle(size, "main_warp");
	}

	bool Validate(const agi::Context *c) override {
		return c && c->project && c->project->VideoProvider() != nullptr;
	}

	bool IsActive(const agi::Context *c) override {
		return c && c->videoDisplay && c->videoDisplay->ToolIsType(typeid(VisualToolFreeTransform));
	}

	void operator()(agi::Context *c) override {
		if (c && c->videoDisplay) {
			c->videoDisplay->SetTool(std::make_unique<VisualToolFreeTransform>(c->videoDisplay, c));
		}
	}
};

struct hibiki_bridge_workbench_toggle final : public cmd::Command {
	CMD_NAME("hibiki/bridge/workbench/toggle")
	STR_MENU("VFX &Bridge Workbench")
	STR_DISP("VFX Bridge Workbench")
	STR_HELP("Show or hide the dockable external VFX bridge workbench")
	CMD_TYPE(COMMAND_TOGGLE)

	bool IsActive(const agi::Context *c) override {
		return IsBridgeWorkbenchVisible(const_cast<agi::Context*>(c));
	}

	void operator()(agi::Context *c) override {
		ToggleBridgeWorkbench(c);
	}
};

} // namespace

void InitVisualAndTrackingCommands() {
	cmd::reg(std::make_unique<hibiki_tool_free_transform>());
	cmd::reg(std::make_unique<hibiki_bridge_workbench_toggle>());
}

} // namespace hibiki
