/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_VSOCK_CORE_H
#define SODIOID_VSOCK_CORE_H
#include <stdint.h>

/*
 * The private channel to the guest's services (virtio_uml.device=<sock>:19).
 * Only the host connects; the guest cannot reach anything out here.
 */
int vsock_start(const char *path, void (*log)(const char *msg));

/*
 * A stream socket whose other end is `port` in the guest, or -1 when the guest
 * has no channel yet. If nothing listens there, it reads end of file.
 */
int vsock_connect(uint32_t port);
#endif
