/* SPDX-License-Identifier: GPL-2.0-only */
/* AF_PHONET request/response client, ISI frame builder and subblock walker */
#ifndef ISI_CLIENT_H
#define ISI_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define ISI_HOST 0x6c
#define ISI_COMMGR 0x10
#define ISI_FRAME_MAX 1024
#define ISI_QUEUED 8

struct isi_client {
	int fd;
	uint8_t tid;
	unsigned queued;
	struct {
		uint8_t resource;
		uint16_t size;
		uint8_t frame[ISI_FRAME_MAX];
	} queue[ISI_QUEUED];
};

struct isi_frame {
	uint8_t data[ISI_FRAME_MAX];
	size_t size;
	bool overflow;
};

struct isi_sb {
	unsigned id;
	const uint8_t *data;
	size_t size;
};

int isi_open(struct isi_client *c, uint8_t object);
void isi_close(struct isi_client *c);
int isi_subscribe(struct isi_client *c, const uint8_t *resources, unsigned count);
int isi_send(struct isi_client *c, uint8_t resource, uint8_t tid,
	     const uint8_t *message, size_t size);
ssize_t isi_receive(struct isi_client *c, uint8_t *resource, uint8_t *frame,
		    size_t capacity, int timeout_ms);
ssize_t isi_request(struct isi_client *c, uint8_t resource, uint8_t tid,
		    const struct isi_frame *message, const uint8_t *accept,
		    unsigned accepted, uint8_t *reply, size_t capacity,
		    int timeout_ms);
bool isi_answer(uint8_t resource, const uint8_t *frame, size_t size,
		uint8_t want_resource, uint8_t tid, const uint8_t *accept,
		unsigned accepted);

void isi_put(struct isi_frame *f, const void *data, size_t size);
void isi_u8(struct isi_frame *f, uint8_t value);
void isi_u16(struct isi_frame *f, uint16_t value);
void isi_u32(struct isi_frame *f, uint32_t value);
size_t isi_sb8(struct isi_frame *f, uint8_t id);
size_t isi_sb16(struct isi_frame *f, uint16_t id);
void isi_sb8_end(struct isi_frame *f, size_t start);
void isi_sb16_end(struct isi_frame *f, size_t start);

int isi_sb_next(const uint8_t *frame, size_t size, size_t *offset, bool wide,
		struct isi_sb *sb);
bool isi_sb_find(const uint8_t *frame, size_t size, size_t offset,
		 unsigned count, bool wide, unsigned id, struct isi_sb *sb);

void isi_hex(char *out, size_t capacity, const uint8_t *data, size_t size);
int isi_unhex(uint8_t *out, size_t capacity, const char *hex);
int isi_object(uint8_t fallback);

#endif
