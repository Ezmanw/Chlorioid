// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Can Linux programs have the phone's Adreno GPU to themselves? Tries on a real
 * phone each step that it takes, in the same places: this program is what the
 * kernel is, a child of the app that opens the GPU and asks it for things; its
 * own child is what each Linux program is, and only gets the open file.
 * A line for each: "ok" or "no", a tab, what, and maybe a tab and more.
 * -DFAKE: a GPU that is none, to test this program.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-heap.h>
#include "third_party/kgsl/msm_kgsl.h"

#define PAGE 4096
#define SIZE (16 * PAGE)

static int bad;

static bool say(bool ok, const char *what, const char *more, ...)
{
	int e = errno;
	va_list a;

	printf("%s\t%s", ok ? "ok" : "no", what);
	if (more) {
		putchar('\t');
		va_start(a, more);
		vprintf(more, a);
		va_end(a);
	} else if (!ok) {
		printf("\t%s", strerror(e));
	}
	putchar('\n');
	fflush(stdout);
	bad += !ok;
	return ok;
}

static uint32_t odd(uint32_t v)
{
	return !__builtin_parity(v);
}

/* GPU: write a number to memory */
static int write_cmd(uint32_t *p, uint64_t to, uint32_t v)
{
	enum { CP_MEM_WRITE = 0x3d, CP_WAIT_MEM_WRITES = 0x12 };

	p[0] = 0x70000000u | 3 | odd(3) << 15 | CP_MEM_WRITE << 16 | odd(CP_MEM_WRITE) << 23;
	p[1] = (uint32_t)to;
	p[2] = (uint32_t)(to >> 32);
	p[3] = v;
	p[4] = 0x70000000u | 0 | odd(0) << 15 | CP_WAIT_MEM_WRITES << 16 | odd(CP_WAIT_MEM_WRITES) << 23;
	return 5 * 4;
}

#ifdef FAKE
#define FAKE_VA 0x500000000ull
static unsigned int fake_next = 16, fake_ts;

static int fake_open(const char *path)
{
	int fd = memfd_create("gpu", 0);

	(void)path;
	return ftruncate(fd, 1 << 24) ? -1 : fd;
}

static int fake_ioctl(int fd, unsigned long rq, void *arg)
{
	if (rq == IOCTL_KGSL_DEVICE_GETPROPERTY) {
		struct kgsl_device_getproperty *g = arg;

		memset(g->value, 0, g->sizebytes);
		if (g->type == KGSL_PROP_DEVICE_INFO)
			((struct kgsl_devinfo *)g->value)->chip_id = 0x44050000;
	} else if (rq == IOCTL_KGSL_GPUMEM_ALLOC_ID) {
		struct kgsl_gpumem_alloc_id *a = arg;

		a->id = fake_next;
		a->mmapsize = a->size;
		a->gpuaddr = FAKE_VA + ((uint64_t)a->id << 12);
		fake_next += a->size / PAGE;
	} else if (rq == IOCTL_KGSL_GPU_COMMAND) {
		struct kgsl_gpu_command *c = arg;
		struct kgsl_command_object *o = (void *)(uintptr_t)c->cmdlist;
		uint32_t p[4];

		if (pread(fd, p, 16, o->gpuaddr - FAKE_VA) != 16 ||
		    pwrite(fd, &p[3], 4, (p[1] | (uint64_t)p[2] << 32) - FAKE_VA) != 4)
			return -1;
		c->timestamp = ++fake_ts;
	} else if (rq == IOCTL_KGSL_TIMESTAMP_EVENT) {
		struct kgsl_timestamp_event *e = arg;
		int p[2];

		if (pipe(p))
			return -1;
		close(p[1]);
		*(int *)e->priv = p[0];
	} else if (rq == DMA_HEAP_IOCTL_ALLOC) {
		struct dma_heap_allocation_data *a = arg;

		a->fd = memfd_create("heap", 0);
		return ftruncate(a->fd, a->len);
	}
	return 0;
}
#define open(p, f) fake_open(p)
#define ioctl fake_ioctl
#endif

static int again(int fd, unsigned long rq, void *arg)
{
	int r;

	do
		r = ioctl(fd, rq, arg);
	while (r < 0 && (errno == EINTR || errno == EAGAIN));
	return r;
}

static bool pass(int sock, int fd)
{
	union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr h; } u;
	char c = 0;
	struct iovec v = { &c, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof(u.b) };

	memset(&u, 0, sizeof(u));
	u.h.cmsg_level = SOL_SOCKET;
	u.h.cmsg_type = SCM_RIGHTS;
	u.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&u.h), &fd, sizeof(int));
	return sendmsg(sock, &m, 0) == 1;
}

