// SPDX-License-Identifier: GPL-2.0
/* audiotap: see audiotap.h */
#define _GNU_SOURCE
#include "audiotap.h"
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define RATE 48000
#define CHANNELS 2

static int lfd = -1;
static int client[TAP_CLIENTS] = {-1, -1};
static char sockpath[108];

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void drop(int i)
{
	close(client[i]);
	client[i] = -1;
}

/* one record to one reader; a full reader loses the record, a dead one is closed */
static void send_to(int i, const void *msg, size_t n)
{
	if (send(client[i], msg, n, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN && errno != EINTR)
		drop(i);
}

static void fill(struct tap_hdr *h, int type, unsigned bytes)
{
	h->magic = TAP_MAGIC;
	h->type = (uint16_t)type;
	h->channels = CHANNELS;
	h->rate = RATE;
	h->bytes = bytes;
	h->ts_ns = now_ns();
}

int tap_open(const char *path)
{
	struct sockaddr_un a;
	char dir[108], *slash;
	if (strlen(path) >= sizeof(a.sun_path))
		return -1;
	snprintf(sockpath, sizeof(sockpath), "%s", path);
	snprintf(dir, sizeof(dir), "%s", path);
	if ((slash = strrchr(dir, '/')) && slash != dir) {
		*slash = 0;
		mkdir(dir, 0755);
	}
	lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (lfd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	strcpy(a.sun_path, path);
	unlink(path);
	if (bind(lfd, (void *)&a, sizeof(a)) || listen(lfd, 4)) {
		close(lfd);
		lfd = -1;
		return -1;
	}
	return 0;
}

void tap_poll(void)
{
	if (lfd < 0)
		return;
	for (;;) {
		int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			return;	/* EAGAIN: nobody waiting */
		int i = 0;
		while (i < TAP_CLIENTS && client[i] >= 0)
			i++;
		if (i == TAP_CLIENTS) {
			close(fd);
			continue;
		}
		client[i] = fd;
		struct tap_hdr h;
		fill(&h, TAP_FORMAT, 0);
		send_to(i, &h, sizeof(h));
	}
}

void tap_event(int type)
{
	struct tap_hdr h;
	fill(&h, type, 0);
	for (int i = 0; i < TAP_CLIENTS; i++)
		if (client[i] >= 0)
			send_to(i, &h, sizeof(h));
}

void tap_audio(const int16_t *frames, unsigned nframes)
{
	unsigned char msg[sizeof(struct tap_hdr) + 4096];
	unsigned bytes = nframes * CHANNELS * 2;
	int any = 0;
	for (int i = 0; i < TAP_CLIENTS; i++)
		any |= client[i] >= 0;
	if (!any || bytes > 4096)
		return;
	fill((struct tap_hdr *)msg, TAP_AUDIO, bytes);
	memcpy(msg + sizeof(struct tap_hdr), frames, bytes);
	for (int i = 0; i < TAP_CLIENTS; i++)
		if (client[i] >= 0)
			send_to(i, msg, sizeof(struct tap_hdr) + bytes);
}

void tap_close(void)
{
	for (int i = 0; i < TAP_CLIENTS; i++)
		if (client[i] >= 0)
			drop(i);
	if (lfd >= 0) {
		close(lfd);
		unlink(sockpath);
		lfd = -1;
	}
}
