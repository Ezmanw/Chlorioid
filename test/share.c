// SPDX-License-Identifier: GPL-2.0-or-later
/* Frames that stay on the GPU, on a PC: Mesa's Zink and gpu_share.c on the same
 * Vulkan driver. Every pixel of every frame is compared. See share.sh */
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gpu_present.h"

typedef void *(*gpa_t)(const char *);
static gpa_t gpa;
static void *dpy, *cfg, *root;
static void *(*create)(void *, void *, void *, const int *);
static unsigned (*make)(void *, void *, void *, void *), (*destroy)(void *, void *);

static void *new_ctx(void) { return create(dpy, cfg, root, (int[]){ 0x3098, 4, 0x30FB, 3, 0x30FD, 1, 0x3038 }); }
static void free_ctx(void *c) { destroy(dpy, c); }
static bool current(void *c) { return make(dpy, NULL, NULL, c); }
static char said[8192];
static void say(const char *m) { printf("  %s\n", m); strncat(said, m, sizeof(said) - strlen(said) - 1); }

static uint32_t *want, W, H, shown, by_gpu, wrong, refuse_from = ~0u;
static uint32_t colour(uint32_t f, uint32_t x, uint32_t y) { return (x * 2654435761u) ^ (y * 40503u + f * 97u) * 65599u; }

static void check(const uint32_t *p)
{
	uint32_t f = p[0] ^ colour(0, 0, 0), bad = 0;

	for (uint32_t k = 0; k < 40; k++)	/* which frame is it? */
		if (p[0] == colour(k, 0, 0))
			f = k;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++)
			bad += p[(size_t)y * W + x] != colour(f, x, y);
	wrong += bad;
	shown++;
}

static void present(void *c, const void *p, uint32_t w, uint32_t h, int32_t stride, uint32_t fmt)
{
	check(stride < 0 ? (const uint32_t *)((const char *)p + (ptrdiff_t)(h - 1) * stride) : p);
}

static bool present_gpu(void *c, void *img, int i, const void *px, uint32_t w, uint32_t h, bool flip, uint32_t fmt)
{
	if (shown >= refuse_from)
		return false;
	if (memcmp(img, px, (size_t)w * h * 4))
		wrong++;
	check(img);
	by_gpu++;
	return true;
}
static const struct gpu_sink sink = { .present = present, .present_gpu = present_gpu };

static bool still, still_tried, still_done;	/* one frame, and then nothing moves */

static bool run(const char *name, const char *guard, bool expect_gpu)
{
	static const uint32_t sizes[][2] = { { 1224, 2992 }, { 1224, 1496 }, { 2560, 1600 }, { 1001, 777 }, { 64, 64 } };
	void (*GenTextures)(int, unsigned *) = gpa("glGenTextures"), (*BindTexture)(unsigned, unsigned) = gpa("glBindTexture");
	void (*DeleteTextures)(int, const unsigned *) = gpa("glDeleteTextures");
	void (*TexStorage2D)(unsigned, int, unsigned, int, int) = gpa("glTexStorage2D");
	void (*TexSubImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *) = gpa("glTexSubImage2D");
	void (*Flush)(void) = gpa("glFlush");
	struct present_ops ops = { gpa, new_ctx, free_ctx, current, say, guard };
	uint32_t before = by_gpu, bad = wrong, total = shown;

	printf("%s\n", name);
	said[0] = 0;
	if (!present_start(&ops, &sink))
		return false;
	for (int s = 0; s < (still ? 1 : 5); s++) {
		unsigned tex;
		uint32_t start = shown;

		W = sizes[s][0];
		H = sizes[s][1];
		current(root);
		GenTextures(1, &tex);
		BindTexture(0xDE1, tex);
		TexStorage2D(0xDE1, 1, 0x8058, W, H);
		want = realloc(want, (size_t)W * H * 4);
		for (uint32_t f = 0; f < (still ? 1 : 8); f++) {
			bool busy;

			for (uint32_t y = 0; y < H; y++)
				for (uint32_t x = 0; x < W; x++)
					want[(size_t)y * W + x] = colour(f, x, y);
			current(root);
			BindTexture(0xDE1, tex);
			TexSubImage2D(0xDE1, 0, 0, 0, W, H, 0x1908, 0x1401, want);
			Flush();
			while (!present_queue(tex, W, H, false, f & 1, 67, &busy)) {
				struct pollfd p = { present_fd(), POLLIN, 0 };

				if (!busy) {
					printf("FAILED: not queued\n");
					return false;
				}
				poll(&p, 1, 1000);
				present_ack();
			}
		}
		for (int i = 0; i < 3000 && shown == start; i++)
			usleep(1000);
		still_tried = still && !access(guard, F_OK);
		usleep(getenv("SLOW") ? 3000000 : 200000);
		if (still) {
			usleep(3500000);
			still_done = access(guard, F_OK);
		}
		printf("  %ux%u: %u frames shown\n", W, H, shown - start);
		current(root);
		DeleteTextures(1, &tex);
		if (shown == start)
			return false;
	}
	current(NULL);
	present_stop();
	current(root);
	printf("  %u shown, %u of them from the GPU, %u wrong pixels: %s\n", shown - total, by_gpu - before, wrong - bad,
	       wrong == bad && (by_gpu != before) == expect_gpu ? "ok" : "FAILED");
	return wrong == bad && (by_gpu != before) == expect_gpu;
}

