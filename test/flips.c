// SPDX-License-Identifier: GPL-2.0-or-later
/* In the guest, as root and without a desktop: shows pictures one after another
 * and says how far apart the kernel says they were, and how far apart they
 * should be. A pause in the middle must not move the clock of the screen. */
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CHECK(x) do { if (x) { printf("%s: %s\n", #x, strerror(errno)); return 1; } } while (0)

int main(void)
{
	uint32_t crtc[8], conn[8], enc[8], fbs[8], fb[2];
	struct drm_mode_modeinfo mode[64];
	uint32_t props[64], encs[8];
	uint64_t vals[64];
	struct drm_mode_card_res res = { .crtc_id_ptr = (uintptr_t)crtc, .connector_id_ptr = (uintptr_t)conn, .encoder_id_ptr = (uintptr_t)enc,
		.fb_id_ptr = (uintptr_t)fbs, .count_crtcs = 8, .count_connectors = 8, .count_encoders = 8, .count_fbs = 8 };
	struct drm_mode_get_connector c = { .modes_ptr = (uintptr_t)mode, .props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)vals,
		.encoders_ptr = (uintptr_t)encs, .count_modes = 64, .count_props = 64, .count_encoders = 8 };
	int fd = open("/dev/dri/card0", O_RDWR), n = 200, early = 0, late = 0, off = 0;
	double want, last = 0, first = 0, sum = 0;
	uint32_t seq = 0, seq0 = 0;

	CHECK(fd < 0);
	CHECK(ioctl(fd, DRM_IOCTL_SET_MASTER, 0) && errno != EINVAL);
	CHECK(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res));
	c.connector_id = conn[0];
	CHECK(ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c));
	want = mode[0].htotal * (double)mode[0].vtotal / mode[0].clock;	/* ms */
	for (int i = 0; i < 2; i++) {
		struct drm_mode_create_dumb d = { .width = mode[0].hdisplay, .height = mode[0].vdisplay, .bpp = 32 };
		struct drm_mode_fb_cmd f = { .width = d.width, .height = d.height, .bpp = 32, .depth = 24 };

		CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d));
		f.pitch = d.pitch;
		f.handle = d.handle;
		CHECK(ioctl(fd, DRM_IOCTL_MODE_ADDFB, &f));
		fb[i] = f.fb_id;
	}
	struct drm_mode_crtc set = { .set_connectors_ptr = (uintptr_t)&conn[0], .count_connectors = 1, .crtc_id = crtc[0], .fb_id = fb[0],
		.mode_valid = 1, .mode = mode[0] };
	CHECK(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set));
	for (int i = 0; i < n; i++) {
		struct drm_mode_crtc_page_flip p = { .crtc_id = crtc[0], .fb_id = fb[i & 1], .flags = DRM_MODE_PAGE_FLIP_EVENT };
		struct pollfd pf = { fd, POLLIN, 0 };
		struct drm_event_vblank e;
		double t;

		if (i == n / 2)
			usleep(123456);
		CHECK(ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &p));
		if (poll(&pf, 1, 2000) != 1 || read(fd, &e, sizeof(e)) != sizeof(e)) {
			printf("picture %d never came\n", i);
			return 1;
		}
		t = e.tv_sec * 1e3 + e.tv_usec / 1e3;
		if (i) {
			double k = (t - last) / want, whole = (double)(long)(k + 0.5);

			early += k < 0.5;
			late += k > 1.5;
			off += k - whole > 0.1 || whole - k > 0.1;
			sum += t - last;
		} else {
			first = t;
			seq0 = e.sequence;
		}
		last = t;
		seq = e.sequence;
	}
	printf("%ux%u: %d pictures, %.2f ms apart, %.2f wanted; %d too early, %d a tick or more late, %d off the grid; %u ticks counted, %.1f passed\n",
	       mode[0].hdisplay, mode[0].vdisplay, n, sum / (n - 1), want, early, late, off, seq - seq0, (last - first) / want);
	return early || off;
}
