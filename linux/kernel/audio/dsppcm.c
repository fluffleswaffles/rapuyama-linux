// SPDX-License-Identifier: GPL-2.0
/* dsppcm: the modem DSP's PCM ring on the Nokia E72, see dsppcm.h.
 *
 * Protocol (E6 audio.c): DSP audio messages on ISI resource 0xf3, the firmware's audio server on 0x0b:
 *   0x32 open/close the PCM stream (0x33, status at 4)  0x3b/0x3d open/close the channel (0x3c/0x3e)
 *   0x3f route (0x40, status at 2)                       0x34 publish the write position (0x35 = read)
 *   audio server: 00 register an app, 14 controls (the five of E6 audio_start), 04 unregister
 * E72 differences: no 0x30 (Symbian sent it at its boot; a second one faults the DSP); the ring comes
 * from Symbian's MDAIF table (dsppcm.h); the DSP is device 0x7c (Phonet route added); no 0x51. */
#include "dsppcm.h"
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <linux/phonet.h>
#include <linux/rtnetlink.h>

#ifndef AF_PHONET
#define AF_PHONET 35
#endif
#define DSP_DEV 0x7c
#define ACODEC_KO "/card/linux/cell/rapuyama-acodec-clock.ko"

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int phonet_route(const char *ifname, uint8_t dev)
{
	struct {
		struct nlmsghdr nh;
		struct rtmsg rt;
		char attrs[32];
	} req;
	memset(&req, 0, sizeof(req));
	int nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (nl < 0)
		return -1;
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(req.rt));
	req.nh.nlmsg_type = RTM_NEWROUTE;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK;
	req.rt.rtm_family = AF_PHONET;
	req.rt.rtm_table = RT_TABLE_MAIN;
	req.rt.rtm_protocol = RTPROT_STATIC;
	req.rt.rtm_scope = RT_SCOPE_UNIVERSE;
	req.rt.rtm_type = RTN_UNICAST;
	req.rt.rtm_dst_len = 6;
	struct rtattr *rta = (void *)((char *)&req + NLMSG_ALIGN(req.nh.nlmsg_len));
	rta->rta_type = RTA_DST;
	rta->rta_len = RTA_LENGTH(1);
	*(uint8_t *)RTA_DATA(rta) = dev;
	req.nh.nlmsg_len = NLMSG_ALIGN(req.nh.nlmsg_len) + RTA_ALIGN(rta->rta_len);
	rta = (void *)((char *)&req + req.nh.nlmsg_len);
	rta->rta_type = RTA_OIF;
	rta->rta_len = RTA_LENGTH(4);
	*(uint32_t *)RTA_DATA(rta) = if_nametoindex(ifname);
	req.nh.nlmsg_len += RTA_ALIGN(rta->rta_len);
	if (send(nl, &req, req.nh.nlmsg_len, 0) < 0) {
		close(nl);
		return -1;
	}
	char buf[512];
	ssize_t n = recv(nl, buf, sizeof(buf), 0);
	close(nl);
	struct nlmsghdr *nh = (void *)buf;
	if (n < (ssize_t)sizeof(*nh) || nh->nlmsg_type != NLMSG_ERROR)
		return -1;
	int err = ((struct nlmsgerr *)NLMSG_DATA(nh))->error;
	return err == 0 || err == -EEXIST ? 0 : -1;
}

static void hex(const char *what, const unsigned char *b, size_t n)
{
	printf("%s", what);
	for (size_t i = 0; i < n && i < 32; i++)
		printf(" %02x", b[i]);
	printf(n > 32 ? " ...\n" : "\n");
}

/* body = message id + payload; reply[0] = transaction id, [1] = message id. Not cut short by signals:
 * closing messages need their replies too. */
static int exchange(struct dsppcm *p, int res, const unsigned char *body, size_t size, unsigned want,
		    unsigned char *reply, int show)
{
	unsigned char m[160];
	if (size + 1 > sizeof(m))
		return -1;
	while (recv(p->fd, reply, 256, MSG_DONTWAIT) > 0) {}
	p->tid = (unsigned char)(p->tid >= 0x7f || p->tid < 0x50 ? 0x50 : p->tid + 1);
	m[0] = p->tid;
	memcpy(m + 1, body, size);
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = (uint8_t)(res == 0xf3 ? DSP_DEV : 0), .spn_resource = (uint8_t)res};
	if (show)
		hex(res == 0xf3 ? ">> f3" : ">> 0b", m, size + 1);
	if (sendto(p->fd, m, size + 1, 0, (void *)&to, sizeof(to)) != (ssize_t)size + 1) {
		perror("dsppcm: ISI send");
		return -1;
	}
	double end = now() + 2;
	while (now() < end) {
		struct pollfd pf = {.fd = p->fd, .events = POLLIN};
		if (poll(&pf, 1, (int)((end - now()) * 1000) + 1) <= 0)
			continue;
		struct sockaddr_pn from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(p->fd, reply, 256, 0, (void *)&from, &fl);
		if (n < 2 || from.spn_resource != res || reply[0] != p->tid)
			continue;
		if (show)
			hex("<<   ", reply, (size_t)n);
		return reply[1] == want ? (int)n : -1;
	}
	fprintf(stderr, "dsppcm: no reply to %02x/%02x\n", res, body[0]);
	return -1;
}

