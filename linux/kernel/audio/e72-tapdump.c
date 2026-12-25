// SPDX-License-Identifier: GPL-2.0
/* e5-tapdump: record what the programs play (e5-audiod's tap, audiotap.h) into a WAV file.
 * The time axis is the wall clock from the moment of the connection: silence (nothing playing, or
 * records a slow reader lost) is written as zeros, so the file lines up with a screen recording
 * started at the same time. It is also the reference for a recorder app reading the tap.
 *
 * usage: e5-tapdump [-t seconds, 0 = until SIGINT/SIGTERM] [-p socket] out.wav */
#include "audiotap.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopped;
static void on_signal(int s) { (void)s; stopped = 1; }

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void put32(unsigned char *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(unsigned char *p, unsigned v) { p[0] = v; p[1] = v >> 8; }

static void wav_header(int fd, uint32_t rate, unsigned ch, uint32_t datalen)
{
	unsigned char h[44];
	memset(h, 0, sizeof(h));
	memcpy(h, "RIFF", 4);
	put32(h + 4, 36 + datalen);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16);
	put16(h + 20, 1);	/* PCM */
	put16(h + 22, ch);
	put32(h + 24, rate);
	put32(h + 28, rate * ch * 2);
	put16(h + 32, ch * 2);
	put16(h + 34, 16);
	memcpy(h + 36, "data", 4);
	put32(h + 40, datalen);
	if (pwrite(fd, h, sizeof(h), 0) != (ssize_t)sizeof(h))
		perror("wav header");
}

static void zeros(int fd, uint64_t bytes)
{
	static const char z[4096];
	while (bytes) {
		size_t n = bytes < sizeof(z) ? (size_t)bytes : sizeof(z);
		if (write(fd, z, n) != (ssize_t)n)
			return;
		bytes -= n;
	}
}

int main(int argc, char **argv)
{
	double seconds = 0;
	const char *path = TAP_PATH;
	int c;
	while ((c = getopt(argc, argv, "t:p:")) != -1) {
		if (c == 't') seconds = atof(optarg);
		else if (c == 'p') path = optarg;
		else { fprintf(stderr, "usage: e5-tapdump [-t seconds] [-p socket] out.wav\n"); return 2; }
	}
	if (optind >= argc) { fprintf(stderr, "usage: e5-tapdump [-t seconds] [-p socket] out.wav\n"); return 2; }
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	if (s < 0 || connect(s, (void *)&a, sizeof(a))) {
		fprintf(stderr, "%s: %s (is e5-audiod running?)\n", path, strerror(errno));
		return 1;
	}
	int out = open(argv[optind], O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (out < 0) { perror(argv[optind]); return 1; }
	unsigned char hdr[44] = {0};
	if (write(out, hdr, 44) != 44) return 1;

	uint64_t t0 = now_ns(), end = seconds > 0 ? t0 + (uint64_t)(seconds * 1e9) : 0;
	uint32_t rate = 48000;
	unsigned ch = 2;
	uint64_t written = 0, padded = 0, lost = 0, blocks = 0;	/* bytes, bytes, count, count */
	unsigned char buf[sizeof(struct tap_hdr) + 4096];
	while (!stopped && (!end || now_ns() < end)) {
		ssize_t n = recv(s, buf, sizeof(buf), 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < (ssize_t)sizeof(struct tap_hdr))
			break;	/* the daemon went away */
		struct tap_hdr *h = (void *)buf;
		if (h->magic != TAP_MAGIC)
			break;
		if (h->type == TAP_FORMAT) {
			rate = h->rate;
			ch = h->channels;
		} else if (h->type == TAP_AUDIO && h->bytes && n == (ssize_t)(sizeof(*h) + h->bytes)) {
			unsigned fb = ch * 2;
			/* where on the wall-clock axis this block belongs, in bytes */
			uint64_t want = (h->ts_ns > t0 ? (h->ts_ns - t0) : 0) * rate / 1000000000ull * fb;
			/* a block is read when its data had played: it ENDS about now; place its start */
			uint64_t len = h->bytes;
			want = want > len ? want - len : 0;
			/* pad only for real gaps (> 10 ms): the read times jitter by a few ms */
			if (want > written + rate / 100 * fb) {
				uint64_t gap = want - written;
				zeros(out, gap);
				written += gap;
				padded += gap;
				lost++;
			}
			if (write(out, buf + sizeof(*h), len) != (ssize_t)len)
				break;
			written += len;
			blocks++;
		}
	}
	wav_header(out, rate, ch, (uint32_t)written);
	close(out);
	printf("%llu blocks, %.2f s of audio, %.2f s of silence/gaps in %llu places; %s\n", (unsigned long long)blocks,
	       (double)(written - padded) / (rate * ch * 2.0), (double)padded / (rate * ch * 2.0), (unsigned long long)lost, argv[optind]);
	return 0;
}
