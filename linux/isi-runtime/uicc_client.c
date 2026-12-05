// SPDX-License-Identifier: GPL-2.0-only
/* modem-sim: the SIM phonebook (EF_ADN) over PN_UICC 0x8c file access */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isi_client.h"
#include "isi_text.h"
#include "uicc_client.h"

#define PN_UICC 0x8c
#define APPLICATION_REQ 0x06
#define APPLICATION_RESP 0x07
#define APPL_CMD_REQ 0x0c
#define APPL_CMD_RESP 0x0d
#define APPL_LIST 0x01
#define APPL_HOST_ACTIVATE 0x03
#define READ_LINEAR_FIXED 0x23
#define UPDATE_LINEAR_FIXED 0x24
#define FILE_INFO 0x25
#define SB_FCI 0x1c
#define CARD_ICC 0x01
#define CARD_UICC 0x02
#define SB_APPL_DATA_OBJECT 0x02
#define SB_APPLICATION 0x03
#define SB_APPL_INFO 0x04
#define SB_APPL_PATH 0x0d
#define SB_FILE_DATA 0x0f
#define SB_LINEAR_FIXED 0x13
#define SB_CLIENT 0x1f
#define START_UP_NO_INIT_PROC 0x00
#define SFI_NOT_PRESENT 0x00
#define MF_FILE 0x3f00
#define APPL_FILE_ID 0x7f10
#define PB_ADN_FID 0x6f3a
#define TID 0x21

void uicc_encode_list(struct isi_frame *f)
{
	memset(f, 0, sizeof(*f));
	isi_u8(f, APPLICATION_REQ);
	isi_u8(f, APPL_LIST);
	isi_u8(f, 0);
}

void uicc_encode_activate(struct isi_frame *f, uint8_t type, uint8_t application)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, APPLICATION_REQ);
	isi_u8(f, APPL_HOST_ACTIVATE);
	isi_u8(f, 2);
	sb = isi_sb16(f, SB_APPL_INFO);
	isi_put(f, "\0\0\0", 3);
	isi_u8(f, START_UP_NO_INIT_PROC);
	isi_sb16_end(f, sb);
	sb = isi_sb16(f, SB_APPLICATION);
	isi_u16(f, 0);
	isi_u8(f, type);
	isi_u8(f, application);
	isi_sb16_end(f, sb);
}

static void adn_path(struct isi_frame *f)
{
	size_t sb = isi_sb16(f, SB_APPL_PATH);

	isi_u16(f, PB_ADN_FID);
	isi_u8(f, SFI_NOT_PRESENT);
	isi_u8(f, 0);
	isi_u8(f, 4);
	isi_u8(f, 0);
	isi_u16(f, MF_FILE);
	isi_u16(f, APPL_FILE_ID);
	isi_sb16_end(f, sb);
}

static void appl_cmd(struct isi_frame *f, const struct uicc_session *s, uint8_t service,
		     uint8_t subblocks)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, APPL_CMD_REQ);
	isi_u8(f, service);
	isi_u8(f, s->application);
	isi_u8(f, 0);
	isi_u16(f, 0);
	isi_u8(f, subblocks);
	sb = isi_sb16(f, SB_CLIENT);
	isi_put(f, "\0\0\0", 3);
	isi_u8(f, s->client);
	isi_sb16_end(f, sb);
}

void uicc_encode_file_info(struct isi_frame *f, const struct uicc_session *s)
{
	appl_cmd(f, s, FILE_INFO, 2);
	adn_path(f);
}

int uicc_decode_records(const uint8_t *frame, size_t size)
{
	struct isi_sb sb;

	if (size < 8 || frame[1] != APPL_CMD_RESP || frame[3])
		return -1;
	if (!isi_sb_find(frame, size, 8, frame[7], true, SB_FCI, &sb) || sb.size < 8)
		return -1;
	size_t n = (size_t)sb.data[4] << 8 | sb.data[5];
	const uint8_t *fci = sb.data + 8;

	if (n > sb.size - 8)
		return -1;
	if (sb.data[6] == CARD_UICC) {
		size_t at = 1;

		if (n < 2 || fci[0] != 0x62)
			return -1;
		if (fci[at] == 0x81)
			at++;
		for (at++; at + 1 < n; at += 2 + fci[at + 1]) {
			if (fci[at] != 0x82)
				continue;
			if (fci[at + 1] != 5 || at + 6 >= n)
				return -1;
			return fci[at + 6];
		}
		return -1;
	}
	if (sb.data[6] == CARD_ICC) {
		if (n < 15 || !fci[14])
			return -1;
		return ((unsigned)fci[2] << 8 | fci[3]) / fci[14];
	}
	return -1;
}

