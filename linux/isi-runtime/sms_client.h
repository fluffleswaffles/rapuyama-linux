/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SMS_CLIENT_H
#define SMS_CLIENT_H

#include <stdbool.h>
#include "isi_client.h"

#define SMS_PARTS 10

struct sms_part {
	size_t start, length, size;
	uint8_t tpdu[176];
};

int sms_submit_parts(struct sms_part *parts, unsigned capacity, uint8_t type,
		     const char *number, const char *text, uint8_t reference);
void sms_encode_send(struct isi_frame *f, const struct sms_part *p, bool more);
int sms_set_smsc(const char *number);
int sms_decode_send_resp(const uint8_t *frame, size_t size, uint8_t *reference);

#define SMS_CAUSE_SENDING_ONGOING 0x0015
#define SMS_CAUSE_NO_SMSC 0x000f
#define SMS_ONGOING_TRIES 15
#ifndef SMS_ONGOING_WAIT_MS
#define SMS_ONGOING_WAIT_MS 2000
#endif

int sms_submit_part(struct isi_client *c, const struct sms_part *p, bool more,
		    uint8_t *reference, const volatile int *stop);

#endif
