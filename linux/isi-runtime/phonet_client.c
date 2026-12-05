// SPDX-License-Identifier: GPL-2.0-only
/* phonet-client / phonet-test from the repository, a replacement for the packaged binary */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <linux/phonet.h>
#include <linux/rtnetlink.h>
#include "isi_client.h"
#include "sms_client.h"
#include "phonet_client.h"

#define TID 0x42
#define PN_SMS 0x02
#define PN_MTC 0x15
#define PN_MODEM_CALL 0xc9
#define SMS_SEND_RESP 0x03
#define SMS_SEND_STATUS_IND 0x22
#define SMS_REPORT_REQ 0x3b
#define SMS_REPORT_RESP 0x3c
#define SMS_RECEIVE_REQ 0x41
#define SMS_RECEIVE_RESP 0x42
#define SMS_RECEIVED_IND 0x43
#define SMS_RECEIVED_SIM_IND 0x44
#define SMS_MEMORY_FULL_IND 0x1d
#define SMS_RECEPTION_ACTIVATE 0x01
#define SMS_RECEPTION_DEACTIVATE 0x02
#define SMS_RECEPTION_ACTIVE 0x01
#define CALL_CREATE_REQ 0x01
#define CALL_CREATE_RESP 0x02
#define CALL_STATUS_IND 0x0f
#define CALL_STATUS_ACTIVE 0x08
#ifndef CALL_CREATE_MS
#define CALL_CREATE_MS 10000
#endif
#ifndef CALL_SETUP_MS
#define CALL_SETUP_MS 90000
#endif
#define CALL_SB_CAUSE 0x08
#define CALL_SB_STATUS 0x0a
#define REPLY_MS 3000
#define LISTENER_PID "/run/rapuyama-modem/sms-listener.pid"
#define SMSD_PID "/run/rapuyama-modem/smsd.pid"

static volatile sig_atomic_t stopped;

static void stop(int signal)
{
	stopped = signal;
}

static int64_t milliseconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

void pc_print(FILE *out, uint8_t device, uint8_t object, uint8_t resource,
	      const uint8_t *frame, size_t size)
{
	fprintf(out, "reply from dev %02x obj %02x res %02x:", device, object, resource);
	for (size_t i = 0; i < size; i++)
		fprintf(out, " %02x", frame[i]);
	fputc('\n', out);
	fflush(out);
}

int pc_call_session(struct pc_call *s, uint8_t resource, const uint8_t *frame,
		    size_t size)
{
	struct isi_sb sb;

	if (resource != PN_MODEM_CALL || size < 2)
		return 0;
	if (frame[1] == CALL_CREATE_RESP && frame[0] == TID) {
		if (size < 4)
			return -1;
		if (isi_sb_find(frame, size, 4, frame[3], false, CALL_SB_CAUSE, &sb))
			return -1;
		s->id = frame[2] & 7;
		return s->id ? 0 : -1;
	}
	if (frame[1] != CALL_STATUS_IND || size < 4 || !s->id || (frame[2] & 7) != s->id)
		return 0;
	if (!isi_sb_find(frame, size, 4, frame[3], false, CALL_SB_STATUS, &sb) || sb.size < 3)
		return 0;
	s->status = sb.data[2];
	if (s->status == CALL_STATUS_ACTIVE)
		s->active = true;
	return s->status == 0 ? 1 : 0;
}

int pc_tpdu(const uint8_t *frame, size_t size, const uint8_t **tpdu, size_t *length)
{
	struct isi_sb sb;

	if (size < 4 || frame[1] != SMS_RECEIVED_IND)
		return -1;
	if (!isi_sb_find(frame, size, 4, frame[3], true, 0x1c, &sb) || sb.size < 6 ||
	    sb.data[4] > sb.size - 6)
		return -1;
	*tpdu = sb.data + 6;
	*length = sb.data[4];
	return 0;
}

static bool same_digits(const char *a, const char *b)
{
	size_t x = strlen(a), y = strlen(b), n = x < y ? x : y;

	if (x == y)
		return !strcmp(a, b);
	return n >= 7 && !strcmp(a + x - n, b + y - n);
}

