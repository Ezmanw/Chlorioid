// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * virtio-snd over vhost-user: two stereo outputs, which are mixed (Android plays
 * its effects on one and music on the other), and a microphone. The guest hands
 * over periods; they go through a short queue to whoever plays them, and back
 * to the guest at that speed, which is the clock all of its players go by.
 */
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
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
enum { OUT_1, MIC, OUT_2, STREAMS };	/* Android wants the second output last */
struct status { uint32_t status, latency; };

#define FRAME (SND_CHANNELS * 2)
#define QUEUED 16384	/* frames; a power of two */
#define AHEAD 960		/* how far the queue is filled: 20 ms */
#define TICK 480		/* 10 ms */
#define PERIODS 256

struct stream {
	/* the card's thread only */
	VuVirtqElement *msg[PERIODS];	/* waiting; the first is copied up to off */
	int nr;
	size_t off;

	/* with the lock */
	int16_t q[QUEUED * SND_CHANNELS];
	unsigned int head, tail;	/* frames in and out, ever */
	bool on;
};

static struct {
	struct vdev d;			/* first */
	void (*running)(bool on);
	void (*heard)(const int16_t *s, int frames);
	void (*listening)(bool on);
	int64_t since, ticks;		/* of the timer */
	int mic_channels;
	unsigned int mic_piece;		/* frames */
	int64_t mic_since, mic_done;	/* us; frames recorded since then */

	pthread_mutex_t lock;
	struct stream s[STREAMS];
	int64_t pulled;			/* when, in us */
} S = { .lock = PTHREAD_MUTEX_INITIALIZER };

