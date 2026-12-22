// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * virtio-input over vhost-user: a ten-finger touchscreen and the phone's side
 * keys. Names, product numbers and the touch protocol follow Kernarium's
 * (darwin/device/input/virtio), whose Android image has settings for them.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "libvhost-user.h"
#include "gpu_core.h"
#include "input_core.h"

#define MAX_WATCHES 8
#define RING 4096		/* events waiting for guest buffers */
#define MT_FINGER 0
#define MT_PALM 2

enum { CFG_NAME = 1, CFG_SERIAL, CFG_IDS, CFG_PROPS = 0x10, CFG_BITS, CFG_ABS };

struct input_config {
	uint8_t select, subsel, size, reserved[5];
	union {
		uint8_t bytes[128];
		uint32_t abs[5];	/* min max fuzz flat res */
		uint16_t ids[4];	/* bus vendor product version */
	} u;
} __attribute__((packed));

struct event { uint16_t type, code; int32_t value; };

struct watch { int fd; vu_watch_cb cb; void *data; };

struct input_dev {
	VuDev dev;		/* first: callbacks cast it back */
	enum input_kind kind;
	int listen_fd, wake[2];
	uint8_t select, subsel;
	bool quit;
	struct watch watches[MAX_WATCHES];
	int nr_watches;
	pthread_mutex_t lock;	/* everything below */
	bool live;		/* the guest's driver has started the queue */
	struct event ring[RING];
	unsigned int head, tail;
	unsigned int buttons;	/* of the pointer */
	int px, py;
	int notch[2];		/* scrolling not yet a full notch */
	struct { int id, x, y; } contact[INPUT_CONTACTS];
	int next_id;
};

static struct input_dev *devs[INPUT_KINDS];
static pthread_mutex_t devs_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*log_cb)(const char *msg);
static const uint16_t side_keys[] = {
	KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_POWER, KEY_BACK, KEY_HOMEPAGE,
};

