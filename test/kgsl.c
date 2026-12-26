/*
 * Programs with the phone's GPU, on the pretend one (fake-kgsl.c): what
 * gpu_check.c does not do, that is, many at once, badly behaved, and killed.
 * Is the first program of the guest; runs gpu_check too.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-heap.h>
#include <linux/sync_file.h>
#include "../gpu/third_party/kgsl/msm_kgsl.h"

static int bad;
#define T(x, ...) do { int ok_ = !!(x); printf("%s ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); if (!ok_) printf(" (%s)", strerror(errno)); puts(""); fflush(stdout); bad += !ok_; } while (0)

static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static uint32_t odd(uint32_t v) { return !__builtin_parity(v); }

struct bo { uint32_t id; uint64_t va; size_t size; volatile uint32_t *p; };

static int bo_new(int g, struct bo *b, size_t size)
{
	struct kgsl_gpumem_alloc_id a = { .size = size };

	if (ioctl(g, IOCTL_KGSL_GPUMEM_ALLOC_ID, &a))
		return -1;
	b->id = a.id; b->va = a.gpuaddr; b->size = a.mmapsize;
	b->p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, g, (off_t)a.id << 12);
	return b->p == MAP_FAILED ? -1 : 0;
}

static void bo_end(int g, struct bo *b)
{
	munmap((void *)b->p, b->size);
	ioctl(g, IOCTL_KGSL_GPUMEM_FREE_ID, &(struct kgsl_gpumem_free_id){ .id = b->id });
}

static uint32_t ctx_new(int g)
{
	struct kgsl_drawctxt_create c = { 0 };

	return ioctl(g, IOCTL_KGSL_DRAWCTXT_CREATE, &c) ? 0 : c.drawctxt_id;
}

/* GPU: *to = v, after the fences; its timestamp, or 0 */
static uint32_t put(int g, uint32_t ctx, struct bo *cmd, int slot, uint64_t to, uint32_t v, const int *fences, int n)
{
	uint32_t *p = (uint32_t *)cmd->p + slot * 16;
	struct kgsl_command_object o = { .gpuaddr = cmd->va + slot * 64, .size = 16, .flags = KGSL_CMDLIST_IB, .id = cmd->id };
	struct kgsl_cmd_syncpoint_fence f[8];
	struct kgsl_command_syncpoint s[8];
	struct kgsl_gpu_command c = { .flags = KGSL_CMDBATCH_SUBMIT_IB_LIST, .cmdlist = (uintptr_t)&o, .cmdsize = sizeof(o), .numcmds = 1,
		.synclist = (uintptr_t)s, .syncsize = sizeof(s[0]), .numsyncs = n, .context_id = ctx };

	p[0] = 0x70000003u | odd(3) << 15 | 0x3d << 16 | odd(0x3d) << 23;
	p[1] = to; p[2] = to >> 32; p[3] = v;
	for (int i = 0; i < n; i++) {
		f[i].fd = fences[i];
		s[i] = (struct kgsl_command_syncpoint){ .priv = (uintptr_t)&f[i], .size = sizeof(f[i]), .type = KGSL_CMD_SYNCPOINT_TYPE_FENCE };
	}
	__sync_synchronize();
	return ioctl(g, IOCTL_KGSL_GPU_COMMAND, &c) ? 0 : c.timestamp;
}

static int fence(int g, uint32_t ctx, uint32_t ts)
{
	int fd = -1;
	struct kgsl_timestamp_event e = { .type = KGSL_TIMESTAMP_EVENT_FENCE, .timestamp = ts, .context_id = ctx, .priv = &fd, .len = sizeof(fd) };

	return ioctl(g, IOCTL_KGSL_TIMESTAMP_EVENT, &e) ? -1 : fd;
}

static int wait_ts(int g, uint32_t ctx, uint32_t ts, unsigned int timeout)
{
	struct kgsl_device_waittimestamp_ctxtid w = { .context_id = ctx, .timestamp = ts, .timeout = timeout };
	int r;

	do
		r = ioctl(g, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &w);
	while (r && errno == EINTR);
	return r;
}

static int one_gpu;
static volatile int wrong;