static bool playing(void) { return S.s[OUT_1].on || S.s[OUT_2].on; }

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* With the lock: both outputs together. Returns whether there was anything */
static bool take(int16_t *out, int frames)
{
	bool any = false;

	memset(out, 0, (size_t)frames * FRAME);
	for (int k = OUT_1; k <= OUT_2; k += OUT_2 - OUT_1) {
		struct stream *s = &S.s[k];

		for (int n = 0; s->on && n < frames && s->tail != s->head; n++) {
			const int16_t *f = s->q + (s->tail++ % QUEUED) * SND_CHANNELS;

			for (int c = 0; c < SND_CHANNELS; c++) {
				int v = out[n * SND_CHANNELS + c] + f[c];

				out[n * SND_CHANNELS + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
			}
			any = true;
		}
	}
	return any;
}

void snd_pull(int16_t *samples, int frames)
{
	pthread_mutex_lock(&S.lock);
	S.pulled = now_us();
	take(samples, frames);
	pthread_mutex_unlock(&S.lock);
	vdev_wake(&S.d);
}

void snd_push(const int16_t *samples, int frames)
{
	struct stream *m = &S.s[MIC];

	pthread_mutex_lock(&S.lock);
	for (int i = 0; m->on && i < frames; i++)
		m->q[m->head++ % QUEUED] = samples[i];
	/* It is handed over in as large pieces as the guest wants them, and kept until
	 * then. More than that: nobody took it in time, and the newest counts. */
	if (m->head - m->tail > S.mic_piece + AHEAD * 2)
		m->tail = m->head - S.mic_piece - AHEAD;
	pthread_mutex_unlock(&S.lock);
}

static int queue_of(int k) { return k == MIC ? Q_RX : Q_TX; }

static void complete(int k, int i, size_t data)
{
	struct stream *s = &S.s[k];
	struct status st = { S_OK, k == MIC ? 0 : (s->head - s->tail) * FRAME };

	vdev_in(s->msg[i], data, &st, sizeof(st));
	vu_queue_push(&S.d.dev, vu_get_queue(&S.d.dev, queue_of(k)), s->msg[i], (unsigned int)(data + sizeof(st)));
	free(s->msg[i]);
}

/* The first n messages have gone back */
static void forget(int k, int n)
{
	struct stream *s = &S.s[k];

	if (!n)
		return;
	s->nr -= n;
	memmove(s->msg, s->msg + n, (size_t)s->nr * sizeof(*s->msg));
	vu_queue_notify(&S.d.dev, vu_get_queue(&S.d.dev, queue_of(k)));
}

/* Periods from the guest into the queue; those that are in completely go back */
static void feed_out(int k)
{
	struct stream *s = &S.s[k];
	int done = 0;

	pthread_mutex_lock(&S.lock);
	while (s->on && done < s->nr && s->head - s->tail < AHEAD) {
		VuVirtqElement *e = s->msg[done];
		int16_t f[64 * SND_CHANNELS];
		size_t n = vdev_out(e, 4 + s->off, f, sizeof(f)) / FRAME;

		for (size_t i = 0; i < n; i++)
			memcpy(s->q + (s->head++ % QUEUED) * SND_CHANNELS, f + i * SND_CHANNELS, FRAME);
		s->off += n * FRAME;
		if (n)
			continue;
		complete(k, done++, 0);
		s->off = 0;
	}
	pthread_mutex_unlock(&S.lock);
	forget(k, done);
}

static void feed(void)
{
	feed_out(OUT_1);
	feed_out(OUT_2);
}

static size_t room(const VuVirtqElement *e)
{
	size_t n = 0;

	for (unsigned int i = 0; i < e->in_num; i++)
		n += e->in_sg[i].iov_len;
	return n > sizeof(struct status) ? n - sizeof(struct status) : 0;
}

/* The microphone goes by the time that passes; what is not there is silence */
static void record(void)
{
	struct stream *m = &S.s[MIC];
	int done = 0;

	pthread_mutex_lock(&S.lock);
	while (m->on && done < m->nr) {
		VuVirtqElement *e = m->msg[done];
		size_t bytes = room(e), frames = bytes / 2 / S.mic_channels, at = 0;
		int64_t due = (now_us() - S.mic_since) * SND_RATE / 1000000 - S.mic_done;
		int16_t f[64 * SND_CHANNELS];

		S.mic_piece = frames < QUEUED / 2 ? frames : QUEUED / 2;
		if (due < (int64_t)frames)
			break;
		if (due > SND_RATE) {	/* it slept */
			S.mic_since = now_us();
			S.mic_done = 0;
		}
		while (at < bytes) {
			size_t n = 0, want = bytes - at < sizeof(f) ? bytes - at : sizeof(f);

			while (n + S.mic_channels <= want / 2) {
				int16_t v = m->tail != m->head ? m->q[m->tail++ % QUEUED] : 0;

				for (int c = 0; c < S.mic_channels; c++)
					f[n++] = v;
			}
			if (!n || vdev_in(e, at, f, n * 2) != n * 2)
				break;
			at += n * 2;
		}
		S.mic_done += (int64_t)frames;
		complete(MIC, done++, bytes);
	}
	pthread_mutex_unlock(&S.lock);
	forget(MIC, done);
}

static void give_back(int k)
{
	struct stream *s = &S.s[k];

	for (int i = 0; i < s->nr; i++)
		complete(k, i, k == MIC ? room(s->msg[i]) : 0);
	forget(k, s->nr);
	s->off = 0;
}

static void play(int k, bool on)
{
	bool was, is;

	pthread_mutex_lock(&S.lock);
	was = k == MIC ? S.s[MIC].on : playing();
	S.s[k].on = on;
	is = k == MIC ? on : playing();
	if (k != MIC && is && !was)
		S.pulled = now_us();	/* give the output time to open */
	if (k == MIC) {
		S.mic_since = now_us();
		S.mic_done = 0;
	}
	pthread_mutex_unlock(&S.lock);
	if (was == is)
		return;
	if (k == MIC) {
		if (S.listening)
			S.listening(is);
		return;
	}
	S.since = 0;
	if (S.running)
		S.running(is);
}

static void on_data(VuDev *dev, int qidx)
{
	VuVirtq *vq = vu_get_queue(dev, qidx);
	VuVirtqElement *e;

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {
		uint32_t k = STREAMS;

		vdev_out(e, 0, &k, sizeof(k));
		if (k >= STREAMS || queue_of((int)k) != qidx) {
			vu_queue_push(dev, vq, e, 0);
			vu_queue_notify(dev, vq);
			free(e);
			continue;
		}
		S.s[k].msg[S.s[k].nr++] = e;
		if (S.s[k].nr == PERIODS)
			give_back((int)k);	/* a guest that does not know how much it may send */
	}
	if (qidx == Q_TX)
		feed();
	else
		record();
}

static uint32_t pcm(uint32_t code, int k, const struct params *p)
{
	struct stream *s = &S.s[k];

	switch (code) {
	case R_PCM_SET_PARAMS:
		if (p->format != FMT_S16 || p->rate != RATE_48000 || p->features ||
		    (p->channels != SND_CHANNELS && !(k == MIC && p->channels == 1)))
			return S_NOT_SUPP;
		if (k == MIC)
			S.mic_channels = p->channels;
		break;
	case R_PCM_PREPARE:
		pthread_mutex_lock(&S.lock);
		s->head = s->tail = 0;
		pthread_mutex_unlock(&S.lock);
		break;
	case R_PCM_START:
		play(k, true);
		break;
	case R_PCM_STOP:
		play(k, false);
		break;
	case R_PCM_RELEASE:	/* all of its messages must be back before the answer */
		play(k, false);
		give_back(k);
		break;
	}
	return S_OK;
}

static size_t control(VuVirtqElement *e, uint32_t code)
{
	uint32_t st = S_OK;
	struct query q = { 0 };
	struct params p = { 0 };
	size_t n = sizeof(st);

	switch (code) {
	case R_PCM_INFO:
		vdev_out(e, 0, &q, sizeof(q));
		if (q.start >= STREAMS || q.count > STREAMS - q.start) {
			st = S_BAD_MSG;
			break;
		}
		for (uint32_t k = q.start; k < q.start + q.count; k++) {
			struct pcm_info i = { .formats = 1u << FMT_S16, .rates = 1u << RATE_48000,
				.direction = k == MIC, .ch_min = k == MIC ? 1 : SND_CHANNELS, .ch_max = SND_CHANNELS };

			n += vdev_in(e, n, &i, q.size < sizeof(i) ? q.size : sizeof(i));
		}
		break;
	case R_CHMAP_INFO:
		vdev_out(e, 0, &q, sizeof(q));
		if (q.start >= 2 || q.count > 2 - q.start) {
			st = S_BAD_MSG;
			break;
		}
		for (uint32_t k = q.start; k < q.start + q.count; k++) {
			struct chmap_info i = { .direction = (uint8_t)k, .channels = 2, .positions = { CHMAP_FL, CHMAP_FR } };

			n += vdev_in(e, n, &i, q.size < sizeof(i) ? q.size : sizeof(i));
		}
		break;
	case R_PCM_SET_PARAMS:
	case R_PCM_PREPARE:
	case R_PCM_START:
	case R_PCM_STOP:
	case R_PCM_RELEASE:
		vdev_out(e, 0, &p, sizeof(p));
		if (p.stream >= STREAMS)
			st = S_BAD_MSG;
		else
			st = pcm(code, (int)p.stream, &p);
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
	else if (qidx == Q_TX || qidx == Q_RX)
		vu_set_queue_handler(dev, vq, started ? on_data : NULL);
}

static int get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	const struct config c = { .streams = STREAMS, .chmaps = 2 };

	memset(config, 0, len);
	memcpy(config, &c, len < sizeof(c) ? len : sizeof(c));
	return 0;
}

static uint64_t get_features(VuDev *dev) { return 1ull << 32; }	/* VERSION_1 */
static void set_features(VuDev *dev, uint64_t f) { }
static uint64_t protocol_features(VuDev *dev) { return 1ull << VHOST_USER_PROTOCOL_F_CONFIG; }

static int fill(struct vdev *d, struct pollfd *p, int max, int *timeout_ms)
{
	if (playing() || S.s[MIC].on)
		*timeout_ms = 5;
	return 0;
}

static void ready(struct vdev *d, struct pollfd *p, int n)
{
	int16_t b[TICK * SND_CHANNELS];
	int64_t t = now_us();
	bool alone;

	if (S.s[MIC].on)
		record();
	if (!playing())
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
		bool got;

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
	for (int k = 0; k < STREAMS; k++) {
		for (int i = 0; i < S.s[k].nr; i++)
			free(S.s[k].msg[i]);
		S.s[k].nr = 0;
		S.s[k].off = 0;
		play(k, false);
	}
}

static const VuDevIface iface = {
	.get_features = get_features, .set_features = set_features, .get_protocol_features = protocol_features,
	.queue_set_started = queue_started, .get_config = get_config,
};

int snd_start(const char *path, void (*log)(const char *msg), void (*running)(bool on),
	      void (*heard)(const int16_t *samples, int frames), void (*listening)(bool on))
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
	S.listening = listening;
	S.mic_channels = 1;
	return vdev_start(&S.d, path, log);
}