static int take(int sock)
{
	union { char b[CMSG_SPACE(sizeof(int) * 16)]; struct cmsghdr h; } u;
	char c[4096];
	struct iovec v = { c, sizeof(c) };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof(u.b) };
	int fd = -1;

	if (recvmsg(sock, &m, 0) <= 0 || !CMSG_FIRSTHDR(&m) || CMSG_FIRSTHDR(&m)->cmsg_type != SCM_RIGHTS)
		return -1;
	memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(int));
	return fd;
}

struct job {
	uint64_t offset;
	uint32_t find, leave;
};

/* What a Linux program is: maps what it is given, at a place it does not choose */
static void program(int sock)
{
	for (;;) {
		int fd = take(sock), e = 0;
		struct job j;
		uint32_t *p;

		if (fd < 0 || read(sock, &j, sizeof(j)) != sizeof(j))
			_exit(0);
		p = mmap((void *)0x7000000000, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_POPULATE, fd, (off_t)j.offset);
		if (p == MAP_FAILED) {
			e = errno;
		} else {
			if (p[0] != j.find)
				e = -1;
			p[1] = j.leave;
			__sync_synchronize();
			munmap(p, SIZE);
		}
		close(fd);
		if (write(sock, &e, sizeof(e)) != sizeof(e))
			_exit(1);
	}
}

static bool in_program(int sock, int fd, uint64_t offset, volatile uint32_t *ours, const char *what)
{
	struct job j = { offset, 0x600d0001, 0x600d0002 };
	int e = -1;

	ours[0] = j.find;
	ours[1] = 0;
	__sync_synchronize();
	if (!pass(sock, fd) || write(sock, &j, sizeof(j)) != sizeof(j) || read(sock, &e, sizeof(e)) != sizeof(e))
		return say(false, what, "the program died");
	errno = e;
	if (e > 0)
		return say(false, what, NULL);
	return say(!e && ours[1] == j.leave, what, e || ours[1] != j.leave ? "it sees other memory" : "same memory");
}

static bool alloc(int gpu, struct kgsl_gpumem_alloc_id *a)
{
	memset(a, 0, sizeof(*a));
	a->size = SIZE;
	a->flags = KGSL_CACHEMODE_WRITECOMBINE << KGSL_CACHEMODE_SHIFT;
	return !again(gpu, IOCTL_KGSL_GPUMEM_ALLOC_ID, a);
}

/* 0: did it; else errno, or -1 when it took too long */
static int submit(int gpu, unsigned int ctx, struct kgsl_gpumem_alloc_id *cmd, int len)
{
	struct kgsl_command_object ib = { .gpuaddr = cmd->gpuaddr, .size = len, .flags = KGSL_CMDLIST_IB, .id = cmd->id };
	struct kgsl_gpu_command c = {
		.flags = KGSL_CMDBATCH_SUBMIT_IB_LIST, .cmdlist = (uintptr_t)&ib, .cmdsize = sizeof(ib), .numcmds = 1, .context_id = ctx,
	};
	int fence = -1, r;
	struct kgsl_timestamp_event e = { .type = KGSL_TIMESTAMP_EVENT_FENCE, .context_id = ctx, .priv = &fence, .len = sizeof(fence) };
	struct pollfd p;

	if (again(gpu, IOCTL_KGSL_GPU_COMMAND, &c))
		return errno;
	e.timestamp = c.timestamp;
	if (again(gpu, IOCTL_KGSL_TIMESTAMP_EVENT, &e))
		return errno;
	p = (struct pollfd){ .fd = fence, .events = POLLIN };
	r = poll(&p, 1, 2000);
	close(fence);
	return r > 0 ? 0 : r ? errno : -1;
}

