// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sodioid virtio-gpu device: a vhost-user backend for the UML kernel's
 * virtio_uml transport (virtio_uml.device=<socket>:16).
 *
 * Stage 1: the 2D command set (resources, backing, transfers, scanout,
 * flush) so the guest framebuffer reaches a display sink. Stage 2 adds
 * virglrenderer (virgl + Venus) behind the same command dispatch.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "libvhost-user.h"
#include "standard-headers/linux/virtio_gpu.h"
#include "gpu_core.h"

#define GPU_MAX_WATCHES 32
#define GPU_MAX_RESOURCES 4096
#define GPU_QUEUE_CONTROL 0
#define GPU_QUEUE_CURSOR 1

struct gpu_resource {
	uint32_t id, format, width, height;
	uint8_t *pixels;		/* host copy, width*height*4 */
	struct iovec *backing;		/* guest pages, mapped */
	unsigned int nr_backing;
};

struct watch {
	int fd, events;
	vu_watch_cb cb;
	void *data;
};

static struct gpu_state {
	VuDev dev;
	const struct gpu_sink *sink;
	uint32_t width, height;
	struct gpu_resource res[GPU_MAX_RESOURCES];
	uint32_t scanout_res;		/* resource on scanout 0, 0 = disabled */
	struct watch watches[GPU_MAX_WATCHES];
	int nr_watches;
	bool quit;
	unsigned long frames;
} G;

static void logf_(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (G.sink && G.sink->log)
		G.sink->log(G.sink->ctx, buf);
	else
		fprintf(stderr, "sodioid-gpu: %s\n", buf);
}

static size_t sg_to_buf(const struct iovec *sg, unsigned int n, void *buf, size_t len)
{
	size_t done = 0;
	unsigned int i;

	for (i = 0; i < n && done < len; i++) {
		size_t c = sg[i].iov_len < len - done ? sg[i].iov_len : len - done;

		memcpy((uint8_t *)buf + done, sg[i].iov_base, c);
		done += c;
	}
	return done;
}

static size_t sg_from_buf(const struct iovec *sg, unsigned int n, const void *buf, size_t len)
{
	size_t done = 0;
	unsigned int i;

	for (i = 0; i < n && done < len; i++) {
		size_t c = sg[i].iov_len < len - done ? sg[i].iov_len : len - done;

		memcpy(sg[i].iov_base, (const uint8_t *)buf + done, c);
		done += c;
	}
	return done;
}

/* Request buffer: header + up to 16384 backing entries. */
static uint8_t req[4096 + 16384 * sizeof(struct virtio_gpu_mem_entry)];

/* ---------------- resources ---------------- */

static struct gpu_resource *res_get(uint32_t id)
{
	if (!id || id >= GPU_MAX_RESOURCES || !G.res[id].id)
		return NULL;
	return &G.res[id];
}

static void res_free_backing(struct gpu_resource *r)
{
	free(r->backing);
	r->backing = NULL;
	r->nr_backing = 0;
}

