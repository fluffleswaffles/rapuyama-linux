// SPDX-License-Identifier: GPL-2.0-only
/* modem-callctl: one call-control request on PN_MODEM_CALL 0xc9 during a modem-call or modem-answer call */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isi_client.h"
#include "call_client.h"

#define PN_MODEM_CALL 0xc9
#define CREATE_REQ 0x01
#define CREATE_RESP 0x02
#define ANSWER_REQ 0x07
#define ANSWER_RESP 0x08
#define RELEASE_REQ 0x09
#define RELEASE_RESP 0x0a
#define STATUS_REQ 0x0d
#define STATUS_RESP 0x0e
#define CONTROL_REQ 0x11
#define CONTROL_RESP 0x12
#define DTMF_SEND_REQ 0x17
#define DTMF_SEND_RESP 0x18
#define DTMF_STOP_REQ 0x19
#define DTMF_STOP_RESP 0x1a
#define DTMF_STATUS_IND 0x1b
#define SB_DESTINATION_ADDRESS 0x03
#define SB_MODE 0x07
#define SB_CAUSE 0x08
#define SB_OPERATION 0x09
#define SB_STATUS 0x0a
#define SB_STATUS_INFO 0x0b
#define SB_DTMF_DIGIT 0x0f
#define SB_DTMF_STRING 0x10
#define SB_DTMF_STATUS 0x11
#define SB_STATUS_MODE 0x1c
#define SB_ADDR_AND_STATUS_INFO 0x1d
#define SB_DTMF_TIMERS 0x1e
#define MODE_SPEECH 0x01
#define CAUSE_TYPE_CLIENT 0x01
#define CAUSE_RELEASE_BY_USER 0x03
#define STATUS_MODE_ADDR_AND_ORIGIN 0x02
#define DTMF_PAUSE 0x03
#define DTMF_NO_DELAY 0x01
#define NBR_INTERNATIONAL 0x11
#define NBR_UNKNOWN 0x01
#define TID_CALL 1
#define TID_CONFERENCE 2

static bool dialable(char c)
{
	return (c >= '0' && c <= '9') || c == '*' || c == '#';
}

/* the number as UTF-16BE, not BCD */
int call_encode_dial(struct isi_frame *f, const char *number)
{
	bool international = *number == '+';
	size_t digits, sb;

	memset(f, 0, sizeof(*f));
	if (international)
		number++;
	digits = strlen(number);
	if (digits < 1 || digits > 40)
		return -1;
	for (size_t i = 0; i < digits; i++)
		if (!dialable(number[i]) || (international && !(number[i] >= '0' && number[i] <= '9')))
			return -1;
	isi_u8(f, CREATE_REQ);
	isi_u8(f, 0);
	isi_u8(f, 2);
	sb = isi_sb8(f, SB_MODE);
	isi_u8(f, MODE_SPEECH);
	isi_u8(f, 0);
	isi_sb8_end(f, sb);
	sb = isi_sb8(f, SB_DESTINATION_ADDRESS);
	isi_u8(f, international ? NBR_INTERNATIONAL : NBR_UNKNOWN);
	isi_u8(f, 0);
	isi_u8(f, 0);
	isi_u8(f, digits);
	for (size_t i = 0; i < digits; i++)
		isi_u16(f, (uint8_t)number[i]);
	isi_sb8_end(f, sb);
	return f->overflow ? -1 : 0;
}

void call_encode_answer(struct isi_frame *f, uint8_t id)
{
	memset(f, 0, sizeof(*f));
	isi_u8(f, ANSWER_REQ);
	isi_u8(f, id);
	isi_u8(f, 0);
}

void call_encode_release(struct isi_frame *f, uint8_t id)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, RELEASE_REQ);
	isi_u8(f, id);
	isi_u8(f, 1);
	sb = isi_sb8(f, SB_CAUSE);
	isi_u8(f, CAUSE_TYPE_CLIENT);
	isi_u8(f, CAUSE_RELEASE_BY_USER);
	isi_sb8_end(f, sb);
}