static double now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void draws(int gpu)
{
	struct kgsl_drawctxt_create ctx = { .flags = KGSL_CONTEXT_SAVE_GMEM | KGSL_CONTEXT_NO_GMEM_ALLOC | KGSL_CONTEXT_PREAMBLE };
	struct kgsl_drawctxt_destroy end;
	struct kgsl_gpumem_alloc_id cmd, out;
	volatile uint32_t *c, *o;
	double t;
	int r = 0, n = 0;

	if (!say(!again(gpu, IOCTL_KGSL_DRAWCTXT_CREATE, &ctx), "The GPU takes work from us", NULL))
		return;
	if (alloc(gpu, &cmd) && alloc(gpu, &out)) {
		c = mmap(NULL, cmd.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)cmd.id << 12);
		o = mmap(NULL, out.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)out.id << 12);
		if (c != MAP_FAILED && o != MAP_FAILED) {
			t = now_us();
			for (n = 0; n < 100 && !r; n++) {
				int len = write_cmd((uint32_t *)c, out.gpuaddr, 0x600d1000 + n);

				__sync_synchronize();
				r = submit(gpu, ctx.drawctxt_id, &cmd, len);
				if (!r && o[0] != 0x600d1000u + n)
					r = -2;
			}
			t = now_us() - t;
			errno = r;
			if (r < 0)
				say(false, "The GPU does the work", r == -1 ? "it never finished" : "but the result is wrong");
			else if (r)
				say(false, "The GPU does the work", NULL);
			else
				say(true, "The GPU does the work", "%.0f \302\265s there and back", t / n);
		} else {
			say(false, "Memory for commands", NULL);
		}
	} else {
		say(false, "Memory for commands", NULL);
	}
	end.drawctxt_id = ctx.drawctxt_id;
	again(gpu, IOCTL_KGSL_DRAWCTXT_DESTROY, &end);
}

static bool import(int gpu, int fd, const char *what)
{
	struct kgsl_gpuobj_import_dma_buf d = { .fd = fd };
	struct kgsl_gpuobj_import i = { .priv = (uintptr_t)&d, .priv_len = sizeof(d), .type = KGSL_USER_MEM_TYPE_DMABUF };

	return say(!again(gpu, IOCTL_KGSL_GPUOBJ_IMPORT, &i), what, NULL);
}

#if defined(__ANDROID__) && !defined(FAKE)
#include <android/hardware_buffer.h>

/* The screen's own memory as something Linux can draw into */
static void screen_buffer(int gpu)
{
	AHardwareBuffer_Desc d = {
		.width = 1280, .height = 720, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		/* read by the CPU: or it gets a layout that only the driver knows */
		.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,
	};
	AHardwareBuffer *b = NULL;
	int r = AHardwareBuffer_allocate(&d, &b), s[2], fd = -1;

	if (!say(!r, "A buffer for the screen", r ? "error %d" : NULL, r))
		return;
	AHardwareBuffer_describe(b, &d);
	if (!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s)) {
		if (!AHardwareBuffer_sendHandleToUnixSocket(b, s[0]))
			fd = take(s[1]);
		close(s[0]);
		close(s[1]);
	}
	if (say(fd >= 0, "Its memory as a file", "%u pixels per row", d.stride))
		import(gpu, fd, "The GPU can draw into it");
	if (fd >= 0)
		close(fd);
	AHardwareBuffer_release(b);
}
#else
static void screen_buffer(int gpu) { (void)gpu; }
#endif

int main(void)
{
	struct kgsl_devinfo info = { 0 };
	struct kgsl_device_getproperty g = { .type = KGSL_PROP_DEVICE_INFO, .value = &info, .sizebytes = sizeof(info) };
	struct kgsl_gpumem_alloc_id a;
	struct dma_heap_allocation_data h = { .len = SIZE, .fd_flags = O_RDWR | O_CLOEXEC };
	volatile uint32_t *p;
	int s[2], gpu, heap, r;
	pid_t child;

	signal(SIGPIPE, SIG_IGN);
	alarm(30);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s) || (child = fork()) < 0)
		return 2;
	if (!child) {
		close(s[0]);
		program(s[1]);
	}
	close(s[1]);

	gpu = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
	if (!say(gpu >= 0, "Open the GPU", errno == ENOENT ? "this device has no Adreno GPU" : NULL))
		goto out;
	r = again(gpu, IOCTL_KGSL_DEVICE_GETPROPERTY, &g);
	if (say(!r, "Which one", r ? NULL : "chip %#x", info.chip_id) && alloc(gpu, &a)) {
		p = mmap(NULL, a.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)a.id << 12);
		if (say(p != MAP_FAILED, "GPU memory here", NULL))
			in_program(s[0], gpu, (uint64_t)a.id << 12, p, "GPU memory in a Linux program");
	} else {
		say(false, "GPU memory", NULL);
	}
	draws(gpu);
	heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (say(heap >= 0, "Memory to share between programs", NULL)) {
		if (say(!again(heap, DMA_HEAP_IOCTL_ALLOC, &h), "Get some of it", NULL)) {
			import(gpu, h.fd, "The GPU can use it");
			p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, h.fd, 0);
			if (say(p != MAP_FAILED, "Shared memory here", NULL))
				in_program(s[0], h.fd, 0, p, "Shared memory in a Linux program");
		}
	}
	screen_buffer(gpu);
out:
	close(s[0]);
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	printf("%s\n", bad ? "end\tnot all of it works" : "end\tall of it works");
	return 0;
}
