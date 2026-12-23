/*
 * A program with more scattered pages than the host lets a process have
 * mappings (65530): every page must still be there, with what was written.
 * usage: manymaps [pages]
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define P 4096L
static long n = 80000;
static volatile long *mem;
static long wrong;

static void *walk(void *a)
{
	long bad = 0;

	for (long i = (long)a; i < n; i += 2)
		if (mem[i * 2 * P / 8] != i + 1)
			bad++;
		else
			mem[i * 2 * P / 8 + 1]++;
	__atomic_add_fetch(&wrong, bad, __ATOMIC_RELAXED);
	return NULL;
}

int main(int c, char **v)
{
	pthread_t t[2];
	int st;

	if (c > 1)
		n = atol(v[1]);
	mem = mmap(NULL, n * 2 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (mem == MAP_FAILED)
		return perror("mmap"), 1;
	madvise((void *)mem, n * 2 * P, MADV_NOHUGEPAGE);
	for (long i = 0; i < n; i++)
		mem[i * 2 * P / 8] = i + 1;
	puts("MANY filled");
	fflush(stdout);
	for (long k = 0; k < 2; k++)
		pthread_create(&t[k], NULL, walk, (void *)k);
	for (int k = 0; k < 2; k++)
		pthread_join(t[k], NULL);
	printf("MANY read by two threads: %ld wrong\n", wrong);
	fflush(stdout);
	if (!fork()) {	/* a copy, that writes to its own */
		for (long i = 0; i < n; i += 3)
			mem[i * 2 * P / 8] = -1;
		_exit(0);
	}
	wait(&st);
	for (long i = 0; i < n; i++)
		if (mem[i * 2 * P / 8] != i + 1 || mem[i * 2 * P / 8 + 1] != 1)
			wrong++;
	printf("MANY after a fork (status %x): %ld wrong\nMANY end\n", st, wrong);
	return wrong || st;
}