void call_encode_control(struct isi_frame *f, uint8_t id, uint8_t operation)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, CONTROL_REQ);
	isi_u8(f, id);
	isi_u8(f, 1);
	sb = isi_sb8(f, SB_OPERATION);
	isi_u8(f, operation);
	isi_u8(f, 0);
	isi_sb8_end(f, sb);
}

void call_encode_status(struct isi_frame *f)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, STATUS_REQ);
	isi_u8(f, CALL_ID_ALL);
	isi_u8(f, 1);
	sb = isi_sb8(f, SB_STATUS_MODE);
	isi_u8(f, STATUS_MODE_ADDR_AND_ORIGIN);
	isi_u8(f, 0);
	isi_sb8_end(f, sb);
}

static bool dtmf_char(char c)
{
	return dialable(c) || (c >= 'A' && c <= 'D') || c == 'p' || c == 'w';
}

int call_encode_dtmf(struct isi_frame *f, const char *digits)
{
	size_t n = strlen(digits), sb;

	memset(f, 0, sizeof(*f));
	if (!n || n > 100)
		return -1;
	for (size_t i = 0; i < n; i++)
		if (!dtmf_char(digits[i]))
			return -1;
	isi_u8(f, DTMF_SEND_REQ);
	isi_u8(f, CALL_ID_ACTIVE);
	if (n == 1) {
		isi_u8(f, 1);
		sb = isi_sb8(f, SB_DTMF_DIGIT);
		isi_u16(f, (uint8_t)digits[0]);
		isi_sb8_end(f, sb);
		return f->overflow ? -1 : 0;
	}
	isi_u8(f, 2);
	sb = isi_sb8(f, SB_DTMF_STRING);
	isi_u8(f, DTMF_PAUSE);
	isi_u8(f, n);
	for (size_t i = 0; i < n; i++)
		isi_u16(f, (uint8_t)digits[i]);
	isi_sb8_end(f, sb);
	sb = isi_sb8(f, SB_DTMF_TIMERS);
	isi_u16(f, DTMF_NO_DELAY);
	isi_u16(f, DTMF_NO_DELAY);
	isi_sb8_end(f, sb);
	return f->overflow ? -1 : 0;
}

void call_encode_dtmf_stop(struct isi_frame *f)
{
	memset(f, 0, sizeof(*f));
	isi_u8(f, DTMF_STOP_REQ);
	isi_u8(f, CALL_ID_ACTIVE);
	isi_u8(f, 0);
}

int call_cause(const uint8_t *frame, size_t size)
{
	struct isi_sb sb;

	if (size < 4 || !isi_sb_find(frame, size, 4, frame[3], false, SB_CAUSE, &sb) ||
	    sb.size < 4)
		return 0;
	return sb.data[2] << 8 | sb.data[3];
}

const char *call_status_name(unsigned status)
{
	static const char *const names[] = {
		"idle", "create", "coming", "proceeding", "mo-alerting",
		"mt-alerting", "waiting", "answered", "active", "mo-release",
		"mt-release", "hold-initiated", "hold", "retrieve-initiated",
		"reconnect-pending", "unknown", "swap-initiated"
	};

	return status < sizeof(names) / sizeof(*names) ? names[status] : "unknown";
}

const char *call_cause_name(int cause)
{
	switch (cause & 0xff) {
	case 0x01: return "no call";
	case 0x03: return "released by user";
	case 0x04: return "busy";
	case 0x05: return "request error";
	case 0x07: return "a call is active";
	case 0x08: return "no active call";
	case 0x09: return "invalid call mode";
	case 0x0b: return "address too long";
	case 0x0c: return "invalid address";
	case 0x0e: return "no service";
	case 0x11: return "not allowed";
	case 0x12: return "DTMF error";
	case 0x13: return "channel lost";
	case 0x14: return "FDN refused it";
	case 0x1f: return "no SIM";
	case 0x24: return "DTMF already sending";
	case 0x25: return "circuit-switched service inactive";
	case 0x26: return "not ready";
	}
	return "error";
}

