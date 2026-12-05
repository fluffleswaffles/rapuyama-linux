// SPDX-License-Identifier: GPL-2.0-only
/* sms-submit NUMBER TEXT: an SMS to a number in any address type, in phonet-client's RAW9.1 form */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "isi_client.h"
#include "isi_text.h"
#include "sms_client.h"

#define PN_SMS 0x02
#define SEND_REQ 0x02
#define SEND_RESP 0x03
#define SB_TPDU 0x1c
#define SB_SMS_PARAMETERS 0x31
#define SB_ADDRESS 0x82
#define SMSC_ADDRESS 0x02
#define SB_ADDRESS_SIZE 18
#define PARAMETERS 0x02
#define TID 0x42
#define SUBMIT 0x01
#define SUBMIT_SRR 0x20
#define SUBMIT_UDHI 0x40
#define GSM7_SINGLE 160
#define GSM7_PART 153
#define UCS2_SINGLE 140
#define UCS2_PART 134

static int address(uint8_t *out, uint8_t type, const char *number)
{
	size_t n = strlen(number);

	if (n < 1 || n > 20)
		return -1;
	out[0] = n;
	out[1] = type;
	memset(out + 2, 0xff, (n + 1) / 2);
	for (size_t i = 0; i < n; i++) {
		unsigned d;

		if (number[i] >= '0' && number[i] <= '9')
			d = number[i] - '0';
		else if (number[i] == '*')
			d = 10;
		else if (number[i] == '#')
			d = 11;
		else
			return -1;
		if (i % 2)
			out[2 + i / 2] = (out[2 + i / 2] & 0x0f) | d << 4;
		else
			out[2 + i / 2] = 0xf0 | d;
	}
	return 2 + (n + 1) / 2;
}

int sms_submit_parts(struct sms_part *parts, unsigned capacity, uint8_t type,
		     const char *number, const char *text, uint8_t reference)
{
	uint8_t septets[GSM7_PART * SMS_PARTS + 1], ucs2[UCS2_PART * SMS_PARTS + 2];
	uint8_t da[12];
	int n = gsm7_septets(septets, sizeof(septets), text), da_size;
	bool gsm = n >= 0;
	size_t total, per, single, count = 0;

	da_size = address(da, type, number);
	if (da_size < 0 || !*text)
		return -1;
	if (!gsm) {
		n = utf8_ucs2(ucs2, sizeof(ucs2), text);
		if (n < 0)
			return -1;
	}
	total = n;
	single = gsm ? GSM7_SINGLE : UCS2_SINGLE;
	per = gsm ? GSM7_PART : UCS2_PART;
	for (size_t at = 0; at < total; count++) {
		size_t take = total <= single ? total : per;

		if (take > total - at)
			take = total - at;
		/* an escape stays with its character, a surrogate with its pair */
		if (gsm && at + take < total && take && septets[at + take - 1] == 0x1b)
			take--;
		if (!gsm && at + take < total && take >= 2 &&
		    (ucs2[at + take - 2] & 0xfc) == 0xd8)
			take -= 2;
		if (count == capacity)
			return -1;
		parts[count].start = at;
		parts[count].length = take;
		at += take;
	}
	for (size_t i = 0; i < count; i++) {
		struct sms_part *p = &parts[i];
		uint8_t *t = p->tpdu;
		size_t at = 0, udh = count > 1 ? 6 : 0;

		memset(t, 0, sizeof(p->tpdu));

		t[at++] = SUBMIT | SUBMIT_SRR | (udh ? SUBMIT_UDHI : 0);
		t[at++] = 0;
		memcpy(t + at, da, da_size);
		at += da_size;
		t[at++] = 0;
		t[at++] = gsm ? 0x00 : 0x08;
		if (udh) {
			uint8_t header[] = {5, 0x00, 3, reference, count, i + 1};

			memcpy(t + at + 1, header, udh);
		}
		if (gsm) {
			size_t first = (udh * 8 + 6) / 7;

			t[at] = first + p->length;
			at += 1 + gsm7_pack(t + at + 1, septets + p->start, p->length, first);
		} else {
			t[at] = udh + p->length;
			memcpy(t + at + 1 + udh, ucs2 + p->start, p->length);
			at += 1 + udh + p->length;
		}
		p->size = at;
	}
	return count;
}

static uint8_t smsc[12];
static size_t smsc_size;

int sms_set_smsc(const char *number)
{
	uint8_t a[sizeof(smsc)] = {0, 0x81};
	size_t digits = 0;

	if (*number == '+') {
		a[1] = 0x91;
		number++;
	}
	for (; *number; number++, digits++) {
		if (*number < '0' || *number > '9' || digits >= 2 * (sizeof(a) - 2))
			return -1;
		a[2 + digits / 2] |= (*number - '0') << (digits % 2 ? 4 : 0);
	}
	if (!digits)
		return -1;
	if (digits % 2)
		a[2 + digits / 2] |= 0xf0;
	a[0] = 1 + (digits + 1) / 2;
	smsc_size = 1 + a[0];
	memcpy(smsc, a, sizeof(smsc));
	return 0;
}

void sms_encode_send(struct isi_frame *f, const struct sms_part *p, bool more)
{
	size_t sb;

	memset(f, 0, sizeof(*f));
	isi_u8(f, SEND_REQ);
	isi_u8(f, more);
	isi_u8(f, 0);
	isi_u8(f, 0);
	isi_u16(f, 0);
	isi_u8(f, smsc_size ? 3 : 2);
	sb = isi_sb16(f, SB_SMS_PARAMETERS);
	isi_u8(f, 0);
	/* no parameter set with our own SMSC: its SMSC flag would win over SMS_SB_ADDRESS */
	isi_u8(f, smsc_size ? 0 : PARAMETERS);
	isi_u16(f, 0);
	isi_sb16_end(f, sb);
	sb = isi_sb16(f, SB_TPDU);
	isi_u8(f, p->size);
	isi_u8(f, 0);
	isi_put(f, p->tpdu, p->size);
	isi_sb16_end(f, sb);
	if (smsc_size) {
		uint8_t a[SB_ADDRESS_SIZE] = {0, SB_ADDRESS, 0, SB_ADDRESS_SIZE, SMSC_ADDRESS, smsc_size};

		memcpy(a + 6, smsc, smsc_size);
		isi_put(f, a, sizeof(a));
	}
}