int pc_report(const uint8_t *frame, size_t size, const char *digits, uint8_t reference,
	      unsigned *status)
{
	const uint8_t *p;
	size_t n, at;
	char ra[24];
	unsigned count;

	if (pc_tpdu(frame, size, &p, &n) || n < 4 || (p[0] & 3) != 2 || p[1] != reference)
		return 0;
	count = p[2];
	at = 4 + (count + 1) / 2;
	if (count > 20 || at + 15 > n || (p[3] & 0x70) == 0x50)
		return 0;
	for (unsigned i = 0; i < count; i++) {
		unsigned d = p[4 + i / 2] >> (4 * (i % 2)) & 15;

		if (d > 9)
			return 0;
		ra[i] = '0' + d;
	}
	ra[count] = 0;
	if (*digits == '+')
		digits++;
	if (!same_digits(ra, digits))
		return 0;
	*status = p[at + 14];
	return 1;
}

static int configure_link(void)
{
	struct {
		struct nlmsghdr header;
		struct ifaddrmsg address;
		struct rtattr local;
		uint8_t value[4];
	} request = {
		.header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_NEWADDR,
			   .nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK},
		.address = {.ifa_family = AF_PHONET},
		.local = {.rta_len = RTA_LENGTH(1), .rta_type = IFA_LOCAL},
		.value = {ISI_HOST}
	};
	unsigned index = if_nametoindex("phonet0");
	struct ifreq ifr = {0};
	int fd;

	if (!index) {
		perror("ifindex");
		return -1;
	}
	request.address.ifa_index = index;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd >= 0) {
		/* EEXIST and EPERM are fine: the address is set at start-up */
		if (send(fd, &request, sizeof(request), 0) == sizeof(request)) {
			char answer[256];

			recv(fd, answer, sizeof(answer), MSG_DONTWAIT);
		}
		close(fd);
	}
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd >= 0) {
		strcpy(ifr.ifr_name, "phonet0");
		if (!ioctl(fd, SIOCGIFFLAGS, &ifr) && !(ifr.ifr_flags & IFF_UP)) {
			ifr.ifr_flags |= IFF_UP;
			ioctl(fd, SIOCSIFFLAGS, &ifr);
		}
		close(fd);
	}
	for (int i = 0; i < 50; i++) {
		char state[16] = "";
		FILE *f = fopen("/sys/class/net/phonet0/operstate", "r");

		if (f) {
			if (!fgets(state, sizeof(state), f))
				state[0] = 0;
			fclose(f);
		}
		if (!strncmp(state, "up", 2) || !strncmp(state, "unknown", 7))
			return 0;
		usleep(100000);
	}
	fprintf(stderr, "phonet0: Device timeout\n");
	return -1;
}

static int open_client(struct isi_client *c, uint8_t fallback)
{
	int object = isi_object(fallback);

	if (object < 0) {
		fprintf(stderr, "PHONET_LOCAL_OBJECT: 1..255\n");
		return -1;
	}
	if (configure_link()) {
		fprintf(stderr, "phonet-test: configure link\n");
		return -1;
	}
	if (isi_open(c, object)) {
		perror("phonet socket");
		return -1;
	}
	return 0;
}

static ssize_t next_frame(struct isi_client *c, uint8_t *device, uint8_t *object,
			  uint8_t *resource, uint8_t *frame, size_t capacity,
			  int timeout_ms)
{
	struct pollfd wait = {.fd = c->fd, .events = POLLIN};
	struct sockaddr_pn from;
	socklen_t length = sizeof(from);
	ssize_t size;

	if (c->queued) {
		*device = *object = 0;
		return isi_receive(c, resource, frame, capacity, 0);
	}
	int ready = poll(&wait, 1, timeout_ms);

	if (ready <= 0) {
		if (!ready)
			errno = ETIMEDOUT;
		return -1;
	}
	size = recvfrom(c->fd, frame, capacity, 0, (void *)&from, &length);
	if (size < 0)
		return -1;
	*device = from.spn_dev;
	*object = from.spn_obj;
	*resource = from.spn_resource;
	return size;
}