int call_decode_status(const uint8_t *frame, size_t size, struct call_info *calls,
		       unsigned capacity)
{
	struct isi_sb sb;
	size_t offset = 4;
	unsigned n = 0;

	if (size < 4 || frame[1] != STATUS_RESP)
		return -1;
	for (unsigned i = 0; i < frame[3]; i++) {
		int got = isi_sb_next(frame, size, &offset, false, &sb);
		struct call_info *c;

		if (got != 1)
			return -1;
		if (sb.id != SB_STATUS_INFO && sb.id != SB_ADDR_AND_STATUS_INFO)
			continue;
		if (sb.size < 8 || !(sb.data[2] & 7) || n == capacity)
			continue;
		c = &calls[n++];
		memset(c, 0, sizeof(*c));
		c->raw_id = sb.data[2];
		c->id = sb.data[2] & 7;
		c->mode = sb.data[3];
		c->mode_info = sb.data[4];
		c->status = sb.data[5];
		if (sb.id == SB_ADDR_AND_STATUS_INFO && sb.size >= 12) {
			unsigned digits = sb.data[11], at = 0;

			if (digits > 40 || 12 + digits * 2 > sb.size)
				return -1;
			if ((sb.data[8] & 0x70) == 0x10)
				c->number[at++] = '+';
			for (unsigned j = 0; j < digits; j++) {
				unsigned v = sb.data[12 + 2 * j] << 8 | sb.data[13 + 2 * j];

				if (v < 0x20 || v > 0x7e) {
					at = 0;
					break;
				}
				c->number[at++] = v;
			}
			c->number[at] = 0;
		}
	}
	return n;
}

#ifndef ISI_TEST
static struct isi_client client;

static int request(uint8_t tid, const struct isi_frame *f, uint8_t answer,
		   uint8_t *reply, size_t capacity, int timeout_ms)
{
	ssize_t size = isi_request(&client, PN_MODEM_CALL, tid, f, &answer, 1,
				   reply, capacity, timeout_ms);

	if (size < 0) {
		printf("error %s\n", errno == ETIMEDOUT ? "no answer from the modem" :
		       strerror(errno));
		return -1;
	}
	int cause = call_cause(reply, size);

	/* a "no call" cause in a status answer just means none are listed */
	if (cause && reply[1] != STATUS_RESP) {
		printf("error %s (cause type %u value 0x%02x)\n",
		       call_cause_name(cause), cause >> 8, cause & 0xff);
		return -1;
	}
	return size;
}

static int status(void)
{
	uint8_t reply[ISI_FRAME_MAX];
	struct call_info calls[7];
	struct isi_frame f;
	int size, n;

	call_encode_status(&f);
	size = request(TID_CALL, &f, STATUS_RESP, reply, sizeof(reply), 5000);
	if (size < 0)
		return 1;
	n = call_decode_status(reply, size, calls, 7);
	if (n < 0) {
		printf("error malformed status\n");
		return 1;
	}
	for (int i = 0; i < n; i++)
		printf("call %u %s 0x%02x %s%s\n", calls[i].id,
		       call_status_name(calls[i].status), calls[i].raw_id,
		       calls[i].mode_info & 1 ? "incoming " : "", calls[i].number);
	if (!n)
		printf("no calls\n");
	return 0;
}

static void dtmf_done(int seconds)
{
	for (int i = 0; i < seconds * 10; i++) {
		uint8_t frame[ISI_FRAME_MAX], resource;
		ssize_t size = isi_receive(&client, &resource, frame, sizeof(frame), 100);
		struct isi_sb sb;

		if (size < 4 || resource != PN_MODEM_CALL || frame[1] != DTMF_STATUS_IND)
			continue;
		if (isi_sb_find(frame, size, 4, frame[3], false, SB_DTMF_STATUS, &sb) &&
		    sb.size >= 4 && sb.data[2] == 0) {
			printf("dtmf done\n");
			return;
		}
	}
}

static int parse_id(const char *text, uint8_t *id)
{
	char *end;
	unsigned long value = strtoul(text, &end, 0);

	if (*end || value < 1 || value > 7)
		return -1;
	*id = value;
	return 0;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: modem-callctl status | hold ID | retrieve ID | swap |\n"
		"       conference [ID] | split ID | transfer | answer ID |\n"
		"       release ID|conference|all | dtmf DIGITS | dtmf-stop |\n"
		"       dial NUMBER | --encode COMMAND...\n");
	return 2;
}