static void *worker(void *arg)
{
	int me = (int)(long)arg, g = me & 1 ? one_gpu : open("/dev/kgsl-3d0", O_RDWR);
	uint32_t c = ctx_new(g);
	struct bo cmd;

	if (!c || bo_new(g, &cmd, 4096)) {
		wrong++;
		return NULL;
	}
	for (int i = 0; i < 60; i++) {
		struct bo b;
		uint32_t ts, v = me << 16 | i;
		size_t n = (1 + (i * 37 + me) % 300) * 4096;

		if (bo_new(g, &b, n)) { wrong++; break; }
		/* the first and the last page of it, at once */
		b.p[0] = v;
		b.p[n / 4 - 1] = ~v;
		ts = put(g, c, &cmd, i % 64, b.va + n - 8, v, NULL, 0);
		if (!ts || wait_ts(g, c, ts, 5000) || b.p[n / 4 - 2] != v || b.p[0] != v || b.p[n / 4 - 1] != ~v)
			wrong++;
		bo_end(g, &b);
	}
	bo_end(g, &cmd);
	ioctl(g, IOCTL_KGSL_DRAWCTXT_DESTROY, &(struct kgsl_drawctxt_destroy){ .drawctxt_id = c });
	if (g != one_gpu)
		close(g);
	return NULL;
}

static void run(const char *p)
{
	int st;
	pid_t c = fork();

	if (!c) { execl(p, p, NULL); _exit(9); }
	waitpid(c, &st, 0);
	T(!st, "%s", p);
}

