/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_GPU_PRESENT_H
#define SODIOID_GPU_PRESENT_H

#include <stdbool.h>
#include <stdint.h>
#include "gpu_core.h"

/* Shows finished frames without stalling the thread that runs the guest's GL. */
struct present_ops {
	void *(*proc)(const char *name);
	void *(*new_ctx)(void);			/* in the share group of the frames' textures */
	void (*free_ctx)(void *ctx);
	bool (*make_current)(void *ctx);	/* NULL: none */
	void (*log)(const char *msg);
	const char *share;	/* NULL: no; else a file that says a try is under way */
};

/* On the GPU thread. false: not available, read frames back the slow way. */
bool present_start(const struct present_ops *ops, const struct gpu_sink *sink);
void present_stop(void);

/* Queue a frame; bgra: read as B,G,R,A bytes; flip: the texture has its last row first. Changes the current
 * context. false: not queued (*busy: every buffer is in use, try again when
 * present_fd() is readable). */
bool present_queue(unsigned int tex, uint32_t w, uint32_t h, bool bgra, bool flip,
		   uint32_t virtio_fmt, bool *busy);
int present_fd(void);
/* Report to the log every second, not every 300 frames */
void present_often(bool on);
/* Around everything the guest's OpenGL keeps its thread with */
void present_work(bool on);
/* What the screen can show in a second */
void present_hz(unsigned int hz);
void present_ack(void);

#endif
