// SPDX-License-Identifier: GPL-2.0-only
/*
 * bt-audio
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <sbc/sbc.h>
#include <systemd/sd-bus.h>

#ifndef RUN
#define RUN "/run/bt"
#endif
#define ENDPOINT "/org/rapuyama/sbc"
#define SOURCE_UUID "0000110a-0000-1000-8000-00805f9b34fb"
#define TRANSPORT "org.bluez.MediaTransport1"

#define FREQ_48000 0x10
#define MODES 0x0f
#define MODE_JOINT 0x01
#define MODE_STEREO 0x02
#define MODE_DUAL 0x04
#define MODE_MONO 0x08
#define BLOCKS 0xf0
#define BLOCKS_16 0x10
#define SUBBANDS_8 0x04
#define SUBBANDS_4 0x08
#define ALLOC_LOUDNESS 0x01
#define ALLOC_SNR 0x02
#define BITPOOL_MAX 53
#define BITPOOL_HIGH 51

#define RTP 12
#define FRAMES_MAX 15
#define LINGER_MS 5000
#define STUCK_MS 100

static const uint8_t caps[4] = {
	FREQ_48000 | MODES,
	BLOCKS | SUBBANDS_8 | SUBBANDS_4 | ALLOC_LOUDNESS | ALLOC_SNR,
	2, BITPOOL_MAX,
};

static struct {
	sd_bus *bus;
	char transport[128];
	uint8_t config[4];
	int listener, client, out;
	size_t mtu;
	sbc_t sbc;
	int sbc_ready;
	uint8_t pcm[8192];
	size_t have;
	uint8_t packet[1100];
	size_t filled;
	unsigned frames, samples;
	uint16_t seq;
	uint32_t stamp;
	int64_t last;
	unsigned sent, dropped;
} a = { .listener = -1, .client = -1, .out = -1 };

static volatile sig_atomic_t stopped;

static void stop(int sig)
{
	(void)sig;
	stopped = 1;
}

static int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

static void release(void)
{
	if (a.out < 0)
		return;
	close(a.out);
	a.out = -1;
	if (a.transport[0])
		sd_bus_call_method(a.bus, "org.bluez", a.transport, TRANSPORT,
				   "Release", NULL, NULL, "");
	printf("released, %u packets, %u dropped\n", a.sent, a.dropped);
}

static int acquire(void)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	uint16_t in, out;
	int fd, r;

	r = sd_bus_call_method(a.bus, "org.bluez", a.transport, TRANSPORT,
			       "Acquire", &e, &m, "");
	if (r >= 0)
		r = sd_bus_message_read(m, "hqq", &fd, &in, &out);
	if (r < 0) {
		fprintf(stderr, "acquire: %s\n", e.message ? e.message : strerror(-r));
		goto end;
	}
	r = -EIO;
	a.out = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (a.out < 0)
		goto end;
	fcntl(a.out, F_SETFL, O_NONBLOCK);
	a.mtu = out < sizeof(a.packet) ? out : sizeof(a.packet);
	if (a.sbc_ready)
		sbc_finish(&a.sbc);
	a.sbc_ready = !sbc_init_a2dp(&a.sbc, 0, a.config, sizeof(a.config));
	a.sbc.endian = SBC_LE;
	/* the library starts at 32 whatever was argeed */
	a.sbc.bitpool = a.config[3] < BITPOOL_HIGH ? a.config[3] : BITPOOL_HIGH;
	a.have = a.frames = a.samples = a.sent = a.dropped = 0;
	a.filled = RTP + 1;
	if (!a.sbc_ready || sbc_get_codesize(&a.sbc) > sizeof(a.pcm) / 2 ||
	    a.filled + sbc_get_frame_length(&a.sbc) > a.mtu) {
		fprintf(stderr, "unusable stream, mtu %zu\n", a.mtu);
		release();
		goto end;
	}
	printf("acquired, mtu %zu, frame %zu, bitpool %u\n", a.mtu,
	       sbc_get_frame_length(&a.sbc), a.sbc.bitpool);
	r = 0;
end:
	sd_bus_message_unref(m);
	sd_bus_error_free(&e);
	return r;
}

static int flush_packet(void)
{
	uint8_t *p = a.packet;
	struct pollfd out = { .fd = a.out, .events = POLLOUT };
	ssize_t n;

	p[0] = 0x80;
	p[1] = 96;
	p[2] = a.seq >> 8;
	p[3] = a.seq;
	p[4] = a.stamp >> 24;
	p[5] = a.stamp >> 16;
	p[6] = a.stamp >> 8;
	p[7] = a.stamp;
	p[8] = p[9] = p[10] = 0;
	p[11] = 1;
	p[RTP] = a.frames;
	do {
		n = write(a.out, p, a.filled);
	} while (n < 0 && (errno == EINTR || (errno == EAGAIN && poll(&out, 1, STUCK_MS) > 0 && !(out.revents & (POLLERR | POLLHUP)))));
	if (n < 0 && errno != EAGAIN)
		return -errno;
	a.sent += n > 0;
	a.dropped += n < 0;
	a.seq++;
	a.stamp += a.samples;
	a.filled = RTP + 1;
	a.frames = a.samples = 0;
	return 0;
}

