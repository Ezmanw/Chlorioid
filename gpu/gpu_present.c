// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Reading a frame straight back makes the GPU thread wait until the frame is
 * drawn, copy it, and wait for a buffer of the phone's screen: all time in
 * which no guest command runs. Here the GPU copies the frame into one of a
 * few buffers in its own time, and a second thread waits and shows it.
 */
#include <pthread.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include "gpu_hint.h"
#include "gpu_present.h"
#ifdef SODIOID_SHARE
#include "gpu_share.h"
#endif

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

#ifdef SODIOID_SHARE
/* GL_EXT_memory_object_fd: buffers in memory from elsewhere */
#define SHARE_FUNCS \
	F(void, CreateMemoryObjectsEXT, (int, unsigned *)) F(void, DeleteMemoryObjectsEXT, (int, const unsigned *)) \
	F(void, ImportMemoryFdEXT, (unsigned, uint64_t, unsigned, int)) \
	F(void, BufferStorageMemEXT, (unsigned, intptr_t, unsigned, uint64_t)) \
	F(void, BufferSubData, (unsigned, intptr_t, intptr_t, const void *)) F(void, Finish, (void))
#define F(r, n, a) static r (*gl##n) a;
SHARE_FUNCS
#undef F
enum { HANDLE_OPAQUE_FD = 0x9586 };
#endif

struct slot {
	unsigned int pbo;
	void *ptr, *sync;
	size_t size;
	uint32_t w, h, fmt;
	bool flip;
	uint64_t seq;		/* 0: free */
	int64_t begin, queued, cpu;
#ifdef SODIOID_SHARE
	struct share_buf shared;	/* the pbo's memory, if ptr is set */
#endif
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
	int64_t since, waited, copied, worst;
	volatile int64_t gl;	/* spent running the guest's OpenGL, by another thread */
	volatile bool often;
	volatile unsigned int hz;
	int64_t begin, cpu;	/* the next frame: its first command, the work it was */
	int64_t work, last;	/* since when the thread works, and what is counted */
	/* frames stay on the GPU; cleared for good by whichever thread finds that it does not work */
	volatile bool share;
	bool share_up, tried, begun;
	int64_t trying;		/* since when a frame of a new size is out */
	char guard[300], why[120];	/* why they do not stay there */
} P = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .efd = -1 };

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

void present_often(bool on) { P.often = on; }
void present_hz(unsigned int hz) { P.hz = hz; }

void present_work(bool on)
{
	int64_t now = now_us();

	if (on) {
		/* After a pause: what came before had nothing to do with the next frame */
		if (!P.begin || now - P.last > 5000) {
			P.begin = now;
			P.cpu = 0;
		}
	} else {
		P.gl += now - P.work;
		if (!P.begin && now - P.last > 500)	/* more than the end of the last frame */
			P.begin = P.last;
		P.cpu += now - P.last;
	}
	P.work = on ? now : P.work;
	P.last = now;
}

/* As ops.log, and keeps why frames do not stay on the GPU */
static void say(const char *m)
{
	static const char no[] = "screen: not kept on the GPU: ";

	if (!strncmp(m, no, sizeof(no) - 1))
		snprintf(P.why, sizeof(P.why), " (%s)", m + sizeof(no) - 1);
	P.ops.log(m);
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
	char m[420], copy[150];

	if (P.often ? now - P.since < 1000000 : P.shown < 300)
		return;
	snprintf(copy, sizeof(copy), "copy by the CPU%s", P.why);
	snprintf(m, sizeof(m), "screen: %u frames in %.1f s, %u skipped, %u waited for a buffer; per frame: GPU %.1f ms (most %.1f), %s %.1f ms; OpenGL took %d %% of the time",
		 P.shown, (now - P.since) / 1e6, P.skipped, P.busy, P.waited / 1e3 / P.shown, P.worst / 1e3, P.share ? "hand over (all on the GPU)" : copy, P.copied / 1e3 / P.shown,
		 (int)(P.gl * 100 / (now - P.since + 1)));
	P.ops.log(m);
	P.shown = P.skipped = P.busy = 0;
	P.waited = P.copied = P.worst = P.gl = 0;
	P.since = now;
}