void uicc_encode_adn(struct isi_frame *f, const struct uicc_session *s,
		     uint8_t record, const uint8_t *data, size_t size)
{
	size_t sb;

	appl_cmd(f, s, data ? UPDATE_LINEAR_FIXED : READ_LINEAR_FIXED, data ? 4 : 3);
	sb = isi_sb16(f, SB_LINEAR_FIXED);
	isi_u8(f, record);
	isi_u8(f, 0);
	isi_u8(f, data ? size : 0);
	isi_sb16_end(f, sb);
	adn_path(f);
	if (data) {
		sb = isi_sb16(f, SB_FILE_DATA);
		isi_u32(f, size);
		isi_put(f, data, size);
		isi_sb16_end(f, sb);
	}
}

int uicc_decode_list(const uint8_t *frame, size_t size, struct uicc_session *s)
{
	struct isi_sb sb;
	size_t offset = 8;

	if (size < 8 || frame[1] != APPLICATION_RESP || frame[3])
		return -1;
	for (unsigned i = 0; i < frame[7]; i++) {
		if (isi_sb_next(frame, size, &offset, true, &sb) != 1)
			return -1;
		if (sb.id != SB_APPL_DATA_OBJECT || sb.size < 10)
			continue;
		if (sb.data[6] == UICC_TYPE_USIM || sb.data[6] == UICC_TYPE_SIM) {
			s->type = sb.data[6];
			s->application = sb.data[7];
			return 0;
		}
	}
	return -1;
}

int uicc_decode_client(const uint8_t *frame, size_t size, struct uicc_session *s)
{
	struct isi_sb sb;

	if (size < 8 || frame[1] != APPLICATION_RESP || frame[3])
		return -1;
	if (!isi_sb_find(frame, size, 8, frame[7], true, SB_CLIENT, &sb) || sb.size < 8)
		return -1;
	s->client = sb.data[7];
	return 0;
}

int uicc_decode_data(const uint8_t *frame, size_t size, const uint8_t **data,
		     size_t *length)
{
	struct isi_sb sb;
	uint32_t n;

	if (size < 8 || frame[1] != APPL_CMD_RESP)
		return -1;
	if (frame[3])
		return frame[3];
	*data = NULL;
	*length = 0;
	if (!isi_sb_find(frame, size, 8, frame[7], true, SB_FILE_DATA, &sb))
		return 0;
	if (sb.size < 8)
		return -1;
	n = (uint32_t)sb.data[4] << 24 | sb.data[5] << 16 | sb.data[6] << 8 | sb.data[7];
	if (n > sb.size - 8)
		return -1;
	*data = sb.data + 8;
	*length = n;
	return 0;
}

/* TS 102.221 annex A alpha: 0x80 UCS-2, 0x81/0x82 a base plus 7-bit offsets */
static size_t alpha_utf8(char *out, size_t capacity, const uint8_t *alpha, size_t n)
{
	size_t at = 0, count, start;
	unsigned base;

	*out = 0;
	while (n && alpha[n - 1] == 0xff)
		n--;
	if (!n)
		return 0;
	if (alpha[0] == 0x80)
		return ucs2_utf8(out, capacity, alpha + 1, (n - 1) & ~(size_t)1);
	if (alpha[0] != 0x81 && alpha[0] != 0x82)
		return gsm7_unpacked_utf8(out, capacity, alpha, n);
	start = alpha[0] == 0x81 ? 3 : 4;
	if (n < start)
		return 0;
	count = alpha[1];
	base = alpha[0] == 0x81 ? alpha[2] << 7 : alpha[2] << 8 | alpha[3];
	for (size_t i = 0; i < count && start + i < n; i++) {
		uint8_t c = alpha[start + i];

		if (c & 0x80) {
			at = utf8_put(out, capacity, at, base + (c & 0x7f));
		} else {
			char one[8];

			gsm7_unpacked_utf8(one, sizeof(one), &c, 1);
			for (const char *p = one; *p && at + 1 < capacity; p++) {
				out[at++] = *p;
				out[at] = 0;
			}
		}
	}
	return at;
}

/* an EF_ADN record: alpha, BCD length, TON/NPI, 10 BCD bytes, CCP, EXT */
int adn_decode(const uint8_t *record, size_t size, struct adn_entry *e)
{
	static const char bcd[] = "0123456789*#pwe?";
	const uint8_t *tail;
	size_t at = 0, length;

	memset(e, 0, sizeof(*e));
	if (size < 14)
		return -1;
	tail = record + size - 14;
	alpha_utf8(e->name, sizeof(e->name), record, size - 14);
	length = tail[0];
	if (length == 0xff || length == 0) {
		e->empty = !*e->name;
		return 0;
	}
	if (length > 11)
		return -1;
	e->type = tail[1];
	if ((e->type & 0x70) == 0x10)
		e->number[at++] = '+';
	for (size_t i = 0; i < (length - 1) * 2; i++) {
		unsigned digit = i % 2 ? tail[2 + i / 2] >> 4 : tail[2 + i / 2] & 15;

		if (digit == 15)
			break;
		e->number[at++] = bcd[digit];
	}
	e->number[at] = 0;
	return 0;
}

