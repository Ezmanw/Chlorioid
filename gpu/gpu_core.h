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
};

/* Create the listening socket the kernel connects to (virtio_uml.device=). */
/* Allow the 3D renderer (virglrenderer) when built in. Default: on. */
void gpu_allow_3d(int allow);

int gpu_listen(const char *path);

/* Accept the kernel and serve the device until it disconnects. */
int gpu_serve(int listen_fd, uint32_t width, uint32_t height,
	      const struct gpu_sink *sink);

#endif