static void logf_(const char *fmt, ...)
{
	char b[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (log_cb)
		log_cb(b);
}

/* ---- device configuration ---- */

static void set_bit(struct input_config *c, int bit)
{
	c->u.bytes[bit / 8] |= 1 << (bit % 8);
	if (c->size < bit / 8 + 1)
		c->size = bit / 8 + 1;
}

static void set_string(struct input_config *c, const char *s)
{
	c->size = strlen(s);
	memcpy(c->u.bytes, s, c->size);
}

static const struct { const char *name, *serial, *log; } about[INPUT_KINDS] = {
	[INPUT_TOUCH] = { "Kernarium Touchscreen", "kernarium-touch-0", "touchscreen" },
	[INPUT_KEYS] = { "Kernarium Keyboard", "kernarium-keyboard-0", "side keys" },
	[INPUT_KEYBOARD] = { "Chlorioid Keyboard", "chlorioid-keyboard-0", "keyboard" },
	[INPUT_MOUSE] = { "Chlorioid Mouse", "chlorioid-mouse-0", "mouse" },
	[INPUT_POINTER] = { "Chlorioid Pointer", "chlorioid-pointer-0", "pointer" },
};

static int get_config(VuDev *dev, uint8_t *config, uint32_t len)
{
	struct input_dev *d = (struct input_dev *)dev;
	bool touch = d->kind == INPUT_TOUCH;
	struct input_config c = { .select = d->select, .subsel = d->subsel };
	unsigned int i;

	switch (d->select) {
	case CFG_NAME:
		set_string(&c, about[d->kind].name);
		break;
	case CFG_SERIAL:
		set_string(&c, about[d->kind].serial);
		break;
	case CFG_IDS:
		c.u.ids[0] = BUS_VIRTUAL;
		c.u.ids[1] = 0x1af4;
		c.u.ids[2] = d->kind + 1;
		c.u.ids[3] = 1;
		c.size = sizeof(c.u.ids);
		break;
	case CFG_PROPS:
		if (touch && !d->subsel)
			set_bit(&c, INPUT_PROP_DIRECT);
		break;
	case CFG_BITS:
		if (touch && d->subsel == EV_KEY) {
			set_bit(&c, BTN_TOUCH);
		} else if (touch && d->subsel == EV_ABS) {
			static const uint8_t axes[] = {
				ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_POSITION_X,
				ABS_MT_POSITION_Y, ABS_MT_TOOL_TYPE, ABS_MT_TRACKING_ID,
			};
			for (i = 0; i < sizeof(axes); i++)
				set_bit(&c, axes[i]);
		} else if (d->kind == INPUT_KEYBOARD && d->subsel == EV_KEY) {
			for (i = KEY_ESC; i <= KEY_MICMUTE; i++)
				set_bit(&c, i);
		} else if (d->kind == INPUT_POINTER && d->subsel == EV_ABS) {
			set_bit(&c, ABS_X);
			set_bit(&c, ABS_Y);
		} else if ((d->kind == INPUT_MOUSE || d->kind == INPUT_POINTER) && d->subsel == EV_KEY) {
			for (i = BTN_LEFT; i <= BTN_EXTRA; i++)
				set_bit(&c, i);
		} else if (d->kind == INPUT_MOUSE && d->subsel == EV_REL) {
			static const uint8_t axes[] = {
				REL_X, REL_Y, REL_WHEEL, REL_HWHEEL,
				REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES,
			};
			for (i = 0; i < sizeof(axes); i++)
				set_bit(&c, axes[i]);
		} else if (d->kind == INPUT_KEYS && d->subsel == EV_KEY) {
			for (i = 0; i < sizeof(side_keys) / sizeof(side_keys[0]); i++)
				set_bit(&c, side_keys[i]);
		}
		break;
	case CFG_ABS:
		if (!touch && !(d->kind == INPUT_POINTER && d->subsel <= ABS_Y))
			break;
		c.size = sizeof(c.u.abs);
		switch (d->subsel) {
		case ABS_X: case ABS_Y: case ABS_MT_POSITION_X: case ABS_MT_POSITION_Y:
			c.u.abs[1] = INPUT_ABS_MAX;
			break;
		case ABS_MT_SLOT:
			c.u.abs[1] = INPUT_CONTACTS - 1;
			break;
		case ABS_MT_TOOL_TYPE:
			c.u.abs[1] = MT_PALM;
			break;
		case ABS_MT_TRACKING_ID:
			c.u.abs[1] = 65535;
			break;
		default:
			c.size = 0;
		}
		break;
	}
	memset(config, 0, len);
	memcpy(config, &c, len < sizeof(c) ? len : sizeof(c));
	return 0;
}

static int set_config(VuDev *dev, const uint8_t *data, uint32_t offset,
		      uint32_t size, uint32_t flags)
{
	struct input_dev *d = (struct input_dev *)dev;
	uint32_t i;

	for (i = 0; i < size; i++) {
		if (offset + i == 0)
			d->select = data[i];
		else if (offset + i == 1)
			d->subsel = data[i];
	}
	return 0;
}

/* ---- queues (device thread) ---- */

static void deliver(struct input_dev *d)
{
	VuVirtq *vq = vu_get_queue(&d->dev, 0);
	bool any = false;

	pthread_mutex_lock(&d->lock);
	while (d->live && d->head != d->tail) {
		VuVirtqElement *e = vu_queue_pop(&d->dev, vq, sizeof(*e));
		struct event *ev = &d->ring[d->head % RING];

		if (!e)
			break;	/* the guest kicks when it adds buffers */
		if (e->in_num && e->in_sg[0].iov_len >= sizeof(*ev)) {
			memcpy(e->in_sg[0].iov_base, ev, sizeof(*ev));
			d->head++;
			vu_queue_push(&d->dev, vq, e, sizeof(*ev));
		} else {
			vu_queue_push(&d->dev, vq, e, 0);
		}
		free(e);
		any = true;
	}
	pthread_mutex_unlock(&d->lock);
	if (any)
		vu_queue_notify(&d->dev, vq);
}

static void on_event_kick(VuDev *dev, int q) { deliver((struct input_dev *)dev); }

static void on_status_kick(VuDev *dev, int q)
{
	VuVirtq *vq = vu_get_queue(dev, q);
	VuVirtqElement *e;

	while ((e = vu_queue_pop(dev, vq, sizeof(*e)))) {	/* LEDs: none */
		vu_queue_push(dev, vq, e, 0);
		free(e);
	}
	vu_queue_notify(dev, vq);
}

static void queue_started(VuDev *dev, int q, bool started)
{
	struct input_dev *d = (struct input_dev *)dev;

	vu_set_queue_handler(dev, vu_get_queue(dev, q),
			     !started ? NULL : q ? on_status_kick : on_event_kick);
	if (q == 0) {
		pthread_mutex_lock(&d->lock);
		d->live = started;
		d->head = d->tail = 0;
		d->buttons = 0;
		d->px = d->py = -1;
		pthread_mutex_unlock(&d->lock);
		if (started)
			logf_("input: %s ready", about[d->kind].log);
	}
}

static uint64_t get_features(VuDev *dev)
{
	return (1ULL << 32) /* VIRTIO_F_VERSION_1 */;
}

static void set_features(VuDev *dev, uint64_t f) { }

static uint64_t get_protocol_features(VuDev *dev)
{
	return 1ULL << VHOST_USER_PROTOCOL_F_CONFIG;
}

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
	logf_("input: vhost-user error: %s", err);
	((struct input_dev *)dev)->quit = true;
}

