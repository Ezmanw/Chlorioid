// SPDX-License-Identifier: GPL-2.0-or-later
/* In the guest, as root: fills pictures as desktops do, and says what a page of
 * them costs and how many in a row are neighbours in memory (one mapping each) */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define N 3600	/* pages: a phone's screen */
static double us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }

static void one(const char *what, int shared)
{
	int fd = shared ? memfd_create("p", 0) : -1, pm = open("/proc/self/pagemap", O_RDONLY), runs = 0;
	static uint64_t e[N];
	double t = us(), t2;
	char *p;

	if (shared && ftruncate(fd, N * 4096L))
		exit(1);
	p = mmap(0, N * 4096L, PROT_READ | PROT_WRITE, shared ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, fd, 0);
	for (int i = 0; i < N; i++)
		p[i * 4096L] = 1;
	t = us() - t;
	if (pread(pm, e, sizeof(e), (uintptr_t)p / 4096 * 8) != sizeof(e))
		exit(2);
	for (int i = 1; i < N; i++)
		runs += (e[i] << 9) != ((e[i - 1] << 9) + (1 << 9));
	t2 = us();
	munmap(p, N * 4096L);
	if (shared)
		close(fd);
	printf("RUNS %s: %.1f us a page, %.1f in a row; to give it back %.1f\n", what, t / N, N / (runs + 1.0), (us() - t2) / N);
	close(pm);
}

int main(void)
{
	for (int i = 0; i < 3; i++) one("picture", 1), one("memory ", 0);
	/* As after hours: every other of many pages is in use */
	size_t n = 300 << 20;
	char *m = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < n; i += 4096) m[i] = 1;
	for (size_t i = 0; i < n; i += 16384) madvise(m + i, 4096, MADV_DONTNEED);
	puts("RUNS after some use:");
	for (int i = 0; i < 4; i++) one("picture", 1), one("memory ", 0);
	puts("RUNS end");
	return 0;
}
