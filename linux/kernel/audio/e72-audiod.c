// SPDX-License-Identifier: GPL-2.0
/* e5-audiod: ALSA playback on the Nokia E72 through the modem DSP (dsppcm.c), the E6 port's design
 * (upstream linux/isi-runtime/audio.c): programs play into the snd-aloop loopback card (the default
 * device, /etc/asound.conf), this daemon reads its capture side and feeds the DSP's PCM ring.
 *
 *   modprobe snd-aloop id=Loopback pcm_substreams=1 coherent_buffers=1   (e72-kernel: coherent_buffers)
 *   playback: hw:Loopback,0,0 (through plug: any format, converted to S16_LE 48000 Hz stereo)
 *   capture:  hw:Loopback,1,0, read here
 *
 * The DSP stream is opened while the loopback's "PCM Slave Active" control (device 1) says a program
 * plays and closed when it stops, so the output path is off when nothing plays. Volume: LEVEL/MUTE of
 * /etc/e5-volume (e72shell's side keys), applied in software. No alsa-lib: the ALSA control and PCM
 * ioctls directly. Runs as SCHED_FIFO 40, below the modem runtime (50).
 *
 * A copy of what plays (before the volume) is offered to a recorder on the socket of audiotap.h
 * (e5-tapdump is the reference reader); -t <path> changes it, -t - turns it off.
 *
 * usage: e5-audiod [-v] [-a dsp-address] [-s ring-size] [-t tap-socket]     (-v: log the DSP messages) */
#include "audiotap.h"
#include "dsppcm.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

#define QUEUE 20		/* blocks kept ahead of the DSP: 100 ms */
#define PERIOD 960		/* capture period, frames (as E6) */
#define BUFFER (PERIOD * 8)	/* capture buffer: 160 ms */
#define VOLUME_FILE "/etc/e5-volume"

static volatile sig_atomic_t stopped;
static void on_signal(int s) { (void)s; stopped = 1; }

static void msleep(unsigned ms)
{
	struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
	nanosleep(&t, NULL);
}

/* ---- ALSA control: the loopback card and its "PCM Slave Active" ---- */
static int find_card(char *ctlpath, size_t n)
{
	for (int c = 0; c < 8; c++) {
		char p[32];
		snprintf(p, sizeof(p), "/dev/snd/controlC%d", c);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		struct snd_ctl_card_info info;
		memset(&info, 0, sizeof(info));
		int ok = !ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) && !strcmp((char *)info.driver, "Loopback");
		close(fd);
		if (ok) {
			snprintf(ctlpath, n, "%s", p);
			return c;
		}
	}
	return -1;
}

static int slave_active(int ctl)
{
	struct snd_ctl_elem_value v;
	memset(&v, 0, sizeof(v));
	v.id.iface = SNDRV_CTL_ELEM_IFACE_PCM;
	v.id.device = 1;
	v.id.subdevice = 0;
	snprintf((char *)v.id.name, sizeof(v.id.name), "PCM Slave Active");
	if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_READ, &v))
		return -1;
	return v.value.integer.value[0] != 0;
}

/* ---- ALSA PCM: the loopback capture, S16_LE 2 x 48000 ---- */
static struct snd_mask *mask(struct snd_pcm_hw_params *p, int n) { return &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK]; }
static struct snd_interval *ival(struct snd_pcm_hw_params *p, int n) { return &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]; }
static void set_mask(struct snd_pcm_hw_params *p, int n, unsigned bit)
{
	struct snd_mask *m = mask(p, n);
	memset(m, 0, sizeof(*m));
	m->bits[bit / 32] = 1u << (bit % 32);
}
static void set_int(struct snd_pcm_hw_params *p, int n, unsigned v)
{
	struct snd_interval *i = ival(p, n);
	i->min = i->max = v;
	i->integer = 1;
}

static int capture_open(int card)
{
	char path[40];
	snprintf(path, sizeof(path), "/dev/snd/pcmC%dD1c", card);
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return -1;
	}
	struct snd_pcm_hw_params hw;
	memset(&hw, 0, sizeof(hw));
	for (int n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++)
		memset(mask(&hw, n), 0xff, sizeof(struct snd_mask));
	for (int n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++)
		ival(&hw, n)->max = UINT_MAX;
	hw.rmask = ~0u;
	hw.info = ~0u;
	set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	set_int(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set_int(&hw, SNDRV_PCM_HW_PARAM_RATE, 48000);
	set_int(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	set_int(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw)) {
		fprintf(stderr, "capture hw_params (S16_LE, 2 ch, 48000 Hz): %s; the player's format must match (plug)\n", strerror(errno));
		close(fd);
		return -1;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) || ioctl(fd, SNDRV_PCM_IOCTL_START)) {
		fprintf(stderr, "capture start: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* one 240-frame block; restarts the capture after an overrun. -1 = the device is gone */
static int capture_block(int fd, int16_t *frames, unsigned *overruns)
{
	unsigned got = 0;
	while (got < DSPPCM_FRAMES) {
		struct snd_xferi x = {.buf = frames + got * 2, .frames = DSPPCM_FRAMES - got};
		if (!ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &x)) {
			got += (unsigned)x.result;
			continue;
		}
		if (errno == EINTR && !stopped)
			continue;
		if (errno == EPIPE) {
			(*overruns)++;
			if (!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) && !ioctl(fd, SNDRV_PCM_IOCTL_START))
				continue;
		}
		return -1;
	}
	return 0;
}

