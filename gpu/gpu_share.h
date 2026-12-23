/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_GPU_SHARE_H
#define SODIOID_GPU_SHARE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Hands frames from the guest's GL (Mesa on Vulkan) to the phone's own GL
 * without the CPU touching them: Vulkan memory both can open, and a copy on
 * the GPU into a buffer Android's graphics can show. */

#define SHARE_IMAGES 3

struct share_buf {
	uint64_t buffer, memory;	/* Vulkan's */
	void *ptr;			/* for the CPU: checks, and when showing it fails */
	void *native;			/* the AHardwareBuffer it is in, if any */
	size_t size, alloc;		/* asked for, and what Vulkan took: an importer must say the same */
};

/* false: this phone cannot; the reason is logged */
bool share_start(void (*log)(const char *msg));
void share_stop(void);

/* Any thread. fd: to be imported by GL, which then owns it */
bool share_alloc(struct share_buf *b, size_t size, int *fd);
void share_free(struct share_buf *b);
/* Before the CPU reads ptr: so that it sees what the GPU wrote */
void share_look(struct share_buf *b);

/* One thread. Copies w x h tightly packed pixels into the next of the images
 * and waits for the GPU. Returns the AHardwareBuffer (in tests: the pixels),
 * valid until SHARE_IMAGES - 1 more calls or another size; NULL: failed. */
void *share_copy(const struct share_buf *b, uint32_t w, uint32_t h, int *index);

#endif