static int dsp(struct dsppcm *p, const unsigned char *body, size_t size, unsigned want, unsigned status_at)
{
	unsigned char r[256];
	int n = exchange(p, 0xf3, body, size, want, r, p->verbose);
	if (n < (int)status_at + 2 || r[status_at] || r[status_at + 1]) {
		fprintf(stderr, "dsppcm: DSP message %02x failed\n", body[0]);
		return -1;
	}
	return 0;
}

static const unsigned char open_pcm[] = {0x32, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01, 0x00, 0x03, 0x02, 0x00, 0x00, 0x22};
static const unsigned char close_pcm[] = {0x32, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x03, 0x02, 0x00, 0x00, 0x22};
static const unsigned char open_channel[] = {0x3b, 0x00, 0x04, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x06, 0x00, 0x07};
static const unsigned char close_channel[] = {0x3d, 0x00, 0x04};
static const unsigned char route_open[129] = {0x3f, 0x00, 0x00, 0x00, 0x01, 0x00, 0x06, 0x00, 0x01, 0x00, 0x01, 0x00, 0x07, 0x00, 0xff};
static const unsigned char route_empty[129] = {0x3f, 0x00, 0xff};
static const unsigned char ctl[5][32] = {	/* E6 audio_start, app id at [1] */
	{0x14, 0, 0x06, 0, 0, 0, 0x01, 0x03, 0x08, 0x01, 0x00, 0x00, 0x0d, 0x00, 0x00},
	{0x14, 0, 0x04, 0, 0, 0, 0x01, 0x03, 0x08, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x14, 0, 0x04, 0, 0, 0, 0x01, 0x03, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00},
	{0x14, 0, 0x05, 0, 0, 0, 0x02, 0x03, 0x08, 0x0c, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x08, 0x05, 0x00, 0x00, 0x10, 0x00, 0x00},
	{0x14, 0, 0x05, 0, 0, 0, 0x03, 0x03, 0x08, 0x08, 0x00, 0x00, 0x01, 0x00, 0x00, 0x03, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x08, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00},
};
static const size_t ctl_len[5] = {15, 15, 15, 23, 31};

void dsppcm_ring_default(unsigned long *address, unsigned long *size)
{
	char line[128];
	unsigned long a, s;
	*address = DSPPCM_ADDRESS;
	*size = DSPPCM_SIZE;
	FILE *f = fopen(DSPPCM_RING_FILE, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "buffer0=%li %li", &a, &s) == 2) {
			/* the ring holds whole blocks: the rest of the buffer stays unused */
			*address = a;
			*size = s - s % DSPPCM_BLOCK;
			break;
		}
	fclose(f);
}

int dsppcm_init(struct dsppcm *p, unsigned long address, unsigned long size, int verbose)
{
	memset(p, 0, sizeof(*p));
	p->fd = -1;
	p->lock = -1;
	p->verbose = verbose;
	if (size % DSPPCM_BLOCK || size < 8 * DSPPCM_BLOCK || address % 4 || address < 0x140000 || address + size > 0x1ff000) {
		fprintf(stderr, "dsppcm: bad ring %#lx + %#lx\n", address, size);
		return -1;
	}
	if (access("/sys/module/rapuyama_acodec_clock", F_OK)) {	/* the codec interface clock, CGC 0x22 */
		int k = open(ACODEC_KO, O_RDONLY | O_CLOEXEC);
		if (k < 0 || (syscall(SYS_finit_module, k, "", 0) && errno != EEXIST))
			fprintf(stderr, "dsppcm: warning: ACodec clock module: %s\n", strerror(errno));
		if (k >= 0)
			close(k);
	}
	unsigned long physical = 0x10000000ul + address, page = physical & ~4095ul;
	int mem = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (mem < 0) {
		perror("dsppcm: /dev/mem");
		return -1;
	}
	unsigned char *map = mmap(NULL, (physical - page) + size, PROT_READ | PROT_WRITE, MAP_SHARED, mem, (off_t)page);
	close(mem);
	if (map == MAP_FAILED) {
		perror("dsppcm: mmap");
		return -1;
	}
	p->ring = (volatile uint32_t *)(map + (physical - page));
	p->size = (unsigned)size;
	if (phonet_route("phonet0", DSP_DEV))
		fprintf(stderr, "dsppcm: warning: Phonet route 0x%02x: %s\n", DSP_DEV, strerror(errno));
	p->fd = socket(AF_PHONET, SOCK_DGRAM | SOCK_CLOEXEC, PN_PROTO_PHONET);
	struct sockaddr_pn local = {.spn_family = AF_PHONET, .spn_dev = 0x6c, .spn_obj = 0};
	if (p->fd < 0 || bind(p->fd, (void *)&local, sizeof(local))) {
		perror("dsppcm: Phonet socket");
		return -1;
	}
	return 0;
}

