// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/commands.h"
#include "hibiki/gif_exporter.h"
#include "hibiki/mcp_runtime.h"
#include "hibiki/runtime_caps.h"
#include "hibiki/video_color_picker.h"

#include "command/command.h"

#include <libaegisub/log.h>

namespace hibiki {
namespace {

struct hibiki_system_diagnostics final : public cmd::Command {
	CMD_NAME("hibiki/system/diagnostics")
	STR_MENU("Hibiki Runtime Diagnostics")
	STR_DISP("Hibiki Runtime Diagnostics")
	STR_HELP("Log Aegisub-Hibiki runtime capabilities and hardware acceleration state")

	void operator()(agi::Context *) override {
		auto const caps = ProbeRuntimeCapabilities();
		LOG_I("hibiki/diagnostics") << SerializeCapabilitiesJson(caps);
	}
};

} // namespace

void InitCommands() {
	cmd::reg(std::make_unique<hibiki_system_diagnostics>());
	InitVideoCommands();
	InitGifExportCommand();
	InitColorPickCommands();
	InitAudioAndTimingCommands();
	InitVisualAndTrackingCommands();
	InitServiceCommands();
}

} // namespace hibiki