static void set_watch(VuDev *dev, int fd, int cond, vu_watch_cb cb, void *data)
{
	struct input_dev *d = (struct input_dev *)dev;
	int i;

	for (i = 0; i < d->nr_watches && d->watches[i].fd != fd; i++)
		;
	if (i == MAX_WATCHES)
		return;
	if (i == d->nr_watches)
		d->nr_watches++;
	d->watches[i] = (struct watch){ fd, cb, data };
}

static void remove_watch(VuDev *dev, int fd)
{
	struct input_dev *d = (struct input_dev *)dev;
	int i;

	for (i = 0; i < d->nr_watches; i++)
		if (d->watches[i].fd == fd) {
			d->watches[i] = d->watches[--d->nr_watches];
			return;
		}
}

static void *serve(void *arg)
{
	struct input_dev *d = arg;
	int conn = accept4(d->listen_fd, NULL, NULL, SOCK_CLOEXEC), i, k;

	close(d->listen_fd);
	if (conn >= 0 && vu_init(&d->dev, 2, conn, on_panic, NULL, set_watch,
				 remove_watch, &iface)) {
		while (!d->quit) {
			struct pollfd p[MAX_WATCHES + 2];
			int n = 2;

			p[0] = (struct pollfd){ conn, POLLIN, 0 };
			p[1] = (struct pollfd){ d->wake[0], POLLIN, 0 };
			for (i = 0; i < d->nr_watches; i++)
				p[n++] = (struct pollfd){ d->watches[i].fd, POLLIN, 0 };
			if (poll(p, n, -1) < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (p[0].revents & (POLLHUP | POLLERR))
				break;
			if ((p[0].revents & POLLIN) && !vu_dispatch(&d->dev))
				break;
			if (p[1].revents & POLLIN) {
				char b[64];

				while (read(d->wake[0], b, sizeof(b)) > 0)
					;
				deliver(d);
			}
			for (i = 2; i < n; i++) {
				if (!(p[i].revents & POLLIN))
					continue;
				for (k = 0; k < d->nr_watches; k++)
					if (d->watches[k].fd == p[i].fd) {
						d->watches[k].cb(&d->dev, VU_WATCH_IN,
								 d->watches[k].data);
						break;
					}
			}
		}
		vu_deinit(&d->dev);
	}
	if (conn >= 0)
		close(conn);
	pthread_mutex_lock(&devs_lock);
	if (devs[d->kind] == d)
		devs[d->kind] = NULL;
	pthread_mutex_unlock(&devs_lock);
	close(d->wake[0]);
	close(d->wake[1]);
	free(d);
	return NULL;
}

int input_start(enum input_kind kind, const char *path, void (*log)(const char *msg))
{
	struct input_dev *d = calloc(1, sizeof(*d));
	pthread_t t;
	int i;

	if (!d)
		return -ENOMEM;
	log_cb = log;
	d->kind = kind;
	pthread_mutex_init(&d->lock, NULL);
	for (i = 0; i < INPUT_CONTACTS; i++)
		d->contact[i].id = -1;
	d->listen_fd = gpu_listen(path);
	if (d->listen_fd < 0) {
		i = d->listen_fd;
		free(d);
		return i;
	}
	if (pipe2(d->wake, O_NONBLOCK | O_CLOEXEC)) {
		i = -errno;
		close(d->listen_fd);
		free(d);
		return i;
	}
	pthread_mutex_lock(&devs_lock);
	devs[kind] = d;
	pthread_mutex_unlock(&devs_lock);
	if (pthread_create(&t, NULL, serve, d))
		return -EAGAIN;
	pthread_detach(t);
	return 0;
}

/* ---- events (any thread) ---- */

static void put(struct input_dev *d, int type, int code, int value)
{
	d->ring[d->tail++ % RING] = (struct event){ type, code, value };
}

/* The device, locked and with room for one report, or NULL. */
static struct input_dev *begin(enum input_kind kind)
{
	struct input_dev *d;

	pthread_mutex_lock(&devs_lock);
	d = devs[kind];
	if (d) {
		pthread_mutex_lock(&d->lock);
		if (d->live && d->tail - d->head < RING - 32)
			return d;
		pthread_mutex_unlock(&d->lock);
	}
	pthread_mutex_unlock(&devs_lock);
	return NULL;
}

static void end(struct input_dev *d)
{
	pthread_mutex_unlock(&d->lock);
	if (write(d->wake[1], "", 1) < 0) { }	/* full: already awake */
	pthread_mutex_unlock(&devs_lock);
}

static void report(struct input_dev *d, int slot, int tool, bool id_changed, bool pos)
{
	int i, first = -1;

	for (i = 0; i < INPUT_CONTACTS && first < 0; i++)
		if (d->contact[i].id >= 0)
			first = i;
	put(d, EV_KEY, BTN_TOUCH, first >= 0);
	put(d, EV_ABS, ABS_MT_SLOT, slot);
	if (tool >= 0)
		put(d, EV_ABS, ABS_MT_TOOL_TYPE, tool);
	if (id_changed)
		put(d, EV_ABS, ABS_MT_TRACKING_ID, d->contact[slot].id);
	if (pos) {
		put(d, EV_ABS, ABS_MT_POSITION_X, d->contact[slot].x);
		put(d, EV_ABS, ABS_MT_POSITION_Y, d->contact[slot].y);
	}
	if (first < 0)
		first = slot;
	put(d, EV_ABS, ABS_X, d->contact[first].x);
	put(d, EV_ABS, ABS_Y, d->contact[first].y);
	put(d, EV_SYN, SYN_REPORT, 0);
}

static int clamp(int v) { return v < 0 ? 0 : v > INPUT_ABS_MAX ? INPUT_ABS_MAX : v; }

void input_touch(int slot, int x, int y, enum touch_action action)
{
	struct input_dev *d;
	bool was;

	if (slot < 0 || slot >= INPUT_CONTACTS || !(d = begin(INPUT_TOUCH)))
		return;
	was = d->contact[slot].id >= 0;
	x = clamp(x);
	y = clamp(y);
	switch (action) {
	case TOUCH_DOWN:
	case TOUCH_MOVE:
		if (action == TOUCH_MOVE && (!was || (x == d->contact[slot].x &&
						     y == d->contact[slot].y)))
			break;
		if (!was) {
			d->contact[slot].id = d->next_id;
			d->next_id = (d->next_id + 1) & 0xffff;
		}
		d->contact[slot].x = x;
		d->contact[slot].y = y;
		report(d, slot, was ? -1 : MT_FINGER, !was, true);
		break;
	case TOUCH_CANCEL:
		if (was)	/* Android drops a contact that turns into a palm */
			report(d, slot, MT_PALM, false, false);
		/* fall through */
	case TOUCH_UP:
		if (!was)
			break;
		d->contact[slot].id = -1;
		report(d, slot, -1, true, false);
		break;
	}
	end(d);
}

void input_key(int code, int pressed)
{
	struct input_dev *d = NULL;
	bool side = false;
	size_t i;

	/* Android wants the phone's own keys on a device of their own */
	for (i = 0; i < sizeof(side_keys) / sizeof(*side_keys); i++)
		side = side || side_keys[i] == code;
	if (side)
		d = begin(INPUT_KEYS);
	if (!d && !(d = begin(INPUT_KEYBOARD)) && !(d = begin(INPUT_KEYS)))
		return;
	put(d, EV_KEY, code, !!pressed);
	put(d, EV_SYN, SYN_REPORT, 0);
	end(d);
}

void input_mouse(int dx, int dy)
{
	struct input_dev *d = dx || dy ? begin(INPUT_MOUSE) : NULL;

	if (!d)
		return;
	if (dx)
		put(d, EV_REL, REL_X, dx);
	if (dy)
		put(d, EV_REL, REL_Y, dy);
	put(d, EV_SYN, SYN_REPORT, 0);
	end(d);
}

void input_pointer(int x, int y, unsigned int buttons)
{
	struct input_dev *d = begin(INPUT_POINTER);
	unsigned int changed;
	int i;

	if (!d)
		return;
	x = clamp(x);
	y = clamp(y);
	buttons &= (1u << (BTN_EXTRA - BTN_LEFT + 1)) - 1;
	changed = buttons ^ d->buttons;
	if (x != d->px || y != d->py) {
		put(d, EV_ABS, ABS_X, x);
		put(d, EV_ABS, ABS_Y, y);
	}
	/* One report: a click cannot overtake the move that led to it */
	for (i = 0; changed >> i; i++)
		if (changed >> i & 1)
			put(d, EV_KEY, BTN_LEFT + i, buttons >> i & 1);
	if (changed || x != d->px || y != d->py)
		put(d, EV_SYN, SYN_REPORT, 0);
	d->px = x;
	d->py = y;
	d->buttons = buttons;
	end(d);
}

void input_button(int code, int pressed)
{
	struct input_dev *d = code >= BTN_LEFT && code <= BTN_EXTRA ? begin(INPUT_MOUSE) : NULL;

	if (!d)
		return;
	put(d, EV_KEY, code, !!pressed);
	put(d, EV_SYN, SYN_REPORT, 0);
	end(d);
}

void input_scroll(int dx120, int dy120)
{
	static const int hi[2] = { REL_HWHEEL_HI_RES, REL_WHEEL_HI_RES }, lo[2] = { REL_HWHEEL, REL_WHEEL };
	int v[2] = { dx120, dy120 }, i;
	struct input_dev *d = dx120 || dy120 ? begin(INPUT_MOUSE) : NULL;

	if (!d)
		return;
	for (i = 0; i < 2; i++) {
		if (!v[i])
			continue;
		put(d, EV_REL, hi[i], v[i]);
		d->notch[i] += v[i];
		if (d->notch[i] / 120)
			put(d, EV_REL, lo[i], d->notch[i] / 120);
		d->notch[i] %= 120;
	}
	put(d, EV_SYN, SYN_REPORT, 0);
	end(d);
}