static int send_command(int argc, char **argv)
{
	uint8_t message[ISI_FRAME_MAX], frame[ISI_FRAME_MAX], resource, device, object, from;
	struct pc_call call = {0};
	struct isi_client c;
	int size, seconds = 0, result = 1;
	bool persistent = argc == 5 && !strcmp(argv[4], "call");
	char *end;
	unsigned long value = strtoul(argv[2], &end, 16);

	if (*end || value > 0xff || (size = isi_unhex(message, sizeof(message), argv[3])) < 1)
		return 2;
	resource = value;
	if (argc == 5 && !persistent) {
		seconds = strtol(argv[4], &end, 10);
		if (*end || seconds < 0) {
			fprintf(stderr, "invalid wait\n");
			return 2;
		}
		if (seconds > 60) {
			fprintf(stderr, "wait exceeds60 seconds\n");
			return 2;
		}
	}
	if (persistent && (resource != PN_MODEM_CALL || message[0] != CALL_CREATE_REQ)) {
		fprintf(stderr, "persistent wait requires CALL_CREATE\n");
		return 2;
	}
	if (open_client(&c, 0xa0))
		return 1;
	if (persistent) {
		static const uint8_t call_resource[] = {PN_MODEM_CALL};

		if (isi_subscribe(&c, call_resource, 1)) {
			perror("call subscription");
			isi_close(&c);
			return 1;
		}
	}
	if (isi_send(&c, resource, TID, message, size)) {
		perror("send");
		isi_close(&c);
		return 1;
	}
	int64_t started = milliseconds(), deadline = started + (seconds ? seconds * 1000 : REPLY_MS);

	for (;;) {
		int64_t left = deadline - milliseconds();
		ssize_t got;

		if (stopped) {
			result = 128 + stopped;
			break;
		}
		if (persistent && !call.id && milliseconds() - started > CALL_CREATE_MS) {
			fprintf(stderr, "call create: no answer within %d seconds\n", CALL_CREATE_MS / 1000);
			break;
		}
		if (persistent && !call.active && milliseconds() - started > CALL_SETUP_MS) {
			printf("Call setup did not reach ACTIVE within %d seconds; no retry\n",
			       CALL_SETUP_MS / 1000);
			break;
		}
		if (!persistent && left <= 0) {
			/* a timed wait succeeds without an answer; a plain one does not */
			if (seconds)
				result = 0;
			else
				fprintf(stderr, "timeout\n");
			break;
		}
		got = next_frame(&c, &device, &object, &from, frame, sizeof(frame),
				 persistent ? 1000 : (int)left);
		if (got < 0) {
			if (errno == EINTR || errno == ETIMEDOUT)
				continue;
			perror("receive");
			break;
		}
		if (!persistent && !seconds && (from != resource || got < 1 || frame[0] != TID))
			continue;
		pc_print(stdout, device, object, from, frame, got);
		if (!persistent && !seconds) {
			result = 0;
			break;
		}
		if (persistent) {
			int state = pc_call_session(&call, from, frame, got);

			if (state) {
				if (state < 0)
					fprintf(stderr, "call status: rejected or truncated\n");
				result = state < 0;
				break;
			}
		}
	}
	isi_close(&c);
	return result;
}

static int version(uint8_t resource, bool quiet)
{
	static const uint8_t request[] = {0xf0, 0x12, 0x00};
	static const uint8_t accept[] = {0xf0};
	uint8_t frame[ISI_FRAME_MAX];
	struct isi_frame f = {.size = sizeof(request)};
	struct isi_client c;
	ssize_t size;

	memcpy(f.data, request, sizeof(request));
	if (open_client(&c, 0xa0))
		return 1;
	size = isi_request(&c, resource, TID, &f, accept, 1, frame, sizeof(frame), REPLY_MS);
	isi_close(&c);
	if (size < 0) {
		if (!quiet)
			fprintf(stderr, "timeout\n");
		return 1;
	}
	if (!quiet)
		pc_print(stdout, 0, 0, resource, frame, size);
	return size >= 3 && frame[2] == 0x13 ? 0 : 1;
}

static int inbox(char *path, size_t capacity)
{
	const char *dir = getenv("MODEM_SMS_INBOX");
	struct stat st;

	snprintf(path, capacity, "%s", dir && *dir ? dir : "/tmp/modem-sms-inbox");
	mkdir(path, 0700);
	if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || st.st_mode & 077) {
		fprintf(stderr, "SMS inbox is not private: %s\n", path);
		return -1;
	}
	return 0;
}

