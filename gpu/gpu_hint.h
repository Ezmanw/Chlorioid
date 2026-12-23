/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_GPU_HINT_H
#define SODIOID_GPU_HINT_H

#include <stdint.h>

/* Call on a thread that draws, before it starts others. */
void hint_thread(void);
/* A frame is done. In microseconds: when its first command came, how long until
 * it was on its way to the screen, how much of that the CPU and the GPU worked. */
void hint_frame(int64_t begin, int64_t total, int64_t cpu, int64_t gpu, unsigned int hz);
void hint_stop(void);

#endif
