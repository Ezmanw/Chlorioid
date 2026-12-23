// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sodioid virtio-gpu device: a vhost-user backend for the UML kernel's
 * virtio_uml transport (virtio_uml.device=<socket>:16).
 *
 * Without SODIOID_VIRGL: the 2D command set only (test harness).
 * With SODIOID_VIRGL (Android): virglrenderer serves 3D, virgl (GLES via
 * EGL contexts this file creates) and Venus (Vulkan), with blob resources
 * mapped into the guest through the vhost-user shared-memory aperture.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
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
#include "gpu_hint.h"
#include "gpu_present.h"

#ifdef SODIOID_VIRGL
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "virglrenderer.h"
#include "virgl_hw.h"
#endif

#define GPU_MAX_WATCHES 32
#define GPU_MAX_RESOURCES 65536
#define GPU_MAX_PENDING 1024
#define GPU_MAX_CTX 256
#define GPU_QUEUE_CONTROL 0
#define GPU_QUEUE_CURSOR 1

/* vhost-user shared-memory aperture (see the kernel's virtio_uml) */
#define SHM_REGION_HOST_VISIBLE 1
#define SHM_SIZE (1ULL << 30)
#define SHM_ALIGN (16ULL * 1024)
#define VHOST_USER_GET_SHMEM_CONFIG 44
#ifndef VHOST_USER_PROTOCOL_F_SHMEM
#define VHOST_USER_PROTOCOL_F_SHMEM 22
#endif

#ifndef VIRTIO_GPU_CAPSET_VENUS
#define VIRTIO_GPU_CAPSET_VENUS 4
#endif

struct gpu_resource {
	uint32_t id, format, width, height;
	uint8_t *pixels;		/* 2D path: host copy, width*height*4 */
	struct iovec *backing;		/* guest pages, mapped */
	unsigned int nr_backing;
	uint64_t blob_size;		/* blob resources */
	int64_t shm_offset;		/* mapped blob: offset in aperture, else -1 */
};

struct pending {
	VuVirtqElement *elem;
	struct virtio_gpu_ctrl_hdr resp;
	uint64_t fence_id;
	uint32_t ctx_id, ring_idx;
	bool ctx_fence;
};

struct watch {
	int fd, events;
	vu_watch_cb cb;
	void *data;
};

static struct gpu_state {
	VuDev dev;
	int conn;
	const struct gpu_sink *sink;
	uint32_t width, height;
	struct gpu_resource *res;	/* GPU_MAX_RESOURCES */
	uint32_t scanout_res;		/* resource on scanout 0, 0 = disabled */
	bool scanout_blob;
	uint32_t scanout_w, scanout_h, scanout_fmt, scanout_stride, scanout_offset;
	uint32_t late_flush;		/* a scanout to show once a buffer is free */
	uint8_t *scan_buf;		/* readback buffer for 3D scanouts */
	size_t scan_buf_size;
	struct watch watches[GPU_MAX_WATCHES];
	int nr_watches;
	struct pending pending[GPU_MAX_PENDING];
	int nr_pending;
	uint32_t contexts[GPU_MAX_CTX];
	int ctx_fd[GPU_MAX_CTX];	/* readable once its GPU work is done; -1: as the renderer's own, -2: it has to be asked */
	int fence_fd;			/* the renderer's own, -1: it has to be asked */
	int nr_contexts;
	bool virgl;
	bool quit;
	unsigned long frames;
	unsigned long scanout_changes;
	uint32_t events;		/* VIRTIO_GPU_EVENT_*, until the guest clears them */
	uint32_t mm_w, mm_h, hz;
	/* The guest reads the size, resizes and only then clears the event: with it
	 * goes any later one, so it has to be told again. */
	uint32_t size_gen, info_gen, edid_gen;	/* sizes so far, and which the guest knows */
	bool has_edid, tell_again;
} G;

/* The next size of the display, handed to the serving thread */
static struct {
	pthread_mutex_t lock;
	int wake[2];
	bool set;
	uint32_t w, h, mm_w, mm_h, hz;
} resize = { PTHREAD_MUTEX_INITIALIZER, { -1, -1 }, false, 0, 0, 0, 0, 0 };

static int allow_3d = 1, allow_share = 1;

void gpu_allow_share(int allow) { allow_share = allow; }

void gpu_allow_3d(int allow)
{
	allow_3d = allow;
}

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