int main(int argc, char **argv)
{
	void *h = dlopen("libEGL.so.1", RTLD_NOW);
	const char *guard = argv[1];
	int n;
	bool ok;

	gpa = (gpa_t)dlsym(h, "eglGetProcAddress");
	create = dlsym(h, "eglCreateContext");
	make = dlsym(h, "eglMakeCurrent");
	destroy = dlsym(h, "eglDestroyContext");
	dpy = ((void *(*)(unsigned, void *, void *))dlsym(h, "eglGetPlatformDisplay"))(0x31DD, NULL, NULL);
	((unsigned (*)(void *, int *, int *))dlsym(h, "eglInitialize"))(dpy, &n, &n);
	((unsigned (*)(unsigned))dlsym(h, "eglBindAPI"))(0x30A2);
	((unsigned (*)(void *, const int *, void **, int, int *))dlsym(h, "eglChooseConfig"))(dpy, (int[]){ 0x3040, 8, 0x3033, 1, 0x3038 }, &cfg, 1, &n);
	root = create(dpy, cfg, NULL, (int[]){ 0x3098, 4, 0x30FB, 3, 0x30FD, 1, 0x3038 });
	if (!root || !current(root)) {
		printf("no OpenGL\n");
		return 1;
	}
	printf("%s\n", ((const char *(*)(unsigned))gpa("glGetString"))(0x1F01));
	unlink(guard);
	ok = run("on the GPU", guard, true) && !strstr(said, "through the CPU") && access(guard, F_OK);
	ok = run("again, as for the next Linux", guard, true) && ok;
	refuse_from = shown + 3;
	ok = run("the phone refuses after 3 frames", guard, true) && strstr(said, "through the CPU") && access(guard, F_OK) && ok;
	refuse_from = ~0u;
	for (int i = 0; i < 4; i++) {
		int fd = open(guard, O_CREAT | O_WRONLY | O_TRUNC, 0600);

		n = (int)write(fd, "xxx", (size_t)i);
		close(fd);
		ok = n == i && run(i < 3 ? "the app was closed then, but not often" : "it takes the app down each time", guard, i < 3) &&
		     !strstr(said, "each time") == (i < 3) && !access(guard, F_OK) == (i == 3) && ok;
	}
	unlink(guard);
	still = true;
	ok = run("one frame only", guard, true) && still_tried && still_done && ok;
	still = false;
	unlink(guard);
	ok = run("turned off", NULL, false) && ok;
	printf(ok ? "all ok\n" : "FAILED\n");
	return !ok;
}