void dsppcm_put(struct dsppcm *p, const int16_t *frames, int volume)
{
	/* channel planes of 240 int32 each; word stores into the uncached ring */
	volatile uint32_t *w = p->ring + p->writepos / 4;
	for (unsigned ch = 0; ch < 2; ch++)
		for (unsigned f = 0; f < DSPPCM_FRAMES; f++) {
			int32_t s = frames ? (int32_t)frames[f * 2 + ch] * volume : 0;	/* s16 << 8 at volume 256 = Q23 */
			w[ch * DSPPCM_FRAMES + f] = (uint32_t)s;
		}
	p->writepos = (p->writepos + DSPPCM_BLOCK) % p->size;
	p->written += DSPPCM_BLOCK;
}

static int audio_start(struct dsppcm *p)
{
	unsigned char r[256], b[40];
	const unsigned char reg[] = {0x00, 0x01, 0x00};
	int n = exchange(p, 0x0b, reg, sizeof(reg), 0x01, r, p->verbose);
	if (n < 4 || !r[2] || r[3])
		return -1;
	p->app = r[2];
	for (unsigned i = 0; i < 5; i++) {
		memcpy(b, ctl[i], ctl_len[i]);
		b[1] = (unsigned char)p->app;
		/* the output: control id 0c of the 4th message (E6: 4 = loudspeaker); E5_AUDIO_OUTPUT=<n>
		   (or the old E72_AUDIO_OUTPUT) overrides it while the earpiece / headphone values are tried out */
		const char *ao = getenv("E5_AUDIO_OUTPUT") ? getenv("E5_AUDIO_OUTPUT") : getenv("E72_AUDIO_OUTPUT");
		if (i == 3 && ao)
			b[12] = (unsigned char)strtoul(ao, NULL, 0);
		n = exchange(p, 0x0b, b, ctl_len[i], 0x15, r, p->verbose);
		if (n < 4 || r[3])
			return -1;
	}
	return 0;
}

static int stream_lock(struct dsppcm *p)
{
	if (p->lock >= 0)
		return 0;
	int fd = open(DSPPCM_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) {
		fprintf(stderr, "dsppcm: %s: %s\n", DSPPCM_LOCK, strerror(errno));
		return -1;
	}
	for (int waited = 0; flock(fd, LOCK_EX | LOCK_NB); waited += 50) {
		if (errno != EWOULDBLOCK || waited >= DSPPCM_LOCK_WAIT_MS) {
			fprintf(stderr, "dsppcm: another program plays through the DSP\n");
			close(fd);
			return -1;
		}
		usleep(50000);
	}
	p->lock = fd;
	return 0;
}

int dsppcm_open(struct dsppcm *p)
{
	if (stream_lock(p))
		return -1;
	if (dsp(p, open_pcm, sizeof(open_pcm), 0x33, 4))
		return -1;
	p->opened = 1;
	if (dsp(p, open_channel, sizeof(open_channel), 0x3c, 4))
		return -1;
	p->channel = 1;
	if (dsp(p, route_open, sizeof(route_open), 0x40, 2) || audio_start(p))
		return -1;
	p->lastread = 0;
	p->consumed = 0;
	return 0;
}

int dsppcm_publish(struct dsppcm *p)
{
	unsigned w = p->writepos;
	unsigned char m[13] = {0x34, 0, 0, (unsigned char)(w >> 24), (unsigned char)(w >> 16), (unsigned char)(w >> 8), (unsigned char)w,
			       0, 5, 0, 1, 2, 0}, r[256];
	int n = exchange(p, 0xf3, m, sizeof(m), 0x35, r, 0);
	if (n != 8 || r[2] || r[3]) {
		fprintf(stderr, "dsppcm: publish: bad reply (%d)\n", n);
		return -1;
	}
	unsigned readpos = (unsigned)r[4] << 24 | (unsigned)r[5] << 16 | (unsigned)r[6] << 8 | r[7];
	if (readpos >= p->size || readpos % 8) {
		fprintf(stderr, "dsppcm: read position %u out of the ring\n", readpos);
		return -1;
	}
	unsigned advance = (readpos + p->size - p->lastread) % p->size;
	p->lastread = readpos;
	p->consumed += advance;
	if (p->consumed > p->written)	/* the DSP read past our data: underrun, it played stale blocks */
		p->consumed = p->written;
	return (int)advance;
}

int dsppcm_close(struct dsppcm *p)
{
	int failed = 0;
	unsigned char r[256];
	if (p->app) {
		unsigned char b[] = {0x04, (unsigned char)p->app, 0x00};
		exchange(p, 0x0b, b, sizeof(b), 0x05, r, p->verbose);
		p->app = 0;
	}
	if (p->opened && dsp(p, close_pcm, sizeof(close_pcm), 0x33, 4))
		failed = 1;
	p->opened = 0;
	if (p->channel) {
		if (dsp(p, route_empty, sizeof(route_empty), 0x40, 2))
			failed = 1;
		if (dsp(p, close_channel, sizeof(close_channel), 0x3e, 4))
			failed = 1;
		p->channel = 0;
	}
	if (p->lock >= 0) {
		close(p->lock);	/* drops the flock */
		p->lock = -1;
	}
	return failed ? -1 : 0;
}
