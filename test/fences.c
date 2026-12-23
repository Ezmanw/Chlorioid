// SPDX-License-Identifier: GPL-2.0-or-later
/* The renderer's fences, waited for as gpu_serve() does: all come, in order, and soon. */
#include "../gpu/gpu_core.c"
#include <assert.h>

static uint64_t got[8], when[8];
static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void took(int i, uint64_t f)
{
	assert(f >= got[i]);
	got[i] = f;
	when[i] = now_ns();
	G.nr_pending = 0;
}
static void on_fence(void *c, uint32_t f) { took(0, f); }
static void on_ctx_fence(void *c, uint32_t ctx, uint32_t ring, uint64_t f) { took(ctx, f); }

static int wait_for(int i, uint64_t f)	/* how often it woke up */
{
	uint64_t end = now_ns() + 5000000000ull;
	int turns = 0;

	while (got[i] < f) {
		struct pollfd p[GPU_MAX_CTX + 4];
		int ms = -1, n;

		assert(now_ns() < end);
		G.nr_pending = 1;
		n = fence_fds(p, &ms);
		poll(p, n, ms);
		virgl_poll();
		turns++;
	}
	return turns;
}

int main(void)
{
	void (*clear)(unsigned) , (*color)(float, float, float, float), (*finish)(void);
	void *(*gpa)(const char *);
	uint64_t t, sum = 0, worst = 0;
	int turns = 0, i, n = 400, venus;

	(void)gpu_listen("/dev/null/x");
	gpu_dir[0] = 0;
	G.fence_fd = -1;
	virgl_cbs.write_fence = on_fence;
	virgl_cbs.write_context_fence = on_ctx_fence;
	assert(virgl_start());
	gpa = dlsym(dlopen(mesa_egl_lib(), RTLD_NOW), "eglGetProcAddress");
	clear = gpa("glClear"); color = gpa("glClearColor"); finish = gpa("glFinish");
	assert(!virgl_renderer_context_create_with_flags(1, VIRTIO_GPU_CAPSET_VIRGL2, 4, "virg"));
	ctx_track(1, true, false);
	venus = !virgl_renderer_context_create_with_flags(2, VIRTIO_GPU_CAPSET_VENUS, 4, "venu");
	if (venus)
		ctx_track(2, true, true);
	for (i = 1; i <= n; i++) {
		virgl_renderer_force_ctx_0();
		color(i / 500.f, 0, 0, 1);
		clear(0x4000);
		t = now_ns();
		assert(!virgl_renderer_create_fence(i, 1));
		turns += wait_for(0, i);
		sum += when[0] - t;
		if (when[0] - t > worst)
			worst = when[0] - t;
		if (i % 10 == 0) {	/* many at once */
			for (int k = 1; k <= 5; k++)
				assert(!virgl_renderer_context_create_fence(1, 0, 0, i * 10 + k));
			wait_for(1, i * 10 + 5);
		}
	}
	printf("%s: %d fences, %.2f ms each, worst %.2f, %.1f wake-ups each\n", G.fence_fd >= 0 ? "signalled" : "polled", n, sum / 1e6 / n, worst / 1e6, (double)turns / n);
	if (venus) {
		for (sum = 0, turns = 0, i = 1; i <= n; i++) {
			t = now_ns();
			assert(!virgl_renderer_context_create_fence(2, 0, 0, i));
			turns += wait_for(2, i);
			sum += when[2] - t;
		}
		printf("Venus: %d fences, %.2f ms each, %.1f wake-ups each\n", n, sum / 1e6 / n, (double)turns / n);
		ctx_track(2, false, false);
		virgl_renderer_context_destroy(2);
	} else
		printf("Venus: no context here\n");
	virgl_renderer_force_ctx_0();
	assert(!virgl_renderer_create_fence(n + 1, 1));
	wait_for(0, n + 1);
	ctx_track(1, false, false);
	virgl_renderer_context_destroy(1);
	present_stop();
	virgl_renderer_cleanup(&G);
	(void)finish;
	puts("ok");
	return 0;
}
