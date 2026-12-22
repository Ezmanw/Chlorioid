/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_SND_CORE_H
#define SODIOID_SND_CORE_H

#include <stdbool.h>
#include <stdint.h>

/* The guest's speaker and microphone: a virtio sound card, always 48 kHz, stereo, 16 bits. */
#define SND_RATE 48000
#define SND_CHANNELS 2

/* running: the guest started or stopped playing. heard: what was played while
 * nobody called snd_pull(), 10 ms at a time. listening: it began or ended to record. All on the card's thread. */
int snd_start(const char *path, void (*log)(const char *msg), void (*running)(bool on),
	      void (*heard)(const int16_t *samples, int frames), void (*listening)(bool on));

/* From the audio output's callback: its clock drives the guest's. Fills up
 * with silence. Without a caller for a tenth of a second a timer takes over. */
void snd_pull(int16_t *samples, int frames);

/* From the microphone, one channel. The guest records silence without it. */
void snd_push(const int16_t *samples, int frames);

#endif
