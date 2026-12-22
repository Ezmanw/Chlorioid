// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * virtio-snd over vhost-user: one stereo output. The guest hands over periods;
 * they go through a short queue to whoever plays them, and back to the guest
 * at that speed, which is the clock all of its players go by.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "snd_core.h"
#include "vdev.h"

/* linux/virtio_snd.h, which Android's headers may lack */
enum { Q_CONTROL, Q_EVENT, Q_TX, Q_RX, QUEUES };
enum { R_JACK_INFO = 1, R_PCM_INFO = 0x100, R_PCM_SET_PARAMS, R_PCM_PREPARE, R_PCM_RELEASE, R_PCM_START, R_PCM_STOP,
       R_CHMAP_INFO = 0x200, S_OK = 0x8000, S_BAD_MSG, S_NOT_SUPP, S_IO_ERR };
enum { FMT_S16 = 5, RATE_48000 = 7, CHMAP_FL = 3, CHMAP_FR = 4 };
struct config { uint32_t jacks, streams, chmaps, controls; };
struct query { uint32_t code, start, count, size; };
struct pcm_info { uint32_t nid, features; uint64_t formats, rates; uint8_t direction, ch_min, ch_max, pad[5]; };
struct chmap_info { uint32_t nid; uint8_t direction, channels, positions[18]; };
struct params { uint32_t code, stream, buffer, period, features; uint8_t channels, format, rate, pad; };
struct status { uint32_t status, latency; };

#define FRAME (SND_CHANNELS * 2)
#define QUEUED 4096		/* frames, a power of two */
#define AHEAD 960		/* how far the queue is filled: 20 ms */
#define TICK 480		/* 10 ms */
#define PERIODS 256

static struct {
	struct vdev d;			/* first */
	void (*running)(bool on);
	void (*heard)(const int16_t *s, int frames);

	/* the card's thread only */
	VuVirtqElement *tx[PERIODS];	/* waiting; the first is copied up to off */
	int nr_tx;
	size_t off;
	int64_t since, ticks;		/* of the timer */

	pthread_mutex_t lock;		/* everything below */
	int16_t q[QUEUED * SND_CHANNELS];
	unsigned int head, tail;	/* frames in and out, ever */
	bool on;
	int64_t pulled;			/* when, in us */
} S = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* With the lock */
static int take(int16_t *out, int frames)
{
	int n = 0;

	while (n < frames && S.tail != S.head) {
		memcpy(out + n * SND_CHANNELS, S.q + (S.tail++ % QUEUED) * SND_CHANNELS, FRAME);
		n++;
	}
	memset(out + n * SND_CHANNELS, 0, (size_t)(frames - n) * FRAME);
	return n;
}

void snd_pull(int16_t *samples, int frames)
{
	pthread_mutex_lock(&S.lock);
	S.pulled = now_us();
	if (S.on)
		take(samples, frames);
	else
		memset(samples, 0, (size_t)frames * FRAME);
	pthread_mutex_unlock(&S.lock);
	vdev_wake(&S.d);
}

static void complete(int i, uint32_t what)
{
	struct status st = { what, (S.head - S.tail) * FRAME };
	VuVirtq *vq = vu_get_queue(&S.d.dev, Q_TX);

	vdev_in(S.tx[i], 0, &st, sizeof(st));
	vu_queue_push(&S.d.dev, vq, S.tx[i], sizeof(st));
	free(S.tx[i]);
}

/* Periods from the guest into the queue; those that are in completely go back */
static void feed(void)
{
	int done = 0;

	pthread_mutex_lock(&S.lock);
	while (S.on && done < S.nr_tx && S.head - S.tail < AHEAD) {
		VuVirtqElement *e = S.tx[done];
		int16_t f[SND_CHANNELS];

		if (vdev_out(e, 4 + S.off, f, FRAME) == FRAME) {
			memcpy(S.q + (S.head++ % QUEUED) * SND_CHANNELS, f, FRAME);
			S.off += FRAME;
			continue;
		}
		complete(done++, S_OK);
		S.off = 0;
	}
	pthread_mutex_unlock(&S.lock);
	if (done) {
		S.nr_tx -= done;
		memmove(S.tx, S.tx + done, (size_t)S.nr_tx * sizeof(*S.tx));
		vu_queue_notify(&S.d.dev, vu_get_queue(&S.d.dev, Q_TX));
	}
}

static void give_back(void)
{
	for (int i = 0; i < S.nr_tx; i++)
		complete(i, S_OK);
	if (S.nr_tx)
		vu_queue_notify(&S.d.dev, vu_get_queue(&S.d.dev, Q_TX));
	S.nr_tx = 0;
	S.off = 0;
}

static void play(bool on)
{
	bool was;

	pthread_mutex_lock(&S.lock);
	was = S.on;
	S.on = on;
	S.pulled = now_us();	/* give the output time to open */
	pthread_mutex_unlock(&S.lock);
	S.since = 0;
	if (was != on && S.running)
		S.running(on);
}

static void on_tx(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *e;

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {
		S.tx[S.nr_tx++] = e;
		if (S.nr_tx == PERIODS)
			give_back();	/* a guest that does not know how much it may send */
	}
	feed();
}

