// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/video_out_modern_gl.h"

#ifdef _WIN32
#include <GL/gl.h>
#elif defined(__APPLE__)
#include <OpenGL/gl.h>
#include <dlfcn.h>
#else
#include <GL/gl.h>
#include <GL/glx.h>
#endif

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace hibiki {

namespace {

// Minimal GL 2.0 / PBO constants and typedefs so zero external glad/glew dependency is needed.
#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER 0x8B30
#endif
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER 0x8B31
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS 0x8B81
#endif
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS 0x8B82
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_WRITE_ONLY
#define GL_WRITE_ONLY 0x88B9
#endif

#ifdef _WIN32
#define HIBIKI_GLAPI APIENTRY
#else
#define HIBIKI_GLAPI
#endif

using GLchar_t = char;
using GLsizeiptr_t = std::ptrdiff_t;

using PFN_glCreateShader = GLuint(HIBIKI_GLAPI*)(GLenum);
using PFN_glShaderSource = void(HIBIKI_GLAPI*)(GLuint, GLsizei, const GLchar_t**, const GLint*);
using PFN_glCompileShader = void(HIBIKI_GLAPI*)(GLuint);
using PFN_glGetShaderiv = void(HIBIKI_GLAPI*)(GLuint, GLenum, GLint*);
using PFN_glDeleteShader = void(HIBIKI_GLAPI*)(GLuint);
using PFN_glCreateProgram = GLuint(HIBIKI_GLAPI*)();
using PFN_glAttachShader = void(HIBIKI_GLAPI*)(GLuint, GLuint);
using PFN_glLinkProgram = void(HIBIKI_GLAPI*)(GLuint);
using PFN_glGetProgramiv = void(HIBIKI_GLAPI*)(GLuint, GLenum, GLint*);
using PFN_glUseProgram = void(HIBIKI_GLAPI*)(GLuint);
using PFN_glDeleteProgram = void(HIBIKI_GLAPI*)(GLuint);
using PFN_glGetUniformLocation = GLint(HIBIKI_GLAPI*)(GLuint, const GLchar_t*);
using PFN_glUniform1i = void(HIBIKI_GLAPI*)(GLint, GLint);
using PFN_glUniform2f = void(HIBIKI_GLAPI*)(GLint, GLfloat, GLfloat);
using PFN_glActiveTexture = void(HIBIKI_GLAPI*)(GLenum);
using PFN_glGenBuffers = void(HIBIKI_GLAPI*)(GLsizei, GLuint*);
using PFN_glDeleteBuffers = void(HIBIKI_GLAPI*)(GLsizei, const GLuint*);
using PFN_glBindBuffer = void(HIBIKI_GLAPI*)(GLenum, GLuint);
using PFN_glBufferData = void(HIBIKI_GLAPI*)(GLenum, GLsizeiptr_t, const void*, GLenum);
using PFN_glMapBuffer = void*(HIBIKI_GLAPI*)(GLenum, GLenum);
using PFN_glUnmapBuffer = GLboolean(HIBIKI_GLAPI*)(GLenum);

void *LoadGLProc(const char *name) {
#ifdef _WIN32
	void *p = reinterpret_cast<void*>(wglGetProcAddress(name));
	if (!p || p == reinterpret_cast<void*>(1) || p == reinterpret_cast<void*>(2) ||
	    p == reinterpret_cast<void*>(3) || p == reinterpret_cast<void*>(-1)) {
		HMODULE mod = GetModuleHandleA("opengl32.dll");
		if (mod) p = reinterpret_cast<void*>(GetProcAddress(mod, name));
		else p = nullptr;
	}
	return p;
#elif defined(__APPLE__)
	return dlsym(RTLD_DEFAULT, name);
#else
	return reinterpret_cast<void*>(glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name)));
#endif
}

// Compatibility GLSL 1.20 works seamlessly inside wxGLCanvas compatibility profiles across NVIDIA/AMD/Intel/Mesa.
constexpr const char *kVertexShaderSrc = R"GLSL(
#version 120
varying vec2 v_uv;
void main() {
	v_uv = gl_MultiTexCoord0.xy;
	gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;
}
)GLSL";

