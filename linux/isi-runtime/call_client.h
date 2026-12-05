/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CALL_CLIENT_H
#define CALL_CLIENT_H

#include "isi_client.h"

#define CALL_ID_CONFERENCE 0x10
#define CALL_ID_ACTIVE 0x80
#define CALL_ID_ALL 0xf0

enum {
	CALL_OP_HOLD = 0x01, CALL_OP_RETRIEVE, CALL_OP_SWAP,
	CALL_OP_CONFERENCE_BUILD, CALL_OP_CONFERENCE_SPLIT,
	CALL_OP_TRANSFER = 0xa1
};

struct call_info {
	uint8_t id, raw_id, mode, mode_info, status;
	char number[44];
};

int call_encode_dial(struct isi_frame *f, const char *number);
void call_encode_answer(struct isi_frame *f, uint8_t id);
void call_encode_release(struct isi_frame *f, uint8_t id);
void call_encode_control(struct isi_frame *f, uint8_t id, uint8_t operation);
void call_encode_status(struct isi_frame *f);
int call_encode_dtmf(struct isi_frame *f, const char *digits);
void call_encode_dtmf_stop(struct isi_frame *f);
int call_cause(const uint8_t *frame, size_t size);
const char *call_status_name(unsigned status);
const char *call_cause_name(int cause);
int call_decode_status(const uint8_t *frame, size_t size, struct call_info *calls,
		       unsigned capacity);

#endif
