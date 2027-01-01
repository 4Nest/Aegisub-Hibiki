// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file video_input_interceptor.h
/// @brief Scoped modal input interceptor mounted ahead of VisualTool on VideoDisplay.
///        Used by high-precision eyedropper so picking colors never destroys active VisualTool state.

#pragma once

#include "hibiki/logical_canvas.h"

#include <optional>
#include <wx/cursor.h>

class wxKeyEvent;
class wxMouseEvent;

namespace hibiki {

class VideoInputInterceptor {
public:
	virtual ~VideoInputInterceptor() = default;

	/// Cursor displayed while this interceptor is active on VideoDisplay.
	virtual wxCursor GetCursor() const = 0;

	/// Optional active sample point in logical canvas coordinates to draw a precision crosshair on VideoDisplay.
	virtual std::optional<Point2D> GetCrosshairCanvasPoint() const { return std::nullopt; }

	/// Return true to consume the event (preventing propagation to active VisualTool).
	virtual bool OnMouseEvent(wxMouseEvent &event) = 0;
	virtual bool OnMouseWheel(wxMouseEvent &event) = 0;
	virtual bool OnKeyDown(wxKeyEvent &event) = 0;
	virtual void OnMouseLeave() {}
	virtual void OnCancel() {}
};

} // namespace hibiki
