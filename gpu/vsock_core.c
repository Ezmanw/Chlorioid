// SPDX-License-Identifier: GPL-2.0-or-later
/* virtio-vsock over vhost-user: host-to-guest stream connections. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "libvhost-user.h"
#include "gpu_core.h"
#include "vsock_core.h"

#define GUEST_CID 3
#define HOST_CID 2
#define MAX_WATCHES 8
#define MAX_CONNS 32
#define WINDOW (256 * 1024)	/* what the guest may send unread, per stream */
#define MAX_REPLIES 64

enum { OP_REQUEST = 1, OP_RESPONSE, OP_RST, OP_SHUTDOWN, OP_RW, OP_CREDIT_UPDATE, OP_CREDIT_REQUEST };
enum { SHUT_RCV_BIT = 1, SHUT_SEND_BIT = 2 };

struct hdr {
	uint64_t src_cid, dst_cid;
	uint32_t src_port, dst_port, len;
	uint16_t type, op;
	uint32_t flags, buf_alloc, fwd_cnt;
} __attribute__((packed));

struct conn {
	bool used, open, ask, credit, eof, gone, last;
	uint32_t told;		/* SHUT_* bits the guest has been sent */
	int fd;			/* our end of the socket pair */
	uint32_t port, local;
	uint32_t peer_alloc, peer_fwd, sent;	/* host to guest credit */
	uint32_t fwd;				/* guest bytes passed on */
	uint8_t *out;				/* guest bytes not yet passed on */
	uint32_t out_len;
};

static struct {
	VuDev dev;
	struct { int fd; vu_watch_cb cb; void *data; } watches[MAX_WATCHES];
	int nr_watches, listen_fd, wake[2];
	bool quit, live[3];
	struct hdr replies[MAX_REPLIES];	/* resets for unknown streams */
	int nr_replies;
	pthread_mutex_t lock;			/* conn slots, up */
	bool up;
	struct conn conn[MAX_CONNS];
	uint32_t next_port;
	void (*log)(const char *msg);
} V = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = { -1, -1 }, .next_port = 40000 };

static size_t copy_out(const VuVirtqElement *e, size_t off, void *buf, size_t len)
{
	size_t done = 0;

	for (unsigned int i = 0; i < e->out_num && done < len; i++) {
		size_t n = e->out_sg[i].iov_len;

		if (off >= n) {
			off -= n;
			continue;
		}
		n -= off;
		if (n > len - done)
			n = len - done;
		memcpy((char *)buf + done, (char *)e->out_sg[i].iov_base + off, n);
		done += n;
		off = 0;
	}
	return done;
}

static size_t copy_in(const VuVirtqElement *e, size_t off, const void *buf, size_t len)
{
	size_t done = 0;

	for (unsigned int i = 0; i < e->in_num && done < len; i++) {
		size_t n = e->in_sg[i].iov_len;

		if (off >= n) {
			off -= n;
			continue;
		}
		n -= off;
		if (n > len - done)
			n = len - done;
		memcpy((char *)e->in_sg[i].iov_base + off, (const char *)buf + done, n);
		done += n;
		off = 0;
	}
	return done;
}

static void drop(struct conn *c)
{
	pthread_mutex_lock(&V.lock);
	close(c->fd);
	free(c->out);
	memset(c, 0, sizeof(*c));
	pthread_mutex_unlock(&V.lock);
}

static struct conn *find(const struct hdr *h)
{
	for (int i = 0; i < MAX_CONNS; i++) {
		struct conn *c = &V.conn[i];

		if (c->used && c->local == h->dst_port && c->port == h->src_port)
			return c;
	}
	return NULL;
}

