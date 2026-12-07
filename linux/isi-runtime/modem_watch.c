// SPDX-License-Identifier: GPL-2.0-only
/* Persistent Phonet observer for call state, network registration, RAT and signal.
 * Subscribes to PN_MODEM_CALL (0xc9) indications for immediate call updates while
 * keeping idle polling lightweight; also provides --wait-config for modem-data. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "isi_client.h"
#include "../yamashell/apps/common/calls.h"

#define STATE_DIR "/run/rapuyama-modem"
#define EXIT_FILE "/tmp/isasw.exit"
#define REPLY_TIMEOUT_MS 3000
#define CALL_IDLE_MS 2000
#define CALL_ACTIVE_MS 1000
#define CALL_IND_MIN_MS 200
#define NET_POLL_MS 10000

struct session {
	struct call_record call;
	unsigned id;
};

static volatile sig_atomic_t stopped;

static void on_signal(int sig)
{
	stopped = sig;
}

static int64_t mono_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static uint64_t mono_sec(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec;
}

static bool owner_alive(pid_t owner)
{
	return access(EXIT_FILE, F_OK) != 0 && kill(owner, 0) == 0;
}

static bool write_atomic(const char *path, const char *content)
{
	char tmp[256];
	size_t len = strlen(content);

	if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp))
		return false;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	bool ok = write(fd, content, len) == (ssize_t)len;
	if (close(fd))
		ok = false;
	if (!ok || rename(tmp, path)) {
		unlink(tmp);
		return false;
	}
	return true;
}

static bool decode_call_frame(const uint8_t *bytes, size_t n, struct call_state *call)
{
	*call = (struct call_state){0};
	if (n < 4 || bytes[1] != 0x0e)
		return false;
	size_t off = 4;
	bool valid = false;
	for (unsigned i = 0; i < bytes[3]; i++) {
		if (off + 2 > n)
			return false;
		unsigned len = bytes[off + 1];
		if (len < 2 || len > n - off)
			return false;
		const uint8_t *s = bytes + off;
		if (s[0] == 8 && len == 4 && s[2] == 2 && s[3] == 1)
			valid = true;
		if ((s[0] == 0x0b && len >= 8) || (s[0] == 0x1d && len >= 12)) {
			unsigned id = s[2] & 7;
			if (!id)
				return false;
			struct call_state candidate = {
				.id = id,
				.state = s[5],
				.incoming = (s[4] & 1) != 0 || s[5] == 2 || s[5] == 5,
			};
			valid = true;
			if (s[0] == 0x1d) {
				unsigned digits = s[11], at = 0;
				if (digits > 20 || 12 + digits * 2 > len)
					return false;
				if ((s[8] & 0x70) == 0x10)
					candidate.number[at++] = '+';
				for (unsigned j = 0; j < digits; j++) {
					unsigned c = (unsigned)s[12 + j * 2] << 8 | s[13 + j * 2];
					if ((c < '0' || c > '9') && !(c == '+' && !at)) {
						candidate.number[0] = 0;
						break;
					}
					candidate.number[at++] = (char)c;
					candidate.number[at] = 0;
				}
			}
			if (!call->id || call->id == id || (candidate.incoming && candidate.state == 5))
				*call = candidate;
		}
		off += len;
	}
	return valid && off == n;
}

static bool decode_registration(const uint8_t *b, size_t n, uint8_t *state)
{
	if (n < 7 || b[1] != 0x01 || b[2] != 0x00 || b[4] != 0x00 || b[5] != 0x04)
		return false;
	*state = b[6];
	return true;
}

static unsigned decode_rat(const uint8_t *b, size_t n)
{
	if (n == 8 && b[1] == 0x37 && b[2] == 0x00 && b[3] == 0x01 &&
	    b[4] == 0x2c && b[5] == 0x04 && b[7] == 0x00) {
		if (b[6] == 0x01)
			return 2;
		if (b[6] == 0x02)
			return 3;
	}
	return 0;
}

static bool decode_signal(const uint8_t *b, size_t n, unsigned *percent)
{
	if (n < 7 || b[1] != 0x0c || b[2] != 0x00 || b[3] != 0x01 ||
	    b[4] != 0x04 || b[5] != 0x04)
		return false;
	*percent = b[6];
	return true;
}

static bool update_call_session(struct call_state *state, char *shown_number, size_t shown_cap)
{
	struct session session = {0};
	int fd = open(STATE_DIR "/session", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd >= 0) {
		if (read(fd, &session, sizeof(session)) != (ssize_t)sizeof(session) ||
		    session.call.magic != 0x59434c31 ||
		    !memchr(session.call.id, 0, sizeof(session.call.id)))
			memset(&session, 0, sizeof(session));
		close(fd);
	}
	struct session original = session;
	if (session.id == state->id && state->state >= 6)
		state->incoming = session.call.incoming;
	if (session.id && (session.id != state->id || session.call.incoming != state->incoming)) {
		session.call.ended = time(NULL);
		session.call.result = session.call.answered ? CALL_COMPLETED
			: session.call.result == CALL_DECLINED ? CALL_DECLINED
			: session.call.incoming ? CALL_MISSED
			: CALL_NOT_CONNECTED;
		if (!call_save(&session.call))
			return false;
		memset(&session, 0, sizeof(session));
	}
	if (state->id) {
		if (!session.id) {
			session.id = state->id;
			session.call.started = time(NULL);
			session.call.incoming = state->incoming;
			session.call.result = state->incoming ? CALL_RINGING : CALL_DIALING;
		}
		if (*state->number)
			snprintf(session.call.number, sizeof(session.call.number), "%s", state->number);
		if (state->state == 8 && !session.call.answered) {
			session.call.answered = time(NULL);
			session.call.result = CALL_CONNECTED;
		}
	}
	if (memcmp(&original, &session, sizeof(session))) {
		if (session.id && !call_save(&session.call))
			return false;
		fd = open(STATE_DIR "/session.new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0)
			return false;
		bool ok = write(fd, &session, sizeof(session)) == (ssize_t)sizeof(session);
		if (close(fd))
			ok = false;
		if (!ok || rename(STATE_DIR "/session.new", STATE_DIR "/session")) {
			unlink(STATE_DIR "/session.new");
			return false;
		}
	}
	const char *num = *state->number ? state->number
		: (session.id && *session.call.number) ? session.call.number : "-";
	snprintf(shown_number, shown_cap, "%s", num);
	return true;
}

static uint8_t next_tid(struct isi_client *c)
{
	c->tid = c->tid >= 0x7f ? 1 : (uint8_t)(c->tid + 1);
	return c->tid;
}

static void drain_socket(struct isi_client *c)
{
	uint8_t junk[256];

	c->queued = 0;
	while (recv(c->fd, junk, sizeof(junk), MSG_DONTWAIT) > 0) {
	}
}

static ssize_t query(struct isi_client *c, uint8_t resource, const uint8_t *body,
		     size_t body_len, uint8_t expect, uint8_t *reply, size_t cap)
{
	struct isi_frame req = {0};

	c->queued = 0;
	isi_put(&req, body, body_len);
	return isi_request(c, resource, next_tid(c), &req, &expect, 1, reply, cap, REPLY_TIMEOUT_MS);
}

static int wait_config(pid_t owner, const char *dir, int seconds)
{
	int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (ifd < 0) {
		poll(NULL, 0, seconds > 2 ? 2000 : seconds * 1000);
		return 0;
	}
	/* Only watch completed writes/renames/deletes, and filter to settings.conf so temp files
	 * (e.g. settings.conf.<pid> before atomic rename) never cause a premature wakeup. */
	if (inotify_add_watch(ifd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE) < 0) {
		close(ifd);
		poll(NULL, 0, seconds > 2 ? 2000 : seconds * 1000);
		return 0;
	}
	int64_t deadline = mono_ms() + (int64_t)seconds * 1000;
	while (!stopped && owner_alive(owner)) {
		int64_t left = deadline - mono_ms();
		if (left <= 0)
			break;
		struct pollfd pfd = {.fd = ifd, .events = POLLIN};
		int wait_ms = left > 2000 ? 2000 : (int)left;
		int r = poll(&pfd, 1, wait_ms);
		if (r > 0 && (pfd.revents & POLLIN)) {
			char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
			bool matched = false;
			for (;;) {
				ssize_t n = read(ifd, buf, sizeof(buf));
				if (n <= 0)
					break;
				for (ssize_t off = 0; off + (ssize_t)sizeof(struct inotify_event) <= n;) {
					const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
					if ((ev->mask & (IN_Q_OVERFLOW | IN_DELETE_SELF | IN_MOVE_SELF)) ||
					    (ev->len > 0 && !strcmp(ev->name, "settings.conf")))
						matched = true;
					off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ev->len;
				}
			}
			if (matched)
				break;
		}
		if (r < 0 && errno != EINTR)
			break;
	}
	close(ifd);
	return 0;
}