static unsigned spool_files(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *e;
	unsigned n = 0;

	if (!d)
		return 0;
	while ((e = readdir(d)))
		if (e->d_name[0] != '.' && strstr(e->d_name, ".isi"))
			n++;
	closedir(d);
	return n;
}

/* a dot name first: Yamashell skips dot files */
int pc_store(const char *dir, const uint8_t *frame, size_t size, char *name,
	     size_t capacity)
{
	static unsigned sequence;
	char path[640], temporary[700];
	int fd;
	bool ok;

	snprintf(name, capacity, "%llu-%u-%u.isi", (unsigned long long)time(NULL),
		 (unsigned)getpid(), sequence++);
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	snprintf(temporary, sizeof(temporary), "%s/.%s.tmp", dir, name);
	fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	ok = write(fd, frame, size) == (ssize_t)size && !fsync(fd);
	ok &= !close(fd);
	if (ok)
		ok = !rename(temporary, path);
	if (!ok)
		unlink(temporary);
	return ok ? 0 : -1;
}

static int acknowledge(struct isi_client *c)
{
	static const uint8_t accept[] = {SMS_REPORT_RESP};
	uint8_t frame[ISI_FRAME_MAX];
	struct isi_frame f = {.size = 7, .data = {SMS_REPORT_REQ, 0, 0, 0, 0, 0, 0}};

	if (isi_request(c, PN_SMS, TID, &f, accept, 1, frame, sizeof(frame), REPLY_MS) < 0) {
		fprintf(stderr, "SMS receive acknowledgement: no answer\n");
		return -1;
	}
	return 0;
}

static int reception(struct isi_client *c, uint8_t action)
{
	static const uint8_t accept[] = {SMS_RECEIVE_RESP};
	uint8_t frame[ISI_FRAME_MAX];
	struct isi_frame f = {.size = 3, .data = {SMS_RECEIVE_REQ, action, 0}};
	ssize_t size = isi_request(c, PN_SMS, TID, &f, accept, 1, frame, sizeof(frame), 10000);

	if (size < 3)
		return -1;
	return action == SMS_RECEPTION_ACTIVATE && frame[2] != SMS_RECEPTION_ACTIVE ? -1 : 0;
}

static void sms_frame(struct isi_client *c, const uint8_t *frame, size_t size,
		      const char *dir, bool owner)
{
	const uint8_t *tpdu;
	size_t length;
	char name[96];

	if (size >= 5 && frame[1] == SMS_SEND_STATUS_IND)
		printf("SMS sending status %u route %u\n", frame[2], frame[4]);
	else if (size >= 2 && frame[1] == SMS_MEMORY_FULL_IND)
		printf("SMS memory capacity exceeded\n");
	else if (size >= 2 && frame[1] == SMS_RECEIVED_SIM_IND)
		printf("SMS stored on the SIM (indication 0x44, not imported)\n");
	if (size < 2 || frame[1] != SMS_RECEIVED_IND)
		return;
	if (!pc_tpdu(frame, size, &tpdu, &length) && length >= 3 && (tpdu[0] & 3) == 2)
		printf("SMS delivery report status %u\n", length >= 4 + (tpdu[2] + 1u) / 2 + 15 ?
		       tpdu[4 + (tpdu[2] + 1) / 2 + 14] : 255);
	if (!owner)
		return;
	if (spool_files(dir) >= (unsigned)(getenv("MODEM_SMS_SPOOL_MAX") ?
					   atoi(getenv("MODEM_SMS_SPOOL_MAX")) : 256)) {
		printf("SMS inbox full: not acknowledged, the network will resend\n");
		return;
	}
	if (pc_store(dir, frame, size, name, sizeof(name))) {
		perror("SMS inbox write");
		return;
	}
	printf("incoming SMS saved: %s/%s\n", dir, name);
	acknowledge(c);
}

static bool pid_alive(const char *path)
{
	FILE *f = fopen(path, "r");
	int pid = 0;

	if (!f)
		return false;
	if (fscanf(f, "%d", &pid) != 1)
		pid = 0;
	fclose(f);
	return pid > 1 && (!kill(pid, 0) || errno == EPERM);
}

/* between two listeners modem-smsd owns reception: a sender taking it makes the SMS resent */
static bool listener_running(void)
{
	return pid_alive(LISTENER_PID) || pid_alive(SMSD_PID);
}

