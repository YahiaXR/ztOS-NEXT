// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * GLES2 viewfinder quad helper for X662 libcamera RGBA8888 frames.
 * Renders upright portrait preview (rear 90 CW, front 270 CW mirrored)
 * with aspect-preserving center crop directly on Mali-G52.
 */
#ifndef X662_GL_H
#define X662_GL_H

#include <GLES2/gl2.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include "x662-libcam.h"

static struct {
	GLuint prog, tex;
	GLint u_tex;
	uint8_t *buf;
	size_t buf_cap;
	int tex_w, tex_h;
	uint32_t drawn_seq;
} xgl;

static GLuint xgl_compile(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static bool xgl_init(void)
{
	if (xgl.prog)
		return true;
	static const char *vs =
		"attribute vec2 a_pos;\n"
		"attribute vec2 a_uv;\n"
		"varying vec2 v_uv;\n"
		"void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
	static const char *fs =
		"precision mediump float;\n"
		"varying vec2 v_uv;\n"
		"uniform sampler2D u_tex;\n"
		"void main() { vec3 c = texture2D(u_tex, v_uv).rgb; gl_FragColor = vec4(c, 1.0); }\n";
	GLuint v = xgl_compile(GL_VERTEX_SHADER, vs);
	GLuint f = xgl_compile(GL_FRAGMENT_SHADER, fs);
	if (!v || !f) {
		if (v) glDeleteShader(v);
		if (f) glDeleteShader(f);
		return false;
	}
	GLuint p = glCreateProgram();
	glAttachShader(p, v);
	glAttachShader(p, f);
	glBindAttribLocation(p, 0, "a_pos");
	glBindAttribLocation(p, 1, "a_uv");
	glLinkProgram(p);
	glDeleteShader(v);
	glDeleteShader(f);
	GLint ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		glDeleteProgram(p);
		return false;
	}
	xgl.prog = p;
	xgl.u_tex = glGetUniformLocation(p, "u_tex");
	glGenTextures(1, &xgl.tex);
	glBindTexture(GL_TEXTURE_2D, xgl.tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return true;
}

static void xgl_reset(void)
{
	xgl.drawn_seq = 0;
	xgl.tex_w = 0;
	xgl.tex_h = 0;
}

static void xgl_draw(double view_w, double view_h)
{
	int fw = x662_cam_width();
	int fh = x662_cam_height();
	if (fw <= 0 || fh <= 0 || !xgl_init())
		return;
	size_t need = (size_t)fw * (size_t)fh * 4;
	if (xgl.buf_cap < need) {
		uint8_t *nb = (uint8_t *)realloc(xgl.buf, need);
		if (!nb)
			return;
		xgl.buf = nb;
		xgl.buf_cap = need;
	}
	int ow = 0, oh = 0;
	if (x662_cam_copy_frame(xgl.buf, xgl.buf_cap, &ow, &oh, &xgl.drawn_seq) && ow > 0 && oh > 0) {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, xgl.tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		if (ow != xgl.tex_w || oh != xgl.tex_h) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, xgl.buf);
			xgl.tex_w = ow;
			xgl.tex_h = oh;
		} else {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ow, oh, GL_RGBA, GL_UNSIGNED_BYTE, xgl.buf);
		}
	}
	if (!xgl.tex_w || !xgl.tex_h)
		return;

	GLint old_prog = 0;
	glGetIntegerv(GL_CURRENT_PROGRAM, &old_prog);
	glUseProgram(xgl.prog);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, xgl.tex);
	glUniform1i(xgl.u_tex, 0);

	int rot = x662_cam_rotation();
	bool front = x662_cam_is_front();
	float u0 = 0.0f, u1 = 1.0f, v0 = 0.0f, v1 = 1.0f;
	float q[16];
	if (rot == 90 || rot == 270) {
		double span = fmin(1.0, (view_w / view_h) * ((double)xgl.tex_w / (double)xgl.tex_h));
		v0 = (float)(0.5 - span * 0.5);
		v1 = (float)(0.5 + span * 0.5);
		/* Rear 90 CW: top->u=0, bottom->u=1. Front 270 CW mirrored: top->u=1, bottom->u=0. */
		float top = front ? 1.0f : 0.0f;
		float bot = front ? 0.0f : 1.0f;
		float verts[16] = {
			-1,  1, top, v1,
			 1,  1, top, v0,
			-1, -1, bot, v1,
			 1, -1, bot, v0,
		};
		memcpy(q, verts, sizeof(q));
	} else {
		double span = fmin(1.0, (view_w / view_h) * ((double)xgl.tex_h / (double)xgl.tex_w));
		u0 = (float)(0.5 - span * 0.5);
		u1 = (float)(0.5 + span * 0.5);
		float left = front ? u1 : u0;
		float right = front ? u0 : u1;
		float verts[16] = {
			-1,  1, left,  0.0f,
			 1,  1, right, 0.0f,
			-1, -1, left,  1.0f,
			 1, -1, right, 1.0f,
		};
		memcpy(q, verts, sizeof(q));
	}

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), q);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), q + 2);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glUseProgram(old_prog);
}

#endif