static int encode(void)
{
	size_t code = sbc_get_codesize(&a.sbc), length = sbc_get_frame_length(&a.sbc), at = 0;
	int r = 0;

	while (a.have - at >= code && r >= 0) {
		ssize_t n = 0;

		if (sbc_encode(&a.sbc, a.pcm + at, code, a.packet + a.filled,
			       sizeof(a.packet) - a.filled, &n) < 0)
			return -EIO;
		at += code;
		a.filled += n;
		a.samples += code / (a.sbc.mode == SBC_MODE_MONO ? 2 : 4);
		if (++a.frames == FRAMES_MAX || a.filled + length > a.mtu)
			r = flush_packet();
	}
	a.have -= at;
	memmove(a.pcm, a.pcm + at, a.have);
	return r;
}

static void drop_client(void)
{
	if (a.client >= 0)
		close(a.client);
	a.client = -1;
	a.have = 0;
}

static void heard(void)
{
	int16_t block[2048];
	ssize_t n = recv(a.client, block, sizeof(block), MSG_DONTWAIT);

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0 || n % 4) {
		drop_client();
		return;
	}
	a.last = now_ms();
	if (a.out < 0 && acquire()) {
		drop_client();
		return;
	}
	if (a.sbc.mode == SBC_MODE_MONO) {
		for (ssize_t i = 0; i < n / 4; i++)
			block[i] = (block[2 * i] + block[2 * i + 1]) / 2;
		n /= 2;
	}
	if (a.have + n > sizeof(a.pcm))
		a.have = 0;
	memcpy(a.pcm + a.have, block, n);
	a.have += n;
	if (encode() < 0) {
		fputs("the headset is gone\n", stderr);
		drop_client();
		release();
	}
}

static void offer(int on)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = RUN "/audio" };

	unlink(addr.sun_path);
	if (a.listener >= 0)
		close(a.listener);
	a.listener = -1;
	if (!on)
		return;
	a.listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (bind(a.listener, (void *)&addr, sizeof(addr)) || listen(a.listener, 1)) {
		perror("audio socket");
		close(a.listener);
		a.listener = -1;
	}
}

static void forget(void)
{
	offer(0);
	drop_client();
	a.transport[0] = 0;
	release();
}

static uint8_t best(uint8_t have, const uint8_t *order, int n)
{
	for (int i = 0; i < n; i++)
		if (have & order[i])
			return order[i];
	return 0;
}

static int choose(const uint8_t *c, size_t n, uint8_t out[4])
{
	uint8_t mode, blocks, bands, alloc;

	if (n != 4 || !(c[0] & FREQ_48000))
		return -EINVAL;
	mode = best(c[0], (uint8_t[]){ MODE_JOINT, MODE_STEREO, MODE_DUAL, MODE_MONO }, 4);
	blocks = best(c[1], (uint8_t[]){ BLOCKS_16, 0x20, 0x40, 0x80 }, 4);
	bands = best(c[1], (uint8_t[]){ SUBBANDS_8, SUBBANDS_4 }, 2);
	alloc = best(c[1], (uint8_t[]){ ALLOC_LOUDNESS, ALLOC_SNR }, 2);
	if (!mode || !blocks || !bands || !alloc)
		return -EINVAL;
	out[0] = FREQ_48000 | mode;
	out[1] = blocks | bands | alloc;
	out[2] = c[2] > 2 ? c[2] : 2;
	out[3] = c[3] < BITPOOL_MAX ? c[3] : BITPOOL_MAX;
	if ((mode & (MODE_DUAL | MODE_MONO)) && out[3] > 31)
		out[3] = 31;
	return out[2] <= out[3] ? 0 : -EINVAL;
}

static int select_configuration(sd_bus_message *m, void *data, sd_bus_error *e)
{
	const void *c;
	uint8_t out[4];
	size_t n;
	sd_bus_message *reply;
	int r = sd_bus_message_read_array(m, 'y', &c, &n);

	(void)data;
	if (r < 0)
		return r;
	if (choose(c, n, out))
		return sd_bus_error_set(e, "org.bluez.Error.InvalidArguments", "no common format");
	r = sd_bus_message_new_method_return(m, &reply);
	if (r < 0)
		return r;
	r = sd_bus_message_append_array(reply, 'y', out, sizeof(out));
	if (r >= 0)
		r = sd_bus_send(NULL, reply, NULL);
	sd_bus_message_unref(reply);
	return r < 0 ? r : 1;
}

