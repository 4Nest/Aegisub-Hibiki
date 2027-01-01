// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file video_out_modern_gl.h
/// @brief Dynamic-loaded OpenGL 2.0+/3.0+ Catmull-Rom shader + dual-PBO renderer
///        with automatic fallback to legacy VideoOutGL.

#pragma once

#include <cstdint>
#include <memory>

namespace hibiki {

class ModernGLRenderer {
public:
	ModernGLRenderer();
	~ModernGLRenderer();

	ModernGLRenderer(ModernGLRenderer const&) = delete;
	ModernGLRenderer& operator=(ModernGLRenderer const&) = delete;

	/// Probe current GL context for shader & PBO support. Safe to call once context is current.
	bool Initialize(int max_texture_size);
	bool IsAvailable() const noexcept;

	/// Upload a BGRA8 frame via dual-PBO async DMA. Returns false if caller should fall back to legacy tiling.
	bool UploadBgra8(uint8_t const* data, int width, int height, int pitch, bool flipped);

	/// Render using Catmull-Rom 16-tap bicubic GPU filter (or exact 1:1 bypass) and restore fixed-function GL state.
	void Render(int client_width, int client_height, int x, int y, int width, int height);

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace hibiki
