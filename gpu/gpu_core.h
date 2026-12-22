/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_GPU_CORE_H
#define SODIOID_GPU_CORE_H

#include <stdint.h>

/* Where finished frames go: a file writer in tests, the app's Surface on Android. */
struct gpu_sink {
	void *ctx;
	/* May be called on another thread than gpu_serve()'s. stride < 0: the last row comes first */
	void (*present)(void *ctx, const void *pixels, uint32_t width,
			uint32_t height, int32_t stride, uint32_t virtio_format);
	void (*log)(void *ctx, const char *msg);
	/* Optional. A new pointer image (B,G,R,A bytes, premultiplied; NULL: hidden). */
	void (*cursor)(void *ctx, const void *bgra, uint32_t width, uint32_t height,
		       uint32_t hot_x, uint32_t hot_y);
	/* Optional. The pointer's top left corner, in display pixels. */
	void (*cursor_at)(void *ctx, int32_t x, int32_t y);
};

/* Create the listening socket the kernel connects to (virtio_uml.device=). */
/* Allow the 3D renderer (virglrenderer) when built in. Default: on. */
void gpu_allow_3d(int allow);

int gpu_listen(const char *path);

/* Accept the kernel and serve the device until it disconnects. */
int gpu_serve(int listen_fd, uint32_t width, uint32_t height,
	      const struct gpu_sink *sink);

/* From any thread: the display is now this big, as if another monitor had been
 * plugged in (the guest's desktop follows). mm: physical size, 0 if unknown. */
void gpu_set_size(uint32_t width, uint32_t height, uint32_t mm_w, uint32_t mm_h);

#endif