int main(int argc, char **argv)
{
	static const uint8_t call_resource[] = {PN_MODEM_CALL};
	bool encode = argc > 1 && !strcmp(argv[1], "--encode");
	uint8_t reply[ISI_FRAME_MAX], id = 0, answer, tid = TID_CALL;
	int object = isi_object(0xaf), wait_dtmf = 0;
	struct isi_frame f;

	if (encode) {
		argv++;
		argc--;
	}
	if (argc < 2 || argc > 3 || object < 0)
		return usage();
	const char *command = argv[1], *argument = argc == 3 ? argv[2] : NULL;

	if (!strcmp(command, "status") && !argument) {
		call_encode_status(&f);
		answer = STATUS_RESP;
		if (!encode) {
			if (isi_open(&client, object)) {
				perror("modem-callctl: Phonet socket");
				return 1;
			}
			int result = status();

			isi_close(&client);
			return result;
		}
	} else if ((!strcmp(command, "hold") || !strcmp(command, "retrieve")) && argument) {
		if (parse_id(argument, &id))
			return usage();
		call_encode_control(&f, id, *command == 'h' ? CALL_OP_HOLD : CALL_OP_RETRIEVE);
		answer = CONTROL_RESP;
	} else if (!strcmp(command, "swap") && !argument) {
		call_encode_control(&f, CALL_ID_ACTIVE, CALL_OP_SWAP);
		answer = CONTROL_RESP;
	} else if (!strcmp(command, "conference")) {
		if (argument && parse_id(argument, &id))
			return usage();
		call_encode_control(&f, argument ? id : CALL_ID_ACTIVE, CALL_OP_CONFERENCE_BUILD);
		answer = CONTROL_RESP;
		tid = TID_CONFERENCE;
	} else if (!strcmp(command, "split") && argument) {
		if (parse_id(argument, &id))
			return usage();
		call_encode_control(&f, id, CALL_OP_CONFERENCE_SPLIT);
		answer = CONTROL_RESP;
		tid = TID_CONFERENCE;
	} else if (!strcmp(command, "transfer") && !argument) {
		call_encode_control(&f, CALL_ID_ACTIVE, CALL_OP_TRANSFER);
		answer = CONTROL_RESP;
	} else if (!strcmp(command, "answer") && argument) {
		if (parse_id(argument, &id))
			return usage();
		call_encode_answer(&f, id);
		answer = ANSWER_RESP;
	} else if (!strcmp(command, "release") && argument) {
		if (!strcmp(argument, "all"))
			id = CALL_ID_ALL;
		else if (!strcmp(argument, "conference"))
			id = CALL_ID_CONFERENCE;
		else if (parse_id(argument, &id))
			return usage();
		call_encode_release(&f, id);
		answer = RELEASE_RESP;
	} else if (!strcmp(command, "dtmf") && argument) {
		if (call_encode_dtmf(&f, argument))
			return usage();
		answer = DTMF_SEND_RESP;
		wait_dtmf = strlen(argument) > 1 ? 2 + strlen(argument) : 0;
	} else if (!strcmp(command, "dtmf-stop") && !argument) {
		call_encode_dtmf_stop(&f);
		answer = DTMF_STOP_RESP;
	} else if (!strcmp(command, "dial") && argument) {
		if (call_encode_dial(&f, argument))
			return usage();
		answer = CREATE_RESP;
	} else {
		return usage();
	}
	if (encode) {
		char hex[ISI_FRAME_MAX * 3];

		isi_hex(hex, sizeof(hex), f.data, f.size);
		printf("%s\n", hex);
		return 0;
	}
	if (isi_open(&client, object) ||
	    (wait_dtmf && isi_subscribe(&client, call_resource, 1))) {
		perror("modem-callctl: Phonet socket");
		return 1;
	}
	int size = request(tid, &f, answer, reply, sizeof(reply), 10000);

	if (size >= 0) {
		if (answer == CREATE_RESP && size >= 3)
			printf("ok call %u\n", reply[2] & 7);
		else
			printf("ok\n");
		if (wait_dtmf)
			dtmf_done(wait_dtmf);
	}
	isi_close(&client);
	return size < 0;
}
#endif
