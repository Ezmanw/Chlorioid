// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test harness: serve the virtio-gpu device and save the scanout to
 * <dir>/frame.ppm on each flush (the latest frame wins).
 * Usage: sodioid-gpu <socket> <width> <height> <outdir>
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gpu_core.h"
#include "standard-headers/linux/virtio_gpu.h"

static const char *outdir;
static unsigned long frames;

static void present(void *ctx, const void *pixels, uint32_t w, uint32_t h,
		    int32_t stride, uint32_t fmt)
{
	char path[512], tmp[520];
	const unsigned char *p = pixels;
	FILE *f;
	uint32_t x, y;

	frames++;
	snprintf(path, sizeof(path), "%s/frame.ppm", outdir);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			const unsigned char *px = p + (ptrdiff_t)y * stride + x * 4;
			unsigned char rgb[3];

			/* B8G8R8X8/A8 (Linux fbdev default) vs R8G8B8X8/A8 */
			if (fmt == VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM ||
			    fmt == VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM) {
				rgb[0] = px[0]; rgb[1] = px[1]; rgb[2] = px[2];
			} else {
				rgb[0] = px[2]; rgb[1] = px[1]; rgb[2] = px[0];
			}
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	rename(tmp, path);
	{	/* FRAME_EVERY=N also keeps every Nth frame */
		const char *n = getenv("FRAME_EVERY");

		if (n && atoi(n) > 0 && frames % atoi(n) == 0) {
			snprintf(tmp, sizeof(tmp), "%s/f%05lu.ppm", outdir, frames);
			link(path, tmp);
		}
	}
	if (frames == 1 || frames % 50 == 0)
		fprintf(stderr, "sodioid-gpu: frame %lu (%ux%u fmt %u)\n", frames, w, h, fmt);
}

int main(int argc, char **argv)
{
	struct gpu_sink sink = { .present = present };
	int fd;

	if (argc != 5) {
		fprintf(stderr, "usage: %s <socket> <width> <height> <outdir>\n", argv[0]);
		return 2;
	}
	outdir = argv[4];
	fd = gpu_listen(argv[1]);
	if (fd < 0) {
		fprintf(stderr, "listen %s: %s\n", argv[1], strerror(-fd));
		return 1;
	}
	return gpu_serve(fd, atoi(argv[2]), atoi(argv[3]), &sink) ? 1 : 0;
}
