/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PHONET_CLIENT_H
#define PHONET_CLIENT_H

#include <stdio.h>
#include "isi_client.h"

struct pc_call {
	uint8_t id, status;
	bool active;
};

void pc_print(FILE *out, uint8_t device, uint8_t object, uint8_t resource,
	      const uint8_t *frame, size_t size);
int pc_call_session(struct pc_call *s, uint8_t resource, const uint8_t *frame,
		    size_t size);
int pc_tpdu(const uint8_t *frame, size_t size, const uint8_t **tpdu, size_t *length);
int pc_report(const uint8_t *frame, size_t size, const char *digits, uint8_t reference,
	      unsigned *status);
int pc_store(const char *dir, const uint8_t *frame, size_t size, char *name,
	     size_t capacity);

#endif