int sms_submit_part(struct isi_client *c, const struct sms_part *p, bool more,
		    uint8_t *reference, const volatile int *stop)
{
	static const uint8_t accept[] = {SEND_RESP};

	for (int tries = 1;; tries++) {
		uint8_t reply[ISI_FRAME_MAX];
		struct isi_frame f;
		ssize_t size;
		int cause;

		sms_encode_send(&f, p, more);
		size = isi_request(c, PN_SMS, TID, &f, accept, 1, reply, sizeof(reply), 60000);
		if (size < 0)
			return -1;
		cause = sms_decode_send_resp(reply, size, reference);
		if (cause < 0)
			return -2;
		if (cause != SMS_CAUSE_SENDING_ONGOING || tries >= SMS_ONGOING_TRIES ||
		    (stop && *stop))
			return cause;
		printf("SMS part waits: the previous submit is still being sent (cause 0x15), try %d\n",
		       tries + 1);
		fflush(stdout);
		for (int ms = 0; ms < SMS_ONGOING_WAIT_MS && !(stop && *stop); ms += 100)
			usleep(100000);
	}
}

int sms_decode_send_resp(const uint8_t *frame, size_t size, uint8_t *reference)
{
	if (size < 5 || frame[1] != SEND_RESP)
		return -1;
	if (frame[2] || frame[3])
		return frame[2] << 8 | frame[3];
	*reference = frame[4];
	return 0;
}

#if !defined(ISI_TEST) && !defined(SMS_LIBRARY)
int main(int argc, char **argv)
{
	static struct sms_part parts[SMS_PARTS];
	const char *type_text = getenv("MODEM_SMS_TYPE"), *number;
	unsigned long type;
	bool encode = argc == 4 && !strcmp(argv[1], "--encode");
	struct isi_client client;
	int count, object = isi_object(0xb1);
	char *end;

	if (encode) {
		argv++;
		argc--;
	}
	if (argc != 3 || object < 0) {
		fprintf(stderr, "usage: sms-submit NUMBER TEXT (MODEM_SMS_TYPE=hh, default 81, 91 for +)\n");
		return 2;
	}
	number = argv[1];
	type = *number == '+' ? 0x91 : 0x81;
	if (*number == '+')
		number++;
	if (type_text && *type_text) {
		type = strtoul(type_text, &end, 16);
		if (*end || type < 0x80 || type > 0xff || (type & 0x70) == 0x50) {
			fprintf(stderr, "sms-submit: MODEM_SMS_TYPE must be a numeric TON/NPI\n");
			return 2;
		}
	}
	{
		const char *env = getenv("MODEM_SMSC");
		char line[40] = "";
		FILE *file;

		if (env && *env)
			snprintf(line, sizeof(line), "%s", env);
		else if ((file = fopen("/etc/rapuyama/smsc", "r"))) {
			if (!fgets(line, sizeof(line), file))
				line[0] = 0;
			fclose(file);
			line[strcspn(line, " \t\r\n")] = 0;
		}
		if (*line && sms_set_smsc(line)) {
			fprintf(stderr, "sms-submit: bad service centre number %s\n", line);
			return 2;
		}
	}
	srand(time(NULL) ^ getpid());
	count = sms_submit_parts(parts, SMS_PARTS, type, number, argv[2],
				 encode ? 0x42 : rand());
	if (count < 0) {
		fprintf(stderr, "use a number and a nonempty message up to ten SMS parts\n");
		return 2;
	}
	if (encode) {
		for (int i = 0; i < count; i++) {
			struct isi_frame f;
			char hex[ISI_FRAME_MAX * 3];

			sms_encode_send(&f, &parts[i], i + 1 < count);
			isi_hex(hex, sizeof(hex), f.data, f.size);
			printf("%s\n", hex);
		}
		return 0;
	}
	if (isi_open(&client, object)) {
		perror("sms-submit: Phonet socket");
		return 1;
	}
	for (int i = 0; i < count; i++) {
		uint8_t reference;
		int cause;

		printf("Submitting SMS part %d/%d once\n", i + 1, count);
		fflush(stdout);
		cause = sms_submit_part(&client, &parts[i], i + 1 < count, &reference, NULL);
		if (cause == -1) {
			/* the modem may still send it: never resend on a timeout */
			printf("SMS delivery unconfirmed; no answer for part %d/%d, no retry\n",
			       i + 1, count);
			isi_close(&client);
			return 1;
		}
		if (cause) {
			printf("SMS submit failed: cause type %u value %u (0x%02x)%s\n",
			       cause < 0 ? 0 : cause >> 8, cause < 0 ? 0 : cause & 0xff,
			       cause < 0 ? 0 : cause & 0xff,
			       cause == SMS_CAUSE_NO_SMSC ? ": no service centre number (MODEM_SMSC or /etc/rapuyama/smsc)" : "");
			printf("Message delivery incomplete; stopped at part %d/%d, no retry\n",
			       i + 1, count);
			isi_close(&client);
			return 1;
		}
		printf("SMSC accepted reference %u; delivery pending\n", reference);
		fflush(stdout);
	}
	isi_close(&client);
	return 0;
}
#endif