static size_t control(VuVirtqElement *e, uint32_t code)
{
	uint32_t st = S_OK;
	struct query q = { 0 };
	struct params p = { 0 };
	size_t n = sizeof(st);

	switch (code) {
	case R_PCM_INFO: {
		const struct pcm_info i = { .formats = 1u << FMT_S16, .rates = 1u << RATE_48000,
			.ch_min = SND_CHANNELS, .ch_max = SND_CHANNELS };

		vdev_out(e, 0, &q, sizeof(q));
		if (q.start || q.count != 1)
			st = S_BAD_MSG;
		else
			n += vdev_in(e, n, &i, q.size < sizeof(i) ? q.size : sizeof(i));
		break;
	}
	case R_CHMAP_INFO: {
		const struct chmap_info i = { .channels = 2, .positions = { CHMAP_FL, CHMAP_FR } };

		vdev_out(e, 0, &q, sizeof(q));
		if (q.start || q.count != 1)
			st = S_BAD_MSG;
		else
			n += vdev_in(e, n, &i, q.size < sizeof(i) ? q.size : sizeof(i));
		break;
	}
	case R_PCM_SET_PARAMS:
		vdev_out(e, 0, &p, sizeof(p));
		if (p.stream)
			st = S_BAD_MSG;
		else if (p.channels != SND_CHANNELS || p.format != FMT_S16 || p.rate != RATE_48000 || p.features)
			st = S_NOT_SUPP;
		break;
	case R_PCM_PREPARE:
		pthread_mutex_lock(&S.lock);
		S.head = S.tail = 0;
		pthread_mutex_unlock(&S.lock);
		break;
	case R_PCM_START:
		play(true);
		break;
	case R_PCM_STOP:
		play(false);
		break;
	case R_PCM_RELEASE:	/* all of its messages must be back before the answer */
		play(false);
		give_back();
		break;
	default:
		st = S_NOT_SUPP;
	}
	vdev_in(e, 0, &st, sizeof(st));
	return n;
}

static void on_control(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *e;

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {
		uint32_t code = 0;

		vdev_out(e, 0, &code, sizeof(code));
		vu_queue_push(dev, vq, e, (unsigned int)control(e, code));
		free(e);
		vu_queue_notify(dev, vq);
	}
	feed();
}

static void queue_started(VuDev *dev, int qidx, bool started)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);

	if (qidx == Q_CONTROL)
		vu_set_queue_handler(dev, vq, started ? on_control : NULL);
	else if (qidx == Q_TX)
		vu_set_queue_handler(dev, vq, started ? on_tx : NULL);
}

static int get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	const struct config c = { .streams = 1, .chmaps = 1 };

	memset(config, 0, len);
	memcpy(config, &c, len < sizeof(c) ? len : sizeof(c));
	return 0;
}

static uint64_t get_features(VuDev *dev) { return 1ull << 32; }	/* VERSION_1 */
static void set_features(VuDev *dev, uint64_t f) { }
static uint64_t protocol_features(VuDev *dev) { return 1ull << VHOST_USER_PROTOCOL_F_CONFIG; }

static int fill(struct vdev *d, struct pollfd *p, int max, int *timeout_ms)
{
	if (S.on)
		*timeout_ms = 5;
	return 0;
}

static void ready(struct vdev *d, struct pollfd *p, int n)
{
	int16_t b[TICK * SND_CHANNELS];
	int64_t t = now_us();
	bool alone;

	if (!S.on)
		return;
	pthread_mutex_lock(&S.lock);
	alone = t - S.pulled > 100000;
	pthread_mutex_unlock(&S.lock);
	if (!alone) {
		S.since = 0;
	} else if (!S.since || t - S.since > (S.ticks + 50) * 10000) {	/* new, or it slept */
		S.since = t;
		S.ticks = 0;
	}
	while (S.since && t - S.since >= (S.ticks + 1) * 10000) {
		int got;

		feed();
		pthread_mutex_lock(&S.lock);
		got = take(b, TICK);
		pthread_mutex_unlock(&S.lock);
		S.ticks++;
		if (got && S.heard)
			S.heard(b, TICK);
	}
	feed();
}

static void gone(struct vdev *d)
{
	for (int i = 0; i < S.nr_tx; i++)
		free(S.tx[i]);
	S.nr_tx = 0;
	S.off = 0;
	play(false);
}

static const VuDevIface iface = {
	.get_features = get_features, .set_features = set_features, .get_protocol_features = protocol_features,
	.queue_set_started = queue_started, .get_config = get_config,
};

int snd_start(const char *path, void (*log)(const char *msg), void (*running)(bool on),
	      void (*heard)(const int16_t *samples, int frames))
{
	vdev_join(&S.d);
	S.d.name = "sound";
	S.d.iface = &iface;
	S.d.queues = QUEUES;
	S.d.fill = fill;
	S.d.ready = ready;
	S.d.gone = gone;
	S.running = running;
	S.heard = heard;
	return vdev_start(&S.d, path, log);
}
