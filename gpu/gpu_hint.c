// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A frame passes through several threads and processes one after another, so
 * none of them looks busy and Android leaves the clocks low: a large window
 * then moves slowly on a GPU that could do far more. Here Android is told what
 * a frame may take and what it took (ADPF, as games do), and picks the speed.
 */
#include <stdio.h>
#include <sys/resource.h>
#include <unistd.h>
#include "gpu_hint.h"

#ifdef __ANDROID__
#include <dirent.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Android 13 has them, the ones after report2 Android 15; the app starts on 12 */
#define FUNCS \
	F(void *, getManager, (void)) \
	F(void *, createSession, (void *, const int32_t *, size_t, int64_t)) \
	F(int, updateTargetWorkDuration, (void *, int64_t)) \
	F(int, reportActualWorkDuration, (void *, int64_t)) \
	F(void, closeSession, (void *))
#define F(r, n, a) static r (*n) a;
FUNCS
#undef F
static int (*report2)(void *, void *);
static void *(*wd_create)(void);
static void (*wd_start)(void *, int64_t), (*wd_total)(void *, int64_t), (*wd_cpu)(void *, int64_t), (*wd_gpu)(void *, int64_t);

static void *session, *work;
static bool tried;
static int frames;
static unsigned int told;	/* hz */

void hint_thread(void)
{
	setpriority(PRIO_PROCESS, (id_t)gettid(), -8);	/* URGENT_DISPLAY */
}

/* Every thread that is on the way of a frame: they share the raised priority */
static size_t threads(int32_t *t, size_t room)
{
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	size_t n = 0;

	while (d && (e = readdir(d)) && n < room) {
		int id = atoi(e->d_name);

		if (id > 0 && getpriority(PRIO_PROCESS, (id_t)id) == -8)
			t[n++] = id;
	}
	if (d)
		closedir(d);
	return n;
}

static void start(int64_t target)
{
	void *h = dlopen("libandroid.so", RTLD_NOW), *m;
	int32_t t[24];
	size_t n;

	tried = true;
#define F(r, n, a) if (!h || !(*(void **)&n = dlsym(h, "APerformanceHint_" #n))) return;
	FUNCS
#undef F
	m = getManager();
	n = threads(t, sizeof(t) / sizeof(*t));
	if (!m || !n || !(session = createSession(m, t, n, target)))
		return;
	*(void **)&report2 = dlsym(h, "APerformanceHint_reportActualWorkDuration2");
	*(void **)&wd_create = dlsym(h, "AWorkDuration_create");
	*(void **)&wd_start = dlsym(h, "AWorkDuration_setWorkPeriodStartTimestampNanos");
	*(void **)&wd_total = dlsym(h, "AWorkDuration_setActualTotalDurationNanos");
	*(void **)&wd_cpu = dlsym(h, "AWorkDuration_setActualCpuDurationNanos");
	*(void **)&wd_gpu = dlsym(h, "AWorkDuration_setActualGpuDurationNanos");
	if (report2 && wd_create && wd_start && wd_total && wd_cpu && wd_gpu)
		work = wd_create();
}

void hint_frame(int64_t begin, int64_t total, int64_t cpu, int64_t gpu, unsigned int hz)
{
	/* The guest needs its part of the time too, before the first command comes */
	int64_t target = 600000000LL / (hz ? hz : 60);

	if (total <= 0)
		return;
	if (!session) {
		/* By then the renderer has all its threads */
		if (tried || ++frames < 60)
			return;
		start(target);
		told = hz;
		if (!session)
			return;
	}
	if (hz != told) {
		updateTargetWorkDuration(session, target);
		told = hz;
	}
	if (work) {
		wd_start(work, begin * 1000);
		wd_total(work, total * 1000);
		wd_cpu(work, (cpu > 0 ? cpu : 1) * 1000);
		wd_gpu(work, (gpu > 0 ? gpu : 0) * 1000);
		if (!report2(session, work))
			return;
		work = NULL;	/* not on this device: a few bytes stay behind */
	}
	reportActualWorkDuration(session, total * 1000);
}

void hint_stop(void)
{
	if (session)
		closeSession(session);
	session = work = NULL;
	tried = false;
	frames = 0;
}
#else
void hint_thread(void) { }
void hint_frame(int64_t begin, int64_t total, int64_t cpu, int64_t gpu, unsigned int hz) { }
void hint_stop(void) { }
#endif
