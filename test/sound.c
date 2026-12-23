/*
 * ALSA without a library: a stream that was written to and never started must
 * still play after it is prepared again, as PipeWire does after a hiccup.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void any(struct snd_pcm_hw_params *p)
{
	memset(p, 0, sizeof(*p));
	memset(p->masks, 0xff, sizeof(p->masks));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++)
		p->intervals[i].max = ~0u;
	p->rmask = ~0u;
	p->info = ~0u;
}

static void only(struct snd_pcm_hw_params *p, int which, unsigned int v)
{
	struct snd_interval *i = &p->intervals[which - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = v;
	i->integer = 1;
}

static void mask(struct snd_pcm_hw_params *p, int which, unsigned int v)
{
	memset(&p->masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(p->masks[0]));
	p->masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[v / 32] = 1u << (v % 32);
}

int main(int c, char **v)
{
	static short data[4800 * 2];
	struct snd_pcm_hw_params p;
	struct snd_xferi x = { .buf = data, .frames = 480 };
	int fd = open(c > 1 ? v[1] : "/dev/snd/pcmC0D0p", O_RDWR), bad = 0;

	any(&p);
	mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	only(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	only(&p, SNDRV_PCM_HW_PARAM_RATE, 48000);
	only(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 480);
	only(&p, SNDRV_PCM_HW_PARAM_PERIODS, 10);
	if (fd < 0 || ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p)) {
		perror("SOUND not opened");
		return 1;
	}
	for (int k = 0; k < 20; k++) {
		if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE)) {
			bad++;
			continue;
		}
		/* less than the threshold (1 by default here: started by hand) */
		struct snd_pcm_sw_params s = { .avail_min = 1, .start_threshold = 1 << 30, .stop_threshold = 4800, .period_step = 1, .boundary = 4800UL << 40 };

		ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s);
		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x))
			bad++;
		if (k % 5 == 4) {
			struct timespec a, b;

			clock_gettime(CLOCK_MONOTONIC, &a);
			if (ioctl(fd, SNDRV_PCM_IOCTL_START) || ioctl(fd, SNDRV_PCM_IOCTL_DRAIN))
				bad++;
			clock_gettime(CLOCK_MONOTONIC, &b);
			printf("SOUND played in %ld ms\n", (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
			fflush(stdout);
		}
	}
	printf("SOUND %d of 20 went wrong\nSOUND end\n", bad);
	return !!bad;
}
