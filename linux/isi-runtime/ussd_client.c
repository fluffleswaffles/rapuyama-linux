// SPDX-License-Identifier: GPL-2.0-only
/* modem-ussd CODE: one USSD session on PN_SS 0x06 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "isi_client.h"
#include "isi_text.h"
#include "ussd_client.h"

#define PN_SS 0x06
#define SEND_REQ 0x04
#define SEND_RESP 0x05
#define RECEIVE_IND 0x06
#define SERVICE_FAILED_RESP 0x02
#define SB_USSD_STRING 0x32
#define SB_CHECK_INFO 0x47
#define SB_OTHER_ERROR 0x02
#define SB_INDICATE_ERROR 0x0e
#define SB_INDICATE_PROBLEM 0x0f
#define SB_INDICATE_MSG_ERROR 0x10
#define SB_MM_RELEASED 0x30
#define NO_FDN_CHECK_SUPPRESS 0x01
#define NO_RESOURCE_CONTROL_SUPPRESS 0x01
#define USSD_TID 5
#define USSD_MAX 160

void ussd_encode(struct isi_frame *f, uint8_t type, uint8_t dcs,
		 const uint8_t *data, size_t size)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, SEND_REQ);
	isi_u8(f, type);
	if (type == USSD_NOTIFY || type == USSD_END) {
		isi_u8(f, 0);
		return;
	}
	isi_u8(f, type == USSD_COMMAND ? 2 : 1);
	sb = isi_sb8(f, SB_USSD_STRING);
	isi_u8(f, dcs);
	isi_u8(f, size);
	isi_put(f, data, size);
	isi_sb8_end(f, sb);
	if (type == USSD_COMMAND) {
		sb = isi_sb8(f, SB_CHECK_INFO);
		isi_u8(f, NO_FDN_CHECK_SUPPRESS);
		isi_u8(f, NO_RESOURCE_CONTROL_SUPPRESS);
		isi_sb8_end(f, sb);
	}
}

int ussd_text_encode(const char *utf8, bool unpacked, uint8_t *dcs,
		     uint8_t *data, size_t capacity)
{
	uint8_t septets[USSD_MAX * 8 / 7 + 1];
	int n = gsm7_septets(septets, sizeof(septets), utf8);

	if (n > 0 && unpacked) {
		if ((size_t)n > capacity)
			return -1;
		*dcs = 0x0f;
		memcpy(data, septets, n);
		return n;
	}
	if (n > 0 && ((size_t)n * 7 + 7) / 8 <= capacity) {
		*dcs = 0x0f;
		return gsm7_ussd_pack(data, septets, n);
	}
	if (n == 0)
		return -1;
	*dcs = 0x48;
	n = utf8_ucs2(data, capacity, utf8);
	return n > 0 ? n : -1;
}

int ussd_decode(const uint8_t *frame, size_t size, struct ussd_message *m)
{
	memset(m, 0, sizeof(*m));
	if (size < 5 || (frame[1] != SEND_RESP && frame[1] != RECEIVE_IND))
		return -1;
	if (frame[4] > size - 5)
		return -1;
	m->dcs = frame[2];
	m->type = frame[3];
	ussd_text(m->text, sizeof(m->text), m->dcs, frame + 5, frame[4]);
	return 0;
}

static const char *mm_cause(unsigned cause)
{
	return cause == 0x12 ? "no network service" : "the network released it";
}

int ussd_failure(const uint8_t *frame, size_t size, char *why, size_t capacity)
{
	struct isi_sb sb;
	size_t offset = 4;

	if (size < 4 || frame[1] != SERVICE_FAILED_RESP)
		return -1;
	snprintf(why, capacity, "the network refused it");
	for (unsigned i = 0; i < frame[3]; i++) {
		if (isi_sb_next(frame, size, &offset, false, &sb) != 1)
			return 0;
		if (sb.size < 4)
			continue;
		switch (sb.id) {
		case SB_OTHER_ERROR:
			if (sb.data[2] == 0x12)
				snprintf(why, capacity, "USSD is not available here (other error 0x12)");
			else
				snprintf(why, capacity, "other error 0x%02x", sb.data[2]);
			return 0;
		case SB_INDICATE_ERROR:
			snprintf(why, capacity, "network error 0x%02x", sb.data[2]);
			return 0;
		case SB_INDICATE_MSG_ERROR:
			snprintf(why, capacity, "message error 0x%02x", sb.data[2]);
			return 0;
		case SB_INDICATE_PROBLEM:
			snprintf(why, capacity, "problem type 0x%02x code 0x%02x",
				 sb.data[2], sb.data[3]);
			return 0;
		case SB_MM_RELEASED:
			snprintf(why, capacity, "%s (MM cause 0x%02x)",
				 mm_cause(sb.data[2]), sb.data[2]);
			return 0;
		}
	}
	return 0;
}

void ussd_escape(char *out, size_t capacity, const char *text)
{
	size_t at = 0;

	for (; *text && at + 3 < capacity; text++) {
		if (*text == '\n' || *text == '\r') {
			out[at++] = '\\';
			out[at++] = 'n';
		} else if (*text == '\\') {
			out[at++] = '\\';
			out[at++] = '\\';
		} else if ((unsigned char)*text >= 32) {
			out[at++] = *text;
		}
	}
	out[at] = 0;
}

#ifndef ISI_TEST
static volatile sig_atomic_t stopped;
static struct isi_client client;
static bool last_request;

static void stop(int signal)
{
	(void)signal;
	stopped = 1;
}

static void event(const char *kind, const char *text)
{
	char line[USSD_TEXT * 2];

	ussd_escape(line, sizeof(line), text);
	if (*line)
		printf("%s %s\n", kind, line);
	else
		printf("%s\n", kind);
	fflush(stdout);
}

static int send_wait(uint8_t type, const char *text)
{
	static const uint8_t accept[] = {SEND_RESP, SERVICE_FAILED_RESP};
	uint8_t data[USSD_MAX], dcs = 0x0f, reply[ISI_FRAME_MAX];
	struct isi_frame f;
	int size = 0;

	if (text) {
		const char *raw = getenv("MODEM_USSD_UNPACKED");

		size = ussd_text_encode(text, raw && !strcmp(raw, "1"), &dcs,
					data, sizeof(data));
		if (size < 0) {
			event("error", "the text is too long or not valid UTF-8");
			return -1;
		}
	}
	ussd_encode(&f, type, dcs, data, size);
	ssize_t got = isi_request(&client, PN_SS, USSD_TID, &f, accept,
				  sizeof(accept), reply, sizeof(reply), 30000);
	if (got < 0) {
		event("error", errno == ETIMEDOUT ? "no answer from the modem" :
		      "the modem did not take the request");
		return -1;
	}
	if (reply[1] == SERVICE_FAILED_RESP) {
		char why[128];

		ussd_failure(reply, got, why, sizeof(why));
		if (type != USSD_END)
			event("error", why);
		return -1;
	}
	/* like the TSY, ignore its string: the text comes in RECEIVE_IND */
	return 0;
}