static uint32_t cmd_create_2d(struct virtio_gpu_resource_create_2d *c)
{
	struct gpu_resource *r;

	if (!c->resource_id || c->resource_id >= GPU_MAX_RESOURCES ||
	    G.res[c->resource_id].id)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (!c->width || !c->height || c->width > 16384 || c->height > 16384)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	r = &G.res[c->resource_id];
	r->pixels = calloc((size_t)c->width * c->height, 4);
	if (!r->pixels)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	r->id = c->resource_id;
	r->format = c->format;
	r->width = c->width;
	r->height = c->height;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_unref(struct virtio_gpu_resource_unref *c)
{
	struct gpu_resource *r = res_get(c->resource_id);

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (G.scanout_res == r->id)
		G.scanout_res = 0;
	res_free_backing(r);
	free(r->pixels);
	memset(r, 0, sizeof(*r));
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_attach_backing(struct virtio_gpu_resource_attach_backing *c,
				   struct virtio_gpu_mem_entry *ents,
				   unsigned int nr_avail)
{
	struct gpu_resource *r = res_get(c->resource_id);
	unsigned int i;

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (c->nr_entries > nr_avail || c->nr_entries > 16384)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	res_free_backing(r);
	r->backing = calloc(c->nr_entries ? c->nr_entries : 1, sizeof(*r->backing));
	if (!r->backing)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	for (i = 0; i < c->nr_entries; i++) {
		uint64_t len = ents[i].length;
		void *va = vu_gpa_to_va(&G.dev, &len, ents[i].addr);

		if (!va || len != ents[i].length) {
			logf_("backing entry %u (gpa %#llx len %u) not mapped", i,
			      (unsigned long long)ents[i].addr, ents[i].length);
			res_free_backing(r);
			return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
		}
		r->backing[i].iov_base = va;
		r->backing[i].iov_len = ents[i].length;
	}
	r->nr_backing = c->nr_entries;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

/* Copy [offset, offset+len) of the guest backing into dst. */
static void backing_read(struct gpu_resource *r, uint64_t offset, void *dst,
			 size_t len)
{
	unsigned int i;
	uint8_t *d = dst;

	for (i = 0; i < r->nr_backing && len; i++) {
		size_t l = r->backing[i].iov_len;

		if (offset >= l) {
			offset -= l;
			continue;
		}
		size_t n = l - offset < len ? l - offset : len;
		memcpy(d, (uint8_t *)r->backing[i].iov_base + offset, n);
		d += n;
		len -= n;
		offset = 0;
	}
}

static uint32_t cmd_transfer_to_host_2d(struct virtio_gpu_transfer_to_host_2d *c)
{
	struct gpu_resource *r = res_get(c->resource_id);
	uint32_t y;

	if (!r || !r->nr_backing)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (c->r.x + c->r.width > r->width || c->r.y + c->r.height > r->height)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	for (y = 0; y < c->r.height; y++) {
		uint64_t src = c->offset + (uint64_t)y * r->width * 4;
		uint8_t *dst = r->pixels + ((size_t)(c->r.y + y) * r->width + c->r.x) * 4;

		backing_read(r, src, dst, (size_t)c->r.width * 4);
	}
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_set_scanout(struct virtio_gpu_set_scanout *c)
{
	if (c->scanout_id != 0)
		return VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
	if (c->resource_id && !res_get(c->resource_id))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	G.scanout_res = c->resource_id;
	logf_("scanout 0 -> resource %u (%ux%u)", c->resource_id,
	      c->r.width, c->r.height);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_flush(struct virtio_gpu_resource_flush *c)
{
	struct gpu_resource *r = res_get(c->resource_id);

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (r->id == G.scanout_res && G.sink && G.sink->present) {
		G.frames++;
		G.sink->present(G.sink->ctx, r->pixels, r->width, r->height,
				r->width * 4, r->format);
	}
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static void fill_display_info(struct virtio_gpu_resp_display_info *d)
{
	memset(d, 0, sizeof(*d));
	d->hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
	d->pmodes[0].r.width = G.width;
	d->pmodes[0].r.height = G.height;
	d->pmodes[0].enabled = 1;
}

/* ---------------- queues ---------------- */

static void handle_ctrl(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *elem;
	bool pushed = false;

	while ((elem = vu_queue_pop(dev, vq, sizeof(*elem)))) {
		size_t len = sg_to_buf(elem->out_sg, elem->out_num, req, sizeof(req));
		struct virtio_gpu_ctrl_hdr *hdr = (void *)req;
		union {
			struct virtio_gpu_ctrl_hdr hdr;
			struct virtio_gpu_resp_display_info info;
		} resp;
		size_t resp_len = sizeof(resp.hdr);
		uint32_t type = VIRTIO_GPU_RESP_ERR_UNSPEC;

		memset(&resp, 0, sizeof(resp));
		if (len < sizeof(*hdr))
			goto reply;

		switch (hdr->type) {
		case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
			fill_display_info(&resp.info);
			resp_len = sizeof(resp.info);
			type = resp.info.hdr.type;
			break;
		case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
			type = cmd_create_2d((void *)req);
			break;
		case VIRTIO_GPU_CMD_RESOURCE_UNREF:
			type = cmd_unref((void *)req);
			break;
		case VIRTIO_GPU_CMD_SET_SCANOUT:
			type = cmd_set_scanout((void *)req);
			break;
		case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
			type = cmd_flush((void *)req);
			break;
		case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
			type = cmd_transfer_to_host_2d((void *)req);
			break;
		case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: {
			struct virtio_gpu_resource_attach_backing *c = (void *)req;
			size_t have = len > sizeof(*c) ? (len - sizeof(*c)) /
				      sizeof(struct virtio_gpu_mem_entry) : 0;

			type = cmd_attach_backing(c, (void *)(c + 1), have);
			break;
		}
		case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: {
			struct virtio_gpu_resource_detach_backing *c = (void *)req;
			struct gpu_resource *r = res_get(c->resource_id);

			if (r)
				res_free_backing(r);
			type = r ? VIRTIO_GPU_RESP_OK_NODATA :
				   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
			break;
		}
		default:
			logf_("unsupported command %#x", hdr->type);
			type = VIRTIO_GPU_RESP_ERR_UNSPEC;
			break;
		}
reply:
		if (getenv("SODIOID_GPU_TRACE"))
			logf_("cmd %#x -> %#x", len >= sizeof(*hdr) ? hdr->type : 0, type);
		resp.hdr.type = type;
		if (len >= sizeof(*hdr) && (hdr->flags & VIRTIO_GPU_FLAG_FENCE)) {
			/* 2D work completes synchronously, so fences signal now */
			resp.hdr.flags |= VIRTIO_GPU_FLAG_FENCE;
			resp.hdr.fence_id = hdr->fence_id;
			resp.hdr.ctx_id = hdr->ctx_id;
		}
		sg_from_buf(elem->in_sg, elem->in_num, &resp, resp_len);
		vu_queue_push(dev, vq, elem, resp_len);
		free(elem);
		pushed = true;
	}
	if (pushed)
		vu_queue_notify(dev, vq);
}

static void handle_cursor(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *elem;
	bool pushed = false;

	/* No hardware cursor yet (Android uses touch); just complete them. */
	while ((elem = vu_queue_pop(dev, vq, sizeof(*elem)))) {
		vu_queue_push(dev, vq, elem, 0);
		free(elem);
		pushed = true;
	}
	if (pushed)
		vu_queue_notify(dev, vq);
}

/* ---------------- vhost-user plumbing ---------------- */

static uint64_t gpu_get_features(VuDev *dev)
{
	return 1ULL << VIRTIO_F_VERSION_1;
}

static void gpu_set_features(VuDev *dev, uint64_t features)
{
}

static uint64_t gpu_get_protocol_features(VuDev *dev)
{
	return 1ULL << VHOST_USER_PROTOCOL_F_CONFIG;
}

static int gpu_get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	struct virtio_gpu_config c = {
		.num_scanouts = 1,
		.num_capsets = 0,
	};

	memset(config, 0, len);
	memcpy(config, &c, len < sizeof(c) ? len : sizeof(c));
	return 0;
}

static int gpu_set_config(VuDev *dev, const uint8_t *data, uint32_t offset,
			  uint32_t size, uint32_t flags)
{
	return 0;	/* events_clear: no events are ever raised */
}

static void gpu_queue_started(VuDev *dev, int qidx, bool started)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);

	if (qidx == GPU_QUEUE_CONTROL)
		vu_set_queue_handler(dev, vq, started ? handle_ctrl : NULL);
	else if (qidx == GPU_QUEUE_CURSOR)
		vu_set_queue_handler(dev, vq, started ? handle_cursor : NULL);
}

static const VuDevIface gpu_iface = {
	.get_features = gpu_get_features,
	.set_features = gpu_set_features,
	.get_protocol_features = gpu_get_protocol_features,
	.queue_set_started = gpu_queue_started,
	.get_config = gpu_get_config,
	.set_config = gpu_set_config,
};

static void gpu_panic(VuDev *dev, const char *err)
{
	logf_("vhost-user error: %s", err);
	G.quit = true;
}

static void set_watch(VuDev *dev, int fd, int cond, vu_watch_cb cb, void *data)
{
	int i;

	for (i = 0; i < G.nr_watches; i++)
		if (G.watches[i].fd == fd)
			break;
	if (i == G.nr_watches) {
		if (G.nr_watches == GPU_MAX_WATCHES)
			return;
		G.nr_watches++;
	}
	G.watches[i] = (struct watch){ fd, cond, cb, data };
}

static void remove_watch(VuDev *dev, int fd)
{
	int i;

	for (i = 0; i < G.nr_watches; i++) {
		if (G.watches[i].fd == fd) {
			G.watches[i] = G.watches[--G.nr_watches];
			return;
		}
	}
}

int gpu_listen(const char *path)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -errno;
	if (strlen(path) >= sizeof(sa.sun_path)) {
		close(fd);
		return -ENAMETOOLONG;
	}
	strcpy(sa.sun_path, path);
	unlink(path);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 1) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

int gpu_serve(int listen_fd, uint32_t width, uint32_t height,
	      const struct gpu_sink *sink)
{
	int conn, i;

	memset(&G, 0, sizeof(G));
	G.sink = sink;
	G.width = width;
	G.height = height;

	conn = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
	if (conn < 0)
		return -errno;
	logf_("kernel connected (display %ux%u)", width, height);
	if (!vu_init(&G.dev, 2, conn, gpu_panic, NULL, set_watch, remove_watch,
		     &gpu_iface)) {
		close(conn);
		return -EIO;
	}

	while (!G.quit) {
		struct pollfd pfd[GPU_MAX_WATCHES + 1];
		int n = 0;

		pfd[n++] = (struct pollfd){ conn, POLLIN, 0 };
		for (i = 0; i < G.nr_watches; i++)
			pfd[n++] = (struct pollfd){ G.watches[i].fd, POLLIN, 0 };
		if (poll(pfd, n, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[0].revents & (POLLHUP | POLLERR)) {
			logf_("kernel disconnected");
			break;
		}
		if (pfd[0].revents & POLLIN) {
			if (!vu_dispatch(&G.dev)) {
				logf_("kernel disconnected");
				break;
			}
		}
		for (i = 1; i < n; i++) {
			if (pfd[i].revents & POLLIN) {
				int k;

				for (k = 0; k < G.nr_watches; k++) {
					if (G.watches[k].fd == pfd[i].fd) {
						G.watches[k].cb(&G.dev, VU_WATCH_IN,
								G.watches[k].data);
						break;
					}
				}
			}
		}
	}
	logf_("served %lu frames", G.frames);
	vu_deinit(&G.dev);
	close(conn);
	return 0;
}