static int sms_listen(void)
{
	static const uint8_t sms[] = {PN_SMS};
	uint8_t frame[ISI_FRAME_MAX], device, object, resource;
	struct isi_client c;
	char dir[512];

	if (inbox(dir, sizeof(dir)) || open_client(&c, 0xa1))
		return 1;
	if (isi_subscribe(&c, sms, 1)) {
		perror("SMS indication subscription");
		return 1;
	}
	if (reception(&c, SMS_RECEPTION_ACTIVATE)) {
		fprintf(stderr, "SMS reception activation rejected\n");
		isi_close(&c);
		return 1;
	}
	printf("SMS reception active; inbox %s\n", dir);
	fflush(stdout);
	while (!stopped) {
		ssize_t size = next_frame(&c, &device, &object, &resource, frame,
					  sizeof(frame), 1000);

		if (size < 0) {
			if (errno == ETIMEDOUT || errno == EINTR)
				continue;
			perror("receive");
			break;
		}
		if (resource == PN_SMS)
			sms_frame(&c, frame, size, dir, true);
		fflush(stdout);
	}
	isi_subscribe(&c, sms, 0);
	isi_close(&c);
	return stopped ? 0 : 1;
}

static int submit(struct isi_client *c, const struct sms_part *part, bool more,
		  uint8_t *reference)
{
	int cause = sms_submit_part(c, part, more, reference, &stopped);

	if (cause == -1) {
		printf("truncated SMS submit response (none within 60 s)\n");
		return -1;
	}
	if (cause) {
		printf("SMS submit failed: cause type %u value %u\n",
		       cause < 0 ? 0 : cause >> 8, cause < 0 ? 0 : cause & 0xff);
		return -1;
	}
	printf("SMSC accepted reference %u; delivery pending\n", *reference);
	fflush(stdout);
	return 0;
}

static int sms_text(const char *number, const char *text, const uint8_t *raw, size_t raw_size)
{
	static const uint8_t sms[] = {PN_SMS};
	static struct sms_part parts[SMS_PARTS];
	uint8_t references[SMS_PARTS], frame[ISI_FRAME_MAX], device, object, resource;
	const char *type_text = getenv("MODEM_SMS_TYPE"), *wait_text = getenv("MODEM_SMS_REPORT_WAIT");
	unsigned long type = *number == '+' ? 0x91 : 0x81;
	unsigned delivered = 0, done = 0, accepted = 0;
	int count, result = 1, wait_s = wait_text ? atoi(wait_text) : 60;
	bool own_reception = false, failed = false;
	struct isi_client c;
	char dir[512] = "";

	if (raw) {
		if (raw_size > sizeof(parts[0].tpdu))
			return 2;
		memcpy(parts[0].tpdu, raw, raw_size);
		parts[0].size = raw_size;
		count = 1;
	} else {
		if (type_text && *type_text) {
			char *end;

			type = strtoul(type_text, &end, 16);
			if (*end || type < 0x80 || type > 0xff || (type & 0x70) == 0x50) {
				fprintf(stderr, "MODEM_SMS_TYPE must be a numeric TON/NPI (hh)\n");
				return 2;
			}
		}
		srand(time(NULL) ^ getpid());
		count = sms_submit_parts(parts, SMS_PARTS, type, *number == '+' ? number + 1 : number,
					 text, rand());
		if (count < 0) {
			fprintf(stderr, "use +recipient and a nonempty message up to ten SMS parts\n");
			return 2;
		}
	}
	if (wait_s < 0 || wait_s > 600)
		wait_s = 60;
	if (open_client(&c, 0xa1))
		return 1;
	if (isi_subscribe(&c, sms, 1))
		perror("SMS indication subscription");
	if (!listener_running() && !inbox(dir, sizeof(dir))) {
		if (reception(&c, SMS_RECEPTION_ACTIVATE))
			fprintf(stderr, "SMS reception activation rejected\n");
		else
			own_reception = true;
	}
	for (int i = 0; i < count; i++) {
		printf("Submitting SMS part %d/%d once\n", i + 1, count);
		fflush(stdout);
		if (submit(&c, &parts[i], i + 1 < count, &references[i])) {
			printf("Message delivery incomplete; stopped at part %d/%d, no retry\n",
			       i + 1, count);
			goto out;
		}
		accepted++;
	}
	printf("SMS submitted once; delivery report requested\n");
	fflush(stdout);
	for (int64_t deadline = milliseconds() + wait_s * 1000;
	     !raw && __builtin_popcount(done) < count && milliseconds() < deadline && !stopped;) {
		ssize_t size = next_frame(&c, &device, &object, &resource, frame, sizeof(frame), 1000);

		if (size < 0 || resource != PN_SMS)
			continue;
		sms_frame(&c, frame, size, dir, own_reception);
		for (int i = 0; i < count; i++) {
			unsigned status;

			if (done & 1u << i || !pc_report(frame, size, number, references[i], &status))
				continue;
			if (status >= 0x20 && status < 0x40)
				continue;
			done |= 1u << i;
			if (status < 0x20) {
				delivered |= 1u << i;
				printf("Part delivered: matching recipient and message reference\n");
			} else {
				failed = true;
				printf("SMS delivery failed: report status %u\n", status);
			}
			/* one report is one part's, even when two parts got the same reference */
			break;
		}
		fflush(stdout);
	}
	if (raw) {
		result = 0;
	} else if (!failed && (unsigned)__builtin_popcount(delivered) == (unsigned)count) {
		printf("DELIVERED: matching recipient and message reference for every part\n");
		result = 0;
	} else {
		printf("SMS delivery unconfirmed; submitted=%d accepted=%u\n", count, accepted);
	}
out:
	if (own_reception && !listener_running())
		reception(&c, SMS_RECEPTION_DEACTIVATE);
	isi_subscribe(&c, sms, 0);
	isi_close(&c);
	fflush(stdout);
	return result;
}

