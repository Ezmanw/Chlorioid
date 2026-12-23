// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Runs in the guest: threads of one program that run at once while its memory
 * changes under them. usage: threads [seconds for each test]
 * aarch64-linux-gnu-gcc -static -O2 -o threads threads.c -lpthread
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 4
#define PG 4096
static atomic_int stop, bad;
static double seconds = 4;
static char *mem;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void fail(const char *what, long a, long b)
{
	if (atomic_fetch_add(&bad, 1) < 5)
		printf("WRONG: %s: %ld, not %ld\n", what, a, b);
}

/* A write to memory that is read-only for a moment: try again */
static void on_segv(int sig, siginfo_t *si, void *uc)
{
	sched_yield();
}

static void *each(void *(*f)(void *))
{
	pthread_t t[N];

	stop = 0;
	for (long i = 0; i < N; i++)
		pthread_create(&t[i], NULL, f, (void *)i);
	return memcpy(malloc(sizeof(t)), t, sizeof(t));
}

static void end(pthread_t *t)
{
	stop = 1;
	for (int i = 0; i < N; i++)
		pthread_join(t[i], NULL);
	free(t);
}

static void *count(void *a)
{
	volatile long *p = (long *)(mem + (long)a * PG);

	while (!stop)
		p[0]++;
	return NULL;
}

/* Once mprotect() is back, nobody may still be writing */
static int protect(void)
{
	double e = now() + seconds;
	void *t = each(count);
	int n = 0;

	for (; now() < e; n++) {
		long v[N];

		mprotect(mem, N * PG, PROT_READ);
		for (int i = 0; i < N; i++)
			v[i] = *(volatile long *)(mem + i * PG);
		for (int k = 0; k < 2000; k++)
			for (int i = 0; i < N; i++)
				if (*(volatile long *)(mem + i * PG) != v[i])
					fail("written while read-only", *(long *)(mem + i * PG), v[i]);
		mprotect(mem, N * PG, PROT_READ | PROT_WRITE);
		usleep(50);
	}
	end(t);
	return n;
}

/* A child has what there was, and none of what comes; the parent goes on */
static int forks(void)
{
	double e = now() + seconds;
	void *t = each(count);
	int n = 0;

	for (; now() < e; n++) {
		int st;
		pid_t p = fork();

		if (!p) {
			long v[N];

			for (int i = 0; i < N; i++)
				v[i] = *(volatile long *)(mem + i * PG);
			for (int k = 0; k < 20000; k++)
				for (int i = 0; i < N; i++)
					if (*(volatile long *)(mem + i * PG) != v[i])
						_exit(1);
			_exit(0);
		}
		waitpid(p, &st, 0);
		if (st)
			fail("the parent wrote into its child", st, 0);
	}
	end(t);
	return n;
}

static atomic_int rounds;

/* Everyone maps, fills, checks and unmaps memory of its own */
static void *maps(void *a)
{
	unsigned seed = (long)a + 1;

	while (!stop) {
		size_t n = (1 + rand_r(&seed) % 40) * PG;
		int flags = MAP_ANONYMOUS | (rand_r(&seed) & 1 ? MAP_SHARED : MAP_PRIVATE);
		long tag = ((long)a << 32) | rand_r(&seed);
		char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, flags, -1, 0);

		if (p == MAP_FAILED)
			continue;
		for (size_t i = 0; i < n; i += PG) {
			if (*(long *)(p + i))
				fail("new memory is not empty", *(long *)(p + i), 0);
			*(long *)(p + i) = tag + i;
		}
		for (size_t i = 0; i < n; i += PG)
			if (*(volatile long *)(p + i) != (long)(tag + i))
				fail("someone else's memory", *(long *)(p + i), tag + i);
		munmap(p, n);
		rounds++;
	}
	return NULL;
}

static int mapping(void)
{
	rounds = 0;
	void *t = each(maps);

	usleep(seconds * 1e6);
	end(t);
	return rounds;
}

/* All touch the same new pages at once */
static char *shared;
static pthread_barrier_t gate;
static void *touch(void *a)
{
	for (;;) {
		pthread_barrier_wait(&gate);
		if (stop)
			return NULL;
		for (int i = 0; i < 256; i++)
			atomic_fetch_add((atomic_int *)(shared + i * PG), 1);
		pthread_barrier_wait(&gate);
	}
}

static int together(void)
{
	double e = now() + seconds;
	int n = 0;
	pthread_t *t;

	pthread_barrier_init(&gate, NULL, N + 1);
	t = each(touch);
	for (; now() < e; n++) {
		shared = mmap(NULL, 256 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		pthread_barrier_wait(&gate);
		pthread_barrier_wait(&gate);
		for (int i = 0; i < 256; i++)
			if (*(int *)(shared + i * PG) != N)
				fail("a write is lost", *(int *)(shared + i * PG), N);
		munmap(shared, 256 * PG);
	}
	stop = 1;
	pthread_barrier_wait(&gate);
	end(t);
	return n;
}

/* The fast side has no barrier of its own: membarrier() is one for both */
static volatile long x, y, turn, r1, r2;
static void *fast(void *a)
{
	long k = 0;

	while (!stop) {
		if (turn != k + 1)
			continue;
		k++;
		x = k;
		__asm__ volatile("" ::: "memory");
		r1 = y;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		__atomic_store_n(&r2, k, __ATOMIC_RELEASE);
	}
	return NULL;
}

static int barrier(void)
{
	double e = now() + seconds;
	pthread_t t;
	long k = 0, seen;

	syscall(SYS_membarrier, 16, 0, 0);
	stop = 0;
	pthread_create(&t, NULL, fast, NULL);
	while (now() < e) {
		k++;
		__atomic_store_n(&turn, k, __ATOMIC_RELEASE);
		y = k;
		if (syscall(SYS_membarrier, 8, 0, 0))
			fail("membarrier", -1, 0);
		seen = x;
		while (__atomic_load_n(&r2, __ATOMIC_ACQUIRE) != k)
			;
		if (seen != k && r1 != k)
			fail("neither saw the other", r1, k);
	}
	stop = 1;
	pthread_join(t, NULL);
	return k;
}

static void *work(void *unused)
{
	volatile unsigned long v = 1;

	for (long i = 0; i < 100000000; i++)
		v = v * 3 + 1;
	return NULL;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	static const struct { const char *name; int (*f)(void); } all[] = {
		{ "protect", protect }, { "forks", forks }, { "mapping", mapping },
		{ "together", together }, { "barrier", barrier },
	};
	double one, four;

	setbuf(stdout, NULL);
	if (argc > 1)
		seconds = atof(argv[1]);
	sigaction(SIGSEGV, &sa, NULL);
	mem = mmap(NULL, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < sizeof(all) / sizeof(*all); i++) {
		int n = all[i].f();

		printf("%s: %d rounds, %d wrong\n", all[i].name, n, bad);
	}
	one = now();
	work(NULL);
	one = now() - one;
	four = now();
	end(each(work));
	printf("four threads do %.1f times the work of one\n", 4 * one / (now() - four));
	puts(bad ? "threads: FAILED" : "threads: ok");
	return !!bad;
}
