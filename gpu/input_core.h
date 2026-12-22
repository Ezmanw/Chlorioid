/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_INPUT_CORE_H
#define SODIOID_INPUT_CORE_H

/* Virtual input devices the kernel connects to (virtio_uml.device=<sock>:18). */
enum input_kind { INPUT_TOUCH, INPUT_KEYS, INPUT_KEYBOARD, INPUT_MOUSE, INPUT_POINTER, INPUT_KINDS };

#define INPUT_ABS_MAX 32767	/* both axes, whatever the display size */
#define INPUT_CONTACTS 10

enum touch_action { TOUCH_MOVE, TOUCH_DOWN, TOUCH_UP, TOUCH_CANCEL };

/* Listen on path and serve the device on its own thread. 0 or -errno. */
int input_start(enum input_kind kind, const char *path,
		void (*log)(const char *msg));

/* Callable from any thread; ignored while the guest is not listening. */
void input_touch(int slot, int x, int y, enum touch_action action);
void input_key(int code, int pressed);	/* the full keyboard when there is one */
void input_mouse(int dx, int dy);
/* A mouse that says where it is, for a pointer drawn elsewhere. Bit n of buttons: BTN_LEFT + n */
void input_pointer(int x, int y, unsigned int buttons);
void input_button(int code, int pressed);	/* BTN_LEFT, ... */
void input_scroll(int dx120, int dy120);	/* 120 per notch, as Linux counts */

#endif
