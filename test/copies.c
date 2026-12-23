/*
 * What a copy of a big process costs, as Android makes one for every app.
 * usage: copies [MB]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define P 4096L
static double ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(int c, char **v)
{
	long n = (c > 1 ? atol(v[1]) : 100) * 256, bad = 0;
	volatile long *m = mmap(NULL, n * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	static const char *const what[] = { "ends at once", "reads a tenth", "writes a tenth", "reads it all" };

	for (long i = 0; i < n; i++)
		m[i * P / 8] = i;
	for (int k = 0; k < 4; k++) {
		double t = ms(), forked;
		int st;

		for (int r = 0; r < 3; r++) {
			if (!fork()) {
				for (long i = 0; k && i < (k == 3 ? n : n / 10); i++) {
					if (m[i * P / 8] != i)
						_exit(1);
					if (k == 2)
						m[i * P / 8] = -1;
				}
				_exit(0);
			}
			wait(&st);
			bad += !!st;
		}
		forked = (ms() - t) / 3;
		printf("COPY of %ld MB that %s: %.1f ms\n", n / 256, what[k], forked);
		fflush(stdout);
	}
	for (long i = 0; i < n; i++)
		bad += m[i * P / 8] != i;
	printf("COPY %ld wrong\nCOPY end\n", bad);
	return !!bad;
}