static void drop(struct slot *s)
{
	if (s->pbo)
		glDeleteBuffers(1, &s->pbo);
	s->pbo = 0;
	s->ptr = NULL;
	s->size = 0;
#ifdef SODIOID_SHARE
	if (s->shared.ptr) {
		glFinish();		/* the driver may still hold on to it */
		share_free(&s->shared);
	}
#endif
}

#ifdef SODIOID_SHARE
#define TRIES 2

/* How often it was tried and never came to an end: a byte in the file for each */
static int tries(void)
{
	char b[TRIES];
	int fd = open(P.guard, O_RDONLY | O_CLOEXEC), n;

	if (fd < 0)
		return 0;
	n = (int)read(fd, b, sizeof(b));
	close(fd);
	return n < 0 ? 0 : n;
}

/* A file that exists while something new is tried: still there at the next
 * start, it took the app down. Or someone closed or updated the app just then,
 * so it takes a few of them to give up. */
static void guard(bool on)
{
	if (!on) {
		unlink(P.guard);
	} else {
		int fd = P.tried ? open(P.guard, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;

		if (fd >= 0) {
			if (write(fd, "x", 1) < 0)
				P.ops.log("screen: cannot note that something new is tried");
			fsync(fd);
			close(fd);
		}
	}
	P.tried = !on;
}

/* The slot's buffer in memory that Vulkan can copy from */
static bool slot_shared(struct slot *s, size_t size)
{
	static const uint32_t mark[4] = { 0x12345678, 0x9abcdef0, 0x0f1e2d3c, 0x4b5a6978 };
	size_t room = (size + 65535) & ~(size_t)65535, last = (size - sizeof(mark)) & ~(size_t)15;
	unsigned int mem = 0;
	int fd = -1;

	if (!P.begun)		/* until the first frames are on the screen */
		guard(true);
	P.begun = true;
	if (!share_alloc(&s->shared, room, &fd))
		return false;
	while (glGetError())
		;
	glCreateMemoryObjectsEXT(1, &mem);
	glImportMemoryFdEXT(mem, s->shared.alloc, HANDLE_OPAQUE_FD, fd);
	glGenBuffers(1, &s->pbo);
	glBindBuffer(PIXEL_PACK, s->pbo);
	glBufferStorageMemEXT(PIXEL_PACK, (intptr_t)room, mem, 0);
	/* Is it really the same memory? */
	glBufferSubData(PIXEL_PACK, 0, sizeof(mark), mark);
	glBufferSubData(PIXEL_PACK, (intptr_t)last, sizeof(mark), mark);
	glFinish();
	glBindBuffer(PIXEL_PACK, 0);
	glDeleteMemoryObjectsEXT(1, &mem);
	share_look(&s->shared);
	if (glGetError() || !s->shared.ptr || memcmp(s->shared.ptr, mark, sizeof(mark)) || memcmp((char *)s->shared.ptr + last, mark, sizeof(mark))) {
		say("screen: not kept on the GPU: OpenGL and Vulkan do not see the same memory");
		drop(s);
		return false;
	}
	s->ptr = s->shared.ptr;
	s->size = size;
	P.why[0] = 0;		/* another way may have failed before */
	return true;
}
#endif

/* On the present thread, with the frame finished */
static bool show_shared(struct slot *s)
{
#ifdef SODIOID_SHARE
	static uint32_t w, h;
	static int fine;
	int i;
	void *img;

	if (!P.share || !s->shared.ptr)
		return false;
	if (w != s->w || h != s->h) {
		guard(true);
		fine = 0;
	}
	img = share_copy(&s->shared, s->w, s->h, &i);
	if (img && (!P.sink->wants_pixels || P.sink->wants_pixels(P.sink->ctx, img, i))) {
		share_look(&s->shared);
		s->ptr = s->shared.ptr;
	}
	if (!img || !s->ptr || !P.sink->present_gpu(P.sink->ctx, img, i, s->ptr, s->w, s->h, s->flip, s->fmt)) {
		P.share = false;
		if (!P.why[0])
			say("screen: not kept on the GPU: the picture came out wrong");
		P.ops.log("screen: frames go through the CPU");
	} else if (w != s->w || h != s->h) {
		P.ops.log("screen: frames stay on the GPU");
		w = s->w;
		h = s->h;
	}
	/* The first is certainly on the screen once the second was taken */
	if (!P.tried && (!P.share || ++fine >= 2))
		guard(false);
	P.trying = P.tried ? 0 : now_us();
	return P.share;
#else
	return false;
#endif
}

static void *present_thread(void *unused)
{
	(void)unused;
	pthread_setname_np(pthread_self(), "sodioid-screen");
	hint_thread();
	if (!P.ops.make_current(P.thread_ctx))
		P.ops.log("screen: the second GL context does not work");
	P.since = now_us();
	for (;;) {
		struct slot *s, *next;
		int64_t t0, t1;

		pthread_mutex_lock(&P.lock);
		while (!(s = oldest(0)) && !P.quit) {
#ifdef SODIOID_SHARE
			struct timespec t;

			/* Nothing moves after the first frame: it went well all the same */
			if (P.trying && now_us() - P.trying > 2000000) {
				guard(false);
				P.trying = 0;
			}
			if (P.trying) {
				clock_gettime(CLOCK_REALTIME, &t);
				t.tv_sec++;
				pthread_cond_timedwait(&P.cond, &P.lock, &t);
				continue;
			}
#endif
			pthread_cond_wait(&P.cond, &P.lock);
		}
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
		if (!show_shared(s)) {
#ifdef SODIOID_SHARE
			if (s->shared.ptr) {
				share_look(&s->shared);
				s->ptr = s->shared.ptr;
			}
#endif
			if (s->ptr)
				P.sink->present(P.sink->ctx, (char *)s->ptr + (s->flip ? (size_t)(s->h - 1) * s->w * 4 : 0),
					s->w, s->h, s->flip ? -(int32_t)(s->w * 4) : (int32_t)(s->w * 4), s->fmt);
		}
		P.copied += now_us() - t1;
		P.waited += t1 - t0;
		if (t1 - t0 > P.worst)
			P.worst = t1 - t0;
		hint_frame(s->begin, now_us() - s->begin, s->cpu, t1 - s->queued, P.hz);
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
	P.share = false;
	P.trying = 0;
	P.why[0] = 0;
#ifdef SODIOID_SHARE
	P.tried = true;
	if (ops->share && sink->present_gpu) {
		snprintf(P.guard, sizeof(P.guard), "%s", ops->share);
		P.share = true;
#define F(r, n, a) if (!(*(void **)&gl##n = ops->proc("gl" #n))) P.share = false;
		SHARE_FUNCS
#undef F
		if (!P.share) {
			say("screen: not kept on the GPU: OpenGL cannot share memory");
		} else if (tries() >= TRIES) {
			say("screen: not kept on the GPU: the app ended each time it was tried");
			P.share = false;
		} else {
			guard(true);
			P.share = P.share_up = share_start(say);
			guard(false);
			P.begun = false;
		}
	}
#endif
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
	hint_stop();
	P.on = false;
	if (P.ops.make_current(P.ctx))
		for (int i = 0; i < SLOTS; i++) {
			if (P.s[i].sync)
				glDeleteSync(P.s[i].sync);
			drop(&P.s[i]);
		}
#ifdef SODIOID_SHARE
	if (P.share_up)
		share_stop();
	if (P.share_up && !P.tried)
		guard(false);
	P.share_up = false;
#endif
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
#ifdef SODIOID_SHARE
	if (s->size != size || (s->shared.ptr && !P.share)) {
		drop(s);
		if (P.share && !slot_shared(s, size)) {
			P.share = false;
			guard(false);
		}
	}
#endif
	if (s->size != size) {
		drop(s);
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
	s->queued = now_us();
	s->begin = P.begin ? P.begin : s->queued;
	s->cpu = P.cpu + s->queued - P.last;
	/* The next frame's commands may be in the same batch */
	P.begin = 0;
	P.last = s->queued;
	P.cpu = 0;
	pthread_mutex_lock(&P.lock);
	s->seq = ++P.seq;
	pthread_cond_signal(&P.cond);
	pthread_mutex_unlock(&P.lock);
	return true;
}