int adn_encode(uint8_t *record, size_t size, const char *name, const char *number)
{
	size_t alpha = size - 14, digits = 0;
	uint8_t *tail = record + alpha, septets[64];
	bool international = *number == '+';
	int n;

	if (size < 14 || size > 255)
		return -1;
	memset(record, 0xff, size);
	n = gsm7_septets(septets, sizeof(septets), name);
	if (n >= 0) {
		if ((size_t)n > alpha)
			return -1;
		memcpy(record, septets, n);
	} else {
		uint8_t ucs2[128];

		n = utf8_ucs2(ucs2, sizeof(ucs2), name);
		if (n < 0 || (size_t)n + 1 > alpha)
			return -1;
		record[0] = 0x80;
		memcpy(record + 1, ucs2, n);
	}
	if (international)
		number++;
	memset(tail + 2, 0xff, 10);
	for (const char *p = number; *p; p++, digits++) {
		const char *bcd = "0123456789*#";
		const char *at = strchr(bcd, *p);

		if (!at || digits == 20)
			return -1;
		if (digits % 2)
			tail[2 + digits / 2] = (tail[2 + digits / 2] & 0x0f) | (at - bcd) << 4;
		else
			tail[2 + digits / 2] = 0xf0 | (at - bcd);
	}
	if (!digits && !*name) {
		memset(record, 0xff, size);
		return 0;
	}
	if (!digits)
		return -1;
	tail[0] = 1 + (digits + 1) / 2;
	tail[1] = international ? 0x91 : 0x81;
	return 0;
}

#ifndef ISI_TEST
static struct isi_client client;

static const char *status_name(int status)
{
	switch (status) {
	case 0x01: return "failed";
	case 0x02: return "unknown";
	case 0x10: return "not ready";
	case 0x20: return "card not ready";
	case 0x23: return "no card";
	case 0x24: return "card rejected";
	case 0x31: return "application not active";
	case 0x40: return "PIN required";
	}
	return "error";
}

static int request(const struct isi_frame *f, uint8_t answer, uint8_t *reply,
		   size_t capacity)
{
	ssize_t size = isi_request(&client, PN_UICC, TID, f, &answer, 1, reply,
				   capacity, 10000);

	if (size < 0)
		printf("error %s\n", errno == ETIMEDOUT ?
		       "no answer from the UICC server (resource 0x8c)" : strerror(errno));
	return size;
}

static int start(struct uicc_session *s)
{
	uint8_t reply[ISI_FRAME_MAX];
	struct isi_frame f;
	int size;

	uicc_encode_list(&f);
	size = request(&f, APPLICATION_RESP, reply, sizeof(reply));
	if (size < 0)
		return -1;
	if (uicc_decode_list(reply, size, s)) {
		printf("error no SIM or USIM application (status 0x%02x)\n",
		       size > 3 ? reply[3] : 0);
		return -1;
	}
	printf("application %u type %s\n", s->application,
	       s->type == UICC_TYPE_USIM ? "usim" : "sim");
	uicc_encode_activate(&f, s->type, s->application);
	size = request(&f, APPLICATION_RESP, reply, sizeof(reply));
	if (size < 0)
		return -1;
	if (uicc_decode_client(reply, size, s)) {
		printf("error activation refused (status 0x%02x)\n",
		       size > 3 ? reply[3] : 0);
		return -1;
	}
	return 0;
}

static int records(const struct uicc_session *s)
{
	uint8_t reply[ISI_FRAME_MAX];
	struct isi_frame f;
	int size;

	uicc_encode_file_info(&f, s);
	size = request(&f, APPL_CMD_RESP, reply, sizeof(reply));
	return size < 0 ? -1 : uicc_decode_records(reply, size);
}

static int read_record(const struct uicc_session *s, unsigned record,
		       uint8_t *out, size_t capacity, bool counted)
{
	uint8_t reply[ISI_FRAME_MAX];
	const uint8_t *data;
	struct isi_frame f;
	size_t length;
	int size, status;

	uicc_encode_adn(&f, s, record, NULL, 0);
	size = request(&f, APPL_CMD_RESP, reply, sizeof(reply));
	if (size < 0)
		return -1;
	status = uicc_decode_data(reply, size, &data, &length);
	if (status == 0x01 && record > 1 && !counted)
		return -2;
	if (status) {
		printf("error record %u: %s (status 0x%02x details 0x%02x)\n", record,
		       status_name(status), status, size > 4 ? reply[4] : 0);
		return -1;
	}
	if (!data || length > capacity) {
		printf("error record %u: no data\n", record);
		return -1;
	}
	memcpy(out, data, length);
	return length;
}

