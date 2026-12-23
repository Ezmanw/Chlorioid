// SPDX-License-Identifier: GPL-2.0-or-later
/* In the guest: does time ever run backwards, on whichever CPU and whether a
 * program reads it itself or asks the kernel? usage: clock [seconds] */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Atomic int64_t latest;
static _Atomic long reads, wrong;
static int secs = 5;

static int64_t ns(struct timespec t) { return t.tv_sec * 1000000000LL + t.tv_nsec; }
static int64_t own(clockid_t c) { struct timespec t; clock_gettime(c, &t); return ns(t); }
static int64_t asked(clockid_t c) { struct timespec t; syscall(SYS_clock_gettime, c, &t); return ns(t); }

static void *run(void *arg)
{
	int64_t end = asked(CLOCK_MONOTONIC) + secs * 1000000000LL, t = 0;

	for (long i = (long)arg; t < end; i++) {
		int64_t before = latest, was;

		t = i % 16 ? own(CLOCK_MONOTONIC) : asked(CLOCK_MONOTONIC);
		if (t < before)
			wrong++;
		was = latest;
		while (was < t && !__atomic_compare_exchange_n((int64_t *)&latest, &was, t, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			;
		reads++;
	}
	return NULL;
}

static double cost(int64_t (*f)(clockid_t), clockid_t c)
{
	int64_t t = asked(CLOCK_MONOTONIC);

	for (int i = 0; i < 20000; i++)
		f(c);
	return (asked(CLOCK_MONOTONIC) - t) / 20000e3;
}

int main(int argc, char **argv)
{
	static const clockid_t all[] = { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_BOOTTIME, CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE };
	char src[40] = "?";
	pthread_t t[8];
	int bad = 0, st;
	FILE *f = fopen("/sys/devices/system/clocksource/clocksource0/current_clocksource", "r");
	struct timeval tv;

	if (argc > 1)
		secs = atoi(argv[1]);
	if (f && !fgets(src, sizeof(src), f))
		src[0] = 0;
	printf("CLOCK vdso %#lx, source %s", getauxval(AT_SYSINFO_EHDR), src);
	for (unsigned int i = 0; i < sizeof(all) / sizeof(*all); i++) {
		int64_t a = asked(all[i]), b = own(all[i]), c = asked(all[i]);

		if (b < a || b > c)
			bad++, printf("CLOCK %d: %ld is not between %ld and %ld\n", all[i], (long)b, (long)a, (long)c);
	}
	gettimeofday(&tv, NULL);
	if (llabs(tv.tv_sec * 1000000LL + tv.tv_usec - asked(CLOCK_REALTIME) / 1000) > 100000)
		bad++, puts("CLOCK gettimeofday is off");
	if (!fork())
		_exit(own(CLOCK_MONOTONIC) > asked(CLOCK_MONOTONIC));
	wait(&st);
	if (st)
		bad++, puts("CLOCK a child's is wrong");
	printf("CLOCK read it: %.2f us, ask: %.2f us, per process: %.2f us\n", cost(own, CLOCK_MONOTONIC), cost(asked, CLOCK_MONOTONIC), cost(own, CLOCK_PROCESS_CPUTIME_ID));
	for (long i = 0; i < 8; i++)
		pthread_create(&t[i], NULL, run, (void *)i);
	for (int i = 0; i < 8; i++)
		pthread_join(t[i], NULL);
	printf("CLOCK %ld reads, %ld backwards, %d other mistakes\n", (long)reads, (long)wrong, bad);
	return wrong || bad;
}