// High-quality 16-tap Catmull-Rom bicubic sampler with fast 1:1 bypass.
constexpr const char *kFragmentShaderSrc = R"GLSL(
#version 120
uniform sampler2D u_tex;
uniform vec2 u_tex_size;
uniform vec2 u_dst_size;
varying vec2 v_uv;

vec4 cubicWeights(float f) {
	float f2 = f * f;
	float f3 = f2 * f;
	return vec4(
		-0.5 * f3 + f2 - 0.5 * f,
		 1.5 * f3 - 2.5 * f2 + 1.0,
		-1.5 * f3 + 2.0 * f2 + 0.5 * f,
		 0.5 * f3 - 0.5 * f2
	);
}

void main() {
	// Exact 1:1 pixel match -> crisp single tap
	if (abs(u_dst_size.x - u_tex_size.x) < 0.5 && abs(u_dst_size.y - u_tex_size.y) < 0.5) {
		gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);
		return;
	}

	vec2 inv_size = 1.0 / u_tex_size;
	vec2 coord = v_uv * u_tex_size - vec2(0.5);
	vec2 base = floor(coord);
	vec2 frac = coord - base;

	vec4 wx = cubicWeights(frac.x);
	vec4 wy = cubicWeights(frac.y);

	vec3 accum = vec3(0.0);
	for (int j = -1; j <= 2; ++j) {
		float wj = (j == -1) ? wy.x : ((j == 0) ? wy.y : ((j == 1) ? wy.z : wy.w));
		float sy = clamp((base.y + float(j) + 0.5) * inv_size.y, 0.5 * inv_size.y, 1.0 - 0.5 * inv_size.y);
		vec3 row_col = vec3(0.0);
		for (int i = -1; i <= 2; ++i) {
			float wi = (i == -1) ? wx.x : ((i == 0) ? wx.y : ((i == 1) ? wx.z : wx.w));
			float sx = clamp((base.x + float(i) + 0.5) * inv_size.x, 0.5 * inv_size.x, 1.0 - 0.5 * inv_size.x);
			row_col += texture2D(u_tex, vec2(sx, sy)).rgb * wi;
		}
		accum += row_col * wj;
	}
	gl_FragColor = vec4(clamp(accum, 0.0, 1.0), 1.0);
}
)GLSL";

} // namespace

struct ModernGLRenderer::Impl {
	bool available = false;
	bool has_pbo = false;
	int max_tex_size = 2048;

	PFN_glCreateShader p_glCreateShader = nullptr;
	PFN_glShaderSource p_glShaderSource = nullptr;
	PFN_glCompileShader p_glCompileShader = nullptr;
	PFN_glGetShaderiv p_glGetShaderiv = nullptr;
	PFN_glDeleteShader p_glDeleteShader = nullptr;
	PFN_glCreateProgram p_glCreateProgram = nullptr;
	PFN_glAttachShader p_glAttachShader = nullptr;
	PFN_glLinkProgram p_glLinkProgram = nullptr;
	PFN_glGetProgramiv p_glGetProgramiv = nullptr;
	PFN_glUseProgram p_glUseProgram = nullptr;
	PFN_glDeleteProgram p_glDeleteProgram = nullptr;
	PFN_glGetUniformLocation p_glGetUniformLocation = nullptr;
	PFN_glUniform1i p_glUniform1i = nullptr;
	PFN_glUniform2f p_glUniform2f = nullptr;
	PFN_glActiveTexture p_glActiveTexture = nullptr;
	PFN_glGenBuffers p_glGenBuffers = nullptr;
	PFN_glDeleteBuffers p_glDeleteBuffers = nullptr;
	PFN_glBindBuffer p_glBindBuffer = nullptr;
	PFN_glBufferData p_glBufferData = nullptr;
	PFN_glMapBuffer p_glMapBuffer = nullptr;
	PFN_glUnmapBuffer p_glUnmapBuffer = nullptr;

	GLuint program = 0;
	GLint loc_tex = -1;
	GLint loc_tex_size = -1;
	GLint loc_dst_size = -1;

	GLuint texture = 0;
	GLuint pbos[2] = {0, 0};
	int pbo_index = 0;
	size_t pbo_capacity = 0;

