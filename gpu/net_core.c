// SPDX-License-Identifier: GPL-2.0-or-later
/* virtio-net over vhost-user on libslirp, with DNS answered by the phone's resolver. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/multinetwork.h>
#endif

#include "libslirp.h"
#include "net_core.h"
#include "vdev.h"

#define HDR 12			/* struct virtio_net_hdr_v1 */
#define FRAME 1514
#define QUEUE 1024		/* frames waiting for guest buffers */
#define MAX_DNS 64
#define DNS_MAX 8192
#define DNS_MS 10000

void (*slirp_glib_log)(const char *msg);

static const uint8_t guest_mac[6] = { 0x52, 0x54, 0x00, 0x50, 0x0d, 0x10 };

struct frame { uint16_t len; uint8_t data[FRAME]; };

struct dns {
	int fd;			/* 0: free */
	int64_t until;
	uint8_t mac[6];
	uint32_t src, dst;	/* the query's addresses and port, network order */
	uint16_t port;
	uint8_t q[512];		/* start of the query, for a SERVFAIL */
	int qlen;
};

static struct {
	struct vdev d;
	Slirp *slirp;
	bool rx_live;
	struct frame q[QUEUE];
	unsigned int head, tail;
	struct dns dns[MAX_DNS];
	struct pollfd *p;	/* during fill() and ready() */
	int n, max;
	uint16_t ip_id;
	bool said;
} N;

static int64_t now_ns(void *opaque)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* ---- frames to the guest ---- */

static ssize_t send_packet(const void *buf, size_t len, void *opaque)
{
	struct frame *f = &N.q[N.head % QUEUE];

	if (len > FRAME || N.head - N.tail == QUEUE)
		return len;	/* lost, as on a real network */
	memcpy(f->data, buf, len);
	f->len = len;
	N.head++;
	return len;
}

static void flush_rx(void)
{
	VuVirtq *vq = vu_get_queue(&N.d.dev, 0);
	bool any = false;

	while (N.rx_live && N.tail != N.head) {
		static const uint8_t hdr[HDR] = { [10] = 1 };	/* one buffer */
		struct frame *f = &N.q[N.tail % QUEUE];
		VuVirtqElement *e = vu_queue_pop(&N.d.dev, vq, sizeof(*e));

		if (!e)
			break;
		vdev_in(e, 0, hdr, HDR);
		vu_queue_push(&N.d.dev, vq, e, HDR + vdev_in(e, HDR, f->data, f->len));
		free(e);
		N.tail++;
		any = true;
	}
	if (any)
		vu_queue_notify(&N.d.dev, vq);
}

/* ---- name server ---- */

static uint32_t sum(const void *p, size_t len, uint32_t s)
{
	const uint8_t *b = p;

	for (size_t i = 0; i < len; i++)
		s += (i & 1) ? b[i] : b[i] << 8;
	return s;
}

static uint16_t fold(uint32_t s)
{
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return ~s;
}

static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }

static void dns_reply(struct dns *d, const uint8_t *msg, int len)
{
	uint8_t udp[8 + DNS_MAX], pseudo[12];
	int total = 8 + len;
	uint16_t c;

	put16(udp, 53);
	memcpy(udp + 2, &d->port, 2);
	put16(udp + 4, total);
	put16(udp + 6, 0);
	memcpy(udp + 8, msg, len);
	memcpy(pseudo, &d->dst, 4);
	memcpy(pseudo + 4, &d->src, 4);
	put16(pseudo + 8, IPPROTO_UDP);
	put16(pseudo + 10, total);
	c = fold(sum(udp, total, sum(pseudo, 12, 0)));
	put16(udp + 6, c ? c : 0xffff);
	N.ip_id++;
	for (int off = 0; off < total; off += 1480) {
		uint8_t f[FRAME] = { 0 }, *ip = f + 14;
		int n = total - off > 1480 ? 1480 : total - off;

		memcpy(f, d->mac, 6);
		memcpy(f + 6, (uint8_t[]){ 0x52, 0x55, 10, 0, 2, 3 }, 6);
		put16(f + 12, 0x0800);
		ip[0] = 0x45;
		put16(ip + 2, 20 + n);
		put16(ip + 4, N.ip_id);
		put16(ip + 6, off / 8 | (off + n < total ? 0x2000 : 0));
		ip[8] = 64;
		ip[9] = IPPROTO_UDP;
		memcpy(ip + 12, &d->dst, 4);
		memcpy(ip + 16, &d->src, 4);
		put16(ip + 10, fold(sum(ip, 20, 0)));
		memcpy(ip + 20, udp + off, n);
		send_packet(f, 34 + n, NULL);
	}
}

