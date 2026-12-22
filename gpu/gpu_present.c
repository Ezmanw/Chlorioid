// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Reading a frame straight back makes the GPU thread wait until the frame is
 * drawn, copy it, and wait for a buffer of the phone's screen: all time in
 * which no guest command runs. Here the GPU copies the frame into one of a
 * few buffers in its own time, and a second thread waits and shows it.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include "gpu_present.h"

#define SLOTS 3

/* The few GL calls used, from whichever GL library runs the renderer */
#define GL_FUNCS \
	F(void, GenBuffers, (int, unsigned *)) F(void, BindBuffer, (unsigned, unsigned)) \
	F(void, BufferStorage, (unsigned, intptr_t, const void *, unsigned)) \
	F(void, DeleteBuffers, (int, const unsigned *)) \
	F(void *, MapBufferRange, (unsigned, intptr_t, intptr_t, unsigned)) \
	F(void, GenFramebuffers, (int, unsigned *)) F(void, BindFramebuffer, (unsigned, unsigned)) \
	F(void, FramebufferTexture2D, (unsigned, unsigned, unsigned, unsigned, int)) \
	F(unsigned, CheckFramebufferStatus, (unsigned)) \
	F(void, ReadPixels, (int, int, int, int, unsigned, unsigned, void *)) \
	F(void *, FenceSync, (unsigned, unsigned)) F(void, DeleteSync, (void *)) \
	F(unsigned, ClientWaitSync, (void *, unsigned, uint64_t)) \
	F(void, Flush, (void)) F(unsigned, GetError, (void))

#define F(r, n, a) static r (*gl##n) a;
GL_FUNCS
#undef F

enum { PIXEL_PACK = 0x88EB, READ_FB = 0x8CA8, COLOR0 = 0x8CE0, TEX2D = 0x0DE1, FB_COMPLETE = 0x8CD5,
       RGBA = 0x1908, BGRA = 0x80E1, UBYTE = 0x1401, SYNC_COMPLETE = 0x9117,
       TIMEOUT = 0x911B, MAP_READ = 1, MAP_PERSISTENT = 0x40, MAP_COHERENT = 0x80, CLIENT_STORAGE = 0x200 };

struct slot {
	unsigned int pbo;
	void *ptr, *sync;
	size_t size;
	uint32_t w, h, fmt;
	bool flip;
	uint64_t seq;		/* 0: free */
};

static struct {
	struct present_ops ops;
	const struct gpu_sink *sink;
	void *ctx, *thread_ctx;
	unsigned int fbo;
	struct slot s[SLOTS];
	uint64_t seq;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int efd;
	bool on, quit;
	/* what the log reports now and then */
	unsigned int shown, skipped, busy;
	int64_t since, waited, copied;
} P = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .efd = -1 };

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static struct slot *oldest(uint64_t after)
{
	struct slot *r = NULL;

	for (int i = 0; i < SLOTS; i++)
		if (P.s[i].seq > after && (!r || P.s[i].seq < r->seq))
			r = &P.s[i];
	return r;
}

static void release(struct slot *s)
{
	uint64_t one = 1;

	glDeleteSync(s->sync);
	pthread_mutex_lock(&P.lock);
	s->sync = NULL;
	s->seq = 0;
	pthread_mutex_unlock(&P.lock);
	if (write(P.efd, &one, sizeof(one)) < 0)
		return;
}

static void report(void)
{
	int64_t now = now_us();
	char m[200];

	if (P.shown < 600)
		return;
	snprintf(m, sizeof(m), "screen: %u frames in %.1f s, %u skipped, %u waited for a buffer; per frame: GPU %.1f ms, copy %.1f ms",
		 P.shown, (now - P.since) / 1e6, P.skipped, P.busy, P.waited / 1e3 / P.shown, P.copied / 1e3 / P.shown);
	P.ops.log(m);
	P.shown = P.skipped = P.busy = 0;
	P.waited = P.copied = 0;
	P.since = now;
}

static void *present_thread(void *unused)
{
	(void)unused;
	pthread_setname_np(pthread_self(), "sodioid-screen");
	if (!P.ops.make_current(P.thread_ctx))
		P.ops.log("screen: the second GL context does not work");
	P.since = now_us();
	for (;;) {
		struct slot *s, *next;
		int64_t t0, t1;

		pthread_mutex_lock(&P.lock);
		while (!(s = oldest(0)) && !P.quit)
			pthread_cond_wait(&P.cond, &P.lock);
		next = s ? oldest(s->seq) : NULL;
		pthread_mutex_unlock(&P.lock);
		if (P.quit)
			break;
		/* Behind, and a newer frame is finished: only that one matters */
		if (next && glClientWaitSync(next->sync, 0, 0) != TIMEOUT) {
			release(s);
			P.skipped++;
			continue;
		}
		t0 = now_us();
		while (glClientWaitSync(s->sync, 0, 100000000) == TIMEOUT && !P.quit)
			;
		t1 = now_us();
		P.sink->present(P.sink->ctx, (char *)s->ptr + (s->flip ? (size_t)(s->h - 1) * s->w * 4 : 0),
				s->w, s->h, s->flip ? -(int32_t)(s->w * 4) : (int32_t)(s->w * 4), s->fmt);
		P.copied += now_us() - t1;
		P.waited += t1 - t0;
		release(s);
		P.shown++;
		report();
	}
	P.ops.make_current(NULL);
	return NULL;
}