	int tex_w = 0;
	int tex_h = 0;
	bool flipped = false;

	GLuint CompileShader(GLenum type, const char *src) {
		GLuint s = p_glCreateShader(type);
		if (!s) return 0;
		p_glShaderSource(s, 1, &src, nullptr);
		p_glCompileShader(s);
		GLint ok = 0;
		p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			p_glDeleteShader(s);
			return 0;
		}
		return s;
	}

	void Cleanup() {
		if (program && p_glDeleteProgram) {
			p_glDeleteProgram(program);
			program = 0;
		}
		if (texture) {
			glDeleteTextures(1, &texture);
			texture = 0;
		}
		if (has_pbo && p_glDeleteBuffers && (pbos[0] || pbos[1])) {
			p_glDeleteBuffers(2, pbos);
			pbos[0] = pbos[1] = 0;
			pbo_capacity = 0;
		}
		available = false;
	}
};

ModernGLRenderer::ModernGLRenderer() : impl_(std::make_unique<Impl>()) {}
ModernGLRenderer::~ModernGLRenderer() {
	if (impl_) impl_->Cleanup();
}

bool ModernGLRenderer::Initialize(int max_texture_size) {
	impl_->Cleanup();
	impl_->max_tex_size = max_texture_size;

#define LOAD_FN(fn) impl_->p_##fn = reinterpret_cast<PFN_##fn>(LoadGLProc(#fn))
	LOAD_FN(glCreateShader);
	LOAD_FN(glShaderSource);
	LOAD_FN(glCompileShader);
	LOAD_FN(glGetShaderiv);
	LOAD_FN(glDeleteShader);
	LOAD_FN(glCreateProgram);
	LOAD_FN(glAttachShader);
	LOAD_FN(glLinkProgram);
	LOAD_FN(glGetProgramiv);
	LOAD_FN(glUseProgram);
	LOAD_FN(glDeleteProgram);
	LOAD_FN(glGetUniformLocation);
	LOAD_FN(glUniform1i);
	LOAD_FN(glUniform2f);
	LOAD_FN(glActiveTexture);
	LOAD_FN(glGenBuffers);
	LOAD_FN(glDeleteBuffers);
	LOAD_FN(glBindBuffer);
	LOAD_FN(glBufferData);
	LOAD_FN(glMapBuffer);
	LOAD_FN(glUnmapBuffer);
#undef LOAD_FN

	if (!impl_->p_glCreateShader || !impl_->p_glShaderSource || !impl_->p_glCompileShader ||
	    !impl_->p_glGetShaderiv || !impl_->p_glDeleteShader || !impl_->p_glCreateProgram ||
	    !impl_->p_glAttachShader || !impl_->p_glLinkProgram || !impl_->p_glGetProgramiv ||
	    !impl_->p_glUseProgram || !impl_->p_glDeleteProgram || !impl_->p_glGetUniformLocation ||
	    !impl_->p_glUniform1i || !impl_->p_glUniform2f) {
		return false;
	}

	GLuint vs = impl_->CompileShader(GL_VERTEX_SHADER, kVertexShaderSrc);
	GLuint fs = impl_->CompileShader(GL_FRAGMENT_SHADER, kFragmentShaderSrc);
	if (!vs || !fs) {
		if (vs) impl_->p_glDeleteShader(vs);
		if (fs) impl_->p_glDeleteShader(fs);
		return false;
	}

	GLuint prog = impl_->p_glCreateProgram();
	impl_->p_glAttachShader(prog, vs);
	impl_->p_glAttachShader(prog, fs);
	impl_->p_glLinkProgram(prog);
	impl_->p_glDeleteShader(vs);
	impl_->p_glDeleteShader(fs);

	GLint linked = 0;
	impl_->p_glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (!linked) {
		impl_->p_glDeleteProgram(prog);
		return false;
	}

	impl_->program = prog;
	impl_->loc_tex = impl_->p_glGetUniformLocation(prog, "u_tex");
	impl_->loc_tex_size = impl_->p_glGetUniformLocation(prog, "u_tex_size");
	impl_->loc_dst_size = impl_->p_glGetUniformLocation(prog, "u_dst_size");

	impl_->has_pbo = impl_->p_glGenBuffers && impl_->p_glDeleteBuffers &&
	                 impl_->p_glBindBuffer && impl_->p_glBufferData &&
	                 impl_->p_glMapBuffer && impl_->p_glUnmapBuffer;

	glGenTextures(1, &impl_->texture);
	if (!impl_->texture) {
		impl_->Cleanup();
		return false;
	}

	if (impl_->has_pbo) {
		impl_->p_glGenBuffers(2, impl_->pbos);
	}

	impl_->available = true;
	return true;
}