/* "Try again": what a guest without the phone's internet should hear, not "no such name" */
static void dns_fail(struct dns *d)
{
	uint8_t m[512];
	int n = 12;

	memcpy(m, d->q, d->qlen);
	while (n < d->qlen && m[n])		/* keep the question */
		n += m[n] + 1;
	n += 5;
	if (n > d->qlen)
		return;
	m[2] |= 0x80;
	m[3] = 0x82;
	memset(m + 6, 0, 6);
	dns_reply(d, m, n);
}

static int dns_ask(const uint8_t *msg, int len)
{
#ifdef __ANDROID__
	return android_res_nsend(NETWORK_UNSPECIFIED, msg, len, 0);
#else
	struct sockaddr_in a = { AF_INET, htons(53), { inet_addr(getenv("RIG_DNS") ?: "127.0.0.53") } };
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (connect(fd, (void *)&a, sizeof(a)) || send(fd, msg, len, 0) < 0) {
		close(fd);
		return -errno;
	}
	return fd;
#endif
}

static int dns_answer(int fd, uint8_t *buf, int max)
{
#ifdef __ANDROID__
	int rcode;

	return android_res_nresult(fd, &rcode, buf, max);	/* closes fd */
#else
	int n = recv(fd, buf, max, 0);

	close(fd);
	return n;
#endif
}

/* Take a DNS query out of the guest's traffic; false for anything else */
static bool dns_query(const uint8_t *f, int len)
{
	const uint8_t *ip = f + 14, *udp;
	struct dns *d = NULL;
	int ihl, n;

	if (len < 42 || f[12] != 8 || f[13] || ip[0] >> 4 != 4 || ip[9] != IPPROTO_UDP ||
	    memcmp(ip + 16, (uint8_t[]){ 10, 0, 2, 3 }, 4))
		return false;
	ihl = (ip[0] & 15) * 4;
	udp = ip + ihl;
	if (ihl < 20 || (ip[6] & 0x3f) || ip[7] || len < 14 + ihl + 8 || udp[2] || udp[3] != 53)
		return false;
	n = (udp[4] << 8 | udp[5]) - 8;
	if (n < 12 || n > len - (14 + ihl + 8))
		return true;
	for (int i = 0; i < MAX_DNS && !d; i++)
		if (!N.dns[i].fd)
			d = &N.dns[i];
	if (!d)
		return true;	/* the guest asks again */
	memcpy(d->mac, f + 6, 6);
	memcpy(&d->src, ip + 12, 4);
	memcpy(&d->dst, ip + 16, 4);
	memcpy(&d->port, udp, 2);
	d->qlen = n > (int)sizeof(d->q) ? (int)sizeof(d->q) : n;
	memcpy(d->q, udp + 8, d->qlen);
	d->until = now_ns(NULL) + DNS_MS * 1000000LL;
	n = dns_ask(udp + 8, n);
	if (n > 0)
		d->fd = n;
	else
		dns_fail(d);
	return true;
}

/* ---- the device ---- */

static void on_tx(VuDev *dev, int qi)
{
	VuVirtq *vq = vu_get_queue(dev, qi);
	VuVirtqElement *e;
	uint8_t f[FRAME + 4];

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {
		int n = vdev_out(e, HDR, f, sizeof(f));

		if (n >= 14 && !dns_query(f, n))
			slirp_input(N.slirp, f, n);
		vu_queue_push(dev, vq, e, 0);
		free(e);
	}
	vu_queue_notify(dev, vq);
}

static void on_rx(VuDev *dev, int q) { }	/* ready() runs after every kick */

static void queue_started(VuDev *dev, int q, bool started)
{
	if (q > 1)
		return;
	if (q == 0)
		N.rx_live = started;
	vu_set_queue_handler(dev, vu_get_queue(dev, q), !started ? NULL : q ? on_tx : on_rx);
	if (q == 1 && started && !N.said && N.d.log) {
		N.d.log("network: the guest's network card is up");
		N.said = true;
	}
}

static uint64_t get_features(VuDev *dev) { return 1ULL << 32 | 1ULL << 5; }	/* VERSION_1, MAC */
static void set_features(VuDev *dev, uint64_t f) { }
static uint64_t get_protocol_features(VuDev *dev) { return 1ULL << VHOST_USER_PROTOCOL_F_CONFIG; }

static int get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	memset(config, 0, len);
	memcpy(config, guest_mac, len < 6 ? len : 6);
	return 0;
}

static int set_config(VuDev *dev, const uint8_t *d, uint32_t o, uint32_t s, uint32_t f) { return 0; }

static const VuDevIface iface = {
	.get_features = get_features,
	.set_features = set_features,
	.get_protocol_features = get_protocol_features,
	.queue_set_started = queue_started,
	.get_config = get_config,
	.set_config = set_config,
};