bool present_start(const struct present_ops *ops, const struct gpu_sink *sink)
{
	if (P.on)
		present_stop();
	P.ops = *ops;
	P.sink = sink;
#define F(r, n, a) if (!(*(void **)&gl##n = ops->proc("gl" #n))) return false;
	GL_FUNCS
#undef F
	P.ctx = ops->new_ctx();
	P.thread_ctx = ops->new_ctx();
	if (!P.ctx || !P.thread_ctx || !ops->make_current(P.ctx))
		return false;
	glGenFramebuffers(1, &P.fbo);
	if (P.efd < 0)
		P.efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	P.quit = false;
	P.on = P.efd >= 0 && !pthread_create(&P.thread, NULL, present_thread, NULL);
	return P.on;
}

void present_stop(void)
{
	if (!P.on)
		return;
	pthread_mutex_lock(&P.lock);
	P.quit = true;
	pthread_cond_signal(&P.cond);
	pthread_mutex_unlock(&P.lock);
	pthread_join(P.thread, NULL);
	P.on = false;
	if (P.ops.make_current(P.ctx))
		for (int i = 0; i < SLOTS; i++) {
			if (P.s[i].sync)
				glDeleteSync(P.s[i].sync);
			if (P.s[i].pbo)
				glDeleteBuffers(1, &P.s[i].pbo);
		}
	memset(P.s, 0, sizeof(P.s));
	P.ops.make_current(NULL);
	P.ops.free_ctx(P.ctx);
	P.ops.free_ctx(P.thread_ctx);
}

int present_fd(void) { return P.on ? P.efd : -1; }

void present_ack(void)
{
	uint64_t n;

	if (read(P.efd, &n, sizeof(n)) < 0)
		return;
}

bool present_queue(unsigned int tex, uint32_t w, uint32_t h, bool bgra, bool flip,
		   uint32_t virtio_fmt, bool *busy)
{
	struct slot *s = NULL;
	size_t size = (size_t)w * h * 4;
	bool ok;

	*busy = false;
	if (!P.on)
		return false;
	pthread_mutex_lock(&P.lock);
	for (int i = 0; i < SLOTS && !s; i++)
		if (!P.s[i].seq)
			s = &P.s[i];
	pthread_mutex_unlock(&P.lock);
	if (!s) {
		P.busy++;
		*busy = true;
		return false;
	}
	if (!P.ops.make_current(P.ctx))
		return false;
	if (s->size != size) {
		if (s->pbo)
			glDeleteBuffers(1, &s->pbo);
		glGenBuffers(1, &s->pbo);
		glBindBuffer(PIXEL_PACK, s->pbo);
		glBufferStorage(PIXEL_PACK, size, NULL, MAP_READ | MAP_PERSISTENT | MAP_COHERENT | CLIENT_STORAGE);
		s->ptr = glMapBufferRange(PIXEL_PACK, 0, size, MAP_READ | MAP_PERSISTENT | MAP_COHERENT);
		s->size = s->ptr ? size : 0;
		if (!s->ptr) {
			glBindBuffer(PIXEL_PACK, 0);
			return false;
		}
	}
	while (glGetError())
		;
	glBindBuffer(PIXEL_PACK, s->pbo);
	glBindFramebuffer(READ_FB, P.fbo);
	glFramebufferTexture2D(READ_FB, COLOR0, TEX2D, tex, 0);
	ok = glCheckFramebufferStatus(READ_FB) == FB_COMPLETE;
	if (ok) {
		glReadPixels(0, 0, w, h, bgra ? BGRA : RGBA, UBYTE, NULL);
		s->sync = glFenceSync(SYNC_COMPLETE, 0);
		ok = !glGetError() && s->sync;
	}
	/* Holding on to the texture would keep it alive after the guest frees it */
	glFramebufferTexture2D(READ_FB, COLOR0, TEX2D, 0, 0);
	glBindBuffer(PIXEL_PACK, 0);
	glFlush();
	if (!ok)
		return false;
	s->w = w;
	s->h = h;
	s->fmt = virtio_fmt;
	s->flip = flip;
	pthread_mutex_lock(&P.lock);
	s->seq = ++P.seq;
	pthread_cond_signal(&P.cond);
	pthread_mutex_unlock(&P.lock);
	return true;
}