bool ModernGLRenderer::IsAvailable() const noexcept {
	return impl_ && impl_->available;
}

bool ModernGLRenderer::UploadBgra8(uint8_t const* data, int width, int height, int pitch, bool flipped) {
	if (!impl_->available || !data || width <= 0 || height <= 0) return false;
	if (width > impl_->max_tex_size || height > impl_->max_tex_size) return false;

	impl_->flipped = flipped;
	if (impl_->p_glActiveTexture) impl_->p_glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, impl_->texture);

	bool const size_changed = (width != impl_->tex_w || height != impl_->tex_h);
	if (size_changed) {
		impl_->tex_w = width;
		impl_->tex_h = height;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
	}

	size_t const row_bytes = static_cast<size_t>(width) * 4;
	size_t const total_bytes = row_bytes * static_cast<size_t>(height);

	if (impl_->has_pbo && impl_->pbos[0] && impl_->pbos[1]) {
		impl_->pbo_index = (impl_->pbo_index + 1) & 1;
		GLuint const cur_pbo = impl_->pbos[impl_->pbo_index];
		impl_->p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, cur_pbo);
		// Orphan buffer to avoid stalling on previous GPU transfer
		impl_->p_glBufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr_t>(total_bytes), nullptr, GL_STREAM_DRAW);
		void *mapped = impl_->p_glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
		if (mapped) {
			if (pitch == static_cast<int>(row_bytes)) {
				std::memcpy(mapped, data, total_bytes);
			} else {
				auto *dst = static_cast<uint8_t*>(mapped);
				for (int y = 0; y < height; ++y) {
					std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
					            data + static_cast<size_t>(y) * static_cast<size_t>(pitch),
					            row_bytes);
				}
			}
			impl_->p_glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
			impl_->p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
			return true;
		}
		impl_->p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	}

	// Direct synchronous fallback
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch / 4);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	return true;
}

void ModernGLRenderer::Render(int client_width, int client_height, int x, int y, int width, int height) {
	if (!impl_->available || impl_->tex_w <= 0 || impl_->tex_h <= 0) return;

	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glViewport(0, 0, client_width, client_height);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, static_cast<double>(client_width), 0.0, static_cast<double>(client_height), -1.0, 1.0);

	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	glDisable(GL_BLEND);
	if (impl_->p_glActiveTexture) impl_->p_glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, impl_->texture);

	impl_->p_glUseProgram(impl_->program);
	impl_->p_glUniform1i(impl_->loc_tex, 0);
	impl_->p_glUniform2f(impl_->loc_tex_size, static_cast<float>(impl_->tex_w), static_cast<float>(impl_->tex_h));
	impl_->p_glUniform2f(impl_->loc_dst_size, static_cast<float>(width), static_cast<float>(height));

	float const v_bottom = impl_->flipped ? 0.0f : 1.0f;
	float const v_top = impl_->flipped ? 1.0f : 0.0f;

	glBegin(GL_QUADS);
		glTexCoord2f(0.0f, v_bottom); glVertex2i(x, y);
		glTexCoord2f(1.0f, v_bottom); glVertex2i(x + width, y);
		glTexCoord2f(1.0f, v_top);    glVertex2i(x + width, y + height);
		glTexCoord2f(0.0f, v_top);    glVertex2i(x, y + height);
	glEnd();

	// Cleanly restore fixed-function pipeline for legacy VisualTool OpenGLWrapper overlays
	impl_->p_glUseProgram(0);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDisable(GL_TEXTURE_2D);
}

} // namespace hibiki