static size_t sg_size(const struct iovec *sg, unsigned int n)
{
	size_t t = 0;

	while (n--)
		t += sg[n].iov_len;
	return t;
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

/* Request buffer; larger requests (command streams) get a heap buffer. */
static uint8_t reqbuf[64 * 1024];

/* ---------------- resources (common) ---------------- */

static struct gpu_resource *res_get(uint32_t id)
{
	if (!id || id >= GPU_MAX_RESOURCES || !G.res[id].id)
		return NULL;
	return &G.res[id];
}

static struct gpu_resource *res_new(uint32_t id)
{
	if (!id || id >= GPU_MAX_RESOURCES || G.res[id].id)
		return NULL;
	memset(&G.res[id], 0, sizeof(G.res[id]));
	G.res[id].id = id;
	G.res[id].shm_offset = -1;
	return &G.res[id];
}

/* Map guest memory entries to host iovecs. Caller frees *out. */
static uint32_t map_entries(struct virtio_gpu_mem_entry *ents, unsigned int n,
			    struct iovec **out)
{
	struct iovec *iov = calloc(n ? n : 1, sizeof(*iov));
	unsigned int i;

	if (!iov)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	for (i = 0; i < n; i++) {
		uint64_t len = ents[i].length;
		void *va = vu_gpa_to_va(&G.dev, &len, ents[i].addr);

		if (!va || len != ents[i].length) {
			logf_("guest memory %#llx+%u not mapped",
			      (unsigned long long)ents[i].addr, ents[i].length);
			free(iov);
			return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
		}
		iov[i].iov_base = va;
		iov[i].iov_len = ents[i].length;
	}
	*out = iov;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

/* ---------------- 2D path (no virglrenderer) ---------------- */

static void backing_read(struct gpu_resource *r, uint64_t offset, void *dst, size_t len)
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

static uint32_t cmd_create_2d(struct virtio_gpu_resource_create_2d *c)
{
	struct gpu_resource *r;

	if (!c->width || !c->height || c->width > 16384 || c->height > 16384)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	r = res_new(c->resource_id);
	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	r->format = c->format;
	r->width = c->width;
	r->height = c->height;
#ifdef SODIOID_VIRGL
	if (G.virgl) {
		struct virgl_renderer_resource_create_args a = {
			.handle = c->resource_id, .target = 2 /* PIPE_TEXTURE_2D */,
			.format = c->format, .bind = 1 << 1 /* render target */,
			.width = c->width, .height = c->height, .depth = 1,
			.array_size = 1, .flags = VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP,
		};
		if (virgl_renderer_resource_create(&a, NULL, 0)) {
			r->id = 0;
			return VIRTIO_GPU_RESP_ERR_UNSPEC;
		}
		return VIRTIO_GPU_RESP_OK_NODATA;
	}
#endif
	r->pixels = calloc((size_t)c->width * c->height, 4);
	if (!r->pixels) {
		r->id = 0;
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	}
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static void res_detach(struct gpu_resource *r)
{
#ifdef SODIOID_VIRGL
	if (G.virgl && r->backing) {
		struct iovec *iov = NULL;
		int n = 0;

		virgl_renderer_resource_detach_iov(r->id, &iov, &n);
	}
#endif
	free(r->backing);
	r->backing = NULL;
	r->nr_backing = 0;
}

static uint32_t cmd_unref(struct virtio_gpu_resource_unref *c)
{
	struct gpu_resource *r = res_get(c->resource_id);

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (G.scanout_res == r->id)
		G.scanout_res = 0;
#ifdef SODIOID_VIRGL
	if (G.virgl && r->shm_offset >= 0)
		vu_shmem_unmap(&G.dev, SHM_REGION_HOST_VISIBLE, r->shm_offset,
			       (r->blob_size + SHM_ALIGN - 1) & ~(SHM_ALIGN - 1));
#endif
	res_detach(r);
#ifdef SODIOID_VIRGL
	if (G.virgl)
		virgl_renderer_resource_unref(r->id);
#endif
	free(r->pixels);
	memset(r, 0, sizeof(*r));
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_attach_backing(struct virtio_gpu_resource_attach_backing *c,
				   struct virtio_gpu_mem_entry *ents, unsigned int nr_avail)
{
	struct gpu_resource *r = res_get(c->resource_id);
	struct iovec *iov;
	uint32_t st;

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (c->nr_entries > nr_avail || c->nr_entries > 262144)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	res_detach(r);
	st = map_entries(ents, c->nr_entries, &iov);
	if (st != VIRTIO_GPU_RESP_OK_NODATA)
		return st;
	r->backing = iov;
	r->nr_backing = c->nr_entries;
#ifdef SODIOID_VIRGL
	if (G.virgl && virgl_renderer_resource_attach_iov(r->id, iov, c->nr_entries)) {
		free(iov);
		r->backing = NULL;
		r->nr_backing = 0;
		return VIRTIO_GPU_RESP_ERR_UNSPEC;
	}
#endif
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t cmd_transfer_to_host_2d(struct virtio_gpu_transfer_to_host_2d *c)
{
	struct gpu_resource *r = res_get(c->resource_id);
	uint32_t y;

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
#ifdef SODIOID_VIRGL
	if (G.virgl) {
		struct virgl_box box = { c->r.x, c->r.y, 0, c->r.width, c->r.height, 1 };

		return virgl_renderer_transfer_write_iov(r->id, 0, 0, 0, 0, &box,
							 c->offset, NULL, 0) ?
		       VIRTIO_GPU_RESP_ERR_UNSPEC : VIRTIO_GPU_RESP_OK_NODATA;
	}
#endif
	if (!r->nr_backing || !r->pixels)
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
	if (G.scanout_res != c->resource_id && ++G.scanout_changes <= 8)
		logf_("scanout 0 -> resource %u (%ux%u)", c->resource_id,
		      c->r.width, c->r.height);
	G.scanout_res = c->resource_id;
	G.scanout_blob = false;
	G.scanout_w = c->r.width;
	G.scanout_h = c->r.height;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint8_t *scan_buf(size_t size)
{
	if (G.scan_buf_size < size) {
		free(G.scan_buf);
		G.scan_buf = malloc(size);
		G.scan_buf_size = G.scan_buf ? size : 0;
	}
	return G.scan_buf;
}

#ifdef SODIOID_VIRGL
/* Show a plain w x h texture without waiting for the GPU; false for any other */
static bool scanout_queue(uint32_t id, uint32_t w, uint32_t h, uint32_t fmt)
{
	struct virgl_renderer_resource_info ri = { 0 };
	bool bgra, busy, ok;

	if (present_fd() < 0 || virgl_renderer_resource_get_info(id, &ri) || !ri.tex_id ||
	    ri.width < w || ri.height != h || (G.scanout_blob && (G.scanout_offset || G.scanout_stride != ri.width * 4)))
		return false;
	bgra = ri.virgl_format == VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM || ri.virgl_format == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
	if (!bgra && ri.virgl_format != VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM &&
	    ri.virgl_format != VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM)
		return false;
	ok = present_queue(ri.tex_id, w, h, bgra, ri.flags & 1 /* VIRGL_RESOURCE_Y_0_TOP */, fmt, &busy);
	if (busy)
		G.late_flush = id;
	else
		virgl_renderer_force_ctx_0();
	return ok || busy;
}
#endif

static uint32_t cmd_flush(struct virtio_gpu_resource_flush *c)
{
	struct gpu_resource *r = res_get(c->resource_id);

	if (!r)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (r->id != G.scanout_res || !G.sink || !G.sink->present)
		return VIRTIO_GPU_RESP_OK_NODATA;
	G.frames++;
#ifdef SODIOID_VIRGL
	if (G.virgl) {
		uint32_t w = G.scanout_w ? G.scanout_w : r->width;
		uint32_t h = G.scanout_h ? G.scanout_h : r->height;
		uint32_t fmt = G.scanout_blob ? G.scanout_fmt : r->format;
		uint8_t *buf;

		if (G.scanout_blob) {
			void *map = NULL;
			uint64_t sz = 0;

			if (!virgl_renderer_resource_map(r->id, &map, &sz) && map) {
				G.sink->present(G.sink->ctx, (uint8_t *)map + G.scanout_offset,
						w, h, G.scanout_stride, fmt);
				virgl_renderer_resource_unmap(r->id);
				return VIRTIO_GPU_RESP_OK_NODATA;
			}
		}
		if (scanout_queue(r->id, w, h, fmt))
			return VIRTIO_GPU_RESP_OK_NODATA;
		/* A scanout blob's host resource need not be a w x h RGBA texture:
		 * the guest allocator may back it with a byte-wide (R8) texture or a
		 * plain buffer.  Read its bytes in the resource's own layout and
		 * present them with the scanout's stride. */
		struct virgl_renderer_resource_info ri;
		uint32_t stride = w * 4, rw = w, rh = h, rstride = w * 4;
		static unsigned int info_logged;

		memset(&ri, 0, sizeof(ri));
		if (G.scanout_blob && !virgl_renderer_resource_get_info(r->id, &ri)) {
			stride = G.scanout_stride ? G.scanout_stride : w * 4;
			if (ri.height <= 1) {			/* buffer */
				rw = stride * h;
				rh = 1;
				rstride = 0;
			} else if (ri.width * 4 != stride) {	/* 1 byte per texel */
				rw = stride;
				rh = h;
				rstride = stride;
			}
			if (info_logged++ < 3)
				logf_("scanout blob %u is virgl format %u %ux%u (scanout stride %u): reading %ux%u",
				      r->id, ri.virgl_format, ri.width, ri.height, stride, rw, rh);
		}
		buf = scan_buf((size_t)stride * h);
		if (!buf)
			return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
		struct iovec iov = { buf, (size_t)stride * h };
		struct virgl_box box = { 0, 0, 0, rw, rh, 1 };
		int rc = virgl_renderer_transfer_read_iov(r->id, 0, 0, rstride, 0, &box, 0, &iov, 1);

		if (rc == 0)
			G.sink->present(G.sink->ctx, buf, w, h, stride, fmt);
		if (G.frames == 1 || G.frames % 300 == 0) {
			uint32_t px = rc == 0 ? *(uint32_t *)(buf + ((size_t)(h / 2) * w + w / 2) * 4) : 0;
			size_t nz = 0, i;

			for (i = 0; rc == 0 && i < (size_t)w * h; i += 997)
				nz += ((uint32_t *)buf)[i] != 0;
			logf_("frame %lu: %zu of %zu sampled pixels non-zero", (unsigned long)G.frames, nz,
			      (size_t)w * h / 997);

			logf_("frame %lu: resource %u %ux%u fmt %u readback %d centre pixel %08x",
			      (unsigned long)G.frames, r->id, w, h, fmt, rc, px);
		}
		return VIRTIO_GPU_RESP_OK_NODATA;
	}
#endif
	G.sink->present(G.sink->ctx, r->pixels, r->width, r->height, r->width * 4, r->format);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

/* An EDID 1.4 block for the one scanout: the phone's resolution, how
 * often a second it can show a new picture (60 unless gpu_set_refresh() says else) and
 * its real physical size (SODIOID_DISPLAY_MM="w,h" from the app), so Android's
 * display stack (drm_hwcomposer, SurfaceFlinger) can identify and size it. */
static uint32_t make_edid(uint8_t *e)
{
	uint32_t w = G.width, h = G.height, hb = 160, vb = 30, hso = 48, hsw = 32, vso = 3, vsw = 5;
	uint32_t wmm = 0, hmm = 0, clk, sum = 0, i;
	const char *mm = getenv("SODIOID_DISPLAY_MM");
	static const uint8_t chroma[10] = { 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 };
	uint8_t *d;

	if (G.mm_w && G.mm_h) {
		wmm = G.mm_w;
		hmm = G.mm_h;
	} else if (mm) {
		sscanf(mm, "%u,%u", &wmm, &hmm);
	}
	if (!wmm || !hmm) {	/* assume ~460 dpi */
		wmm = w * 254 / 4600;
		hmm = h * 254 / 4600;
	}
	memset(e, 0, 128);
	memcpy(e, "\x00\xff\xff\xff\xff\xff\xff\x00", 8);
	e[8] = 0x4D; e[9] = 0xE4;		/* "SOD" */
	e[10] = 1;				/* product */
	e[16] = 1; e[17] = 36;			/* week 1, 2026 */
	e[18] = 1; e[19] = 4;			/* EDID 1.4 */
	e[20] = 0xA5;				/* digital, 8 bpc, DisplayPort */
	e[21] = (wmm + 5) / 10; e[22] = (hmm + 5) / 10;
	e[23] = 0x78;				/* gamma 2.2 */
	e[24] = 0x06;				/* sRGB, preferred timing native */
	memcpy(e + 25, chroma, 10);
	for (i = 38; i < 54; i++)
		e[i] = 1;			/* no standard timings */
	d = e + 54;				/* detailed timing */
	/* in 10 kHz, and 16 bits have to do: shorter pauses for a fast screen, slower for a very large one */
	clk = (uint32_t)((uint64_t)(w + hb) * (h + vb) * (G.hz ? G.hz : 60) / 10000);
	if (clk > 65535) {
		hb = 80;	/* as CVT-RBv2 has it */
		hso = 8;
		clk = (uint32_t)((uint64_t)(w + hb) * (h + vb) * (G.hz ? G.hz : 60) / 10000);
	}
	if (clk > 65535)
		clk = 65535;
	d[0] = clk & 0xff; d[1] = clk >> 8;
	d[2] = w & 0xff; d[3] = hb & 0xff; d[4] = (w >> 8) << 4 | hb >> 8;
	d[5] = h & 0xff; d[6] = vb & 0xff; d[7] = (h >> 8) << 4 | vb >> 8;
	d[8] = hso; d[9] = hsw; d[10] = (vso & 15) << 4 | (vsw & 15);
	d[11] = (hso >> 8) << 6 | (hsw >> 8) << 4 | (vso >> 4) << 2 | (vsw >> 4);
	d[12] = wmm & 0xff; d[13] = hmm & 0xff; d[14] = (wmm >> 8) << 4 | (hmm >> 8);
	d[17] = 0x1E;				/* digital separate sync, +h +v */
	d = e + 72;				/* monitor name */
	d[3] = 0xFC;
	memcpy(d + 5, "Sodioid\n     ", 13);
	d = e + 90;				/* dummy descriptors */
	d[3] = 0x10;
	d = e + 108;
	d[3] = 0x10;
	for (i = 0; i < 127; i++)
		sum += e[i];
	e[127] = (uint8_t)(256 - sum % 256);
	return 128;
}

static void fill_display_info(struct virtio_gpu_resp_display_info *d)
{
	memset(d, 0, sizeof(*d));
	d->hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
	d->pmodes[0].r.width = G.width;
	d->pmodes[0].r.height = G.height;
	d->pmodes[0].enabled = 1;
}

/* ---------------- 3D path (virglrenderer) ---------------- */

#ifdef SODIOID_VIRGL

static EGLDisplay egl_dpy = EGL_NO_DISPLAY;
static EGLConfig egl_cfg;
static EGLContext egl_root = EGL_NO_CONTEXT;
static bool egl_desktop;	/* Mesa Zink: desktop OpenGL; else Android GLES */
static char gpu_dir[256];	/* directory of the socket, for Mesa's caches */

/* The EGL in use: Mesa's (libEGL_sodioid.so, Zink over the phone's Vulkan
 * driver, desktop OpenGL 4.6, as Kernarium runs vrend) or Android's own. */
static struct {
	EGLDisplay (*GetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
	EGLBoolean (*Initialize)(EGLDisplay, EGLint *, EGLint *);
	EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
	EGLBoolean (*BindAPI)(EGLenum);
	EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
	EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext);
	EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
	const char *(*QueryString)(EGLDisplay, EGLint);
	EGLint (*GetError)(void);
} E;

#include <dlfcn.h>

static const char *mesa_egl_lib(void)
{
	const char *l = getenv("SODIOID_EGL_LIB");	/* test builds on Linux */

	return l ? l : "libEGL_sodioid.so";
}

static bool egl_init_mesa(void)
{
	static const EGLint cfg_attr[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint ctx_attr[] = {
		EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
		EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE,
	};
	char cache[300];
	EGLint n = 0;
	void *h;

	if (getenv("SODIOID_GPU_GLES"))
		return false;
	setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
	if (gpu_dir[0]) {
		snprintf(cache, sizeof(cache), "%s/mesa-cache", gpu_dir);
		setenv("MESA_SHADER_CACHE_DIR", cache, 0);
		setenv("XDG_CACHE_HOME", gpu_dir, 0);
	}
	h = dlopen(mesa_egl_lib(), RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		logf_("Mesa EGL not loaded (%s)", dlerror());
		return false;
	}
#define L(f) if (!(*(void **)&E.f = dlsym(h, "egl" #f))) { logf_("Mesa EGL lacks egl" #f); return false; }
	L(GetPlatformDisplay) L(Initialize) L(ChooseConfig) L(BindAPI) L(CreateContext)
	L(DestroyContext) L(MakeCurrent) L(QueryString) L(GetError)
#undef L
	egl_dpy = E.GetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (egl_dpy == EGL_NO_DISPLAY || !E.Initialize(egl_dpy, NULL, NULL)) {
		logf_("Mesa surfaceless EGL failed (%#x)", E.GetError());
		return false;
	}
	E.BindAPI(EGL_OPENGL_API);
	if (!E.ChooseConfig(egl_dpy, cfg_attr, &egl_cfg, 1, &n) || n < 1) {
		logf_("Mesa EGL has no desktop GL config (%#x)", E.GetError());
		return false;
	}
	egl_root = E.CreateContext(egl_dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attr);
	if (egl_root == EGL_NO_CONTEXT) {
		logf_("Mesa EGL could not create a GL 4.3 core context (%#x)", E.GetError());
		return false;
	}
	if (!E.MakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_root))
		return false;
	{
		void *(*gpa)(const char *) = dlsym(h, "eglGetProcAddress");
		const unsigned char *(*gs)(unsigned) = gpa ? (void *)gpa("glGetString") : NULL;
		unsigned (*ge)(void) = gpa ? (void *)gpa("glGetError") : NULL;
		void *(*gcc)(void) = dlsym(h, "eglGetCurrentContext");

		logf_("Mesa check: current=%p (root %p) glGetString=%p", gcc ? gcc() : NULL, egl_root, (void *)gs);
		if (gs) {
			const char *v = (const char *)gs(0x1F02), *r = (const char *)gs(0x1F01);

			logf_("Mesa GL: %s | %s | error %#x", v ? v : "(null)", r ? r : "(null)", ge ? ge() : 0);
		}
	}
	/* libepoxy (inside virglrenderer) must resolve GL from the same EGL */
	setenv("EPOXY_EGL_LIB", mesa_egl_lib(), 1);
	egl_desktop = true;
	return true;
}

static bool egl_init_android(void)
{
	static const EGLint cfg_attr[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint ctx_attr[] = {
		EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE,
	};
	EGLint n = 0;

	E.GetPlatformDisplay = eglGetPlatformDisplay;
	E.Initialize = eglInitialize;
	E.ChooseConfig = eglChooseConfig;
	E.BindAPI = eglBindAPI;
	E.CreateContext = eglCreateContext;
	E.DestroyContext = eglDestroyContext;
	E.MakeCurrent = eglMakeCurrent;
	E.QueryString = eglQueryString;
	E.GetError = eglGetError;
	egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (egl_dpy == EGL_NO_DISPLAY || !eglInitialize(egl_dpy, NULL, NULL))
		return false;
	if (!eglChooseConfig(egl_dpy, cfg_attr, &egl_cfg, 1, &n) || n < 1)
		return false;
	eglBindAPI(EGL_OPENGL_ES_API);
	egl_root = eglCreateContext(egl_dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attr);
	if (egl_root == EGL_NO_CONTEXT)
		return false;
	unsetenv("EPOXY_EGL_LIB");
	egl_desktop = false;
	return eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_root);
}

/* A crash inside the GPU stack (Mesa, the Vulkan driver, virglrenderer) kills
 * the whole app without a word.  Record where it happened, async-signal-safely
 * enough for diagnosis, and report it on the next start. */
#include <signal.h>
#include <ucontext.h>
static int crash_fd = -1;
static struct sigaction crash_old[32];

static void crash_put(const char *s)
{
	if (crash_fd >= 0 && s)
		(void)!write(crash_fd, s, strlen(s));
}

static void crash_hex(uint64_t v)
{
	char b[19] = "0x";
	int i;

	for (i = 0; i < 16; i++)
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
	b[18] = 0;
	crash_put(b);
}

static void crash_handler(int sig, siginfo_t *si, void *uc)
{
#ifdef __aarch64__
	uint64_t pc = ((ucontext_t *)uc)->uc_mcontext.pc;
	uint64_t lr = ((ucontext_t *)uc)->uc_mcontext.regs[30];
#else
	uint64_t pc = 0, lr = 0;
#endif
	uint64_t addrs[2] = { pc, lr };
	const char *names[2] = { "pc ", " lr " };
	int i;

	crash_put("GPU stack crashed: signal ");
	crash_hex((uint64_t)sig);
	crash_put(" fault ");
	crash_hex((uint64_t)(uintptr_t)si->si_addr);
	for (i = 0; i < 2; i++) {
		Dl_info di;

		crash_put(names[i]);
		if (dladdr((void *)(uintptr_t)addrs[i], &di) && di.dli_fname) {
			const char *b = strrchr(di.dli_fname, '/');

			crash_put(b ? b + 1 : di.dli_fname);
			crash_put("+");
			crash_hex(addrs[i] - (uint64_t)(uintptr_t)di.dli_fbase);
			if (di.dli_sname) {
				crash_put(" (");
				crash_put(di.dli_sname);
				crash_put(")");
			}
		} else {
			crash_hex(addrs[i]);
		}
	}
	crash_put("\n");
	fsync(crash_fd);
	sigaction(sig, &crash_old[sig], NULL);	/* let Android's handler run */
}

static void crash_watch(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE };
	char path[300], buf[1024];
	struct sigaction sa;
	unsigned int i;
	ssize_t n;
	int fd;

	if (!gpu_dir[0] || crash_fd >= 0)
		return;
	snprintf(path, sizeof(path), "%s/gpu-crash.txt", gpu_dir);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			char *line, *save = NULL;

			buf[n] = 0;
			for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
				logf_("last run: %s", line);
		}
	}
	crash_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, &crash_old[sigs[i]]);
}

/* Mesa reports why it failed on stderr, which an app never sees: send stderr
 * to a file while Mesa starts and copy what it said into the boot log.  If the
 * app died during the last start, that file still holds Mesa's last words. */
static bool egl_init(void)
{
	char path[300];
	int saved = -1, fd = -1;
	bool ok;

	crash_watch();
	if (gpu_dir[0]) {
		char old[2048];
		ssize_t m;

		snprintf(path, sizeof(path), "%s/mesa-start.log", gpu_dir);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			m = read(fd, old, sizeof(old) - 1);
			close(fd);
			fd = -1;
			if (m > 0) {
				char *line, *save = NULL;

				old[m] = 0;
				for (line = strtok_r(old, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
					logf_("Mesa before the last crash: %s", line);
			}
		}
	}
	if (gpu_dir[0]) {
		snprintf(path, sizeof(path), "%s/mesa-start.log", gpu_dir);
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if (fd >= 0) {
			fflush(stderr);
			saved = dup(2);
			dup2(fd, 2);
		}
		setenv("EGL_LOG_LEVEL", "warning", 0);
	}
	ok = egl_init_mesa();
	if (fd >= 0) {
		char buf[2048], *line, *save = NULL;
		ssize_t n;

		fflush(stderr);
		dup2(saved, 2);
		close(saved);
		n = pread(fd, buf, sizeof(buf) - 1, 0);
		close(fd);
		unlink(path);	/* a file left behind means the app died in Mesa */
		if (n > 0) {
			buf[n] = 0;
			for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
				logf_("Mesa says: %s", line);
		}
	}
	return ok || egl_init_android();
}

static virgl_renderer_gl_context cb_create_gl_context(void *cookie, int scanout,
						      struct virgl_renderer_gl_ctx_param *p)
{
	EGLint attr[] = {
		EGL_CONTEXT_MAJOR_VERSION, p->major_ver,
		EGL_CONTEXT_MINOR_VERSION, p->minor_ver,
		egl_desktop ? EGL_CONTEXT_OPENGL_PROFILE_MASK : EGL_NONE,
		EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE,
	};
	EGLContext c;

	E.BindAPI(egl_desktop ? EGL_OPENGL_API : EGL_OPENGL_ES_API);
	/* One share group for everything.  vrend asks for its context 0 with
	 * shared = false because it is the first of the group, creates every
	 * buffer and texture there, and expects all later contexts to see them.
	 * Leaving context 0 outside egl_root's group makes each guest context
	 * draw with objects that do not exist in its group. */
	c = E.CreateContext(egl_dpy, egl_cfg, egl_root, attr);
	return c == EGL_NO_CONTEXT ? NULL : (virgl_renderer_gl_context)c;
}

static void cb_destroy_gl_context(void *cookie, virgl_renderer_gl_context c)
{
	E.DestroyContext(egl_dpy, (EGLContext)c);
}

static int cb_make_current(void *cookie, int scanout, virgl_renderer_gl_context c)
{
	return E.MakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, (EGLContext)c) ? 0 : -1;
}

static void *cb_get_egl_display(void *cookie)
{
	return egl_dpy;
}

static void respond(VuVirtqElement *elem, void *resp, size_t len);

static void complete_fences(bool ctx_fence, uint32_t ctx_id, uint32_t ring, uint64_t fence)
{
	int i = 0;

	while (i < G.nr_pending) {
		struct pending *p = &G.pending[i];

		if (p->ctx_fence == ctx_fence && p->fence_id <= fence &&
		    (!ctx_fence || (p->ctx_id == ctx_id && p->ring_idx == ring))) {
			respond(p->elem, &p->resp, sizeof(p->resp));
			G.pending[i] = G.pending[--G.nr_pending];
			continue;
		}
		i++;
	}
}

static void cb_write_fence(void *cookie, uint32_t fence)
{
	complete_fences(false, 0, 0, fence);
}

static void cb_write_context_fence(void *cookie, uint32_t ctx_id, uint32_t ring, uint64_t fence)
{
	complete_fences(true, ctx_id, ring, fence);
}

static struct virgl_renderer_callbacks virgl_cbs = {
	.version = 4,
	.write_fence = cb_write_fence,
	.create_gl_context = cb_create_gl_context,
	.destroy_gl_context = cb_destroy_gl_context,
	.make_current = cb_make_current,
	.write_context_fence = cb_write_context_fence,
	.get_egl_display = cb_get_egl_display,
};

static void virgl_log(enum virgl_log_level_flags level, const char *message, void *user)
{
	char line[400];
	size_t n = strlen(message);

	static unsigned long total;

	/* The renderer can report an error per draw; after the first 200
	 * messages only every 1000th gets through, so the log stays readable. */
	if (++total > 200 && total % 1000)
		return;
	snprintf(line, sizeof(line), "virgl%s: %.*s", total > 200 ? " (rate-limited)" : "",
		 (int)(n && message[n - 1] == '\n' ? n - 1 : n), message);
	logf_("%s", line);
}

static void *new_present_ctx(void);
static void free_present_ctx(void *c);
static bool present_current(void *c);
static void present_log(const char *m);

static bool virgl_start(void)
{
	/* As Kernarium: no USE_EXTERNAL_BLOB.  It makes vrend allocate shareable
	 * buffers and textures through GBM, which an Android app does not have,
	 * so they got no storage (black scanouts, failed buffer maps). */
	int flags = VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER;
	int r;

	virgl_set_log_callback(virgl_log, NULL, NULL);
	if (!egl_init()) {
		logf_("EGL init failed (%#x): 3D disabled", eglGetError());
		return false;
	}
	if (!egl_desktop)
		flags |= VIRGL_RENDERER_USE_GLES;
	else if (!getenv("SODIOID_POLL_FENCES"))
		flags |= VIRGL_RENDERER_THREAD_SYNC;	/* says when the GPU is done: no asking every ms */
	{
		extern bool epoxy_is_desktop_gl(void);
		extern int epoxy_gl_version(void);

		logf_("GL as libepoxy sees it: %s %d", epoxy_is_desktop_gl() ? "desktop" : "ES",
		      epoxy_gl_version());
	}
	r = virgl_renderer_init(&G, flags, &virgl_cbs);
	if (r) {
		logf_("virglrenderer with Venus failed (%d); trying without Venus", r);
		flags &= ~(VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER);
		r = virgl_renderer_init(&G, flags, &virgl_cbs);
	}
	if (r) {
		logf_("virglrenderer init failed (%d): 3D disabled", r);
		return false;
	}
	G.fence_fd = flags & VIRGL_RENDERER_THREAD_SYNC ? virgl_renderer_get_poll_fd() : -1;
	logf_("3D: virglrenderer up (%s, EGL %s, Venus %s, fences %s)",
	      egl_desktop ? "desktop GL via Mesa Zink" : "Android GLES",
	      E.QueryString(egl_dpy, EGL_VERSION),
	      flags & VIRGL_RENDERER_VENUS ? "on" : "off", G.fence_fd >= 0 ? "signalled" : "polled");
	if (egl_desktop && !getenv("SODIOID_SLOW_PRESENT")) {
		void *h = dlopen(mesa_egl_lib(), RTLD_NOW | RTLD_LOCAL);
		static char share_guard[320];
		struct present_ops ops = {
			.proc = h ? (void *(*)(const char *))dlsym(h, "eglGetProcAddress") : NULL,
			.new_ctx = new_present_ctx, .free_ctx = free_present_ctx,
			.make_current = present_current, .log = present_log,
			.share = allow_share && gpu_dir[0] ? share_guard : NULL,
		};

		snprintf(share_guard, sizeof(share_guard), "%s/gpu-share.try", gpu_dir);
		if (!ops.proc || !present_start(&ops, G.sink))
			logf_("screen: frames are read back the slow way");
		virgl_renderer_force_ctx_0();
	}
	return true;
}

/* The guest is gone. Its contexts and textures must not be there for the next
 * one, which counts from 1 again and is served by another thread. */
static void virgl_end(void)
{
	int i;

	present_stop();
	/* Nobody waits for these any more */
	for (i = 0; i < G.nr_pending; i++)
		free(G.pending[i].elem);
	G.nr_pending = 0;
	if (G.virgl) {
		virgl_renderer_force_ctx_0();
		virgl_renderer_cleanup(&G);
	}
	G.virgl = false;
	G.nr_contexts = 0;
	/* A context that stays current with a thread that ended is of no use to another */
	if (egl_dpy != EGL_NO_DISPLAY && E.MakeCurrent) {
		E.MakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (egl_root != EGL_NO_CONTEXT)
			E.DestroyContext(egl_dpy, egl_root);
		egl_root = EGL_NO_CONTEXT;
	}
}

static void *new_present_ctx(void)
{
	static const EGLint attr[] = {
		EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 4,
		EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE,
	};

	E.BindAPI(EGL_OPENGL_API);
	return E.CreateContext(egl_dpy, egl_cfg, egl_root, attr);
}

static void free_present_ctx(void *c) { E.DestroyContext(egl_dpy, c); }

static bool present_current(void *c)
{
	E.BindAPI(EGL_OPENGL_API);	/* per thread */
	return E.MakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c ? c : EGL_NO_CONTEXT);
}

static void present_log(const char *m) { logf_("%s", m); }

static const uint32_t capset_ids[] = {
	VIRTIO_GPU_CAPSET_VIRGL, VIRTIO_GPU_CAPSET_VIRGL2, VIRTIO_GPU_CAPSET_VENUS,
};
#define NR_CAPSETS (sizeof(capset_ids) / sizeof(capset_ids[0]))

static void ctx_track(uint32_t id, bool add, bool venus)
{
	int i;

	for (i = 0; i < G.nr_contexts; i++) {
		if (G.contexts[i] == id) {
			if (!add)
				G.contexts[i] = G.contexts[--G.nr_contexts], G.ctx_fd[i] = G.ctx_fd[G.nr_contexts];
			return;
		}
	}
	if (add && G.nr_contexts < GPU_MAX_CTX) {
		int fd = venus && G.fence_fd >= 0 ? virgl_renderer_context_get_poll_fd(id) : -1;

		G.ctx_fd[G.nr_contexts] = !venus ? -1 : fd >= 0 ? fd : -2;
		G.contexts[G.nr_contexts++] = id;
	}
}

static void virgl_poll(void)
{
	int i;

	virgl_renderer_poll();
	for (i = 0; i < G.nr_contexts; i++)
		virgl_renderer_context_poll(G.contexts[i]);
}

/* What to wait on until GPU work is done; *ms: how long at most, as some of it only shows when asked. */
static int fence_fds(struct pollfd *p, int *ms)
{
	int i, n = 0;

	if (!G.nr_pending)
		return 0;
	*ms = G.fence_fd < 0 ? 1 : 20;
	if (G.fence_fd >= 0)
		p[n++] = (struct pollfd){ G.fence_fd, POLLIN, 0 };
	for (i = 0; i < G.nr_contexts; i++) {
		if (G.ctx_fd[i] >= 0)
			p[n++] = (struct pollfd){ G.ctx_fd[i], POLLIN, 0 };
		else if (G.ctx_fd[i] == -2)
			*ms = 1;
	}
	return n;
}

/* Handles 3D commands; returns false if the command is not a 3D one. */
static bool virgl_cmd(struct virtio_gpu_ctrl_hdr *hdr, size_t len, void *resp,
		      size_t *resp_len, uint32_t *type)
{
	switch (hdr->type) {
	case VIRTIO_GPU_CMD_GET_CAPSET_INFO: {
		struct virtio_gpu_get_capset_info *c = (void *)hdr;
		struct virtio_gpu_resp_capset_info *ri = resp;
		uint32_t ver = 0, size = 0;

		if (c->capset_index >= NR_CAPSETS) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		virgl_renderer_get_cap_set(capset_ids[c->capset_index], &ver, &size);
		memset(ri, 0, sizeof(*ri));
		ri->capset_id = capset_ids[c->capset_index];
		ri->capset_max_version = ver;
		ri->capset_max_size = size;
		*resp_len = sizeof(*ri);
		*type = VIRTIO_GPU_RESP_OK_CAPSET_INFO;
		return true;
	}
	case VIRTIO_GPU_CMD_GET_CAPSET: {
		struct virtio_gpu_get_capset *c = (void *)hdr;
		struct virtio_gpu_resp_capset *rc = resp;
		uint32_t ver = 0, size = 0;

		virgl_renderer_get_cap_set(c->capset_id, &ver, &size);
		if (!size || c->capset_version > ver ||
		    sizeof(*rc) + size > 64 * 1024) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		memset(rc, 0, sizeof(*rc) + size);
		virgl_renderer_fill_caps(c->capset_id, c->capset_version, rc->capset_data);
		/* vrend's persistent buffers live in the GL driver's memory and
		 * cannot be exported for the guest to map.  A guest offered
		 * GL_ARB_buffer_storage streams its vertices through such
		 * mappings and draws nothing (black screen), so withhold it. */
		if (c->capset_id == 2 && size >= sizeof(struct virgl_caps_v2))
			((union virgl_caps *)rc->capset_data)->v2.capability_bits &=
				~VIRGL_CAP_ARB_BUFFER_STORAGE;
		*resp_len = sizeof(*rc) + size;
		*type = VIRTIO_GPU_RESP_OK_CAPSET;
		return true;
	}
	case VIRTIO_GPU_CMD_CTX_CREATE: {
		struct virtio_gpu_ctx_create *c = (void *)hdr;
		uint32_t nlen = c->nlen < sizeof(c->debug_name) ? c->nlen : sizeof(c->debug_name);
		int r = c->context_init ?
			virgl_renderer_context_create_with_flags(hdr->ctx_id, c->context_init, nlen, c->debug_name) :
			virgl_renderer_context_create(hdr->ctx_id, nlen, c->debug_name);

		if (!r) {
			ctx_track(hdr->ctx_id, true, (c->context_init & 0xff) == VIRTIO_GPU_CAPSET_VENUS);
			logf_("context %u created (%.*s, capset %u)", hdr->ctx_id, (int)nlen,
			      c->debug_name, c->context_init & 0xff);
		}
		*type = r ? VIRTIO_GPU_RESP_ERR_UNSPEC : VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_CTX_DESTROY:
		virgl_renderer_context_destroy(hdr->ctx_id);
		ctx_track(hdr->ctx_id, false, false);
		*type = VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
	case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE: {
		struct virtio_gpu_ctx_resource *c = (void *)hdr;

		if (hdr->type == VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE)
			virgl_renderer_ctx_attach_resource(hdr->ctx_id, c->resource_id);
		else
			virgl_renderer_ctx_detach_resource(hdr->ctx_id, c->resource_id);
		*type = VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_3D: {
		struct virtio_gpu_resource_create_3d *c = (void *)hdr;
		struct gpu_resource *r = res_new(c->resource_id);
		struct virgl_renderer_resource_create_args a = {
			.handle = c->resource_id, .target = c->target, .format = c->format,
			.bind = c->bind, .width = c->width, .height = c->height,
			.depth = c->depth, .array_size = c->array_size,
			.last_level = c->last_level, .nr_samples = c->nr_samples,
			.flags = c->flags,
		};

		if (!r) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
			return true;
		}
		r->format = c->format;
		r->width = c->width;
		r->height = c->height;
		if (virgl_renderer_resource_create(&a, NULL, 0)) {
			r->id = 0;
			*type = VIRTIO_GPU_RESP_ERR_UNSPEC;
		} else {
			*type = VIRTIO_GPU_RESP_OK_NODATA;
		}
		return true;
	}
	case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D:
	case VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D: {
		struct virtio_gpu_transfer_host_3d *c = (void *)hdr;
		struct virgl_box box = { c->box.x, c->box.y, c->box.z, c->box.w, c->box.h, c->box.d };
		int r = hdr->type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D ?
			virgl_renderer_transfer_write_iov(c->resource_id, hdr->ctx_id, c->level, c->stride,
							  c->layer_stride, &box, c->offset, NULL, 0) :
			virgl_renderer_transfer_read_iov(c->resource_id, hdr->ctx_id, c->level, c->stride,
							 c->layer_stride, &box, c->offset, NULL, 0);

		*type = r ? VIRTIO_GPU_RESP_ERR_UNSPEC : VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_SUBMIT_3D: {
		struct virtio_gpu_cmd_submit *c = (void *)hdr;

		if (sizeof(*c) + c->size > len || (c->size & 3)) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		*type = virgl_renderer_submit_cmd(c + 1, hdr->ctx_id, c->size / 4) ?
			VIRTIO_GPU_RESP_ERR_UNSPEC : VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB: {
		struct virtio_gpu_resource_create_blob *c = (void *)hdr;
		size_t have = len > sizeof(*c) ? (len - sizeof(*c)) / sizeof(struct virtio_gpu_mem_entry) : 0;
		struct gpu_resource *r;
		struct iovec *iov = NULL;
		uint32_t st;

		if (c->nr_entries > have) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		r = res_new(c->resource_id);
		if (!r) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
			return true;
		}
		if (c->nr_entries) {
			st = map_entries((void *)(c + 1), c->nr_entries, &iov);
			if (st != VIRTIO_GPU_RESP_OK_NODATA) {
				r->id = 0;
				*type = st;
				return true;
			}
		}
		struct virgl_renderer_resource_create_blob_args a = {
			.res_handle = c->resource_id, .ctx_id = hdr->ctx_id,
			.blob_mem = c->blob_mem, .blob_flags = c->blob_flags,
			.blob_id = c->blob_id, .size = c->size,
			.iovecs = iov, .num_iovs = c->nr_entries,
		};
		if (virgl_renderer_resource_create_blob(&a)) {
			free(iov);
			r->id = 0;
			*type = VIRTIO_GPU_RESP_ERR_UNSPEC;
			return true;
		}
		r->backing = iov;
		r->nr_backing = c->nr_entries;
		r->blob_size = c->size;
		*type = VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB: {
		struct virtio_gpu_resource_map_blob *c = (void *)hdr;
		struct virtio_gpu_resp_map_info *mi = resp;
		struct gpu_resource *r = res_get(c->resource_id);
		uint64_t len_al;
		uint32_t fd_type = 0, info = 0;
		int fd = -1;

		if (!r || !r->blob_size || (c->offset & (SHM_ALIGN - 1))) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		len_al = (r->blob_size + SHM_ALIGN - 1) & ~(SHM_ALIGN - 1);
		if (c->offset + len_al > SHM_SIZE) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		if (virgl_renderer_resource_export_blob(r->id, &fd_type, &fd) || fd < 0) {
			logf_("blob %u cannot be exported for mapping", r->id);
			*type = VIRTIO_GPU_RESP_ERR_UNSPEC;
			return true;
		}
		if (!vu_shmem_map(&G.dev, SHM_REGION_HOST_VISIBLE, 0, c->offset, len_al,
				  VHOST_USER_FLAG_MAP_RW, fd)) {
			logf_("blob %u: guest refused the mapping (fd type %u)", r->id, fd_type);
			close(fd);
			*type = VIRTIO_GPU_RESP_ERR_UNSPEC;
			return true;
		}
		close(fd);
		r->shm_offset = c->offset;
		virgl_renderer_resource_get_map_info(r->id, &info);
		memset(mi, 0, sizeof(*mi));
		mi->map_info = info;
		*resp_len = sizeof(*mi);
		*type = VIRTIO_GPU_RESP_OK_MAP_INFO;
		return true;
	}
	case VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB: {
		struct virtio_gpu_resource_unmap_blob *c = (void *)hdr;
		struct gpu_resource *r = res_get(c->resource_id);

		if (!r || r->shm_offset < 0) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
			return true;
		}
		vu_shmem_unmap(&G.dev, SHM_REGION_HOST_VISIBLE, r->shm_offset,
			       (r->blob_size + SHM_ALIGN - 1) & ~(SHM_ALIGN - 1));
		r->shm_offset = -1;
		*type = VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	case VIRTIO_GPU_CMD_SET_SCANOUT_BLOB: {
		struct virtio_gpu_set_scanout_blob *c = (void *)hdr;

		if (c->scanout_id != 0) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
			return true;
		}
		if (c->resource_id && !res_get(c->resource_id)) {
			*type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
			return true;
		}
		if (G.scanout_res != c->resource_id && ++G.scanout_changes <= 8)
			logf_("scanout 0 -> blob %u (%ux%u fmt %u stride %u)", c->resource_id,
			      c->width, c->height, c->format, c->strides[0]);
		G.scanout_res = c->resource_id;
		G.scanout_blob = true;
		G.scanout_w = c->width;
		G.scanout_h = c->height;
		G.scanout_fmt = c->format;
		G.scanout_stride = c->strides[0];
		G.scanout_offset = c->offsets[0];
		*type = VIRTIO_GPU_RESP_OK_NODATA;
		return true;
	}
	default:
		return false;
	}
}
#endif /* SODIOID_VIRGL */

/* ---------------- queues ---------------- */

static void respond(VuVirtqElement *elem, void *resp, size_t len)
{
	VuVirtq *vq = vu_get_queue(&G.dev, GPU_QUEUE_CONTROL);

	sg_from_buf(elem->in_sg, elem->in_num, resp, len);
	vu_queue_push(&G.dev, vq, elem, len);
	vu_queue_notify(&G.dev, vq);
	free(elem);
}

static void run_ctrl(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *elem;

	while ((elem = vu_queue_pop(dev, vq, sizeof(*elem)))) {
		size_t total = sg_size(elem->out_sg, elem->out_num);
		uint8_t *req = total > sizeof(reqbuf) ? malloc(total) : reqbuf;
		size_t len;
		struct virtio_gpu_ctrl_hdr *hdr;
		static union {
			struct virtio_gpu_ctrl_hdr hdr;
			struct virtio_gpu_resp_display_info info;
			struct virtio_gpu_resp_edid edid;
			uint8_t raw[64 * 1024];
		} resp;
		size_t resp_len = sizeof(resp.hdr);
		uint32_t type = VIRTIO_GPU_RESP_ERR_UNSPEC;

		if (!req) {
			vu_queue_push(dev, vq, elem, 0);
			vu_queue_notify(dev, vq);
			free(elem);
			continue;
		}
		len = sg_to_buf(elem->out_sg, elem->out_num, req, total);
		hdr = (void *)req;
		memset(&resp.hdr, 0, sizeof(resp.hdr));
		if (len < sizeof(*hdr))
			goto reply;

		switch (hdr->type) {
		case VIRTIO_GPU_CMD_GET_EDID:
			memset(&resp.edid, 0, sizeof(resp.edid));
			resp.edid.hdr.type = VIRTIO_GPU_RESP_OK_EDID;
			G.edid_gen = G.size_gen;
			G.has_edid = true;
			resp.edid.size = make_edid(resp.edid.edid);
			resp_len = sizeof(resp.edid);
			type = resp.edid.hdr.type;
			break;
		case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
			fill_display_info(&resp.info);
			G.info_gen = G.size_gen;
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
				res_detach(r);
			type = r ? VIRTIO_GPU_RESP_OK_NODATA :
				   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
			break;
		}
		default:
#ifdef SODIOID_VIRGL
			if (G.virgl && virgl_cmd(hdr, len, &resp, &resp_len, &type))
				break;
#endif
			logf_("unsupported command %#x", hdr->type);
			type = VIRTIO_GPU_RESP_ERR_UNSPEC;
			break;
		}
reply:
		if (getenv("SODIOID_GPU_TRACE"))
			logf_("cmd %#x -> %#x", len >= sizeof(*hdr) ? hdr->type : 0, type);
		resp.hdr.type = type;
		if (len >= sizeof(*hdr) && (hdr->flags & VIRTIO_GPU_FLAG_FENCE)) {
			resp.hdr.flags |= VIRTIO_GPU_FLAG_FENCE;
			resp.hdr.fence_id = hdr->fence_id;
			resp.hdr.ctx_id = hdr->ctx_id;
#ifdef SODIOID_VIRGL
			/* Reply once the GPU has finished everything before the fence. */
			if (G.virgl && resp_len == sizeof(resp.hdr) && G.nr_pending < GPU_MAX_PENDING) {
				struct pending *p = &G.pending[G.nr_pending];
				bool ring = hdr->flags & VIRTIO_GPU_FLAG_INFO_RING_IDX;
				int r;

				if (ring) {
					resp.hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
					resp.hdr.ring_idx = hdr->ring_idx;
				}
				*p = (struct pending){ elem, resp.hdr, hdr->fence_id, hdr->ctx_id,
						       hdr->ring_idx, ring };
				G.nr_pending++;
				r = ring ? virgl_renderer_context_create_fence(hdr->ctx_id, 0,
									      hdr->ring_idx, hdr->fence_id) :
					   virgl_renderer_create_fence(hdr->fence_id, hdr->ctx_id);
				if (r) {
					G.nr_pending--;
					respond(elem, &resp, resp_len);
				}
				if (req != reqbuf)
					free(req);
				continue;
			}
#endif
		}
		respond(elem, &resp, resp_len);
		if (req != reqbuf)
			free(req);
	}
}

static void cursor_image(struct virtio_gpu_update_cursor *c)
{
	struct gpu_resource *r = c->resource_id ? res_get(c->resource_id) : NULL;

	if (!G.sink || !G.sink->cursor)
		return;
	if (!r) {
		G.sink->cursor(G.sink->ctx, NULL, 0, 0, 0, 0);
		return;
	}
#ifdef SODIOID_VIRGL
	if (G.virgl) {
		uint32_t w = 0, h = 0;
		void *p = virgl_renderer_get_cursor_data(r->id, &w, &h);

		if (p)
			G.sink->cursor(G.sink->ctx, p, w, h, c->hot_x, c->hot_y);
		free(p);
		return;
	}
#endif
	if (r->pixels)
		G.sink->cursor(G.sink->ctx, r->pixels, r->width, r->height, c->hot_x, c->hot_y);
}

static void handle_ctrl(VuDev *dev, int qidx)
{
#ifdef SODIOID_VIRGL
	present_work(true);
	run_ctrl(dev, qidx);
	present_work(false);
#else
	run_ctrl(dev, qidx);
#endif
}

static void handle_cursor(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *elem;
	bool pushed = false;

	while ((elem = vu_queue_pop(dev, vq, sizeof(*elem)))) {
		struct virtio_gpu_update_cursor c = { 0 };

		if (sg_to_buf(elem->out_sg, elem->out_num, &c, sizeof(c)) == sizeof(c)) {
			if (c.hdr.type == VIRTIO_GPU_CMD_UPDATE_CURSOR)
				cursor_image(&c);
			if (G.sink && G.sink->cursor_at)
				G.sink->cursor_at(G.sink->ctx, (int32_t)c.pos.x, (int32_t)c.pos.y);
		}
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
	uint64_t f = 1ULL << VIRTIO_F_VERSION_1 | 1ULL << VIRTIO_GPU_F_EDID;

	if (G.virgl)
		f |= 1ULL << VIRTIO_GPU_F_VIRGL | 1ULL << VIRTIO_GPU_F_RESOURCE_BLOB |
		     1ULL << VIRTIO_GPU_F_CONTEXT_INIT;
	return f;
}

static void gpu_set_features(VuDev *dev, uint64_t features)
{
}

static uint64_t gpu_get_protocol_features(VuDev *dev)
{
	uint64_t f = 1ULL << VHOST_USER_PROTOCOL_F_CONFIG;

	if (G.virgl)
		f |= 1ULL << VHOST_USER_PROTOCOL_F_SHMEM;
	return f;
}

/*
 * VHOST_USER_GET_SHMEM_CONFIG: one host-visible region (id 1) of 1 GiB.
 * The reply is larger than libvhost-user's message buffer, so send it here.
 */
static int gpu_process_msg(VuDev *dev, VhostUserMsg *vmsg, int *do_reply)
{
	struct {
		uint32_t request, flags, size;
		uint32_t num_regions, padding;
		uint64_t sizes[256];
	} __attribute__((packed)) r;

	if (vmsg->request != VHOST_USER_GET_SHMEM_CONFIG)
		return 0;
	memset(&r, 0, sizeof(r));
	r.request = VHOST_USER_GET_SHMEM_CONFIG;
	r.flags = 1 /* version */ | (1 << 2) /* reply */;
	r.size = sizeof(r) - 12;
	r.num_regions = 1;
	r.sizes[SHM_REGION_HOST_VISIBLE] = SHM_SIZE;
	if (write(dev->sock, &r, sizeof(r)) != (ssize_t)sizeof(r))
		logf_("shared-memory config reply failed");
	*do_reply = 0;
	return 1;
}

static int gpu_get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	struct virtio_gpu_config c = {
		.events_read = G.events,
		.num_scanouts = 1,
#ifdef SODIOID_VIRGL
		.num_capsets = G.virgl ? NR_CAPSETS : 0,
#endif
	};

	memset(config, 0, len);
	memcpy(config, &c, len < sizeof(c) ? len : sizeof(c));
	return 0;
}

static int gpu_set_config(VuDev *dev, const uint8_t *data, uint32_t offset,
			  uint32_t size, uint32_t flags)
{
	uint32_t v;

	if (offset == offsetof(struct virtio_gpu_config, events_clear) && size == sizeof(v)) {
		memcpy(&v, data, sizeof(v));
		G.events &= ~v;
		/* Not from here: the guest waits for the answer to this very write */
		if ((v & VIRTIO_GPU_EVENT_DISPLAY) &&
		    (G.info_gen != G.size_gen || (G.has_edid && G.edid_gen != G.size_gen))) {
			G.tell_again = true;
			if (write(resize.wake[1], "", 1) < 0) {
				/* full: it is awake already */
			}
		}
	}
	return 0;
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
	.process_msg = gpu_process_msg,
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
#ifdef SODIOID_VIRGL
	const char *slash = strrchr(path, '/');

	if (slash && (size_t)(slash - path) < sizeof(gpu_dir))
		snprintf(gpu_dir, sizeof(gpu_dir), "%.*s", (int)(slash - path), path);
#endif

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

void gpu_set_size(uint32_t width, uint32_t height, uint32_t mm_w, uint32_t mm_h)
{
	pthread_mutex_lock(&resize.lock);
	resize.w = width;
	resize.h = height;
	resize.mm_w = mm_w;
	resize.mm_h = mm_h;
	resize.set = true;
	if (resize.wake[1] >= 0 && write(resize.wake[1], "", 1) < 0) {
		/* full: it is awake already */
	}
	pthread_mutex_unlock(&resize.lock);
}

void gpu_set_refresh(uint32_t hz)
{
	pthread_mutex_lock(&resize.lock);
	resize.hz = hz;
	if (resize.wake[1] >= 0 && write(resize.wake[1], "", 1) < 0) {
		/* full: it is awake already */
	}
	pthread_mutex_unlock(&resize.lock);
}

/* tell: let the guest know; false before it has started */
static void take_size(bool tell)
{
	char b[64];

	pthread_mutex_lock(&resize.lock);
	while (read(resize.wake[0], b, sizeof(b)) > 0)
		;
	if (resize.hz && G.hz != resize.hz) {
		G.hz = resize.hz;
		G.size_gen++;
		G.tell_again = true;
		logf_("display is now at %u Hz", G.hz);
#ifdef SODIOID_VIRGL
		present_hz(G.hz);
#endif
	}
	if (resize.set && (G.width != resize.w || G.height != resize.h ||
			   G.mm_w != resize.mm_w || G.mm_h != resize.mm_h)) {
		G.width = resize.w;
		G.height = resize.h;
		G.mm_w = resize.mm_w;
		G.mm_h = resize.mm_h;
		G.size_gen++;
		G.tell_again = true;
		logf_("display is now %ux%u", G.width, G.height);
	}
	if (tell && G.tell_again) {
		G.events |= VIRTIO_GPU_EVENT_DISPLAY;
		if (G.dev.backend_fd >= 0)
			vu_config_change_msg(&G.dev);
	}
	G.tell_again = false;
	resize.set = false;
	pthread_mutex_unlock(&resize.lock);
}

int gpu_serve(int listen_fd, uint32_t width, uint32_t height,
	      const struct gpu_sink *sink)
{
	int conn, i;

	memset(&G, 0, sizeof(G));
	G.sink = sink;
	G.width = width;
	G.height = height;
	pthread_mutex_lock(&resize.lock);
	if (resize.wake[0] < 0 && pipe2(resize.wake, O_NONBLOCK | O_CLOEXEC))
		resize.wake[0] = resize.wake[1] = -1;
	pthread_mutex_unlock(&resize.lock);
	G.fence_fd = -1;
	hint_thread();
	G.res = calloc(GPU_MAX_RESOURCES, sizeof(*G.res));
	if (!G.res)
		return -ENOMEM;
#ifdef SODIOID_VIRGL
	/* GL contexts are bound to this thread, which also serves the device. */
	if (allow_3d)
		G.virgl = virgl_start();
	else
		logf_("3D disabled (a previous 3D start crashed the app)");
#endif

	conn = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
	if (conn < 0)
		return -errno;
	G.conn = conn;
	take_size(false);
	logf_("kernel connected (display %ux%u, %s)", width, height,
	      G.virgl ? "3D" : "2D only");
	if (!vu_init(&G.dev, 2, conn, gpu_panic, NULL, set_watch, remove_watch,
		     &gpu_iface)) {
		close(conn);
		return -EIO;
	}

	while (!G.quit) {
		struct pollfd pfd[GPU_MAX_WATCHES + GPU_MAX_CTX + 4];
		int n = 0, shown = -1, sized, ms = -1;

		pfd[n++] = (struct pollfd){ conn, POLLIN, 0 };
		for (i = 0; i < G.nr_watches; i++)
			pfd[n++] = (struct pollfd){ G.watches[i].fd, POLLIN, 0 };
#ifdef SODIOID_VIRGL
		if (present_fd() >= 0) {
			shown = n;
			pfd[n++] = (struct pollfd){ present_fd(), POLLIN, 0 };
		}
#endif
		sized = n;
		pfd[n++] = (struct pollfd){ resize.wake[0], POLLIN, 0 };
		i = n;
#ifdef SODIOID_VIRGL
		i += fence_fds(pfd + n, &ms);
#endif
		if (poll(pfd, i, ms) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
#ifdef SODIOID_VIRGL
		if (G.virgl && G.nr_pending)
			virgl_poll();
#endif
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
#ifdef SODIOID_VIRGL
		if (shown > 0 && (pfd[shown].revents & POLLIN)) {
			present_ack();
			if (G.late_flush) {
				struct virtio_gpu_resource_flush f = { .resource_id = G.late_flush };

				G.late_flush = 0;
				cmd_flush(&f);
			}
		}
#endif
		if (pfd[sized].revents & POLLIN)
			take_size(true);
		for (i = 1; i < n; i++) {
			if (i != shown && i != sized && (pfd[i].revents & POLLIN)) {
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
#ifdef SODIOID_VIRGL
	virgl_end();
#endif
	logf_("served %lu frames", G.frames);
	for (i = 0; i < GPU_MAX_RESOURCES; i++) {	/* what the guest did not give back */
		free(G.res[i].backing);
		free(G.res[i].pixels);
	}
	free(G.res);
	G.res = NULL;
	free(G.scan_buf);
	G.scan_buf = NULL;
	G.scan_buf_size = 0;
	vu_deinit(&G.dev);
	close(conn);
	return 0;
}
