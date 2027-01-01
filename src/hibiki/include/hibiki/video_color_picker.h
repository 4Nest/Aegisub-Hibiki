// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file video_color_picker.h
/// @brief High-precision raw/composited frame color picker with floating pixel magnifier
///        and AmusementClub-style direct video pick commands.

#pragma once

#include <libaegisub/color.h>

namespace agi { struct Context; }

namespace hibiki {

enum class ColorPickTarget : int {
	Primary = 0,   ///< \c / \1c
	Secondary = 1, ///< \2c
	Outline = 2,   ///< \3c
	Shadow = 3,    ///< \4c
};

/// Returns true when a video frame and active subtitle selection are ready for picking.
bool CanPickColorFromVideo(agi::Context const* c);

/// Activate scoped high-precision video eyedropper + magnifier popup on VideoDisplay
/// without destroying the currently active VisualTool.
void StartVideoColorPick(agi::Context *c, ColorPickTarget target);

/// Register edit/color/{primary,secondary,outline,shadow}/pick/video commands.
void InitColorPickCommands();

} // namespace hibiki
