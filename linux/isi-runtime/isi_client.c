// SPDX-License-Identifier: GPL-2.0-only
/* shared AF_PHONET client for the USSD, call, SIM and SMS tools */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/phonet.h>
#include "isi_client.h"

#ifndef AF_PHONET
#define AF_PHONET 35
#endif

static int64_t milliseconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int isi_object(uint8_t fallback)
{
	const char *value = getenv("PHONET_LOCAL_OBJECT");
	char *end;
	unsigned long object;

	if (!value || !*value)
		return fallback;
	object = strtoul(value, &end, 0);
	if (*end || !object || object > 0xff)
		return -1;
	return object;
}

int isi_open(struct isi_client *c, uint8_t object)
{
	struct sockaddr_pn local = {
		.spn_family = AF_PHONET, .spn_dev = ISI_HOST, .spn_obj = object
	};

	memset(c, 0, sizeof(*c));
	c->fd = socket(AF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	if (c->fd < 0)
		return -1;
	if (bind(c->fd, (void *)&local, sizeof(local))) {
		int saved = errno;

		close(c->fd);
		c->fd = -1;
		errno = saved;
		return -1;
	}
	return 0;
}

void isi_close(struct isi_client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
}

int isi_send(struct isi_client *c, uint8_t resource, uint8_t tid,
	     const uint8_t *message, size_t size)
{
	uint8_t frame[ISI_FRAME_MAX + 1];
	struct sockaddr_pn destination = {
		.spn_family = AF_PHONET, .spn_resource = resource
	};

	if (!size || size > ISI_FRAME_MAX) {
		errno = EMSGSIZE;
		return -1;
	}
	frame[0] = tid;
	memcpy(frame + 1, message, size);
	if (sendto(c->fd, frame, size + 1, 0, (void *)&destination,
		   sizeof(destination)) != (ssize_t)size + 1)
		return -1;
	return 0;
}

int isi_subscribe(struct isi_client *c, const uint8_t *resources, unsigned count)
{
	uint8_t message[2 + 16];

	if (count > 16) {
		errno = EINVAL;
		return -1;
	}
	message[0] = 0x10;
	message[1] = count;
	memcpy(message + 2, resources, count);
	return isi_send(c, ISI_COMMGR, 0, message, 2 + count);
}

static ssize_t receive_now(struct isi_client *c, uint8_t *resource,
			   uint8_t *frame, size_t capacity, int timeout_ms)
{
	struct pollfd wait = {.fd = c->fd, .events = POLLIN};
	struct sockaddr_pn from;
	socklen_t length = sizeof(from);
	int64_t deadline = milliseconds() + timeout_ms;
	ssize_t size;

	for (;;) {
		int64_t left = deadline - milliseconds();
		int ready;

		if (left < 0)
			left = 0;
		ready = poll(&wait, 1, timeout_ms < 0 ? -1 : (int)left);
		if (ready < 0 && errno == EINTR)
			return -1;
		if (ready < 0)
			return -1;
		if (!ready) {
			errno = ETIMEDOUT;
			return -1;
		}
		size = recvfrom(c->fd, frame, capacity, MSG_TRUNC, (void *)&from,
				&length);
		if (size < 0)
			return -1;
		if ((size_t)size > capacity || size < 2)
			continue;
		*resource = from.spn_resource;
		return size;
	}
}

ssize_t isi_receive(struct isi_client *c, uint8_t *resource, uint8_t *frame,
		    size_t capacity, int timeout_ms)
{
	if (c->queued) {
		size_t size = c->queue[0].size;

		if (size > capacity) {
			errno = EMSGSIZE;
			return -1;
		}
		*resource = c->queue[0].resource;
		memcpy(frame, c->queue[0].frame, size);
		c->queued--;
		memmove(c->queue, c->queue + 1, c->queued * sizeof(c->queue[0]));
		return size;
	}
	return receive_now(c, resource, frame, capacity, timeout_ms);
}

bool isi_answer(uint8_t resource, const uint8_t *frame, size_t size,
		uint8_t want_resource, uint8_t tid, const uint8_t *accept,
		unsigned accepted)
{
	if (resource != want_resource || size < 2 || frame[0] != tid)
		return false;
	for (unsigned i = 0; i < accepted; i++)
		if (frame[1] == accept[i])
			return true;
	return false;
}

ssize_t isi_request(struct isi_client *c, uint8_t resource, uint8_t tid,
		    const struct isi_frame *message, const uint8_t *accept,
		    unsigned accepted, uint8_t *reply, size_t capacity,
		    int timeout_ms)
{
	int64_t deadline = milliseconds() + timeout_ms;

	if (message->overflow) {
		errno = EMSGSIZE;
		return -1;
	}
	if (isi_send(c, resource, tid, message->data, message->size))
		return -1;
	for (;;) {
		uint8_t from;
		int64_t left = deadline - milliseconds();
		ssize_t size;

		if (left <= 0) {
			errno = ETIMEDOUT;
			return -1;
		}
		size = receive_now(c, &from, reply, capacity, left);
		if (size < 0)
			return -1;
		if (isi_answer(from, reply, size, resource, tid, accept, accepted))
			return size;
		if (c->queued < ISI_QUEUED && (size_t)size <= ISI_FRAME_MAX) {
			c->queue[c->queued].resource = from;
			c->queue[c->queued].size = size;
			memcpy(c->queue[c->queued].frame, reply, size);
			c->queued++;
		}
	}
}

void isi_put(struct isi_frame *f, const void *data, size_t size)
{
	if (f->overflow || size > sizeof(f->data) - f->size) {
		f->overflow = true;
		return;
	}
	memcpy(f->data + f->size, data, size);
	f->size += size;
}

void isi_u8(struct isi_frame *f, uint8_t value)
{
	isi_put(f, &value, 1);
}

void isi_u16(struct isi_frame *f, uint16_t value)
{
	uint8_t bytes[] = {value >> 8, value};

	isi_put(f, bytes, 2);
}

void isi_u32(struct isi_frame *f, uint32_t value)
{
	uint8_t bytes[] = {value >> 24, value >> 16, value >> 8, value};

	isi_put(f, bytes, 4);
}

size_t isi_sb8(struct isi_frame *f, uint8_t id)
{
	size_t start = f->size;

	isi_u8(f, id);
	isi_u8(f, 0);
	return start;
}

size_t isi_sb16(struct isi_frame *f, uint16_t id)
{
	size_t start = f->size;

	isi_u16(f, id);
	isi_u16(f, 0);
	return start;
}

static size_t pad(struct isi_frame *f, size_t start)
{
	while (!f->overflow && (f->size - start) % 4)
		isi_u8(f, 0);
	return f->size - start;
}

void isi_sb8_end(struct isi_frame *f, size_t start)
{
	size_t size = pad(f, start);

	if (size > 0xff)
		f->overflow = true;
	if (!f->overflow)
		f->data[start + 1] = size;
}

void isi_sb16_end(struct isi_frame *f, size_t start)
{
	size_t size = pad(f, start);

	if (size > 0xffff)
		f->overflow = true;
	if (!f->overflow) {
		f->data[start + 2] = size >> 8;
		f->data[start + 3] = size;
	}
}

int isi_sb_next(const uint8_t *frame, size_t size, size_t *offset, bool wide,
		struct isi_sb *sb)
{
	size_t at = *offset, header = wide ? 4 : 2, length;

	if (at >= size)
		return 0;
	if (size - at < header)
		return -1;
	if (wide) {
		sb->id = frame[at] << 8 | frame[at + 1];
		length = frame[at + 2] << 8 | frame[at + 3];
	} else {
		sb->id = frame[at];
		length = frame[at + 1];
	}
	if (length < header || length > size - at)
		return -1;
	sb->data = frame + at;
	sb->size = length;
	*offset = at + length;
	return 1;
}

bool isi_sb_find(const uint8_t *frame, size_t size, size_t offset,
		 unsigned count, bool wide, unsigned id, struct isi_sb *sb)
{
	for (unsigned i = 0; i < count; i++) {
		if (isi_sb_next(frame, size, &offset, wide, sb) != 1)
			return false;
		if (sb->id == id)
			return true;
	}
	return false;
}

void isi_hex(char *out, size_t capacity, const uint8_t *data, size_t size)
{
	size_t at = 0;

	if (!capacity)
		return;
	*out = 0;
	for (size_t i = 0; i < size && at + 4 <= capacity; i++)
		at += snprintf(out + at, capacity - at, i ? " %02x" : "%02x", data[i]);
}

int isi_unhex(uint8_t *out, size_t capacity, const char *hex)
{
	size_t n = 0;
	int high = -1;

	for (; *hex; hex++) {
		int v;

		if (*hex == ' ')
			continue;
		if (*hex >= '0' && *hex <= '9')
			v = *hex - '0';
		else if (*hex >= 'a' && *hex <= 'f')
			v = *hex - 'a' + 10;
		else if (*hex >= 'A' && *hex <= 'F')
			v = *hex - 'A' + 10;
		else
			return -1;
		if (high < 0) {
			high = v;
			continue;
		}
		if (n == capacity)
			return -1;
		out[n++] = high << 4 | v;
		high = -1;
	}
	return high < 0 ? (int)n : -1;
}
