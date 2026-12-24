// SPDX-License-Identifier: GPL-2.0-only
/* what egl.c and gles2.c share */
#ifndef GL_H
#define GL_H

#include <stdint.h>

/* a new context is current: the client side GL state starts over */
void glgl_reset(void);

/*
 * the native window of this EGL: where the window goes on the 640x480
 * screen, NULL = all of it
 */
struct vc_window{
	int x, y, width, height;
};

/*
 * w x h rgb565 image
 * context samples, bottom row first. draw() runs with the image as the draw
 */
struct vcgl_picture{
	uint32_t id0, id1;
};
int vcgl_picture(struct vcgl_picture *p, uint32_t texture, int w, int h, void (*draw)(void *), void *arg);
void vcgl_picture_free(struct vcgl_picture *p);

#endif