static int set_configuration(sd_bus_message *m, void *data, sd_bus_error *e)
{
	const char *path, *key;
	int r = sd_bus_message_read(m, "o", &path), have = 0;

	(void)data;
	if (r >= 0)
		r = sd_bus_message_enter_container(m, 'a', "{sv}");
	while (r >= 0 && (r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
		r = sd_bus_message_read(m, "s", &key);
		if (r >= 0 && !strcmp(key, "Configuration")) {
			const void *c;
			size_t n;

			r = sd_bus_message_enter_container(m, 'v', "ay");
			if (r >= 0)
				r = sd_bus_message_read_array(m, 'y', &c, &n);
			if (r >= 0 && n == sizeof(a.config)) {
				memcpy(a.config, c, n);
				have = 1;
			}
			if (r >= 0)
				r = sd_bus_message_exit_container(m);
		} else if (r >= 0) {
			r = sd_bus_message_skip(m, "v");
		}
		if (r >= 0)
			r = sd_bus_message_exit_container(m);
	}
	if (r < 0)
		return r;
	if (!have || strlen(path) >= sizeof(a.transport))
		return sd_bus_error_set(e, "org.bluez.Error.InvalidArguments", "no configuration");
	forget();
	strcpy(a.transport, path);
	offer(1);
	printf("headset ready, %02x %02x %u..%u\n", a.config[0], a.config[1], a.config[2], a.config[3]);
	return sd_bus_reply_method_return(m, "");
}

static int clear_configuration(sd_bus_message *m, void *data, sd_bus_error *e)
{
	const char *path;

	(void)data;
	(void)e;
	if (sd_bus_message_read(m, "o", &path) >= 0 && !strcmp(path, a.transport)) {
		puts("headset gone");
		forget();
	}
	return sd_bus_reply_method_return(m, "");
}

static int endpoint_released(sd_bus_message *m, void *data, sd_bus_error *e)
{
	(void)data;
	(void)e;
	stopped = 1;
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable endpoint[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("SelectConfiguration", "ay", "ay", select_configuration, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("SetConfiguration", "oa{sv}", "", set_configuration, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("ClearConfiguration", "o", "", clear_configuration, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Release", "", "", endpoint_released, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END
};

static int register_endpoint(void)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	int r = sd_bus_message_new_method_call(a.bus, &m, "org.bluez", "/org/bluez/hci0",
					       "org.bluez.Media1", "RegisterEndpoint");

	if (r >= 0)
		r = sd_bus_message_append(m, "o", ENDPOINT);
	if (r >= 0)
		r = sd_bus_message_open_container(m, 'a', "{sv}");
	if (r >= 0)
		r = sd_bus_message_append(m, "{sv}{sv}{sv}", "UUID", "s", SOURCE_UUID,
					  "Codec", "y", 0, "Capabilities", "ay", 4,
					  caps[0], caps[1], caps[2], caps[3]);
	if (r >= 0)
		r = sd_bus_message_close_container(m);
	if (r >= 0)
		r = sd_bus_call(a.bus, m, 0, &e, NULL);
	if (r < 0)
		fprintf(stderr, "register: %s\n", e.message ? e.message : strerror(-r));
	sd_bus_message_unref(m);
	sd_bus_error_free(&e);
	return r;
}

int main(void)
{
	struct sigaction act = { .sa_handler = stop };
	int r;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setpriority(PRIO_PROCESS, 0, -10);
	sigaction(SIGTERM, &act, NULL);
	sigaction(SIGINT, &act, NULL);
	signal(SIGPIPE, SIG_IGN);
	r = sd_bus_open_system(&a.bus);
	if (r >= 0)
		r = sd_bus_add_object_vtable(a.bus, NULL, ENDPOINT, "org.bluez.MediaEndpoint1", endpoint, NULL);
	if (r >= 0)
		r = register_endpoint();
	if (r < 0) {
		fprintf(stderr, "bt-audio: %s\n", strerror(-r));
		return 1;
	}
	puts("waiting for a headset");
	while (!stopped) {
		struct pollfd p[3] = {
			{ .fd = sd_bus_get_fd(a.bus), .events = POLLIN },
			{ .fd = a.client, .events = POLLIN },
			{ .fd = a.client < 0 ? a.listener : -1, .events = POLLIN },
		};

		while ((r = sd_bus_process(a.bus, NULL)) > 0)
			;
		if (r < 0)
			break;
		sd_bus_flush(a.bus);
		p[1].fd = a.client;
		p[2].fd = a.client < 0 ? a.listener : -1;
		if (poll(p, 3, a.out < 0 ? -1 : 1000) < 0 && errno != EINTR)
			break;
		if (p[2].revents && p[2].fd == a.listener)
			a.client = accept4(a.listener, NULL, NULL, SOCK_CLOEXEC);
		if (p[1].revents)
			heard();
		if (a.out >= 0 && now_ms() - a.last > LINGER_MS)
			release();
	}
	forget();
	sd_bus_flush_close_unref(a.bus);
	return r < 0;
}