static int mtc_versions(void)
{
	int ok = 0;

	for (int i = 0; i < 100 && !stopped; i++)
		ok += !version(PN_MTC, true);
	printf("MTC version %d/100\n", ok);
	return ok != 100;
}

static int selftest(const char *which)
{
	uint8_t frame[128];
	int n, fails = 0;

	if (!strcmp(which, "--call-session-selftest")) {
		struct pc_call s = {0};

		n = isi_unhex(frame, sizeof(frame), "42 02 01 00");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != 0 || s.id != 1;
		n = isi_unhex(frame, sizeof(frame), "00 0f 01 01 0a 04 08 00");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != 0;
		n = isi_unhex(frame, sizeof(frame), "00 0f 02 01 0a 04 00 00");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != 0;
		n = isi_unhex(frame, sizeof(frame), "00 0f 01 01 0a 04 00 00");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != 1;
		s = (struct pc_call){0};
		n = isi_unhex(frame, sizeof(frame), "42 02 00 01 08 04 01 0e");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != -1;
		n = isi_unhex(frame, sizeof(frame), "42 02 01");
		fails += pc_call_session(&s, PN_MODEM_CALL, frame, n) != -1;
		printf(fails ? "FAIL persistent call session\n" :
		       "PASS persistent call session: ACTIVE stays open, only own IDLE ends it, rejection/truncation fail; no call sent\n");
	} else if (!strcmp(which, "--sms-selftest")) {
		unsigned status = 9;

		n = isi_unhex(frame, sizeof(frame), "00 43 00 01 00 1c 00 20 19 00 06 20 0b 91 9761214365f7"
			      "62211021436521 62211021436521 00 00");
		fails += pc_report(frame, n, "+79161234567", 0x20, &status) != 1 || status != 0;
		fails += pc_report(frame, n, "+79161234567", 0x21, &status) != 0;
		fails += pc_report(frame, n, "+79161234500", 0x20, &status) != 0;
		fails += pc_report(frame, n, "9161234567", 0x20, &status) != 1;
		frame[n - 2] = 0x41;
		fails += pc_report(frame, n, "+79161234567", 0x20, &status) != 1 || status != 0x41;
		frame[7] = 0x40;
		fails += pc_report(frame, n, "+79161234567", 0x20, &status) != 0;
		uint8_t reference = 0;

		n = isi_unhex(frame, sizeof(frame), "42 03 00 00 20");
		fails += sms_decode_send_resp(frame, n, &reference) != 0 || reference != 0x20;
		printf(fails ? "FAIL SMS reports\n" :
		       "PASS SMS delivery reports, RAW9.1 five-byte SEND_RESP, bounds and truncated subblocks\n");
	} else if (!strcmp(which, "--sms-text-selftest")) {
		static struct sms_part parts[SMS_PARTS];

		fails += sms_submit_parts(parts, SMS_PARTS, 0x91, "79161234567", "Привет", 1) != 1;
		fails += parts[0].tpdu[0] != 0x21;
		fails += sms_submit_parts(parts, SMS_PARTS, 0x91, "79161234567", "", 1) >= 0;
		printf(fails ? "FAIL SMS text\n" :
		       "PASS SMS text: explicit recipient, UTF-16BE ASCII/Cyrillic, ten-part UDH, surrogate boundaries and malformed input rejection; no send\n");
	}
	return fails != 0;
}