static void release(void)
{
	send_wait(USSD_END, NULL);
}

static int read_line(char *line, size_t capacity)
{
	if (!fgets(line, capacity, stdin))
		return 0;
	line[strcspn(line, "\r\n")] = 0;
	return 1;
}

static int session(void)
{
	int64_t idle = 0;
	bool waiting_user = false, answered = false;

	for (;;) {
		struct pollfd wait[] = {
			{.fd = client.fd, .events = POLLIN},
			{.fd = waiting_user ? 0 : -1, .events = POLLIN}
		};
		int ready = client.queued ? 1 : poll(wait, 2, 1000);

		if (stopped) {
			release();
			event("end", "");
			return 0;
		}
		if (ready < 0 && errno != EINTR)
			return 1;
		if (ready <= 0) {
			/* no END after the answer: close it like Symbian's dismiss */
			if (++idle >= (answered ? 5 : waiting_user ? 180 : 60)) {
				release();
				if (answered) {
					event("end", "");
					return 0;
				}
				event("error", "the network stopped answering");
				return 1;
			}
			continue;
		}
		if (waiting_user && !client.queued && wait[1].revents) {
			char line[512];

			waiting_user = false;
			idle = 0;
			if (!read_line(line, sizeof(line)) || !*line) {
				release();
				event("end", "");
				return 0;
			}
			if (send_wait(last_request ? USSD_MT_REPLY : USSD_COMMAND, line)) {
				release();
				return 1;
			}
			continue;
		}
		if (!client.queued && !(wait[0].revents & POLLIN))
			continue;

		uint8_t frame[ISI_FRAME_MAX], resource;
		ssize_t size = isi_receive(&client, &resource, frame, sizeof(frame), 0);
		struct ussd_message m;

		if (size < 0 || resource != PN_SS || frame[1] != RECEIVE_IND ||
		    ussd_decode(frame, size, &m))
			continue;
		idle = 0;
		switch (m.type) {
		case USSD_REQUEST:
		case USSD_COMMAND:
			last_request = m.type == USSD_REQUEST;
			event("request", m.text);
			waiting_user = true;
			break;
		case USSD_NOTIFY:
			event("notify", m.text);
			send_wait(USSD_NOTIFY, NULL);
			break;
		case USSD_END:
			event("end", m.text);
			return 0;
		default:
			event("reply", m.text);
			answered = true;
		}
	}
}

int main(int argc, char **argv)
{
	static const uint8_t ss[] = {PN_SS};
	int object = isi_object(0xae);

	if (argc == 3 && !strcmp(argv[1], "--encode")) {
		uint8_t data[USSD_MAX], dcs;
		const char *raw = getenv("MODEM_USSD_UNPACKED");
		int size = ussd_text_encode(argv[2], raw && !strcmp(raw, "1"), &dcs,
					    data, sizeof(data));
		struct isi_frame f;
		char hex[ISI_FRAME_MAX * 3];

		if (size < 0)
			return 2;
		ussd_encode(&f, USSD_COMMAND, dcs, data, size);
		isi_hex(hex, sizeof(hex), f.data, f.size);
		printf("%s\n", hex);
		return 0;
	}
	if (argc != 2 || !*argv[1] || strlen(argv[1]) > 182 || object < 0) {
		fprintf(stderr, "usage: modem-ussd CODE (for example *100#)\n");
		return 2;
	}
	signal(SIGTERM, stop);
	signal(SIGINT, stop);
	signal(SIGHUP, stop);
	signal(SIGPIPE, SIG_IGN);
	if (isi_open(&client, object) || isi_subscribe(&client, ss, 1)) {
		perror("modem-ussd: Phonet socket");
		return 1;
	}
	if (send_wait(USSD_COMMAND, argv[1])) {
		isi_close(&client);
		return 1;
	}
	int result = session();

	isi_close(&client);
	return result;
}
#endif
