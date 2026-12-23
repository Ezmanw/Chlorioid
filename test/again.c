// SPDX-License-Identifier: GPL-2.0-or-later
/* One system after another in the same process, as in the app: each has a thread of its
 * own for its GPU, uses the same numbers for its contexts and resources, and is cut off
 * in the middle of its work. The next one must find nothing of it, and draw. */
#include "../gpu/gpu_core.c"
#include <assert.h>
#include <GL/gl.h>

static void nothing(void *c, uint32_t f) { G.nr_pending = 0; }
static void nothing_ctx(void *c, uint32_t x, uint32_t r, uint64_t f) { G.nr_pending = 0; }
static void say(void *c, const char *m) { if (getenv("LOUD")) puts(m); }
static int shows;
static void show(void *c, const void *px, uint32_t w, uint32_t h, int32_t stride, uint32_t fmt) { shows++; }

static const struct gpu_sink quiet = { .log = say, .present = show };

static void *guest(void *arg)
{
	long n = (long)arg;
	struct virgl_renderer_resource_create_args a = { .handle = 5, .target = 2, .format = 1, .bind = 2,
		.width = 64 + 64 * (n & 1), .height = 64, .depth = 1, .array_size = 1 };
	struct virgl_renderer_resource_info info;
	uint32_t sub[] = { 1u << 16 | 28, 1, 1u << 16 | 29, 1 };	/* a sub-context, and into it */
	struct pollfd p[GPU_MAX_CTX + 4];
	uint32_t w = 0, h = 0;
	int ms, k;
	bool busy;

	memset(&G, 0, sizeof(G));
	G.sink = &quiet;
	G.fence_fd = -1;
	assert((G.virgl = virgl_start()));
	if (virgl_renderer_context_create_with_flags(1, VIRTIO_GPU_CAPSET_VIRGL2, 4, "virg"))
		return "no context";
	ctx_track(1, true, false);
	if (!virgl_renderer_resource_get_info(5, &info))
		return "the resource of the one before is still there";
	if (virgl_renderer_resource_create(&a, NULL, 0))
		return "no resource";
	virgl_renderer_ctx_attach_resource(1, 5);
	if (virgl_renderer_submit_cmd(sub, 1, 4))
		return "commands refused";
	virgl_renderer_force_ctx_0();
	if (virgl_renderer_resource_get_info(5, &info) || info.width != a.width || !info.tex_id)
		return "a wrong resource";
	k = shows;
	if (!present_queue(info.tex_id, info.width, info.height, false, false, 67, &busy))
		return "no picture";
	virgl_renderer_force_ctx_0();
	for (int i = 0; i < 400 && shows == k; i++)
		usleep(5000);
	if (shows == k)
		return "the picture never came";
	G.nr_pending = 0;
	assert(!virgl_renderer_create_fence(1, 1));
	for (int i = 0; i < 100 && (G.nr_pending = !i ? 1 : G.nr_pending); i++) {
		int m = fence_fds(p, &ms);

		poll(p, m, ms);
		virgl_poll();
	}
	if (G.nr_pending)
		return "a fence never came";
	G.nr_pending = 0;
	assert(!virgl_renderer_create_fence(2, 1));	/* cut off */
	(void)w; (void)h;
	virgl_end();
	return NULL;
}

int main(void)
{
	(void)gpu_listen("/dev/null/x");
	gpu_dir[0] = 0;
	virgl_cbs.write_fence = nothing;
	virgl_cbs.write_context_fence = nothing_ctx;
	for (long i = 0; i < 6; i++) {
		pthread_t t;
		void *why;

		pthread_create(&t, NULL, guest, (void *)i);
		pthread_join(t, &why);
		printf("system %ld: %s\n", i + 1, why ? (char *)why : "ok");
		fflush(stdout);
		if (why)
			return 1;
	}
	puts("all ok");
	return 0;
}