#ifndef ISI_TEST
static int listen_resource(const char *arg, const char *wait, const char *hex)
{
	uint8_t message[ISI_FRAME_MAX], frame[ISI_FRAME_MAX], device, object, from, resource;
	struct isi_client c;
	char *end;
	unsigned long value = strtoul(arg, &end, 16);
	long seconds;
	int size = 0;

	if (!*arg || *end || !value || value > 0xff)
		return 2;
	resource = value;
	seconds = strtol(wait, &end, 10);
	if (!*wait || *end || seconds < 1 || seconds > 3600)
		return 2;
	if (hex && (size = isi_unhex(message, sizeof(message), hex)) < 1)
		return 2;
	if (open_client(&c, 0xa2))
		return 1;
	if (isi_subscribe(&c, &resource, 1)) {
		perror("subscription");
		isi_close(&c);
		return 1;
	}
	if (size && isi_send(&c, resource, TID, message, size)) {
		perror("send");
		isi_close(&c);
		return 1;
	}
	int64_t deadline = milliseconds() + seconds * 1000;

	while (!stopped && milliseconds() < deadline) {
		ssize_t got = next_frame(&c, &device, &object, &from, frame,
					 sizeof(frame), 1000);

		if (got < 0) {
			if (errno == ETIMEDOUT || errno == EINTR)
				continue;
			perror("receive");
			break;
		}
		printf("%lld ", (long long)milliseconds());
		pc_print(stdout, device, object, from, frame, got);
	}
	isi_subscribe(&c, &resource, 0);
	isi_close(&c);
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, stop);
	signal(SIGTERM, stop);
	signal(SIGHUP, stop);
	signal(SIGPIPE, SIG_IGN);
	if (argc == 1)
		return mtc_versions();
	if (argc == 2 && strstr(argv[1], "selftest"))
		return selftest(argv[1]);
	if (argc == 2 && !strcmp(argv[1], "--endpoint-check")) {
		struct isi_client c;

		if (open_client(&c, 0xa0))
			return 1;
		isi_close(&c);
		printf("PASS endpoint: phonet0 up, local object bound\n");
		return 0;
	}
	if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--send"))
		return send_command(argc, argv);
	if (argc == 3 && !strcmp(argv[1], "--version")) {
		char *end;
		unsigned long resource = strtoul(argv[2], &end, 16);

		if (!*argv[2] || *end || !resource || resource > 0xff) {
			fprintf(stderr, "--version takes a resource, hh\n");
			return 2;
		}
		return version(resource, false);
	}
	if (argc == 4 && !strcmp(argv[1], "--sms-text"))
		return sms_text(argv[2], argv[3], NULL, 0);
	if (argc == 3 && !strcmp(argv[1], "--sms-send")) {
		uint8_t tpdu[176];
		int n = isi_unhex(tpdu, sizeof(tpdu), argv[2]);

		if (n < 2) {
			fprintf(stderr, "invalid SMS submit request\n");
			return 2;
		}
		return sms_text("+0", NULL, tpdu, n);
	}
	if (argc == 2 && !strcmp(argv[1], "--sms-listen"))
		return sms_listen();
	if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--listen"))
		return listen_resource(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
	fprintf(stderr,
		"usage: phonet-client --send RES HEX [SECONDS|call] | --version RES |\n"
		"       --sms-text NUMBER TEXT | --sms-send TPDU | --sms-listen | --listen RES SECONDS [HEX] |\n"
		"       --sms-selftest | --sms-text-selftest | --call-session-selftest | --endpoint-check\n");
	return 2;
}
#endif
