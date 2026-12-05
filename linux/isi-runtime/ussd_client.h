/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USSD_CLIENT_H
#define USSD_CLIENT_H

#include <stdbool.h>
#include "isi_client.h"

enum { USSD_MT_REPLY = 1, USSD_COMMAND, USSD_REQUEST, USSD_NOTIFY, USSD_END };

#define USSD_TEXT 1024

struct ussd_message {
	uint8_t type, dcs;
	char text[USSD_TEXT];
};

void ussd_encode(struct isi_frame *f, uint8_t type, uint8_t dcs,
		 const uint8_t *data, size_t size);
int ussd_text_encode(const char *utf8, bool unpacked, uint8_t *dcs,
		     uint8_t *data, size_t capacity);
int ussd_decode(const uint8_t *frame, size_t size, struct ussd_message *m);
int ussd_failure(const uint8_t *frame, size_t size, char *why, size_t capacity);
void ussd_escape(char *out, size_t capacity, const char *text);

#endif