int main(void)
{
	struct bo cmd, out, big;
	uint32_t a, b, ts;
	int g, st, f1, f2, heap;
	double t;
	pid_t c;

	if (getpid() == 1) {
		mount("dev", "/dev", "devtmpfs", 0, NULL);
		mount("proc", "/proc", "proc", 0, NULL);
	}
	run("/gpu_check");
	g = one_gpu = open("/dev/kgsl-3d0", O_RDWR);
	a = ctx_new(g); b = ctx_new(g);
	T(a && b && !bo_new(g, &cmd, 8192) && !bo_new(g, &out, 65536), "two contexts and memory");

	/* fences: the work of one after that of the other */
	ts = 0;
	for (int i = 0; i < 20; i++)
		ts = put(g, a, &cmd, i, out.va, 100 + i, NULL, 0);
	/* of work that comes later */
	f1 = fence(g, a, ts + 1);
	T(f1 >= 0 && !poll(&(struct pollfd){ .fd = f1, .events = POLLIN }, 1, 0), "a fence that is not there yet");
	ts = put(g, a, &cmd, 20, out.va, 119, NULL, 0);
	ts = put(g, b, &cmd, 30, out.va + 4, 7, &f1, 1);
	f2 = fence(g, b, ts);
	struct sync_merge_data m = { .name = "both", .fd2 = f2 };
	T(!ioctl(f1, SYNC_IOC_MERGE, &m), "two fences in one");
	ts = put(g, a, &cmd, 31, out.va + 8, 8, &m.fence, 1);
	T(ts && !wait_ts(g, a, ts, 5000) && out.p[0] == 119 && out.p[1] == 7 && out.p[2] == 8, "work waits for other work");
	T(poll(&(struct pollfd){ .fd = m.fence, .events = POLLIN }, 1, 1000) == 1, "and its fences are done");
	close(f1); close(f2); close(m.fence);
	t = ms();
	T(wait_ts(g, a, ts + 5, 50) && errno == ETIMEDOUT && ms() - t >= 45, "waiting gives up in time (%.0f ms)", ms() - t);
	t = ms();
	for (int i = 0; i < 200; i++)
		wait_ts(g, a, put(g, a, &cmd, 0, out.va, i, NULL, 0), 1000);
	printf("     %.0f us there and back\n", (ms() - t) * 1000 / 200);

	/* what must not work */
	T(munmap((char *)out.p + 4096, 4096) && errno == EINVAL && out.p[2] == 8, "not in pieces");
	T(mmap(NULL, 4096, PROT_READ, MAP_SHARED, g, (off_t)out.id << 12) == MAP_FAILED, "not a part");
	T(mmap(NULL, out.size, PROT_READ | PROT_WRITE, MAP_PRIVATE, g, (off_t)out.id << 12) == MAP_FAILED, "not a copy");
	st = open("/dev/null", O_WRONLY);
	int p[2];
	T(!pipe(p) && write(p[1], (void *)out.p, 64) < 0 && errno == EFAULT, "the kernel says so when it cannot reach it");
	st = open("/dev/kgsl-3d0", O_RDWR);
	T(ioctl(st, IOCTL_KGSL_GPUMEM_FREE_ID, &(struct kgsl_gpumem_free_id){ .id = out.id }) && out.p[2] == 8, "nobody frees another's");
	close(st);

	/* big, and gone at the right time */
	T(!bo_new(g, &big, 64 << 20), "64 MB");
	t = ms();
	memset((void *)big.p, 0x5a, big.size);
	T(big.p[(64 << 18) - 1] == 0x5a5a5a5a, "all of it (%.0f ms to fill)", ms() - t);
	c = fork();
	if (!c) {
		volatile uint32_t *q = big.p;
		signal(SIGSEGV, SIG_DFL);
		(void)*q;	/* a copy does not have it */
		_exit(0);
	}
	waitpid(c, &st, 0);
	T(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && big.p[5] == 0x5a5a5a5a, "a copy of the program does not have it, the program does");
	bo_end(g, &big);
	c = fork();
	if (!c) { volatile uint32_t *q = big.p; (void)*q; _exit(0); }
	waitpid(c, &st, 0);
	T(WIFSIGNALED(st), "gone when it is gone");

	/* memory to share: by file, with another program */
	heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	struct dma_heap_allocation_data h = { .len = 1 << 20, .fd_flags = O_RDWR };
	T(!ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &h), "memory to share");
	struct kgsl_gpuobj_import_dma_buf d = { .fd = h.fd };
	struct kgsl_gpuobj_import im = { .priv = (uintptr_t)&d, .priv_len = sizeof(d), .type = KGSL_USER_MEM_TYPE_DMABUF };
	struct kgsl_gpuobj_info in = { 0 };
	T(!ioctl(g, IOCTL_KGSL_GPUOBJ_IMPORT, &im), "for the GPU");
	in.id = im.id;
	T(!ioctl(g, IOCTL_KGSL_GPUOBJ_INFO, &in) && in.size == 1 << 20, "its place");
	c = fork();
	if (!c) {
		volatile uint32_t *q = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, h.fd, 0);
		int gg = open("/dev/kgsl-3d0", O_RDWR);
		uint32_t cc = ctx_new(gg);
		struct bo k;

		if (q == MAP_FAILED || bo_new(gg, &k, 4096)) _exit(1);
		wait_ts(gg, cc, put(gg, cc, &k, 0, in.gpuaddr + 4000, 4242, NULL, 0), 5000);
		_exit(q[1000] == 4242 ? 0 : 2);
	}
	waitpid(c, &st, 0);
	T(!st, "another program and its GPU work see the same");
	volatile uint32_t *q = mmap(NULL, 1 << 20, PROT_READ, MAP_SHARED, h.fd, 0);
	T(q != MAP_FAILED && q[1000] == 4242, "and so do we");
	munmap((void *)q, 1 << 20);
	close(h.fd);

	/* more mappings than the host allows: it starts over, and this has to come back whole */
	T(!bo_new(g, &big, 8 << 20), "8 MB");
	for (size_t i = 0; i < big.size / 4; i += 1024)
		big.p[i] = i;
	size_t pages = 72000;
	char *m1 = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < pages; i += 2) m1[i * 4096] = 1;
	for (size_t i = 1; i < pages; i += 2) m1[i * 4096] = 1;
	st = 0;
	for (size_t i = 0; i < big.size / 4; i += 1024)
		st += big.p[i] != i;
	for (size_t i = 0; i < pages; i++) st += m1[i * 4096] != 1;
	T(!st, "after too many mappings: %d wrong", st);
	munmap(m1, pages * 4096);
	bo_end(g, &big);

	/* many at once */
	pthread_t th[6];
	t = ms();
	for (long i = 0; i < 6; i++)
		pthread_create(&th[i], NULL, worker, (void *)i);
	for (int i = 0; i < 6; i++)
		pthread_join(th[i], NULL);
	T(!wrong, "six threads, 360 buffers: %d wrong (%.0f ms)", wrong, ms() - t);

	/* killed in the middle of it, with work and fences on their way */
	for (int k = 0; k < 8; k++) {
		c = fork();
		if (!c) {
			int gg = open("/dev/kgsl-3d0", O_RDWR);
			uint32_t cc = ctx_new(gg);
			struct bo x, o2;

			bo_new(gg, &x, 4096); bo_new(gg, &o2, 1 << 20);
			for (int i = 0;; i++)
				fence(gg, cc, put(gg, cc, &x, i % 64, o2.va, i, NULL, 0));
		}
		usleep(20000 + k * 7000);
		kill(c, SIGKILL);
		waitpid(c, &st, 0);
	}
	usleep(200000);
	T(!wait_ts(g, a, put(g, a, &cmd, 0, out.va, 77, NULL, 0), 5000) && out.p[0] == 77, "still well after eight were killed");
	bo_end(g, &cmd);
	bo_end(g, &out);
	close(g);
	printf("KGSL %d wrong\n", bad);
	fflush(stdout);
	if (getpid() == 1) {
		sync();
		reboot(RB_POWER_OFF);
	}
	return bad;
}
