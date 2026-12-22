// SPDX-License-Identifier: GPL-2.0-or-later
/* The part every small vhost-user device shares: socket, thread, poll loop. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "gpu_core.h"
#include "vdev.h"

static size_t copy(const struct iovec *v, unsigned int n, size_t off, char *buf, size_t len, bool in)
{
	size_t done = 0;

	for (unsigned int i = 0; i < n && done < len; i++) {
		size_t k = v[i].iov_len;
		char *p = v[i].iov_base;

		if (off >= k) {
			off -= k;
			continue;
		}
		k -= off;
		if (k > len - done)
			k = len - done;
		if (in)
			memcpy(p + off, buf + done, k);
		else
			memcpy(buf + done, p + off, k);
		done += k;
		off = 0;
	}
	return done;
}

size_t vdev_out(const VuVirtqElement *e, size_t off, void *buf, size_t len)
{
	return copy(e->out_sg, e->out_num, off, buf, len, false);
}

size_t vdev_in(const VuVirtqElement *e, size_t off, const void *buf, size_t len)
{
	return copy(e->in_sg, e->in_num, off, (char *)buf, len, true);
}

static void on_panic(VuDev *dev, const char *err)
{
	struct vdev *d = (struct vdev *)dev;

	if (d->log)
		d->log(err);
	d->quit = true;
}

static void set_watch(VuDev *dev, int fd, int cond, vu_watch_cb cb, void *data)
{
	struct vdev *d = (struct vdev *)dev;
	int i;

	for (i = 0; i < d->nr_watches && d->watch[i].fd != fd; i++)
		;
	if (i == VDEV_WATCHES)
		return;
	if (i == d->nr_watches)
		d->nr_watches++;
	d->watch[i].fd = fd;
	d->watch[i].cb = cb;
	d->watch[i].data = data;
}

static void remove_watch(VuDev *dev, int fd)
{
	struct vdev *d = (struct vdev *)dev;

	for (int i = 0; i < d->nr_watches; i++)
		if (d->watch[i].fd == fd) {
			d->watch[i] = d->watch[--d->nr_watches];
			return;
		}
}

static void *serve(void *arg)
{
	struct vdev *d = arg;
	int conn = accept4(d->listen_fd, NULL, NULL, SOCK_CLOEXEC);
	static __thread struct pollfd p[VDEV_POLLS];
	bool up = false;

	close(d->listen_fd);
	if (conn >= 0)
		up = vu_init(&d->dev, d->queues, conn, on_panic, NULL, set_watch, remove_watch, d->iface);
	while (up && !d->quit) {
		int own, n = 2, timeout = -1;

		p[0] = (struct pollfd){ conn, POLLIN, 0 };
		p[1] = (struct pollfd){ d->wake[0], POLLIN, 0 };
		for (int i = 0; i < d->nr_watches; i++)
			p[n++] = (struct pollfd){ d->watch[i].fd, POLLIN, 0 };
		own = n;
		if (d->fill)
			n += d->fill(d, p + n, VDEV_POLLS - n, &timeout);
		if (poll(p, n, timeout) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[0].revents & (POLLHUP | POLLERR))
			break;
		if ((p[0].revents & POLLIN) && !vu_dispatch(&d->dev))
			break;
		if (p[1].revents & POLLIN) {
			char b[64];

			while (read(d->wake[0], b, sizeof(b)) > 0)
				;
		}
		for (int i = 2; i < own; i++) {
			if (!(p[i].revents & POLLIN))
				continue;
			for (int k = 0; k < d->nr_watches; k++)
				if (d->watch[k].fd == p[i].fd) {
					d->watch[k].cb(&d->dev, VU_WATCH_IN, d->watch[k].data);
					break;
				}
		}
		if (d->ready)
			d->ready(d, p + own, n - own);
	}
	if (up) {
		if (d->gone)
			d->gone(d);
		vu_deinit(&d->dev);
	}
	if (conn >= 0)
		close(conn);
	d->nr_watches = 0;
	return NULL;
}

void vdev_join(struct vdev *d)
{
	if (d->started)		/* the previous VM's thread ends with its kernel */
		pthread_join(d->thread, NULL);
	d->started = false;
}

int vdev_start(struct vdev *d, const char *path, void (*log)(const char *msg))
{
	vdev_join(d);
	if (!d->piped && pipe2(d->wake, O_NONBLOCK | O_CLOEXEC))
		return -errno;
	d->piped = true;
	d->quit = false;
	d->log = log;
	d->listen_fd = gpu_listen(path);
	if (d->listen_fd < 0)
		return d->listen_fd;
	if (pthread_create(&d->thread, NULL, serve, d)) {
		close(d->listen_fd);
		return -EAGAIN;
	}
	d->started = true;
	return 0;
}

void vdev_wake(struct vdev *d)
{
	if (d->started && write(d->wake[1], "", 1) < 0) {
		/* full: it is awake already */
	}
}