static int list(const struct uicc_session *s, unsigned first, unsigned last)
{
	int count = records(s);

	if (count > 0) {
		printf("records %d\n", count);
		if (last > (unsigned)count)
			last = count;
	} else {
		printf("note the SIM gave no record count: reading until the first refused record\n");
	}
	for (unsigned record = first; record <= last; record++) {
		uint8_t data[256];
		struct adn_entry e;
		char hex[800];
		int n = read_record(s, record, data, sizeof(data), count > 0);

		if (n == -2) {
			printf("note stopped at record %u (refused; taken as the end)\n", record);
			break;
		}
		if (n < 0)
			return 1;
		if (getenv("MODEM_SIM_RAW")) {
			isi_hex(hex, sizeof(hex), data, n);
			printf("raw %u %s\n", record, hex);
		}
		if (adn_decode(data, n, &e))
			printf("entry %u invalid\n", record);
		else if (!e.empty)
			printf("entry %u %s\t%s\n", record, e.number, e.name);
	}
	return 0;
}

static int write_entry(const struct uicc_session *s, unsigned record,
		       const char *name, const char *number)
{
	uint8_t data[256], reply[ISI_FRAME_MAX];
	const uint8_t *ignored;
	struct isi_frame f;
	size_t length;
	int count = records(s), n, size, status;

	if (count > 0 && record > (unsigned)count) {
		printf("error no record %u (the SIM has %d)\n", record, count);
		return 1;
	}
	n = read_record(s, record, data, sizeof(data), count > 0);
	if (n < 0) {
		if (n == -2)
			printf("error no record %u\n", record);
		return 1;
	}
	if (adn_encode(data, n, name, number)) {
		printf("error the name or number does not fit a %d-byte record\n", n);
		return 1;
	}
	uicc_encode_adn(&f, s, record, data, n);
	size = request(&f, APPL_CMD_RESP, reply, sizeof(reply));
	if (size < 0)
		return 1;
	status = uicc_decode_data(reply, size, &ignored, &length);
	if (status) {
		printf("error write: %s (status 0x%02x)\n", status_name(status), status);
		return 1;
	}
	printf("ok\n");
	return 0;
}

static int number(const char *text, unsigned *value)
{
	char *end;
	unsigned long v = strtoul(text, &end, 10);

	if (*end || v < 1 || v > 254)
		return -1;
	*value = v;
	return 0;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: modem-sim adn [FIRST [LAST]] | write-adn RECORD NAME NUMBER |\n"
		"       delete-adn RECORD | apps\n"
		"MODEM_SIM_RAW=1 also prints each record's bytes\n");
	return 2;
}

int main(int argc, char **argv)
{
	struct uicc_session s = {0};
	unsigned first = 1, last = 254;
	int object = isi_object(0xb0), result = 1;

	if (argc < 2 || object < 0)
		return usage();
	if (!strcmp(argv[1], "adn")) {
		if (argc > 4 || (argc > 2 && number(argv[2], &first)) ||
		    (argc > 3 && number(argv[3], &last)))
			return usage();
		if (argc == 3)
			last = first;
	} else if (!strcmp(argv[1], "write-adn")) {
		if (argc != 5 || number(argv[2], &first))
			return usage();
	} else if (!strcmp(argv[1], "delete-adn")) {
		if (argc != 3 || number(argv[2], &first))
			return usage();
	} else if (strcmp(argv[1], "apps") || argc != 2) {
		return usage();
	}
	if (isi_open(&client, object)) {
		perror("modem-sim: Phonet socket");
		return 1;
	}
	if (!strcmp(argv[1], "apps")) {
		uint8_t reply[ISI_FRAME_MAX];
		struct isi_frame f;
		int size;

		uicc_encode_list(&f);
		size = request(&f, APPLICATION_RESP, reply, sizeof(reply));
		if (size >= 0 && !uicc_decode_list(reply, size, &s)) {
			printf("application %u type %s\n", s.application,
			       s.type == UICC_TYPE_USIM ? "usim" : "sim");
			result = 0;
		} else if (size >= 0) {
			printf("error no SIM or USIM application\n");
		}
	} else if (!start(&s)) {
		if (!strcmp(argv[1], "adn"))
			result = list(&s, first, last);
		else if (!strcmp(argv[1], "write-adn"))
			result = write_entry(&s, first, argv[3], argv[4]);
		else
			result = write_entry(&s, first, "", "");
	}
	isi_close(&client);
	return result;
}
#endif
