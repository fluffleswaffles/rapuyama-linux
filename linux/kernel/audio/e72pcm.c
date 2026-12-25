// SPDX-License-Identifier: GPL-2.0
/* e5pcm: play a test tone through the modem DSP's PCM ring on the Nokia E72 (dsppcm.c).
 *
 * usage: e5pcm [-f Hz] [-t seconds, 0 = until SIGTERM/SIGINT] [-v volume %] [-q] [-a dsp-address] [-s ring-size] [-n]
 * -n: only print the plan; -q: no message dump. A stop signal ends the tone and closes the stream
 * properly. Prints "PLAYING <Hz> Hz" once the stream runs (e72shell's Sound test waits for it).
 * Runs as SCHED_FIFO 40 (below the modem runtime's 50) if it may. Exit status: 0 played, 1 failed. */
#include "dsppcm.h"
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define QUEUE 20	/* blocks kept ahead of the DSP: 100 ms */

static volatile sig_atomic_t stopped;
static void on_signal(int s) { (void)s; stopped = 1; }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static double phase, hz = 1000;
static void tone(int16_t *f, double amp)
{
	for (unsigned i = 0; i < DSPPCM_FRAMES; i++) {
		int16_t s = (int16_t)(sin(phase) * amp * 32767.0);
		phase += 2 * M_PI * hz / 48000.0;
		if (phase > 2 * M_PI)
			phase -= 2 * M_PI;
		f[i * 2] = f[i * 2 + 1] = s;
	}
}

int main(int argc, char **argv)
{
	double seconds = 3, amp = 0.5;
	unsigned long address, size;
	dsppcm_ring_default(&address, &size);	/* -a / -s below override it */
	int dry = 0, quiet = 0, c;
	while ((c = getopt(argc, argv, "f:t:v:a:s:nq")) != -1) {
		switch (c) {
		case 'f': hz = atof(optarg); break;
		case 't': seconds = atof(optarg); break;
		case 'v': amp = atof(optarg) / 100.0; amp = amp < 0 ? 0 : amp > 1 ? 1 : amp; break;
		case 'a': address = strtoul(optarg, NULL, 0); break;
		case 's': size = strtoul(optarg, NULL, 0); break;
		case 'n': dry = 1; break;
		case 'q': quiet = 1; break;
		default:
			fprintf(stderr, "usage: e5pcm [-f Hz] [-t seconds|0] [-v volume%%] [-q] [-a dsp-address] [-s ring-size] [-n]\n");
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("ring: DSP %#lx (physical %#lx), %lu bytes = %lu blocks; tone %.0f Hz, volume %.0f%%, %.1f s\n", address,
	       0x10000000ul + address, size, size / DSPPCM_BLOCK, hz, amp * 100, seconds);
	if (dry)
		return 0;
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	struct sched_param sp = {.sched_priority = 40};
	if (sched_setscheduler(0, SCHED_FIFO, &sp))
		perror("SCHED_FIFO (continuing)");

	struct dsppcm p;
	if (dsppcm_init(&p, address, size, !quiet))
		return 1;
	int16_t f[DSPPCM_FRAMES * 2];
	for (unsigned i = 0; i < QUEUE; i++) {
		tone(f, amp);
		dsppcm_put(&p, f, 256);
	}
	int result = 1;
	if (dsppcm_open(&p))
		goto out;
	printf("PLAYING %.0f Hz\n", hz);
	double start = now();
	unsigned rounds = 0, under = 0;
	while (!stopped && (seconds <= 0 || now() - start < seconds)) {
		int adv = dsppcm_publish(&p);
		if (adv < 0)
			goto out;
		if (dsppcm_queued(&p) == 0)
			under++;
		while (dsppcm_queued(&p) < QUEUE * DSPPCM_BLOCK) {
			tone(f, amp);
			dsppcm_put(&p, f, 256);
		}
		if (!quiet && (rounds < 3 || !(rounds % 100)))
			printf("round %u: +%d, queued %u\n", rounds, adv, dsppcm_queued(&p));
		rounds++;
	}
	printf("played %.2f s: %llu bytes consumed by the DSP, %u rounds, %u underruns\n", now() - start,
	       (unsigned long long)p.consumed, rounds, under);
	result = 0;
out:
	if (dsppcm_close(&p))
		result = 1;
	return result;
}
