// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test harness: input-test <touch socket> <key socket>, driven by stdin lines:
 * "d|m|u|c <slot> <x> <y>" (down, move, up, cancel) or "k <code> <0|1>".
 */
#include <stdio.h>
#include <unistd.h>
#include "input_core.h"

static void say(const char *m) { fprintf(stderr, "%s\n", m); }

int main(int argc, char **argv)
{
	char l[100], c;
	int a, b, e;

	if (argc != 3 || input_start(INPUT_TOUCH, argv[1], say) || input_start(INPUT_KEYS, argv[2], say))
		return 1;
	while (fgets(l, sizeof(l), stdin)) {
		if (sscanf(l, "k %d %d", &a, &b) == 2)
			input_key(a, b);
		else if (sscanf(l, "%c %d %d %d", &c, &a, &b, &e) == 4)
			input_touch(a, b, e, c == 'd' ? TOUCH_DOWN : c == 'm' ? TOUCH_MOVE :
				    c == 'u' ? TOUCH_UP : TOUCH_CANCEL);
	}
	pause();
	return 0;
}
