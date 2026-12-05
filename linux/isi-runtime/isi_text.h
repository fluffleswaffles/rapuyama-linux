/* SPDX-License-Identifier: GPL-2.0-only */
/* 3GPP 23.038 text: GSM 7-bit default alphabet, UCS-2, data coding schemes */
#ifndef ISI_TEXT_H
#define ISI_TEXT_H

#include <stddef.h>
#include <stdint.h>

enum { TEXT_GSM7, TEXT_8BIT, TEXT_UCS2, TEXT_UCS2_LANGUAGE, TEXT_GSM7_LANGUAGE,
       TEXT_UNKNOWN };

int gsm7_septets(uint8_t *out, size_t capacity, const char *utf8);
size_t gsm7_pack(uint8_t *out, const uint8_t *septets, size_t count,
		 size_t first);
size_t gsm7_ussd_pack(uint8_t *out, const uint8_t *septets, size_t count);
size_t gsm7_utf8(char *out, size_t capacity, const uint8_t *packed,
		 size_t bytes, size_t from, size_t count);
size_t ucs2_utf8(char *out, size_t capacity, const uint8_t *ucs2, size_t bytes);
int utf8_ucs2(uint8_t *out, size_t capacity, const char *utf8);
size_t gsm7_unpacked_utf8(char *out, size_t capacity, const uint8_t *septets,
			  size_t count);
size_t utf8_put(char *out, size_t capacity, size_t at, unsigned value);
int cbs_alphabet(uint8_t dcs);
size_t ussd_text(char *out, size_t capacity, uint8_t dcs, const uint8_t *data,
		 size_t bytes);

#endif
