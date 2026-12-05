/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef UICC_CLIENT_H
#define UICC_CLIENT_H

#include <stdbool.h>
#include "isi_client.h"

#define UICC_TYPE_SIM 0x01
#define UICC_TYPE_USIM 0x02

struct uicc_session {
	uint8_t type, application, client;
};

struct adn_entry {
	bool empty;
	uint8_t type;
	char name[128], number[24];
};

void uicc_encode_list(struct isi_frame *f);
void uicc_encode_activate(struct isi_frame *f, uint8_t type, uint8_t application);
void uicc_encode_file_info(struct isi_frame *f, const struct uicc_session *s);
int uicc_decode_records(const uint8_t *frame, size_t size);
void uicc_encode_adn(struct isi_frame *f, const struct uicc_session *s,
		     uint8_t record, const uint8_t *data, size_t size);
int uicc_decode_list(const uint8_t *frame, size_t size, struct uicc_session *s);
int uicc_decode_client(const uint8_t *frame, size_t size, struct uicc_session *s);
int uicc_decode_data(const uint8_t *frame, size_t size, const uint8_t **data,
		     size_t *length);
int adn_decode(const uint8_t *record, size_t size, struct adn_entry *e);
int adn_encode(uint8_t *record, size_t size, const char *name, const char *number);

#endif