/* Pass buffered guest bytes on. The stream may be dropped. */
static void flush_out(struct conn *c)
{
	while (c->out_len) {
		ssize_t n = send(c->fd, c->out, c->out_len, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (n < 0 && errno == EAGAIN)
			return;
		if (n <= 0) {	/* the reader is gone: discard */
			n = c->out_len;
			c->eof = c->gone = true;
		}
		c->fwd += n;
		c->out_len -= n;
		memmove(c->out, c->out + n, c->out_len);
		c->credit = true;
	}
	if (c->last)
		drop(c);
}

/* Send one packet if the guest has a buffer for it; false if it has none. */
static bool to_guest(struct conn *c, struct hdr *h, bool data)
{
	VuVirtq *vq = vu_get_queue(&V.dev, 0);
	VuVirtqElement *e;
	size_t room = 0;
	ssize_t n = 0;

	if (!V.live[0] || !(e = vu_queue_pop(&V.dev, vq, sizeof(*e))))
		return false;
	for (unsigned int i = 0; i < e->in_num; i++)
		room += e->in_sg[i].iov_len;
	if (data && room > sizeof(*h)) {
		static uint8_t buf[65536];
		uint32_t credit = c->peer_alloc - (c->sent - c->peer_fwd);

		room -= sizeof(*h);
		if (room > sizeof(buf))
			room = sizeof(buf);
		if (room > credit)
			room = credit;
		n = recv(c->fd, buf, room, MSG_DONTWAIT);
		if (n <= 0) {
			bool eof = n == 0 || errno != EAGAIN;

			vu_queue_unpop(&V.dev, vq, e, 0);
			free(e);
			if (eof)
				c->eof = true;
			return eof;
		}
		copy_in(e, sizeof(*h), buf, n);
		c->sent += n;
		h->len = n;
	}
	copy_in(e, 0, h, sizeof(*h));
	vu_queue_push(&V.dev, vq, e, sizeof(*h) + n);
	free(e);
	return true;
}

static struct hdr packet(struct conn *c, int op, uint32_t flags)
{
	return (struct hdr){ HOST_CID, GUEST_CID, c->local, c->port, 0, 1, op, flags, WINDOW, c->fwd };
}

static bool can_send(struct conn *c)
{
	return c->open && !c->eof && c->peer_alloc - (c->sent - c->peer_fwd) > 0;
}

/* Everything we have to say, as far as the guest's buffers go */
static void pump(void)
{
	bool any = false;

	while (V.nr_replies && to_guest(NULL, &V.replies[V.nr_replies - 1], false)) {
		V.nr_replies--;
		any = true;
	}
	for (int i = 0; i < MAX_CONNS; i++) {
		struct conn *c = &V.conn[i];
		struct hdr h;
		uint32_t shut;

		if (!__atomic_load_n(&c->used, __ATOMIC_ACQUIRE))
			continue;
		if (c->ask) {
			h = packet(c, OP_REQUEST, 0);
			if (!to_guest(c, &h, false))
				break;
			c->ask = false;
			any = true;
		}
		if (c->credit && c->open) {
			h = packet(c, OP_CREDIT_UPDATE, 0);
			if (!to_guest(c, &h, false))
				break;
			c->credit = false;
			any = true;
		}
		for (int k = 0; k < 16 && can_send(c); k++) {
			h = packet(c, OP_RW, 0);
			if (!to_guest(c, &h, true))
				break;
			any = true;
		}
		/* Our program may stop sending and still wait for the answer */
		shut = (c->eof ? SHUT_SEND_BIT : 0) | (c->gone ? SHUT_RCV_BIT : 0);
		if (c->open && shut != c->told) {
			h = packet(c, OP_SHUTDOWN, shut);
			if (!to_guest(c, &h, false))
				break;
			c->told = shut;
			any = true;
		}
	}
	if (any)
		vu_queue_notify(&V.dev, vu_get_queue(&V.dev, 0));
}

static void reset_unknown(const struct hdr *h)
{
	if (h->op != OP_RST && V.nr_replies < MAX_REPLIES)
		V.replies[V.nr_replies++] = (struct hdr){ HOST_CID, GUEST_CID, h->dst_port,
			h->src_port, 0, h->type, OP_RST, 0, 0, 0 };
}

static void from_guest(const struct hdr *h, const VuVirtqElement *e)
{
	struct conn *c = h->dst_cid == HOST_CID && h->type == 1 ? find(h) : NULL;

	if (!c) {
		reset_unknown(h);
		return;
	}
	c->peer_alloc = h->buf_alloc;
	c->peer_fwd = h->fwd_cnt;
	switch (h->op) {
	case OP_RESPONSE:
		c->open = true;
		break;
	case OP_CREDIT_REQUEST:
		c->credit = true;
		break;
	case OP_RW:
		if (h->len > WINDOW - c->out_len) {
			reset_unknown(h);
			drop(c);
			break;
		}
		c->out_len += copy_out(e, sizeof(*h), c->out + c->out_len, h->len);
		flush_out(c);
		break;
	case OP_SHUTDOWN:
		if (!(h->flags & SHUT_SEND_BIT))
			break;
		reset_unknown(h);
		/* fall through */
	case OP_RST:
		c->last = true;
		flush_out(c);
		break;
	}
}

static void on_tx(VuDev *dev, int q)
{
	VuVirtq *vq = vu_get_queue(dev, q);
	VuVirtqElement *e;
	struct hdr h;

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {
		if (copy_out(e, 0, &h, sizeof(h)) == sizeof(h))
			from_guest(&h, e);
		vu_queue_push(dev, vq, e, 0);
		free(e);
	}
	vu_queue_notify(dev, vq);
}

static void on_other(VuDev *dev, int q) { }	/* pump() runs after every kick */

static void queue_started(VuDev *dev, int q, bool started)
{
	if (q > 2)
		return;
	vu_set_queue_handler(dev, vu_get_queue(dev, q), !started ? NULL : q == 1 ? on_tx : on_other);
	V.live[q] = started;
	pthread_mutex_lock(&V.lock);
	V.up = V.live[0] && V.live[1];
	pthread_mutex_unlock(&V.lock);
	if (q == 1 && started && V.log)
		V.log("vsock: channel to the guest ready");
}

static uint64_t get_features(VuDev *dev) { return 1ULL << 32; }
static void set_features(VuDev *dev, uint64_t f) { }
static uint64_t get_protocol_features(VuDev *dev) { return 1ULL << VHOST_USER_PROTOCOL_F_CONFIG; }

static int get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	uint64_t cid = GUEST_CID;

	memset(config, 0, len);
	memcpy(config, &cid, len < 8 ? len : 8);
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

static void on_panic(VuDev *dev, const char *err)
{
	if (V.log)
		V.log(err);
	V.quit = true;
}

static void set_watch(VuDev *dev, int fd, int cond, vu_watch_cb cb, void *data)
{
	int i;

	for (i = 0; i < V.nr_watches && V.watches[i].fd != fd; i++)
		;
	if (i == MAX_WATCHES)
		return;
	if (i == V.nr_watches)
		V.nr_watches++;
	V.watches[i].fd = fd;
	V.watches[i].cb = cb;
	V.watches[i].data = data;
}

static void remove_watch(VuDev *dev, int fd)
{
	for (int i = 0; i < V.nr_watches; i++)
		if (V.watches[i].fd == fd) {
			V.watches[i] = V.watches[--V.nr_watches];
			return;
		}
}

static void *serve(void *arg)
{
	int conn = accept4(V.listen_fd, NULL, NULL, SOCK_CLOEXEC);

	close(V.listen_fd);
	if (conn < 0 || !vu_init(&V.dev, 3, conn, on_panic, NULL, set_watch, remove_watch, &iface))
		goto out;
	while (!V.quit) {
		struct pollfd p[2 + MAX_WATCHES + MAX_CONNS];
		int n = 2, w;

		p[0] = (struct pollfd){ conn, POLLIN, 0 };
		p[1] = (struct pollfd){ V.wake[0], POLLIN, 0 };
		for (int i = 0; i < V.nr_watches; i++)
			p[n++] = (struct pollfd){ V.watches[i].fd, POLLIN, 0 };
		w = n;
		for (int i = 0; i < MAX_CONNS; i++) {
			struct conn *c = &V.conn[i];
			int ev = 0;

			if (__atomic_load_n(&c->used, __ATOMIC_ACQUIRE))
				ev = (can_send(c) ? POLLIN : 0) | (c->out_len ? POLLOUT : 0);
			p[n++] = (struct pollfd){ ev ? c->fd : -1, ev, 0 };
		}
		if (poll(p, n, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[0].revents & (POLLHUP | POLLERR))
			break;
		if ((p[0].revents & POLLIN) && !vu_dispatch(&V.dev))
			break;
		if (p[1].revents & POLLIN) {
			char b[64];

			while (read(V.wake[0], b, sizeof(b)) > 0)
				;
		}
		for (int i = 0; i < MAX_CONNS; i++)
			if ((p[w + i].revents & (POLLOUT | POLLERR | POLLHUP)) && V.conn[i].out_len)
				flush_out(&V.conn[i]);
		for (int i = 2; i < w; i++) {
			if (!(p[i].revents & POLLIN))
				continue;
			for (int k = 0; k < V.nr_watches; k++)
				if (V.watches[k].fd == p[i].fd) {
					V.watches[k].cb(&V.dev, VU_WATCH_IN, V.watches[k].data);
					break;
				}
		}
		pump();
	}
	vu_deinit(&V.dev);
out:
	if (conn >= 0)
		close(conn);
	pthread_mutex_lock(&V.lock);
	V.up = false;
	pthread_mutex_unlock(&V.lock);
	for (int i = 0; i < MAX_CONNS; i++)
		if (V.conn[i].used)
			drop(&V.conn[i]);
	V.nr_watches = V.nr_replies = 0;
	memset(V.live, 0, sizeof(V.live));
	return NULL;
}

int vsock_start(const char *path, void (*log)(const char *msg))
{
	static pthread_t t;
	static bool started;

	if (started)		/* the previous VM's thread ends with its kernel */
		pthread_join(t, NULL);
	started = false;
	V.quit = false;
	V.log = log;
	if (V.wake[0] < 0 && pipe2(V.wake, O_NONBLOCK | O_CLOEXEC))
		return -errno;
	V.listen_fd = gpu_listen(path);
	if (V.listen_fd < 0)
		return V.listen_fd;
	if (pthread_create(&t, NULL, serve, NULL))
		return -EAGAIN;
	started = true;
	return 0;
}

int vsock_connect(uint32_t port)
{
	int s[2], i, r = -1;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s))
		return -1;
	pthread_mutex_lock(&V.lock);
	for (i = 0; i < MAX_CONNS && V.conn[i].used; i++)
		;
	if (V.up && i < MAX_CONNS) {
		struct conn *c = &V.conn[i];

		c->out = malloc(WINDOW);
		if (c->out) {
			c->fd = s[0];
			c->port = port;
			c->local = V.next_port++;
			c->ask = true;
			__atomic_store_n(&c->used, true, __ATOMIC_RELEASE);
			r = s[1];
		}
	}
	pthread_mutex_unlock(&V.lock);
	if (r < 0) {
		close(s[0]);
		close(s[1]);
	} else if (write(V.wake[1], "", 1) < 0) {
	}
	return r;
}