static void selftest(void)
{
	struct call_state cs;
	const uint8_t no_call[] = {0x42, 0x0e, 0xf0, 0x01, 0x08, 0x04, 0x02, 0x01};
	assert(decode_call_frame(no_call, sizeof(no_call), &cs) && cs.id == 0);

	const uint8_t ringing[] = {
		0x42, 0x0e, 0xf0, 0x01,
		0x1d, 16, 0x01, 0x00, 0x11, 0x05, 0x00, 0x00, 0x91, 0x00, 0x00, 0x02,
		0x00, '1', 0x00, '2'
	};
	assert(decode_call_frame(ringing, sizeof(ringing), &cs) && cs.id == 1 && cs.state == 5 &&
	       cs.incoming && !strcmp(cs.number, "+12"));

	uint8_t reg = 0xff;
	const uint8_t reg_home[] = {0x42, 0x01, 0x00, 0x01, 0x00, 0x04, 0x00, 0x00};
	assert(decode_registration(reg_home, sizeof(reg_home), &reg) && reg == 0x00);

	const uint8_t rat3[] = {0x42, 0x37, 0x00, 0x01, 0x2c, 0x04, 0x02, 0x00};
	assert(decode_rat(rat3, sizeof(rat3)) == 3);

	unsigned pct = 0;
	const uint8_t sig[] = {0x42, 0x0c, 0x00, 0x01, 0x04, 0x04, 0x64, 0x00};
	assert(decode_signal(sig, sizeof(sig), &pct) && pct == 100);

	puts("PASS modem-watch binary ISI decoders");
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--self-test")) {
		selftest();
		return 0;
	}
	struct sigaction sa = {.sa_handler = on_signal};
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	if (argc == 5 && !strcmp(argv[1], "--wait-config")) {
		char *end = NULL;
		long owner_val = strtol(argv[2], &end, 10);
		int secs = atoi(argv[4]);
		if (!*argv[2] || *end || owner_val <= 1 || secs < 1)
			return 2;
		return wait_config((pid_t)owner_val, argv[3], secs);
	}
	if (argc != 2) {
		fprintf(stderr, "usage: modem-watch OWNER_PID | --wait-config OWNER_PID DIR SEC\n");
		return 2;
	}
	char *end = NULL;
	long owner_val = strtol(argv[1], &end, 10);
	if (!*argv[1] || *end || owner_val <= 1) {
		fprintf(stderr, "modem-watch: invalid owner pid\n");
		return 2;
	}
	pid_t owner = (pid_t)owner_val;
	umask(077);

	int obj = isi_object(0xa9);
	if (obj < 0) {
		fprintf(stderr, "modem-watch: bad PHONET_LOCAL_OBJECT\n");
		return 2;
	}
	struct isi_client client;
	if (isi_open(&client, (uint8_t)obj)) {
		perror("modem-watch: phonet");
		return 1;
	}
	static const uint8_t call_res[] = {0xc9};
	bool subscribed = isi_subscribe(&client, call_res, 1) == 0;

	static const uint8_t call_req[] = {0x0d, 0xf0, 0x01, 0x1c, 0x04, 0x02, 0x00};
	static const uint8_t reg_req[] = {0x00, 0x00};
	static const uint8_t rat_req[] = {0x36, 0x00};
	static const uint8_t sig_req[] = {0x0b, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00};

	unsigned misses = 0;
	int status_state = -1; /* -1 unknown, 0 ready, 1 degraded */
	bool had_incoming_file = true;
	bool call_active = false;
	int64_t next_call = 0, next_net = 0, last_call_ms = 0;

	while (!stopped && owner_alive(owner)) {
		int64_t now = mono_ms();
		if (now >= next_call) {
			uint8_t reply[256];
			struct call_state cs;
			ssize_t n = query(&client, 0xc9, call_req, sizeof(call_req), 0x0e, reply, sizeof(reply));
			char num[24];
			if (n > 0 && decode_call_frame(reply, (size_t)n, &cs) && update_call_session(&cs, num, sizeof(num))) {
				uint64_t ts = mono_sec();
				char line[96];
				snprintf(line, sizeof(line), "%llu %02x %u %u %s\n",
					 (unsigned long long)ts, cs.id, cs.state, cs.incoming ? 1u : 0u, num);
				write_atomic(STATE_DIR "/calls", line);
				misses = 0;
				call_active = cs.id != 0;
				if (status_state != 0) {
					unlink(STATE_DIR "/failed");
					write_atomic(STATE_DIR "/status", "ready\n");
					status_state = 0;
				}
				if (cs.state == 5 && cs.incoming) {
					snprintf(line, sizeof(line), "%llu %02x\n", (unsigned long long)ts, cs.id);
					write_atomic(STATE_DIR "/call", line);
					had_incoming_file = true;
				} else if (had_incoming_file) {
					unlink(STATE_DIR "/call");
					had_incoming_file = false;
				}
			} else {
				misses++;
				call_active = false;
				if (misses >= 3 && status_state != 1) {
					unlink(STATE_DIR "/call");
					unlink(STATE_DIR "/calls");
					unlink(STATE_DIR "/signal");
					unlink(STATE_DIR "/reg");
					had_incoming_file = false;
					write_atomic(STATE_DIR "/failed", "observer\n");
					write_atomic(STATE_DIR "/status", "degraded\n");
					status_state = 1;
				}
			}
			now = mono_ms();
			last_call_ms = now;
			next_call = now + ((call_active || misses > 0 || !subscribed) ? CALL_ACTIVE_MS : CALL_IDLE_MS);
		}

		if (now >= next_net && !stopped && owner_alive(owner)) {
			uint8_t reply[256];
			uint8_t reg_state = 0xff;
			bool have_reg = false, registered = false;
			unsigned rat = 0, percent = 0;
			ssize_t n = query(&client, 0xc8, reg_req, sizeof(reg_req), 0x01, reply, sizeof(reply));
			if (n > 0 && decode_registration(reply, (size_t)n, &reg_state)) {
				have_reg = true;
				registered = (reg_state == 0x00 || reg_state == 0x01);
			}
			uint64_t ts = mono_sec();
			char buf[64];
			if (have_reg)
				snprintf(buf, sizeof(buf), "%llu %02x\n", (unsigned long long)ts, reg_state);
			else
				snprintf(buf, sizeof(buf), "%llu -\n", (unsigned long long)ts);
			write_atomic(STATE_DIR "/reg", buf);

			if (registered && !stopped) {
				n = query(&client, 0xc8, rat_req, sizeof(rat_req), 0x37, reply, sizeof(reply));
				if (n > 0)
					rat = decode_rat(reply, (size_t)n);
				n = query(&client, 0xc8, sig_req, sizeof(sig_req), 0x0c, reply, sizeof(reply));
				if (n > 0)
					decode_signal(reply, (size_t)n, &percent);
			}
			ts = mono_sec();
			snprintf(buf, sizeof(buf), "%llu %u %u\n", (unsigned long long)ts, percent, rat);
			write_atomic(STATE_DIR "/signal", buf);
			next_net = mono_ms() + NET_POLL_MS;
		}

		if (stopped)
			break;
		now = mono_ms();
		int64_t target = next_call < next_net ? next_call : next_net;
		int64_t left = target - now;
		if (left <= 0)
			continue;
		int wait_ms = left > 1000 ? 1000 : (int)left;
		struct pollfd pfd = {.fd = client.fd, .events = POLLIN};
		int r = poll(&pfd, 1, wait_ms);
		if (r > 0 && (pfd.revents & POLLIN)) {
			drain_socket(&client);
			int64_t earliest = last_call_ms + CALL_IND_MIN_MS;
			if (earliest < next_call)
				next_call = earliest;
		}
	}

	if (subscribed)
		isi_subscribe(&client, call_res, 0);
	isi_close(&client);
	return stopped ? 0 : 1;
}
