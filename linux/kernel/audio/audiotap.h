// SPDX-License-Identifier: GPL-2.0
/* audiotap: a copy of what the programs play, for a recorder. Part of e5-audiod.
 *
 * e5-audiod serves an AF_UNIX SOCK_SEQPACKET socket (default TAP_PATH). Every message is one record
 * (SEQPACKET: whole or not at all), 24-byte header + data:
 *   TAP_FORMAT  sent once on connect: rate and channels of the audio (S16_LE interleaved)
 *   TAP_START   a program started playing        TAP_END   the stream ended
 *   TAP_AUDIO   `bytes` of S16_LE frames, ts_ns = CLOCK_MONOTONIC (ns) when the block was read
 * The audio is taken BEFORE the volume (a recording does not depend on the speaker volume).
 * A reader that is too slow loses whole TAP_AUDIO records (the gap shows in ts_ns); it never
 * slows down playback. Up to TAP_CLIENTS readers at once. */
#ifndef AUDIOTAP_H
#define AUDIOTAP_H
#include <stdint.h>

#define TAP_PATH "/run/e5-rt/audio-tap"
#define TAP_MAGIC 0x31543545u	/* "E5T1" */
#define TAP_CLIENTS 2
enum { TAP_FORMAT = 1, TAP_AUDIO = 2, TAP_START = 3, TAP_END = 4 };

struct tap_hdr {
	uint32_t magic;
	uint16_t type;
	uint16_t channels;
	uint32_t rate;
	uint32_t bytes;		/* data after the header */
	uint64_t ts_ns;
} __attribute__((packed));

int tap_open(const char *path);		/* 0 = listening, -1 = failed (playback works without it) */
void tap_poll(void);			/* accept new readers (never blocks) */
void tap_event(int type);		/* TAP_START / TAP_END */
void tap_audio(const int16_t *frames, unsigned nframes);	/* interleaved stereo, 48000 Hz */
void tap_close(void);
#endif