/* ---- volume: /etc/e5-volume LEVEL=0..100, MUTE=0|1 -> 0..256 (square law) ---- */
static int volume = 256;
static struct timespec volume_mtime;
static void volume_check(void)
{
	struct stat st;
	if (stat(VOLUME_FILE, &st))
		return;
	if (st.st_mtim.tv_sec == volume_mtime.tv_sec && st.st_mtim.tv_nsec == volume_mtime.tv_nsec)
		return;
	volume_mtime = st.st_mtim;
	FILE *f = fopen(VOLUME_FILE, "r");
	int level = 100, mute = 0;
	char l[48];
	while (f && fgets(l, sizeof(l), f)) {
		if (!strncmp(l, "LEVEL=", 6))
			level = atoi(l + 6);
		else if (!strncmp(l, "MUTE=", 5))
			mute = atoi(l + 5);
	}
	if (f)
		fclose(f);
	level = level < 0 ? 0 : level > 100 ? 100 : level;
	volume = mute ? 0 : level * level * 256 / 10000;
}

/* one stream: from "PCM Slave Active" until it ends */
static void stream(struct dsppcm *p, int card, int ctl)
{
	unsigned overruns = 0, underruns = 0, rounds = 0;
	int cap = capture_open(card);
	if (cap < 0) {
		while (!stopped && slave_active(ctl) == 1)	/* do not retry in a tight loop */
			msleep(200);
		return;
	}
	int16_t f[DSPPCM_FRAMES * 2];
	p->writepos = 0;
	p->written = 0;
	volume_check();
	for (unsigned i = 0; i < QUEUE && !stopped; i++) {
		if (capture_block(cap, f, &overruns))
			goto out;
		tap_audio(f, DSPPCM_FRAMES);
		dsppcm_put(p, f, volume);
	}
	if (dsppcm_open(p)) {
		fprintf(stderr, "DSP stream open failed\n");
		goto out;
	}
	printf("stream started\n");
	tap_event(TAP_START);
	while (!stopped) {
		tap_poll();
		if (dsppcm_publish(p) < 0)
			break;
		if (dsppcm_queued(p) == 0)
			underruns++;
		while (!stopped && dsppcm_queued(p) < QUEUE * DSPPCM_BLOCK) {
			if (capture_block(cap, f, &overruns))
				goto out;
			tap_audio(f, DSPPCM_FRAMES);
			dsppcm_put(p, f, volume);
		}
		if (!(++rounds % 40)) {	/* every ~1 s */
			volume_check();
			if (slave_active(ctl) != 1)
				break;
		}
	}
out:
	tap_event(TAP_END);
	if (dsppcm_close(p))
		fprintf(stderr, "DSP stream close failed\n");
	close(cap);
	printf("stream ended: %u rounds, %llu bytes played, %u capture overruns, %u DSP underruns\n", rounds,
	       (unsigned long long)p->consumed, overruns, underruns);
}

int main(int argc, char **argv)
{
	unsigned long address, size;
	dsppcm_ring_default(&address, &size);	/* -a / -s below override it */
	int verbose = 0, c;
	const char *tap_path = TAP_PATH;
	while ((c = getopt(argc, argv, "va:s:t:")) != -1) {
		switch (c) {
		case 'v': verbose = 1; break;
		case 'a': address = strtoul(optarg, NULL, 0); break;
		case 's': size = strtoul(optarg, NULL, 0); break;
		case 't': tap_path = optarg; break;
		default:
			fprintf(stderr, "usage: e5-audiod [-v] [-a dsp-address] [-s ring-size] [-t tap-socket|-]\n");
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	struct sched_param sp = {.sched_priority = 40};
	if (sched_setscheduler(0, SCHED_FIFO, &sp))
		perror("SCHED_FIFO (continuing)");
	char ctlpath[32];
	int card = find_card(ctlpath, sizeof(ctlpath));
	if (card < 0) {
		fprintf(stderr, "no snd-aloop card (modprobe snd-aloop id=Loopback pcm_substreams=1 coherent_buffers=1)\n");
		return 1;
	}
	int ctl = open(ctlpath, O_RDONLY | O_CLOEXEC);
	struct dsppcm p;
	if (ctl < 0 || dsppcm_init(&p, address, size, verbose))
		return 1;
	printf("e5-audiod: loopback card %d, DSP ring %#lx (%lu bytes)\n", card, address, size);
	if (strcmp(tap_path, "-") && tap_open(tap_path))
		fprintf(stderr, "audio tap %s: %s (playback works without it)\n", tap_path, strerror(errno));
	while (!stopped) {
		tap_poll();
		int a = slave_active(ctl);
		if (a < 0) {
			fprintf(stderr, "PCM Slave Active: %s\n", strerror(errno));
			return 1;
		}
		if (a)
			stream(&p, card, ctl);
		else
			msleep(50);
	}
	tap_close();
	return 0;
}