static int add_poll(int fd, int ev, void *opaque)
{
	if (N.n == N.max)
		return -1;
	N.p[N.n].fd = fd;
	N.p[N.n].events = (ev & SLIRP_POLL_IN ? POLLIN : 0) | (ev & SLIRP_POLL_OUT ? POLLOUT : 0) |
			  (ev & SLIRP_POLL_PRI ? POLLPRI : 0);
	N.p[N.n].revents = 0;
	return N.n++;
}

static int get_revents(int i, void *opaque)
{
	int r = i < 0 ? 0 : N.p[i].revents;

	return (r & POLLIN ? SLIRP_POLL_IN : 0) | (r & POLLOUT ? SLIRP_POLL_OUT : 0) |
	       (r & POLLPRI ? SLIRP_POLL_PRI : 0) | (r & POLLERR ? SLIRP_POLL_ERR : 0) |
	       (r & POLLHUP ? SLIRP_POLL_HUP : 0);
}

/* A guest that is behind must not be sent more than it can queue */
static bool behind(void) { return N.head - N.tail > QUEUE / 2; }

static int fill(struct vdev *d, struct pollfd *p, int max, int *timeout)
{
	uint32_t ms = 1000;

	N.p = p;
	N.n = 0;
	N.max = max;
	for (int i = 0; i < MAX_DNS; i++)
		if (N.dns[i].fd)
			add_poll(N.dns[i].fd, SLIRP_POLL_IN, NULL);
	if (!behind())
		slirp_pollfds_fill(N.slirp, &ms, add_poll, NULL);
	*timeout = ms;
	return N.n;
}

static void ready(struct vdev *d, struct pollfd *p, int n)
{
	static uint8_t buf[DNS_MAX];
	int64_t now = now_ns(NULL);
	int k = 0;

	for (int i = 0; i < MAX_DNS; i++) {
		struct dns *q = &N.dns[i];
		int r;

		if (!q->fd)
			continue;
		if (k >= n || p[k].fd != q->fd)	/* asked since the poll */
			continue;
		if (p[k++].revents) {
			r = dns_answer(q->fd, buf, sizeof(buf));
			q->fd = 0;
			if (r >= 12) {
				memcpy(buf, q->q, 2);	/* the guest's own ID */
				dns_reply(q, buf, r);
			} else {
				dns_fail(q);
			}
		} else if (now > q->until) {
#ifdef __ANDROID__
			android_res_cancel(q->fd);
#else
			close(q->fd);
#endif
			q->fd = 0;
			dns_fail(q);
		}
	}
	if (!behind())
		slirp_pollfds_poll(N.slirp, 0, get_revents, NULL);
	flush_rx();
}

static void gone(struct vdev *d)
{
	slirp_cleanup(N.slirp);
	N.slirp = NULL;
	for (int i = 0; i < MAX_DNS; i++)
		if (N.dns[i].fd)
			close(N.dns[i].fd);
	memset(N.dns, 0, sizeof(N.dns));
	N.head = N.tail = 0;
	N.rx_live = N.said = false;
}

static void guest_error(const char *msg, void *opaque) { }
static void *timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque) { return &N; }	/* IPv6 only */
static void timer_free(void *timer, void *opaque) { }
static void timer_mod(void *timer, int64_t t, void *opaque) { }
static void poll_fd(int fd, void *opaque) { }
static void notify(void *opaque) { }

int net_start(const char *path, void (*log)(const char *msg))
{
	static const SlirpCb cb = {
		.send_packet = send_packet, .guest_error = guest_error, .clock_get_ns = now_ns,
		.timer_new = timer_new, .timer_free = timer_free, .timer_mod = timer_mod,
		.register_poll_fd = poll_fd, .unregister_poll_fd = poll_fd, .notify = notify,
	};
	SlirpConfig c = { .version = 4, .in_enabled = true, .disable_host_loopback = true,
			  .disable_dns = true, .if_mtu = 1500, .if_mru = 1500, .vhostname = "sodioid" };

	inet_pton(AF_INET, "10.0.2.0", &c.vnetwork);
	inet_pton(AF_INET, "255.255.255.0", &c.vnetmask);
	inet_pton(AF_INET, "10.0.2.2", &c.vhost);
	inet_pton(AF_INET, "10.0.2.3", &c.vnameserver);
	inet_pton(AF_INET, "10.0.2.15", &c.vdhcp_start);
	N.d.iface = &iface;
	N.d.queues = 2;
	N.d.fill = fill;
	N.d.ready = ready;
	N.d.gone = gone;
	slirp_glib_log = log;
	vdev_join(&N.d);
	if (!N.slirp)
		N.slirp = slirp_new(&c, &cb, NULL);
	return N.slirp ? vdev_start(&N.d, path, log) : -ENOMEM;
}
