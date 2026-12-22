/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_VDEV_H
#define SODIOID_VDEV_H
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include "libvhost-user.h"

#define VDEV_WATCHES 12
#define VDEV_POLLS 512

/* One vhost-user device served by one thread; the device's own poll sources join its loop. */
struct vdev {
	VuDev dev;		/* first: callbacks cast it back */
	const char *name;
	const VuDevIface *iface;
	int queues;
	/* Add descriptors to p (at most max) and lower *timeout_ms; returns how many */
	int (*fill)(struct vdev *d, struct pollfd *p, int max, int *timeout_ms);
	/* After every poll, with the descriptors fill() added */
	void (*ready)(struct vdev *d, struct pollfd *p, int n);
	void (*gone)(struct vdev *d);	/* the kernel disconnected */
	void (*log)(const char *msg);

	int listen_fd, wake[2];
	bool quit, started, piped;
	pthread_t thread;
	struct { int fd; vu_watch_cb cb; void *data; } watch[VDEV_WATCHES];
	int nr_watches;
};

/* Wait for the previous run's thread, so that its state can be reused */
void vdev_join(struct vdev *d);
int vdev_start(struct vdev *d, const char *path, void (*log)(const char *msg));
void vdev_wake(struct vdev *d);		/* from any thread: run ready() */
size_t vdev_out(const VuVirtqElement *e, size_t off, void *buf, size_t len);	/* guest to buf */
size_t vdev_in(const VuVirtqElement *e, size_t off, const void *buf, size_t len);	/* buf to guest */
#endif
