// SPDX-License-Identifier: GPL-2.0-only
/* e72-linux: the e72rt flight recorder and replayer. Modes, call sites, file format: e72rr.h */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include "fwsel.h"
#include "sim_bridge.h"
#include "fw_entry.h"
#include "e72rr.h"

#define DATA 0xc6800000u
#define DATA_SIZE 0x280000u
#define DATA_PA FW(0x1fd50000u, E72_DATA_PA)
#define DSP_BUF 0xcb500000u
#define DSP_SIZE 0x80000u
#define SECURE 0xc6b00000u
#define SRAM 0xc6018000u	/* the MDI rings at c601bce0 */
#define RAMDRIVES 0xcb600000u
#define RR_VERSION 1
#define RR_HEADER_FIXED 56
#define RR_RING (4u << 20)	/* bytes, a power of two */
#define RR_CKPT_EVERY 128	/* iterations between checkpoint CRCs */
#define RR_VFD 0x7000		/* replay and fake devices: the fd of an open at site s is RR_VFD + s */
#define RR_SAME 0x80
#define RR_FIELDS 8
#define RR_PAYLOAD_MAX (64u << 20)	/* bound for a decoded payload length */

struct rr_mdi_status { uint32_t version, ap, dsp, rx, tx, ev; };
struct rr_mdi_put { uint32_t offset, size; uint64_t buffer; };
#define RR_IOC_STATUS _IOR('M', 0, struct rr_mdi_status)
#define RR_IOC_BUFFERS _IOW('M', 1, uint32_t)
#define RR_IOC_PUT _IOW('M', 2, struct rr_mdi_put)
#define RR_IOC_GET _IOW('M', 3, struct rr_mdi_put)

extern char **environ;

int e72rr_mode;
static int rr_fake;
static const char *rr_imgdir;
static uint64_t rr_iters, rr_clk_prev, rr_virtual;
static struct rr_mdi_status rr_st;	/* MDI_STATUS delta base (record and replay keep their own) */
static uint8_t rr_io[65536];		/* main thread: file CRCs, payload compares */

static const struct { const char *name; uint8_t fields, payload; } rr_kinds[RR_KINDS] = {
	[RR_CLK] = {"CLK", 1, 0}, [RR_POLL] = {"POLL", 6, 0}, [RR_MDI_STATUS] = {"MDI_STATUS", 8, 0},
	[RR_MDI_READ] = {"MDI_READ", 7, 1}, [RR_MDI_WRITE] = {"MDI_WRITE", 7, 1}, [RR_MDI_DSP_GET] = {"MDI_DSP_GET", 5, 1},
	[RR_MDI_DSP_PUT] = {"MDI_DSP_PUT", 5, 0}, [RR_POOL2_PREAD] = {"POOL2_PREAD", 5, 1},
	[RR_MDI_BUFFERS] = {"MDI_BUFFERS", 4, 1}, [RR_RAMDRIVES] = {"RAMDRIVES", 3, 1}, [RR_ISI_READ] = {"ISI_READ", 3, 1},
	[RR_ISI_WRITE] = {"ISI_WRITE", 4, 1}, [RR_SIM_READ] = {"SIM_READ", 3, 0}, [RR_SIM_IOCTL] = {"SIM_IOCTL", 8, 0},
	[RR_SIM_MMIO] = {"SIM_MMIO", 8, 0}, [RR_OPEN] = {"OPEN", 2, 0}, [RR_ITER] = {"ITER", 0, 0},
	[RR_CKPT] = {"CKPT", 1, 0}, [RR_END] = {"END", 5, 1},
};
static const char *const rr_site_name[RR_SITES] = {
	[RR_S_CLK_HAL_WAIT] = "hal-wait", [RR_S_CLK_HAL_SERVICE] = "hal-service", [RR_S_CLK_HAL_FIRED] = "hal-fired",
	[RR_S_CLK_HAL_CREATE] = "hal-create", [RR_S_CLK_HAL_REMAINING] = "hal-remaining", [RR_S_CLK_DELAY] = "delay",
	[RR_S_CLK_DELAY_FIRST] = "delay-first", [RR_S_CLK_DELAY_END] = "delay-end", [RR_S_CLK_SIM_TRACE] = "sim-trace",
	[RR_S_CLK_SIM_EVENT] = "sim-event", [RR_S_CLK_SIM_DIAG] = "sim-diag", [RR_S_CLK_OS_REMAINING] = "os-remaining",
	[RR_S_CLK_OS_CANCEL] = "os-cancel", [RR_S_CLK_OS_CREATE] = "os-create", [RR_S_CLK_OS_NEXT] = "os-next",
	[RR_S_CLK_OS_ELAPSED] = "os-elapsed", [RR_S_CLK_OS_REBASE] = "os-rebase", [RR_S_CLK_OS_ATTACH] = "os-attach",
	[RR_S_CLK_OS_SERVICE] = "os-service", [RR_S_CLK_OS_SELFTEST] = "os-selftest", [RR_S_ITER_SERVE] = "serve",
	[RR_S_ITER_LIVE] = "live", [RR_S_POLL_SERVE] = "serve", [RR_S_POLL_LIVE] = "live", [RR_S_OPEN_SIM] = "sim",
	[RR_S_OPEN_MDI] = "mdi", [RR_S_OPEN_BACKEND] = "backend", [RR_S_OPEN_POOL2] = "pool2",
	[RR_S_MDI_BUFFERS] = "setup", [RR_S_MDI_STATUS_SETUP] = "setup", [RR_S_MDI_STATUS_PUMP] = "pump",
	[RR_S_MDI_STATUS_END] = "end", [RR_S_MDI_READ] = "pump", [RR_S_MDI_WRITE] = "forward",
	[RR_S_DSP_GET] = "invalidate", [RR_S_DSP_GET_TAGS] = "dealloc-tags", [RR_S_DSP_PUT] = "ul-tb",
	[RR_S_POOL2] = "invalidate", [RR_S_RAMDRIVES] = "live", [RR_S_ISI_READ] = "serve", [RR_S_ISI_WRITE] = "drain",
	[RR_S_SIM_PROBE] = "probe", [RR_S_SIM_READ] = "service", [RR_S_SIM_TRAP] = "trap", [RR_S_REG_TRACE] = "trace",
	[RR_S_REG_RX_BATCH] = "rx-batch", [RR_S_REG_DIAG] = "diag", [RR_S_PMIC_READ] = "pmic-read",
	[RR_S_PMIC_WRITE] = "pmic-write", [RR_S_PMIC_GAZOO_MASK] = "gazoo-mask", [RR_S_PMIC_GAZOO_PENDING] = "gazoo-pending",
	[RR_S_ADC] = "adc", [RR_S_IRQ] = "irq", [RR_S_IRQ_REENABLE] = "irq-reenable", [RR_S_END] = "end",
};
/* the image files of <imgdir> the runtime loads (e5rt-sim.c main) */
static const char *const rr_images[] = {
	"10480000.bin", FWL("1fd50000.bin", "17d50000.bin"), FWL("1ffe0000.bin", "17fe0000.bin"),
	FWL("1fb60000.bin", "17b60000.bin"), FWL("100ec000.bin", "100db000.bin"),
};

static uint32_t crc_table[256];
uint32_t e72rr_crc32(uint32_t crc, const void *p, size_t n)
{
	const uint8_t *b = p;
	if (!crc_table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320u ^ c >> 1 : c >> 1;
			crc_table[i] = c;
		}
	crc = ~crc;
	while (n--)
		crc = crc_table[(crc ^ *b++) & 255] ^ crc >> 8;
	return ~crc;
}
static uint64_t zz(int64_t v) { return (uint64_t)v << 1 ^ (uint64_t)(v >> 63); }
static int64_t unzz(uint64_t v) { return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
static unsigned put_varint(uint8_t *b, uint64_t v)
{
	unsigned n = 0;
	if (v >> 32)
		for (; v >= 0x80; v >>= 7)
			b[n++] = (uint8_t)v | 0x80;
	uint32_t w = (uint32_t)v;	/* nearly every field: 32-bit arithmetic only */
	for (; w >= 0x80; w >>= 7)
		b[n++] = (uint8_t)w | 0x80;
	b[n++] = (uint8_t)w;
	return n;
}
static uint64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}
/* async-signal-safe: open/read/close */
static uint32_t read_small(const char *path, char *buf, uint32_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	uint32_t n = 0;
	ssize_t r;
	if (fd < 0)
		return 0;
	while (n < size && (r = read(fd, buf + n, size - n)) > 0)
		n += r;
	close(fd);
	return n;
}
static int file_crc(const char *dir, const char *name, uint32_t *size, uint32_t *crc)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	uint32_t s = 0, c = 0;
	ssize_t n;
	while ((n = read(fd, rr_io, sizeof(rr_io))) > 0) {
		c = e72rr_crc32(c, rr_io, n);
		s += n;
	}
	close(fd);
	*size = s;
	*crc = c;
	return n < 0 ? -1 : 0;
}
/* rx: what the kernel copied into the DSP window with descriptor d (mdi.c mdi_rx_buffer) */
static uint32_t rx_payload(const uint32_t d[4], uint32_t *off)
{
	uint32_t n = __builtin_bswap16(d[1] & 0xffff) + 10, o = d[3] - 0x140000u;
	if (((d[2] >> 24) & 0x1e) != 0x16 || d[3] < 0x140000u || o >= DSP_SIZE || n > DSP_SIZE - o)
		return 0;
	*off = o;
	return n;
}
/* tx: the type-06 payload the kernel copies from the AP data with descriptor d (mdi.c mdi_tx_buffer) */
static uint32_t tx_payload(const uint32_t d[4], const uint8_t **p)
{
	uint32_t off = d[3] + 0x10000000u - DATA_PA, n = __builtin_bswap16(d[1] & 0xffff) + 6;
	if (d[2] >> 24 != 6 || off >= DATA_SIZE || n > DATA_SIZE - off)
		return 0;
	*p = (const uint8_t *)(uintptr_t)(DATA + off);
	return n;
}

/* ---- fake devices (E5RT_REC_FAKEDEV=1): deterministic stand-ins for the offline test ---- */
#define FK_RX_AREA 0x7e000u	/* window offset of the fake DSP's messages (16 x 256 bytes) */
static struct {
	uint32_t published, consumed, tx, rx, frames, replies;
	int frame_ready;
	uint8_t regs[0x30];	/* SIM controller */
	struct { uint32_t d[4], n; uint8_t payload[20]; } rxq[16];	/* the fake DSP's answers */
	unsigned rxq_head, rxq_tail;
} fk;
static int fake_file(const char *name, off_t off, void *dst, uint32_t size)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", rr_imgdir, name);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd < 0 ? -1 : pread(fd, dst, size, off);
	if (fd >= 0)
		close(fd);
	return n == (ssize_t)size ? 0 : -1;
}
static void fake_init(void)
{
	const uint32_t r4 = 0x0020a102, rc = 0xae59, r10 = 6, r14 = 0x0f0f;	/* the selftest peer's SIM registers */
	memcpy(fk.regs + 4, &r4, 4);
	memcpy(fk.regs + 0xc, &rc, 4);
	memcpy(fk.regs + 0x10, &r10, 4);
	memcpy(fk.regs + 0x14, &r14, 4);
}
static int fake_poll(unsigned site, struct pollfd *fds, nfds_t nfds, int timeout)
{
	if (timeout > 0)
		poll(NULL, 0, timeout);	/* the real clock goes on */
	for (nfds_t i = 0; i < nfds; i++)
		fds[i].revents = 0;
	if (site == RR_S_POLL_SERVE && nfds >= 2 && rr_iters >= 50 && !((rr_iters - 50) % 200) && fk.frames < 12) {
		fds[1].revents = POLLIN;
		fk.frame_ready = 1;
		return 1;
	}
	return 0;
}
static ssize_t fake_read(unsigned site, void *buf, size_t count)
{
	if (site == RR_S_ISI_READ && fk.frame_ready && count >= 16) {
		static const uint8_t dev[4] = {0, 0, 0, 0x7c}, res[4] = {0x15, 0x0a, 0x31, 0x15};	/* MTC, NET, GPDS; the DSP's MTC */
		const unsigned k = fk.frames % 4, n = dev[k] ? 16 : 12;	/* to the DSP: >= 15 bytes (mdi.c) */
		const uint8_t m[16] = {0x15, dev[k], 0x6c, res[k], n - 6, 0, 0, 0xa1, (uint8_t)(fk.frames + 1), 0xf0, 0x12, 0};
		memcpy(buf, m, n);	/* ISI_VERSION_GET_REQ */
		fk.frames++;
		fk.frame_ready = 0;
		return n;
	}
	if (site == RR_S_MDI_READ && fk.rxq_tail != fk.rxq_head && count >= 16) {
		const typeof(fk.rxq[0]) *e = &fk.rxq[fk.rxq_tail++ % 16];
		if (e->n)	/* as the kernel: the payload into the window, then the descriptor */
			memcpy((void *)(uintptr_t)(DSP_BUF + e->d[3] - 0x140000u), e->payload, e->n);
		memcpy(buf, e->d, 16);
		return 16;
	}
	errno = EAGAIN;
	return -1;
}
/* the fake DSP takes a published type-06 message: an ack (0x19020001 frees the AP buffer) and, for
 * a version request, a version reply (type 0x16, payload in the window) as in dsp_selftest */
static ssize_t fake_write(unsigned site, const void *buf, size_t count)
{
	uint32_t d[4], n;
	const uint8_t *p;
	if (site != RR_S_MDI_WRITE || count != 16)
		return count;
	fk.published++;
	memcpy(d, buf, 16);
	if (!(n = tx_payload(d, &p)) || fk.rxq_head - fk.rxq_tail > 14)
		return count;
	typeof(fk.rxq[0]) *e = &fk.rxq[fk.rxq_head++ % 16];
	*e = (typeof(*e)){{d[3], 0, 0x19020001, 0}, 0, {0}};
	fk.rx++;
	if (n >= 11 && p[1] == 0x7c && p[9] == 0xf0 && p[10] == 0x12) {
		uint32_t at = FK_RX_AREA + fk.replies++ % 16 * 256, tag = 0x7cda0000u | (fk.replies & 0xffff);
		const uint8_t r[20] = {tag >> 24, tag >> 16, tag >> 8, tag, 0x12, 0x6c, 0x7c, p[3], 0, 10, p[7], 0x1e, p[8], 0xf0, 0x13, 18, 2, 0, 0, 0};
		e = &fk.rxq[fk.rxq_head++ % 16];
		*e = (typeof(*e)){{tag, 0x1e000a00u | (uint32_t)p[7] << 16, 0x1600f000u | (fk.replies & 0xff), 0x140000u + at}, sizeof(r), {0}};
		memcpy(e->payload, r, sizeof(r));
		fk.rx++;
	}
	return count;
}
static int fake_reg(struct isi_sim_reg *q)
{
	if (q->offset >= 0x30 || (q->size != 1 && q->size != 2 && q->size != 4) || q->offset % q->size ||
	    (q->offset >= 0x20 && q->offset < 0x24 && q->size != 1)) {
		errno = EINVAL;
		return -1;
	}
	int fifo = q->offset >= 0x20 && q->offset < 0x28;
	if (q->write) {
		if (!fifo)
			memcpy(fk.regs + q->offset, &q->value, q->size);
	} else {
		q->value = 0;
		if (!fifo)
			memcpy(&q->value, fk.regs + q->offset, q->size);
	}
	return 0;
}
static int fake_ioctl(unsigned long request, void *arg)
{
	switch (request) {
	case RR_IOC_STATUS: {	/* the DSP takes every published descriptor at once */
		struct rr_mdi_status *st = arg;
		if (fk.published != fk.consumed) {
			fk.consumed = fk.published;
			fk.tx++;
		}
		*st = (struct rr_mdi_status){2, fk.published & 31, (fk.consumed & 31) << 16 | (fk.rx & 31), fk.rx, fk.tx, 0};
		return 0;
	}
	case RR_IOC_BUFFERS:
		if (*(uint32_t *)arg == 1)
			fake_file("low-10000000.bin", 0x140000, (void *)(uintptr_t)DSP_BUF, DSP_SIZE);
		return 0;
	case RR_IOC_GET:
	case RR_IOC_PUT:
	case ISI_SIM_IRQ:
		return 0;
	case ISI_SIM_REG:
		return fake_reg(arg);
	case ISI_SIM_PMIC: {
		struct isi_sim_pmic *p = arg;
		if (!p->write)	/* the selftest peer's values: Gazoo mask 2.03, SIM supply 1.1c-1.1e */
			p->value = p->device == 2 && p->reg == 3 ? 0x45fd : p->device == 1 && p->reg == 0x1c ? 0x488 :
				   p->device == 1 && (p->reg == 0x1d || p->reg == 0x1e) ? 2 : 0;
		return 0;
	}
	case ISI_SIM_ADC: {
		struct isi_sim_adc *a = arg;
		if (a->channel >= 19) {	/* the version probe of isi_sim_open */
			errno = EINVAL;
			return -1;
		}
		a->value = 600 + a->channel;
		return 0;
	}
	}
	errno = ENOTTY;
	return -1;
}

/* ---- recording: main thread -> ring -> writer thread -> file ---- */
static uint8_t rr_ring[RR_RING];
static _Atomic uint32_t rr_head, rr_tail;
static _Atomic int rr_owner;	/* the file: 0 free, 1 writer thread, 2 the final flush */
static _Atomic int rr_stopping;
static volatile sig_atomic_t rr_on;	/* recording, not ended or failed */
static volatile sig_atomic_t rr_write_failed;	/* the writer thread gave up: nothing more reaches the file */
static int rr_fd = -1;
static pid_t rr_pid;	/* record and replay: the runtime, not an E5RT_HS_TRACE snapshot child */
static uint64_t rr_records, rr_same, rr_bytes, rr_stalls, rr_stall_ms, rr_t0;
static uint32_t rr_ring_peak, rr_ring_peak_w;	/* main thread when it looks at tail, writer per drain */
static uint64_t rr_last[RR_SITES][RR_FIELDS];	/* the last full record per site, for SAME */
static uint8_t rr_last_kind[RR_SITES];
static pthread_t rr_thread;
static char rr_thread_stack[65536] __attribute__((aligned(16)));	/* no mmap(NULL): fixed VAs (meas_tap.c) */

static void rr_msg(const char *a, const char *b, int err)	/* async-signal-safe enough: failure() does the same */
{
	char text[300];
	int n = snprintf(text, sizeof(text), "e72rr: %s%s%s%s\n", a, b ? b : "", err ? ": " : "", err ? strerror(err) : "");
	if (n > 0)
		write(2, text, n < (int)sizeof(text) ? n : (int)sizeof(text) - 1);
}
static void rr_fail(const char *what, int err)
{
	if (!rr_on)
		return;
	rr_on = 0;
	rr_msg("recording stopped (the runtime goes on): ", what, err);
}
static void rr_copy(uint32_t at, const void *p, uint32_t n)
{
	const uint8_t *b = p;
	uint32_t o = at & (RR_RING - 1);
	if (n <= 16 && n <= RR_RING - o) {	/* the common record: a few bytes, no call */
		uint8_t *d = rr_ring + o;
		for (uint32_t i = 0; i < n; i++)
			d[i] = b[i];
	} else if (n <= RR_RING - o)
		memcpy(rr_ring + o, b, n);
	else {
		memcpy(rr_ring + o, b, RR_RING - o);
		memcpy(rr_ring, b + (RR_RING - o), n - (RR_RING - o));
	}
}
/* main thread: one record (head + payload), published at once, so a run that ends inside the
 * append (a signal) leaves it out of the file. Ring full: wait for the writer, never drop; a card
 * that keeps it full for 1 s ends the recording there (the runtime's alarm(2) would end the run,
 * and a gap would make the rest unusable): the file keeps every record up to that point, no END. */
static uint32_t rr_room;	/* free ring bytes as of the last look at rr_tail */
static void rec_put(const uint8_t *b, uint32_t n, const void *payload, uint32_t pn)
{
	uint32_t h = atomic_load_explicit(&rr_head, memory_order_relaxed), need = n + pn, used;
	if (need > rr_room) {
		if (need > RR_RING) {
			rr_fail("a record larger than the ring", 0);
			return;
		}
		for (int waited = 0; (used = h - atomic_load_explicit(&rr_tail, memory_order_acquire)) + need > RR_RING; waited++) {
			if (!rr_on)
				return;
			if (!waited)
				rr_stalls++;
			if (waited >= 1000) {
				rr_fail("the card kept the ring full for 1 s, the file ends here", 0);
				return;
			}
			rr_stall_ms++;
			struct timespec d = {0, 1000000};
			nanosleep(&d, NULL);
		}
		if (used + need > rr_ring_peak)
			rr_ring_peak = used + need;
		rr_room = RR_RING - used;
	}
	rr_room -= need;
	rr_copy(h, b, n);
	if (pn)
		rr_copy(h + n, payload, pn);
	atomic_store_explicit(&rr_head, h + need, memory_order_release);
	rr_records++;
	rr_bytes += need;
}
/* f: the kind's fields */
static void rec(unsigned kind, unsigned site, const uint64_t *f, const void *payload)
{
	if (!rr_on)
		return;
	unsigned nf = rr_kinds[kind].fields, n = 2, i = 0;
	uint32_t pn = rr_kinds[kind].payload ? (uint32_t)f[nf - 1] : 0;
	uint8_t b[2 + RR_FIELDS * 10];
	b[0] = kind;
	b[1] = site;
	if (!pn && kind < RR_ITER && rr_last_kind[site] == kind) {	/* idle iterations: mostly repeats */
		while (i < nf && rr_last[site][i] == f[i])
			i++;
		if (i == nf) {
			b[0] |= RR_SAME;
			rr_same++;
			rec_put(b, 2, NULL, 0);
			return;
		}
	}
	for (i = 0; i < nf; i++)
		n += put_varint(b + n, f[i]);
	rr_last_kind[site] = pn ? 0 : kind;
	for (i = 0; !pn && i < nf; i++)
		rr_last[site][i] = f[i];
	rec_put(b, n, payload, pn);
}
static void rec_clk(unsigned site, uint64_t us)
{
	const uint64_t f[1] = {zz((int64_t)(us - rr_clk_prev))};
	rr_clk_prev = us;
	rec(RR_CLK, site, f, NULL);
}
static int rr_write_all(const void *p, uint32_t n)
{
	const uint8_t *c = p;
	while (n) {
		ssize_t w = write(rr_fd, c, n);
		if (w > 0) {
			c += w;
			n -= w;
		} else if (w < 0 && errno == EINTR)
			continue;
		else
			return w < 0 ? errno : EIO;
	}
	return 0;
}
/* the caller owns the file. At most RR_CHUNK per write(), the tail advanced after each: a card that
 * stalled and then takes the backlog quickly frees ring space for the main thread as it goes (one
 * write of the whole backlog, up to the 4 MB ring, would keep the ring full until its end) */
#define RR_CHUNK (64u << 10)
static int rr_drain(void)
{
	uint32_t t = atomic_load_explicit(&rr_tail, memory_order_relaxed), h = atomic_load_explicit(&rr_head, memory_order_acquire);
	if (h - t > rr_ring_peak_w)
		rr_ring_peak_w = h - t;
	while (t != h) {
		uint32_t o = t & (RR_RING - 1), n = h - t;
		if (n > RR_RING - o)
			n = RR_RING - o;
		if (n > RR_CHUNK)
			n = RR_CHUNK;
		int err = rr_write_all(rr_ring + o, n);
		if (err)
			return err;
		t += n;
		atomic_store_explicit(&rr_tail, t, memory_order_release);
	}
	return 0;
}
static void *rr_writer(void *arg)
{
	(void)arg;
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);	/* below the runtime (nice -10) */
	uint64_t synced = mono_ns();
	int dirty = 0;
	while (!atomic_load(&rr_stopping)) {
		if (atomic_load_explicit(&rr_tail, memory_order_relaxed) != atomic_load_explicit(&rr_head, memory_order_acquire)) {
			int free_ = 0;
			if (!atomic_compare_exchange_strong(&rr_owner, &free_, 1))
				break;	/* the final flush took over */
			int err = rr_drain();
			if (err)	/* before the file is free: the final flush must not write the same bytes again */
				rr_write_failed = 1;
			atomic_store(&rr_owner, 0);
			if (err) {
				rr_fail("writing the recording", err);
				break;
			}
			dirty = 1;
		}
		uint64_t now = mono_ns();
		if (dirty && now - synced >= 1000000000u) {	/* a stall that ends in a reboot keeps all but ~1 s */
			fdatasync(rr_fd);
			synced = now;
			dirty = 0;
		}
		struct timespec d = {0, 50 * 1000 * 1000};
		nanosleep(&d, NULL);
	}
	return NULL;
}

/* ---- header (record writes it, replay parses it) ---- */
static uint8_t rr_hdr[1 << 16];
static uint32_t rr_hdr_n;
static int rr_hdr_full;
static void h_put(const void *p, uint32_t n)
{
	if (rr_hdr_n + n > sizeof(rr_hdr)) {
		rr_hdr_full = 1;
		return;
	}
	memcpy(rr_hdr + rr_hdr_n, p, n);
	rr_hdr_n += n;
}
static void h_u16(uint32_t v) { uint16_t x = (uint16_t)v; h_put(&x, 2); }
static void h_u32(uint32_t v) { h_put(&v, 4); }
static void h_u64(uint64_t v) { h_put(&v, 8); }
static void h_str(const char *s, size_t n) { h_u16(n > 65535 ? 65535 : n); h_put(s, n > 65535 ? 65535 : n); }

static void rr_atexit(void) { e72rr_end(RR_END_EXIT, -1); }
/* the replay's observers are never recorded: they belong to the replay (e72rr.h OBSERVERS) */
static const char *const rr_observers[] = {"E5RT_WATCH", "E5RT_REPLAY_DUMP", "E5RT_REPLAY_BREAK"};
static int rr_observer(const char *e)	/* e: "NAME=value" */
{
	for (unsigned i = 0; i < sizeof(rr_observers) / sizeof(rr_observers[0]); i++) {
		size_t n = strlen(rr_observers[i]);
		if (!strncmp(e, rr_observers[i], n) && e[n] == '=')
			return 1;
	}
	return 0;
}

static int rr_start(int argc, char **argv, const char *path)
{
	extern char __executable_start[], etext[];
	extern uintptr_t __stack_chk_guard;
	if (argc < 4 || strcmp(argv[2], "--mdi")) {
		fprintf(stderr, "E5RT_REC: only the live mode (--mdi ...) is recorded\n");
		return 2;
	}
	if (getenv("E5RT_DSP_DIRECT")) {
		fprintf(stderr, "E5RT_REC: refused with E5RT_DSP_DIRECT (the DSP writes the mapped window behind the recorder)\n");
		return 2;
	}
	rr_fake = getenv("E5RT_REC_FAKEDEV") && !strcmp(getenv("E5RT_REC_FAKEDEV"), "1");
	rr_imgdir = argv[1];
	struct timespec real;
	clock_gettime(CLOCK_REALTIME, &real);
	rr_t0 = mono_ns();
	h_put("E72RR1", 6);
	h_u16(RR_VERSION);
	h_u32(0);	/* header size, below */
	h_u32(rr_fake);
	h_u32(e72rr_crc32(0, __executable_start, etext - __executable_start));
	h_u32(etext - __executable_start);
	h_u32(__stack_chk_guard);
	h_u32(RR_CKPT_EVERY);
	h_u64(rr_t0);
	h_u64((uint64_t)real.tv_sec * 1000000000u + real.tv_nsec);
	h_u32(RR_RING);
	h_u32(0);
	h_u16(argc);
	for (int i = 0; i < argc; i++)
		h_str(argv[i], strlen(argv[i]));
	unsigned n = 0;
	for (char **e = environ; *e; e++)
		n += !strncmp(*e, "E5RT_", 5) && !rr_observer(*e);
	h_u16(n);
	for (char **e = environ; *e; e++)
		if (!strncmp(*e, "E5RT_", 5) && !rr_observer(*e))
			h_str(*e, strlen(*e));
	uint32_t size[5], crc[5];
	int have[5];
	n = 0;
	for (unsigned i = 0; i < 5; i++)
		n += have[i] = !file_crc(rr_imgdir, rr_images[i], &size[i], &crc[i]);
	h_u16(n);
	for (unsigned i = 0; i < 5; i++)
		if (have[i]) {
			h_str(rr_images[i], strlen(rr_images[i]));
			h_u32(size[i]);
			h_u32(crc[i]);
		}
	char text[1024];
	uint32_t tn = read_small("/proc/cpu/alignment", text, sizeof(text));
	h_str(text, tn);
	struct utsname u;
	tn = uname(&u) ? 0 : snprintf(text, sizeof(text), "%s %s %s %s", u.sysname, u.release, u.version, u.machine);
	h_str(text, tn < sizeof(text) ? tn : sizeof(text) - 1);
	memcpy(rr_hdr + 8, &rr_hdr_n, 4);
	if (rr_fake)
		fake_init();
	int err = rr_hdr_full ? E2BIG : 0;
	if (!err && (rr_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_LARGEFILE, 0600)) < 0)
		err = errno;
	if (!err)
		err = rr_write_all(rr_hdr, rr_hdr_n);
	if (!err) {
		pthread_attr_t a;
		sigset_t all, old;
		sigfillset(&all);
		pthread_attr_init(&a);
		pthread_attr_setstack(&a, rr_thread_stack, sizeof(rr_thread_stack));
		pthread_sigmask(SIG_BLOCK, &all, &old);	/* the writer takes no signal: SIGTERM/SIGALRM/SIGSEGV stay on the main thread */
		err = pthread_create(&rr_thread, &a, rr_writer, NULL);
		pthread_sigmask(SIG_SETMASK, &old, NULL);
		pthread_attr_destroy(&a);
	}
	if (err) {
		rr_msg("E5RT_REC=", path, err);
		if (rr_fd >= 0)
			close(rr_fd);
		rr_fd = -1;
		if (rr_fake)
			return 2;
		rr_msg("not recording, the runtime starts anyway", NULL, 0);
		return 0;
	}
	rr_pid = getpid();
	rr_on = 1;
	e72rr_mode = E72RR_RECORD;
	atexit(rr_atexit);
	fprintf(stderr, "e72rr: recording to %s%s\n", path,
		rr_fake ? " with fake devices (E5RT_REC_FAKEDEV=1: an offline test, no phone I/O)" : "");
	return 0;
}

/* ---- replay ---- */
struct rp_rec {
	uint64_t index, offset, iter, value;	/* value: CLK in us */
	uint64_t f[RR_FIELDS];
	struct rr_mdi_status st;		/* MDI_STATUS: the struct after this record */
	uint32_t n;				/* payload bytes */
	uint8_t kind, site, same;
};
static int rp_fd = -1, rp_continue, rp_have;
static uint8_t rp_buf[1 << 16];
static uint32_t rp_pos, rp_len, rp_left;	/* rp_left: payload bytes of the taken record not read yet */
static uint64_t rp_base, rp_taken, rp_divergences, rp_first_clk;
static struct rp_rec rp_cur, rp_hist[16];
static uint64_t rp_last[RR_SITES][RR_FIELDS];
static uint8_t rp_last_kind[RR_SITES];
static const char *rp_path;
/* the replay watchdog (E5RT_REPLAY_WATCHDOG seconds, 0 = off): armed where the runtime arms its
 * alarm, re-armed while records are taken; rp_wd_fired: it ended the run (no input for that long) */
static unsigned rp_wd = 60;
static uint64_t rp_wd_taken;
static volatile sig_atomic_t rp_wd_fired;

/* the replay's reports: formatted into a static buffer, one write() each (little stack: they come
 * from hooks, the DSP_GET veneer's 8 KB stack and the end stack; the replay is single-threaded).
 * Payload bytes, and checksums of them, are never printed: the frames carry SIM and user data. */
static char rp_text[8192];
__attribute__((format(printf, 1, 2))) static void rp_print(const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	int n = vsnprintf(rp_text, sizeof(rp_text), fmt, a);
	va_end(a);
	if (n > 0)
		write(2, rp_text, n < (int)sizeof(rp_text) ? n : (int)sizeof(rp_text) - 1);
}

static int rp_fill(void)
{
	if (rp_pos < rp_len)
		return 1;
	rp_base += rp_len;
	rp_pos = rp_len = 0;
	ssize_t n;
	do
		n = read(rp_fd, rp_buf, sizeof(rp_buf));
	while (n < 0 && errno == EINTR);
	if (n <= 0)
		return 0;
	rp_len = n;
	return 1;
}
static int rp_getc(void) { return rp_fill() ? rp_buf[rp_pos++] : -1; }
static int rp_bytes(void *dst, uint32_t n)	/* dst NULL: skip */
{
	while (n) {
		if (!rp_fill())
			return 0;
		uint32_t k = rp_len - rp_pos < n ? rp_len - rp_pos : n;
		if (dst) {
			memcpy(dst, rp_buf + rp_pos, k);
			dst = (uint8_t *)dst + k;
		}
		rp_pos += k;
		n -= k;
	}
	return 1;
}
/* 1 a value, 0 end of file, -1 corrupt */
static int rp_varint(uint64_t *v)
{
	uint64_t x = 0;
	for (unsigned s = 0; s < 64; s += 7) {
		int c = rp_getc();
		if (c < 0)
			return 0;
		x |= (uint64_t)(c & 0x7f) << s;
		if (!(c & 0x80)) {
			*v = x;
			return 1;
		}
	}
	return -1;
}
/* 1 a record (fields, payload left in the stream), 0 the end of the file (a record cut short
 * counts as the end), -1 corrupt. Also the state carried from record to record (CLK, STATUS). */
static int rp_decode(struct rp_rec *r)
{
	uint64_t offset = rp_base + rp_pos;
	int k = rp_getc(), s = k < 0 ? -1 : rp_getc();
	if (s < 0)
		return 0;
	memset(r, 0, sizeof(*r));
	r->offset = offset;
	r->kind = k & ~RR_SAME;
	r->same = !!(k & RR_SAME);
	r->site = s;
	if (!r->kind || r->kind >= RR_KINDS || !s || s >= RR_SITES)
		return -1;
	unsigned nf = rr_kinds[r->kind].fields;
	if (r->same) {
		if (rp_last_kind[s] != r->kind)
			return -1;
		memcpy(r->f, rp_last[s], sizeof(r->f));
	} else {
		for (unsigned i = 0; i < nf; i++) {
			int x = rp_varint(&r->f[i]);
			if (x <= 0)
				return x;
		}
		if (rr_kinds[r->kind].payload) {
			if (r->f[nf - 1] > RR_PAYLOAD_MAX)
				return -1;
			r->n = (uint32_t)r->f[nf - 1];
		}
		rp_last_kind[s] = r->n ? 0 : r->kind;
		if (!r->n)
			memcpy(rp_last[s], r->f, sizeof(r->f));
	}
	if (r->kind == RR_CLK) {	/* the virtual time moves when the record is taken (rp_consume) */
		rr_clk_prev += (uint64_t)unzz(r->f[0]);
		r->value = rr_clk_prev;
	}
	if (r->kind == RR_MDI_STATUS && !r->f[0]) {
		uint32_t *p = &rr_st.version;
		for (unsigned i = 0; i < 6; i++)
			p[i] += (uint32_t)unzz(r->f[2 + i]);
	}
	if (r->kind == RR_MDI_STATUS)
		r->st = rr_st;
	return 1;
}
static void rp_describe(const struct rp_rec *r, char *s, size_t size)
{
	const uint64_t *f = r->f;
	static const char *const cmd[4] = {"REG", "PMIC", "IRQ", "ADC"};
	const char *kind = r->kind < RR_KINDS && rr_kinds[r->kind].name ? rr_kinds[r->kind].name : "?";
	int n = snprintf(s, size, "%s %u/%s", kind, r->site, r->site < RR_SITES && rr_site_name[r->site] ? rr_site_name[r->site] : "?");
	int64_t ret = 0;
	int has_ret = 1;
#define ADD(...) do { if (n >= 0 && (size_t)n < size) n += snprintf(s + n, size - n, __VA_ARGS__); } while (0)
	switch (r->kind) {
	case RR_CLK:
		ADD(" %llu.%06llu s", (unsigned long long)(r->value / 1000000), (unsigned long long)(r->value % 1000000));
		has_ret = 0;
		break;
	case RR_POLL:
		ret = unzz(f[1]);
		ADD(" nfds %llu ret %lld revents %llx %llx %llx", (unsigned long long)f[0], (long long)ret,
		    (unsigned long long)f[3], (unsigned long long)f[4], (unsigned long long)f[5]);
		break;
	case RR_MDI_STATUS:
		ret = unzz(f[0]);
		ADD(" ret %lld", (long long)ret);
		if (!ret)
			ADD(" version %u ap %08x dsp %08x rx %u tx %u event %u", r->st.version, r->st.ap, r->st.dsp, r->st.rx, r->st.tx, r->st.ev);
		break;
	case RR_MDI_READ:
		ret = unzz(f[0]);
		ADD(" ret %lld", (long long)ret);
		if (ret == 16)
			ADD(" d %08llx %08llx %08llx %08llx payload %u", (unsigned long long)f[2], (unsigned long long)f[3],
			    (unsigned long long)f[4], (unsigned long long)f[5], r->n);
		break;
	case RR_MDI_WRITE:
		ret = unzz(f[4]);
		ADD(" d %08llx %08llx %08llx %08llx payload %u ret %lld", (unsigned long long)f[0], (unsigned long long)f[1],
		    (unsigned long long)f[2], (unsigned long long)f[3], r->n, (long long)ret);
		break;
	case RR_MDI_DSP_GET:
	case RR_POOL2_PREAD:
		ret = unzz(f[2]);
		ADD(" offset %05llx size %llu ret %lld", (unsigned long long)f[0], (unsigned long long)f[1], (long long)ret);
		break;
	case RR_MDI_DSP_PUT:	/* the CRC of the uplink block is compared, not shown */
		ret = unzz(f[3]);
		ADD(" offset %05llx size %llu ret %lld", (unsigned long long)f[0], (unsigned long long)f[1], (long long)ret);
		break;
	case RR_MDI_BUFFERS:
		ret = unzz(f[1]);
		ADD(" mode %llu ret %lld snapshot %u", (unsigned long long)f[0], (long long)ret, r->n);
		break;
	case RR_RAMDRIVES:
	case RR_ISI_READ:
		ret = unzz(f[0]);
		ADD(" ret %lld bytes %u", (long long)ret, r->n);
		break;
	case RR_ISI_WRITE:
		ret = unzz(f[1]);
		ADD(" size %llu ret %lld", (unsigned long long)f[0], (long long)ret);
		break;
	case RR_SIM_READ:
		ret = unzz(f[0]);
		ADD(" ret %lld mask %llx", (long long)ret, (unsigned long long)f[2]);
		break;
	case RR_SIM_IOCTL:
		ret = unzz(f[5]);
		ADD(" %s", f[0] < 4 ? cmd[f[0]] : "?");
		if (f[0] == 0 && f[1] >= 0x20 && f[1] < 0x28)	/* FIFO data (card bytes: IMSI, RAND) never printed */
			ADD(" %s %02llx/%llu value (fifo)", f[4] ? "W" : "R", (unsigned long long)f[1], (unsigned long long)f[2]);
		else if (f[0] == 0)
			ADD(" %s %02llx/%llu value %08llx", f[4] ? "W" : "R", (unsigned long long)f[1], (unsigned long long)f[2],
			    (unsigned long long)(f[4] ? f[3] : f[7]));
		else if (f[0] == 1)
			ADD(" %s %llu.%02llx value %04llx", f[4] ? "W" : "R", (unsigned long long)f[1], (unsigned long long)f[2],
			    (unsigned long long)(f[4] ? f[3] : f[7]));
		else if (f[0] == 2)
			ADD(" %02llx %s", (unsigned long long)f[1], f[2] ? "on" : "off");
		else
			ADD(" channel %llu value %llu", (unsigned long long)f[1], (unsigned long long)f[7]);
		ADD(" ret %lld", (long long)ret);
		break;
	case RR_SIM_MMIO:
		ret = unzz(f[5]);
		ADD(" pc %08llx %s %02llx/%llu", (unsigned long long)f[0], f[3] ? "W" : "R", (unsigned long long)f[1], (unsigned long long)f[2]);
		if (f[1] >= 0x20 && f[1] < 0x28)
			ADD(" value (fifo)");
		else
			ADD(" value %08llx", (unsigned long long)(f[3] ? f[4] : f[7]));
		ADD(" ret %lld", (long long)ret);
		break;
	case RR_OPEN:
		ret = unzz(f[0]);
		ADD(" ret %lld", (long long)ret);
		break;
	case RR_CKPT:
		ADD(" crc %08llx", (unsigned long long)f[0]);
		has_ret = 0;
		break;
	case RR_END:
		ADD(" %s %lld after %llu iterations", f[0] == RR_END_RETURN ? "main returned" : f[0] == RR_END_EXIT ? "exit" :
		    f[0] == RR_END_SIGNAL ? "signal" : "?", (long long)unzz(f[1]), (unsigned long long)f[2]);
		has_ret = 0;
		break;
	default:
		has_ret = 0;
	}
	if (has_ret && ret < 0) {
		uint64_t e = r->kind == RR_POLL ? f[2] : r->kind == RR_MDI_STATUS || r->kind == RR_MDI_READ || r->kind == RR_RAMDRIVES ||
			     r->kind == RR_ISI_READ || r->kind == RR_SIM_READ || r->kind == RR_OPEN ? f[1] :
			     r->kind == RR_MDI_WRITE ? f[5] : r->kind == RR_MDI_DSP_GET || r->kind == RR_POOL2_PREAD || r->kind == RR_MDI_BUFFERS ? f[3 - (r->kind == RR_MDI_BUFFERS)] :
			     r->kind == RR_MDI_DSP_PUT ? f[4] : r->kind == RR_ISI_WRITE ? f[2] : f[6];
		ADD(" (%s)", strerror((int)e));
	}
#undef ADD
}
static void rp_obs_end(void);
/* code 0: done, 3: FAILED (a divergence), 2: failed during startup (why says how) */
static _Noreturn void rp_exit(int code, const char *why)
{
	uint64_t span = rr_virtual > rp_first_clk ? rr_virtual - rp_first_clk : 0;
	if (!code && rp_divergences)
		code = 3;
	fflush(stdout);
	rp_obs_end();
	rp_print("e72rr: replay %s%s; %llu records, %llu iterations, virtual time %llu.%03llu..%llu.%03llu s (%llu.%03llu s), %llu divergence%s\n",
		 code == 2 ? "failed " : code ? "FAILED: " : "done: ", why, (unsigned long long)rp_taken, (unsigned long long)rr_iters,
		 (unsigned long long)(rp_first_clk / 1000000), (unsigned long long)(rp_first_clk / 1000 % 1000),
		 (unsigned long long)(rr_virtual / 1000000), (unsigned long long)(rr_virtual / 1000 % 1000),
		 (unsigned long long)(span / 1000000), (unsigned long long)(span / 1000 % 1000),
		 (unsigned long long)rp_divergences, rp_divergences == 1 ? "" : "s");
	_exit(code);
}
/* the first mismatch, at record index (at: its offset): report and exit 3 (E5RT_REPLAY_CONTINUE=1:
 * report and go on) */
static void rp_diverge(const struct rp_rec *at, uint64_t index, const char *what, const char *recorded, const char *replayed)
{
	char line[400];
	fflush(stdout);
	if (++rp_divergences <= 20) {
		rp_print("e72rr: DIVERGENCE at record %llu (file offset %#llx), iteration %llu, virtual time %llu.%03llu s: %s\n"
			 "  recording: %s\n  replay:    %s\n  last records:\n",
			 (unsigned long long)index, (unsigned long long)at->offset, (unsigned long long)rr_iters,
			 (unsigned long long)(rr_virtual / 1000000), (unsigned long long)(rr_virtual / 1000 % 1000), what, recorded, replayed);
		for (uint64_t i = rp_taken > 16 ? rp_taken - 16 : 0; i < rp_taken; i++) {
			rp_describe(&rp_hist[i % 16], line, sizeof(line));
			rp_print("    #%llu it %llu: %s\n", (unsigned long long)rp_hist[i % 16].index, (unsigned long long)rp_hist[i % 16].iter, line);
		}
	} else if (rp_divergences == 21)
		rp_print("e72rr: more divergences, not reported one by one\n");
	if (!rp_continue)
		rp_exit(3, "divergence");
}
static void rp_corrupt(const char *why)
{
	rp_continue = 0;
	rp_diverge(&rp_cur, rp_taken, why, "(no valid record)", "-");
	rp_exit(3, why);	/* not reached */
}
static struct rp_rec *rp_peek(void)
{
	if (rp_have)
		return &rp_cur;
	if (rp_left && !rp_bytes(NULL, rp_left))
		return NULL;
	rp_left = 0;
	int x = rp_decode(&rp_cur);
	if (x < 0)
		rp_corrupt("corrupt record (unknown kind or site, or a bad field)");
	rp_have = x;
	return x ? &rp_cur : NULL;
}
static void rp_consume(void)
{
	if (rp_cur.kind == RR_CLK) {	/* not when the record is only looked at (e72rr_iter, rp_end) */
		rr_virtual = rp_cur.value;
		if (!rp_first_clk)
			rp_first_clk = rr_virtual;
	}
	rp_cur.index = rp_taken++;
	rp_cur.iter = rr_iters;
	rp_hist[rp_cur.index % 16] = rp_cur;
	rp_have = 0;
	rp_left = rp_cur.n;
}
/* an end from outside the firmware's path: a stop (SIGTERM ...) or the watchdog (SIGALRM) */
static int rr_async(uint64_t reason, int64_t d)
{
	return (reason == RR_END_SIGNAL && (d == SIGALRM || d == SIGTERM || d == SIGINT || d == SIGHUP || d == SIGQUIT)) ||
	       (reason == RR_END_EXIT && d == 143);
}
static int rp_async_end(const struct rp_rec *r)	/* an END the replay cannot reach by itself */
{
	return rr_async(r->f[0], unzz(r->f[1]));
}

/* ---- the replay's observers: E5RT_WATCH, E5RT_REPLAY_DUMP, E5RT_REPLAY_BREAK (e72rr.h OBSERVERS) ----
 * A check point (rp_check) comes when the replay takes a record and when a C -> firmware call
 * returns. The observers only read memory and write stdout and their files: no record, no firmware
 * memory, no firmware call. They run on rp_obs_stack (a hook stack, the 8 KB DSP_GET stack or the
 * signal altstack may be the caller's); e72rr_break is called back on the caller's stack. */
#define RP_WATCHES 16
#define RP_WATCH_MAX 4096
#define RP_WHENS 64
#define RP_SHOW 32		/* bytes per watch line */
struct rp_when { uint64_t at; int index, done; char text[24]; };	/* at: us, or a record index */
static struct { uint32_t address, size; int state; } rp_watch[RP_WATCHES];	/* state 0 waits for its mapping, 1 armed, -1 dropped */
static uint8_t rp_watch_old[RP_WATCHES][RP_WATCH_MAX];
static unsigned rp_nwatch, rp_watch_checked;
static struct rp_when rp_dumps[RP_WHENS], rp_breaks[RP_WHENS];
static unsigned rp_ndump, rp_nbreak;
static char rp_dump_dir[400];
static int rp_obs;	/* an observer is set: the check points run */
static struct { uint32_t start, size; } rp_regions[32];	/* the runtime's fixed mappings (region()) */
static unsigned rp_nregions;
static struct { const struct rp_rec *r; uint32_t fn; unsigned breaks; } rp_cp;	/* the check point */
static uint64_t rp_obs_stack[4096];	/* 32 KB: printf, the dump writes */
__attribute__((naked)) static void rr_on_stack(int reason, int detail, void (*fn)(int, int), void *top);

void e72rr_region(uint32_t start, uint32_t size)
{
	if (e72rr_mode == E72RR_REPLAY && rp_nregions < sizeof(rp_regions) / sizeof(rp_regions[0])) {
		rp_regions[rp_nregions].start = start;
		rp_regions[rp_nregions++].size = size;
	}
}
__attribute__((noinline)) void e72rr_break(unsigned int idx, uint64_t vt_us)
{
	__asm__ volatile("" : : "r"(idx), "r"(vt_us) : "memory");	/* a call gdb can stop in, never optimised away */
}
static int rp_mapped(uint32_t address, uint32_t size)	/* inside the regions (adjacent ones joined) */
{
	uint64_t p = address, end = (uint64_t)address + size;
	while (p < end) {
		unsigned i = 0;
		while (i < rp_nregions && !(p >= rp_regions[i].start && p < (uint64_t)rp_regions[i].start + rp_regions[i].size))
			i++;
		if (i == rp_nregions)
			return 0;
		p = (uint64_t)rp_regions[i].start + rp_regions[i].size;
	}
	return 1;
}
static int rp_reached(const struct rp_when *w) { return w->index ? rp_taken > w->at : rr_virtual >= w->at; }
static const char *rp_fw_name(uint32_t fn)	/* the runtime's own entry points */
{
	static const struct { uint32_t fn; const char *name; } names[] = {
		{FW(0xc63c646du, E72_FW_ALLOCATE), "allocate"}, {FW(0xc635b4e3u, E72_FW_SEND), "send"},
		{FW(0xc63bef51u, E72_FW_RECEIVE), "receive"}, {FW(0xc63c69bfu, E72_FW_RELEASE), "release"},
		{FW(0xc63bca37u, E72_FW_SCHEDULE), "schedule"}, {FW(0xc63c8f6du, E72_FW_MDI_RX_IRQ), "mdi-rx-irq"},
		{FW(0xc63c9031u, E72_FW_MDI_TX_IRQ), "mdi-tx-irq"}, {FW(0xc63c8e0du, E72_FW_MDI_EVENT_IRQ), "mdi-event-irq"},
		{FW(0xc6346c37u, E72_SBIF_API), "sbif-api"}, {FW(0xc63ba68fu, E72_OS_START), "os-start"},
		{FW(0xc63ba94fu, E72_OS_STOP), "os-stop"},
	};
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if ((names[i].fn | 1) == (fn | 1))
			return names[i].name;
	return NULL;
}
static void rp_hex(char *out, const uint8_t *b, unsigned n)
{
	static const char x[] = "0123456789abcdef";
	for (unsigned i = 0; i < n; i++) {
		out[2 * i] = x[b[i] >> 4];
		out[2 * i + 1] = x[b[i] & 15];
	}
	out[2 * n] = 0;
}
static void rp_watch_check(const struct rp_rec *r, const char *where, long long idx)
{
	for (unsigned i = 0; i < rp_nwatch; i++) {
		uint8_t *old = rp_watch_old[i];
		const uint8_t *now = (const uint8_t *)(uintptr_t)rp_watch[i].address;
		uint32_t size = rp_watch[i].size, first = 0, last = size - 1, shown, more = 0;
		if (rp_watch[i].state < 0 || (!rp_watch[i].state && !rp_mapped(rp_watch[i].address, size)))
			continue;
		if (!rp_watch[i].state) {	/* armed: the snapshot, nothing printed */
			memcpy(old, now, size);
			rp_watch[i].state = 1;
			continue;
		}
		if (!memcmp(old, now, size))
			continue;
		while (old[first] == now[first])
			first++;
		while (old[last] == now[last])
			last--;
		shown = last - first + 1 < RP_SHOW ? last - first + 1 : RP_SHOW;
		for (uint32_t k = first + shown; k <= last; k++)
			more += old[k] != now[k];
		char a[2 * RP_SHOW + 1], b[2 * RP_SHOW + 1], tail[80] = "";
		rp_hex(a, old + first, shown);
		rp_hex(b, now + first, shown);
		if (more)
			snprintf(tail, sizeof(tail), " (+%u more bytes changed, the last at +%x)", more, last);
		printf("watch %llu.%06llu it %llu #%lld %s %08x+%x: %s -> %s%s\n", (unsigned long long)(rr_virtual / 1000000),
		       (unsigned long long)(rr_virtual % 1000000), (unsigned long long)rr_iters, idx, where, rp_watch[i].address, first, a, b, tail);
		memcpy(old + first, now + first, last - first + 1);
	}
	if (r && r->kind == RR_ITER && !rp_watch_checked) {	/* the runtime has mapped everything by now */
		rp_watch_checked = 1;
		for (unsigned i = 0; i < rp_nwatch; i++) {
			char t[1024];
			int n;
			if (rp_watch[i].state)
				continue;
			rp_watch[i].state = -1;
			n = snprintf(t, sizeof(t), "e72rr: E5RT_WATCH %08x:%u is not inside memory the runtime maps, not watched; mapped:",
				     rp_watch[i].address, rp_watch[i].size);
			for (unsigned j = 0; j < rp_nregions && n > 0 && n < (int)sizeof(t) - 20; j++)
				n += snprintf(t + n, sizeof(t) - n, " %08x+%x", rp_regions[j].start, rp_regions[j].size);
			if (n < 0)
				continue;
			if (n > (int)sizeof(t) - 2)
				n = sizeof(t) - 2;
			t[n++] = '\n';
			write(2, t, n);
		}
	}
}
static int rp_file(const char *path, const void *p, size_t n)	/* mode 0600 */
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600), err = fd < 0 ? errno : 0;
	if (fd >= 0) {
		if (fchmod(fd, 0600))	/* an existing file keeps its mode through O_TRUNC */
			err = errno;
		for (size_t done = 0; !err && done < n;) {
			ssize_t w = write(fd, (const char *)p + done, n - done);
			if (w > 0)
				done += w;
			else if (w < 0 && errno == EINTR)
				continue;
			else
				err = w < 0 ? errno : EIO;
		}
		if (close(fd) && !err)
			err = errno;
	}
	if (err) {
		char t[600];
		int k = snprintf(t, sizeof(t), "e72rr: dump %s: %s\n", path, strerror(err));
		if (k > 0)
			write(2, t, k < (int)sizeof(t) ? k : (int)sizeof(t) - 1);
	}
	return err ? -1 : 0;
}
static void rp_dump(const struct rp_when *w, const char *where, long long idx)
{
	static const struct { uint32_t start; const char *name; } want[] = {
		{DATA, "firmware data"}, {DSP_BUF, "DSP window + pool 2"}, {SECURE, "secure pool"},
		{SRAM, "SRAM, MDI rings"}, {RAMDRIVES, "SBIF RAM drives"},
	};
	static char text[2048];
	char path[512];
	unsigned long long s = rr_virtual / 1000000, us = rr_virtual % 1000000;
	int n = snprintf(text, sizeof(text), "when %s\nvirtual time %llu.%06llu s\niteration %llu\nrecord #%lld %s\nrecording %s\n",
			 w->text, s, us, (unsigned long long)rr_iters, idx, where, rp_path);
	if (mkdir(rp_dump_dir, 0700) && errno != EEXIST) {
		char t[600];
		int k = snprintf(t, sizeof(t), "e72rr: E5RT_REPLAY_DUMP %s: %s\n", rp_dump_dir, strerror(errno));
		if (k > 0)
			write(2, t, k < (int)sizeof(t) ? k : (int)sizeof(t) - 1);
		return;
	}
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		for (unsigned j = 0; j < rp_nregions; j++)
			if (rp_regions[j].start == want[i].start) {
				snprintf(path, sizeof(path), "%s/dump-%s-%08x.bin", rp_dump_dir, w->text, want[i].start);
				if (!rp_file(path, (const void *)(uintptr_t)want[i].start, rp_regions[j].size) && n > 0 && n < (int)sizeof(text))
					n += snprintf(text + n, sizeof(text) - n, "region %08x %x dump-%s-%08x.bin %s\n", want[i].start,
						      rp_regions[j].size, w->text, want[i].start, want[i].name);
				break;
			}
	snprintf(path, sizeof(path), "%s/dump-%s.txt", rp_dump_dir, w->text);
	if (n > 0)
		rp_file(path, text, n < (int)sizeof(text) ? (size_t)n : sizeof(text) - 1);
	printf("dump %s at %llu.%06llu it %llu #%lld %s: %s\n", w->text, s, us, (unsigned long long)rr_iters, idx, where, path);
}
static void rp_obs_body(int unused, int unused2)	/* on rp_obs_stack */
{
	const struct rp_rec *r = rp_cp.r;
	long long idx = (long long)rp_taken - 1;	/* the last record taken */
	char where[64];
	(void)unused;
	(void)unused2;
	if (r)
		snprintf(where, sizeof(where), "%s %u/%s", rr_kinds[r->kind].name, r->site, rr_site_name[r->site] ? rr_site_name[r->site] : "?");
	else {
		const char *name = rp_fw_name(rp_cp.fn);
		snprintf(where, sizeof(where), "fw %08x%s%s", rp_cp.fn & ~1u, name ? "/" : "", name ? name : "");
	}
	rp_watch_check(r, where, idx);
	for (unsigned i = 0; i < rp_ndump; i++)
		if (!rp_dumps[i].done && rp_reached(&rp_dumps[i])) {
			rp_dumps[i].done = 1;
			rp_dump(&rp_dumps[i], where, idx);
		}
	for (unsigned i = 0; i < rp_nbreak; i++)
		if (!rp_breaks[i].done && rp_reached(&rp_breaks[i])) {
			rp_breaks[i].done = 1;
			printf("break #%lld at %llu.%06llu it %llu %s (%s)\n", idx, (unsigned long long)(rr_virtual / 1000000),
			       (unsigned long long)(rr_virtual % 1000000), (unsigned long long)rr_iters, where, rp_breaks[i].text);
			rp_cp.breaks++;
		}
}
/* r: the record just taken, or NULL after a call of the firmware function fn */
static void rp_check(const struct rp_rec *r, uint32_t fn)
{
	static volatile sig_atomic_t busy;	/* a check point from a signal handler inside one: skipped */
	if (busy)
		return;
	busy = 1;
	rp_cp.r = r;
	rp_cp.fn = fn;
	rp_cp.breaks = 0;
	/* the compiler sees no call in rr_on_stack's assembler and would take rp_cp for unchanged */
	__asm__ volatile("" : : : "memory");
	rr_on_stack(0, 0, rp_obs_body, rp_obs_stack + sizeof(rp_obs_stack) / sizeof(rp_obs_stack[0]));
	__asm__ volatile("" : : : "memory");
	unsigned n = *(volatile unsigned *)&rp_cp.breaks;
	busy = 0;
	while (n--)
		e72rr_break((unsigned)(rp_taken - 1), rr_virtual);
}
static void rp_fw_returned(uint32_t fn) { rp_check(NULL, fn); }
static void rp_obs_end(void)	/* the replay ends: the times and records it never reached */
{
	for (unsigned i = 0; i < rp_ndump + rp_nbreak; i++) {
		const struct rp_when *w = i < rp_ndump ? &rp_dumps[i] : &rp_breaks[i - rp_ndump];
		char t[120];
		int k = w->done ? 0 : snprintf(t, sizeof(t), "e72rr: %s %s not reached\n", i < rp_ndump ? "E5RT_REPLAY_DUMP" : "E5RT_REPLAY_BREAK", w->text);
		if (k > 0)
			write(2, t, k < (int)sizeof(t) ? k : (int)sizeof(t) - 1);
	}
}
/* "<seconds>[.<at most 6 digits>]" or "#<record index>" */
static int rp_when(const char *s, size_t n, struct rp_when *w)
{
	uint64_t v = 0, us = 0;
	size_t i, digits = 0;
	if (!n || n >= sizeof(w->text))
		return -1;
	memcpy(w->text, s, n);
	w->text[n] = 0;
	w->index = s[0] == '#';
	for (i = w->index; i < n && s[i] >= '0' && s[i] <= '9' && digits < 18; i++, digits++)
		v = v * 10 + (uint64_t)(s[i] - '0');
	if (!digits || (!w->index && digits > 12))
		return -1;
	if (!w->index && i < n && s[i] == '.') {
		unsigned f = 0;
		for (i++; i < n && s[i] >= '0' && s[i] <= '9' && f < 6; i++, f++)
			us = us * 10 + (uint64_t)(s[i] - '0');
		for (; f < 6; f++)
			us *= 10;
	}
	if (i != n)
		return -1;
	w->at = w->index ? v : v * 1000000 + us;
	return 0;
}
static int rp_whens(const char *list, struct rp_when *w, unsigned *count)
{
	for (const char *p = list;;) {
		const char *e = strchr(p, ',');
		size_t n = e ? (size_t)(e - p) : strlen(p);
		if (*count >= RP_WHENS || rp_when(p, n, &w[*count]))
			return -1;
		++*count;
		if (!e)
			return 0;
		p = e + 1;
	}
}
static int rp_hex32(const char *s, uint32_t *v)	/* 1-8 hex digits, "0x" optional */
{
	uint32_t x = 0;
	unsigned n = 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	for (; *s; s++, n++) {
		int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
		if (d < 0 || n >= 8)
			return -1;
		x = x << 4 | (uint32_t)d;
	}
	*v = x;
	return n ? 0 : -1;
}
static int rp_watches(const char *list)
{
	for (const char *p = list;;) {
		const char *e = strchr(p, ',');
		size_t n = e ? (size_t)(e - p) : strlen(p);
		char item[48], *c, *len;
		uint32_t a, size = 0;
		unsigned digits = 0;
		if (!n || n >= sizeof(item) || rp_nwatch >= RP_WATCHES)
			return -1;
		memcpy(item, p, n);
		item[n] = 0;
		if (!(c = strchr(item, ':')))
			return -1;
		*c = 0;
		len = c + 1;
		if (len[0] == '0' && (len[1] == 'x' || len[1] == 'X')) {
			if (rp_hex32(len, &size))
				return -1;
		} else
			for (; *len; len++, digits++)
				if (*len < '0' || *len > '9' || digits >= 5)
					return -1;
				else
					size = size * 10 + (uint32_t)(*len - '0');
		if (rp_hex32(item, &a) || !size || size > RP_WATCH_MAX || (uint64_t)a + size > 0x100000000ull)
			return -1;
		rp_watch[rp_nwatch].address = a;
		rp_watch[rp_nwatch++].size = size;
		if (!e)
			return 0;
		p = e + 1;
	}
}
static int rp_obs_init(void)	/* replay start: the observers' settings */
{
	const char *w = getenv("E5RT_WATCH"), *d = getenv("E5RT_REPLAY_DUMP"), *b = getenv("E5RT_REPLAY_BREAK");
	static const char when[] = "<when> = seconds (at most 6 decimals) or #<record>";
	if (w && *w && rp_watches(w)) {
		fprintf(stderr, "e72rr: E5RT_WATCH=%s: expected <hex address>:<length>[,...], length 1..%u (decimal or 0x-hex), "
			"at most %u ranges\n", w, RP_WATCH_MAX, RP_WATCHES);
		return -1;
	}
	if (d && *d) {
		const char *c = strrchr(d, ':');
		size_t n = c ? (size_t)(c - d) : 0;
		if (!n || n >= sizeof(rp_dump_dir) || rp_whens(c + 1, rp_dumps, &rp_ndump)) {
			fprintf(stderr, "e72rr: E5RT_REPLAY_DUMP=%s: expected <dir>:<when>[,<when>...], %s, at most %u\n", d, when, RP_WHENS);
			return -1;
		}
		memcpy(rp_dump_dir, d, n);
		rp_dump_dir[n] = 0;
	}
	if (b && *b && rp_whens(b, rp_breaks, &rp_nbreak)) {
		fprintf(stderr, "e72rr: E5RT_REPLAY_BREAK=%s: expected <when>[,<when>...], %s, at most %u\n", b, when, RP_WHENS);
		return -1;
	}
	rp_obs = rp_nwatch || rp_ndump || rp_nbreak;
	if (rp_obs)
		fw_entry_observer = rp_fw_returned;
	return 0;
}
static void rp_obs_ignored(void)	/* any run but a replay */
{
	char t[200] = "e72rr:";
	int any = 0;
	for (unsigned i = 0; i < sizeof(rr_observers) / sizeof(rr_observers[0]); i++)
		if (getenv(rr_observers[i])) {
			strcat(t, " ");
			strcat(t, rr_observers[i]);
			any = 1;
		}
	if (any)
		fprintf(stderr, "%s ignored outside --replay\n", t);
}
/* the next record, which must be (kind, site) */
static struct rp_rec *rp_take(unsigned kind, unsigned site)
{
	char e[300], g[120];
	struct rp_rec *r = rp_peek();
	if (!r)
		rp_exit(0, "end of the recording");
	if (r->kind != kind || r->site != site) {
		rp_describe(r, e, sizeof(e));
		snprintf(g, sizeof(g), "%s %u/%s", rr_kinds[kind].name, site, rr_site_name[site] ? rr_site_name[site] : "?");
		if (r->kind == RR_END) {
			if (rp_async_end(r)) {
				char why[400];
				snprintf(why, sizeof(why), "the recording ends here: %s", e);
				rp_exit(0, why);
			}
			rp_continue = 0;
			rp_diverge(r, rp_taken, "the recorded run ended here, the replay goes on", e, g);
		}
		rp_diverge(r, rp_taken, "the next record is not what the replay asks for", e, g);
		for (uint64_t skipped = 0; r->kind != kind || r->site != site; skipped++) {	/* E5RT_REPLAY_CONTINUE: resync */
			rp_consume();
			if (!(r = rp_peek()) || r->kind == RR_END || skipped > 1000000)
				rp_exit(3, "no record to resynchronise on");
		}
		rp_print("e72rr: resynchronised at record %llu\n", (unsigned long long)rp_taken);
	}
	rp_consume();
	if (rp_obs)	/* a check point of the observers, before the caller applies the record */
		rp_check(&rp_hist[(rp_taken - 1) % 16], 0);
	return &rp_hist[(rp_taken - 1) % 16];
}
/* the taken record's payload into dst (at most max bytes, the rest skipped) */
static void rp_payload(void *dst, uint32_t max)
{
	uint32_t n = rp_left < max ? rp_left : max;
	if (!rp_bytes(dst, n) || !rp_bytes(NULL, rp_left - n))
		rp_exit(0, "end of the recording (inside a record)");
	rp_left = 0;
}
/* compares the taken record's payload with p[0..n): -1 equal, else the first differing offset */
static long rp_payload_cmp(const void *p, uint32_t n)
{
	const uint8_t *b = p;
	uint32_t m = rp_left;
	long diff = -1;
	for (uint32_t done = 0; done < m;) {
		uint32_t k = m - done < sizeof(rr_io) ? m - done : sizeof(rr_io);
		if (!rp_bytes(rr_io, k))
			rp_exit(0, "end of the recording (inside a record)");
		for (uint32_t j = 0; diff < 0 && j < k && done + j < n; j++)
			if (rr_io[j] != b[done + j])
				diff = done + j;
		done += k;
	}
	if (diff < 0 && n != m)
		diff = n < m ? n : m;
	rp_left = 0;
	return diff;
}
static int64_t rp_ret(uint64_t zret, uint64_t err)
{
	int64_t ret = unzz(zret);
	if (ret < 0)
		errno = (int)err;
	return ret;
}
/* request mismatch: the recorded record against what the replay does (same kind and site) */
static void rp_request(const struct rp_rec *r, const uint64_t *got, uint32_t got_n, const char *what)
{
	char e[300], g[300];
	struct rp_rec x = *r;
	rp_describe(r, e, sizeof(e));
	memcpy(x.f, got, sizeof(x.f));
	x.n = got_n;
	rp_describe(&x, g, sizeof(g));
	rp_diverge(r, r->index, what, e, g);
}

/* header parsing */
static const uint8_t *hp;
static uint32_t hleft;
static int hbad;
static const void *g_take(uint32_t n)
{
	if (hbad || n > hleft) {
		hbad = 1;
		return NULL;
	}
	const void *p = hp;
	hp += n;
	hleft -= n;
	return p;
}
static uint32_t g_u16(void) { uint16_t v = 0; const void *p = g_take(2); if (p) memcpy(&v, p, 2); return v; }
static uint32_t g_u32(void) { uint32_t v = 0; const void *p = g_take(4); if (p) memcpy(&v, p, 4); return v; }
static uint64_t g_u64(void) { uint64_t v = 0; const void *p = g_take(8); if (p) memcpy(&v, p, 8); return v; }
static char *g_str(void)
{
	uint32_t n = g_u16();
	const char *p = g_take(n);
	char *s = malloc(n + 1);
	if (!s)
		abort();
	if (p)
		memcpy(s, p, n);
	s[p ? n : 0] = 0;
	return s;
}
static char **rp_env;
static unsigned rp_envn;
static const char *rp_env_get(const char *name)
{
	size_t l = strlen(name);
	for (unsigned i = 0; i < rp_envn; i++)
		if (!strncmp(rp_env[i], name, l) && rp_env[i][l] == '=')
			return rp_env[i] + l + 1;
	return NULL;
}
/* the recorded value, or absent, also in the replay */
static void rp_apply(const char *name, char *note, size_t size)
{
	const char *v = rp_env_get(name), *cur = getenv(name);
	size_t n = strlen(note);
	if (v && (!cur || strcmp(cur, v))) {
		setenv(name, v, 1);
		snprintf(note + n, size - n, " %s=%s", name, v);
	} else if (!v && cur) {
		unsetenv(name);
		snprintf(note + n, size - n, " -%s", name);
	}
}

static int rp_init(int *argcp, char ***argvp)
{
	extern char __executable_start[], etext[];
	char **argv = *argvp, note[1024] = "", obs[512] = "";
	const char *imgdir = argv[1];
	rp_path = argv[3];
	if (getenv("E5RT_REC")) {
		fprintf(stderr, "e72rr: E5RT_REC and --replay exclude each other\n");
		return 2;
	}
	rp_fd = open(rp_path, O_RDONLY | O_CLOEXEC | O_LARGEFILE);
	if (rp_fd < 0) {
		perror(rp_path);
		return 2;
	}
	uint8_t fixed[RR_HEADER_FIXED];
	uint32_t hsize = 0;
	if (read(rp_fd, fixed, sizeof(fixed)) != sizeof(fixed) || memcmp(fixed, "E72RR1", 6) ||
	    (memcpy(&hsize, fixed + 8, 4), hsize < sizeof(fixed) || hsize > sizeof(rr_hdr))) {
		fprintf(stderr, "e72rr: %s: not an e72rt recording\n", rp_path);
		return 2;
	}
	uint16_t version;
	memcpy(&version, fixed + 6, 2);
	if (version != RR_VERSION) {
		fprintf(stderr, "e72rr: %s: format version %u, this binary reads %u\n", rp_path, version, RR_VERSION);
		return 2;
	}
	if (pread(rp_fd, rr_hdr, hsize, 0) != (ssize_t)hsize) {
		fprintf(stderr, "e72rr: %s: short header\n", rp_path);
		return 2;
	}
	hp = rr_hdr + 12;
	hleft = hsize - 12;
	uint32_t flags = g_u32(), text_crc = g_u32(), text_size = g_u32(), guard = g_u32();
	g_u32();	/* checkpoint interval: this binary's own */
	g_u64();
	uint64_t real = g_u64();
	g_u32();
	g_u32();
	int argc = g_u16();
	char **av = calloc(argc + 1, sizeof(*av));
	if (!av)
		abort();
	for (int i = 0; i < argc; i++)
		av[i] = g_str();
	rp_envn = g_u16();
	rp_env = calloc(rp_envn + 1, sizeof(*rp_env));
	if (!rp_env)
		abort();
	for (unsigned i = 0; i < rp_envn; i++)
		rp_env[i] = g_str();
	unsigned nimg = g_u16(), bad = 0;
	for (unsigned i = 0; i < nimg && !hbad; i++) {
		char *name = g_str();
		uint32_t size = g_u32(), crc = g_u32(), s2 = 0, c2 = 0;
		if (strchr(name, '/') || file_crc(imgdir, name, &s2, &c2) || s2 != size || c2 != crc) {
			fprintf(stderr, "e72rr: image %s/%s is not the recorded one (%u bytes, crc %08x)\n", imgdir, name, size, crc);
			bad++;
		}
		free(name);
	}
	free(g_str());	/* /proc/cpu/alignment at the start */
	char *uts = g_str();
	if (hbad || argc < 4) {
		fprintf(stderr, "e72rr: %s: damaged header\n", rp_path);
		return 2;
	}
	if (text_crc != e72rr_crc32(0, __executable_start, etext - __executable_start) || text_size != (uint32_t)(etext - __executable_start)) {
		/* E72RR_FOREIGN_TEXT=1: replay anyway (a fixed runtime on an old recording: it follows the
		   recorded inputs until its behaviour changes, then reports the divergence) */
		if (!getenv("E72RR_FOREIGN_TEXT") || strcmp(getenv("E72RR_FOREIGN_TEXT"), "1")) {
			fprintf(stderr, "e72rr: %s was recorded by another e72rt build (text crc %08x), refusing\n", rp_path, text_crc);
			return 2;
		}
		fprintf(stderr, "e72rr: %s was recorded by another e72rt build (text crc %08x): replaying anyway (E72RR_FOREIGN_TEXT=1)\n", rp_path, text_crc);
	}
	if (bad)
		return 2;
	if (rp_env_get("E5RT_IMEI_FILE") && !getenv("E5RT_IMEI_FILE")) {
		fprintf(stderr, "e72rr: the recording ran with E5RT_IMEI_FILE: give the same IMEI file again (it is not in the recording)\n");
		return 2;
	}
	/* the settings that change the firmware path, as recorded */
	static const char *const applied[] = {"E5RT_SIM_DEVICE", "E5RT_OS_CLOCK", "E5RT_NO_DSP_GET", "E5RT_NO_UL_PUT", "E5RT_MSG_TRACE",
		"E5RT_SIM_TRACE", "E5RT_HS_TRACE", "E5RT_DSP_GET_TEST", "E5RT_DSP_DIRECT"};	/* never recorded: cleared */
	for (unsigned i = 0; i < sizeof(applied) / sizeof(applied[0]); i++)
		rp_apply(applied[i], note, sizeof(note));
	unsetenv("E5RT_REC_FAKEDEV");
	if (!rp_env_get("E5RT_IMEI_FILE") && getenv("E5RT_IMEI_FILE")) {
		unsetenv("E5RT_IMEI_FILE");
		strncat(note, " -E5RT_IMEI_FILE", sizeof(note) - strlen(note) - 1);
	}
	static const char *const paths[] = {"E5RT_POOL_DUMP", "E5RT_MEAS_TAP"};	/* on/off as recorded, output here or nowhere */
	for (unsigned i = 0; i < 2; i++) {
		size_t n = strlen(note);
		if (rp_env_get(paths[i]) && !getenv(paths[i])) {
			setenv(paths[i], "/dev/null", 1);
			snprintf(note + n, sizeof(note) - n, " %s=/dev/null", paths[i]);
		} else if (!rp_env_get(paths[i]) && getenv(paths[i])) {
			unsetenv(paths[i]);
			snprintf(note + n, sizeof(note) - n, " -%s", paths[i]);
		}
	}
	static const char *const observers[] = {"E5RT_QUIET", "E5RT_TX_DUMP", "E5RT_RX_DUMP", "E5RT_DUMP_RES", "E5RT_INV_LOG",
		"E5RT_PERIPH_WATCH", "E5RT_PROBES", "E5RT_OS_TRACE", "E5RT_FIFO", "E5RT_WATCH", "E5RT_REPLAY_DUMP", "E5RT_REPLAY_BREAK"};
	for (unsigned i = 0; i < sizeof(observers) / sizeof(observers[0]); i++) {
		const char *v = rp_env_get(observers[i]), *cur = getenv(observers[i]);
		size_t n = strlen(obs);
		if ((!v) != (!cur) || (v && strcmp(v, cur)))
			snprintf(obs + n, sizeof(obs) - n, " %s", observers[i] + 5);
	}
	if (rp_obs_init())
		return 2;
	e72_pin_stack_guard(guard);	/* glibc's canary as on the phone (fw_entry.h) */
	free(av[1]);
	av[1] = strdup(imgdir);
	free(av[0]);
	av[0] = strdup(argv[0]);
	*argcp = argc;
	*argvp = av;
	rp_continue = getenv("E5RT_REPLAY_CONTINUE") && !strcmp(getenv("E5RT_REPLAY_CONTINUE"), "1");
	if (getenv("E5RT_REPLAY_WATCHDOG"))
		rp_wd = (unsigned)strtoul(getenv("E5RT_REPLAY_WATCHDOG"), NULL, 0);
	rr_fake = flags & 1;
	rp_base = hsize;
	lseek(rp_fd, hsize, SEEK_SET);
	rr_pid = getpid();
	e72rr_mode = E72RR_REPLAY;
	atexit(rr_atexit);
	time_t t = (time_t)(real / 1000000000u);
	struct tm tm;
	char when[32] = "?";
	if (gmtime_r(&t, &tm))
		strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S UTC", &tm);
	fprintf(stderr, "e72rr: replaying %s: recorded %s on %s%s; binary and %u image(s) match\n", rp_path, when, uts,
		rr_fake ? ", fake devices" : "", nimg);
	fprintf(stderr, "e72rr: recorded settings applied:%s%s; observers differing:%s\n", *note ? "" : " (none needed)", note, *obs ? obs : " none");
	if (rp_obs)
		fprintf(stderr, "e72rr: observers: %u watch range%s, %u dump point%s, %u break point%s\n", rp_nwatch, rp_nwatch == 1 ? "" : "s",
			rp_ndump, rp_ndump == 1 ? "" : "s", rp_nbreak, rp_nbreak == 1 ? "" : "s");
	free(uts);
	return 0;
}
/* the replay's run ends (on the end stack, e72rr_end): the same end as recorded? Never returns. */
static void rp_end(int reason, int detail)
{
	char e[300], g[100], why[500];
	struct rp_rec *r = rp_peek();
	snprintf(g, sizeof(g), "END %s %d", reason == RR_END_RETURN ? "main returned" : reason == RR_END_EXIT ? "exit" : "signal", detail);
	if (r && r->kind == RR_END && r->f[0] == (uint64_t)reason && unzz(r->f[1]) == detail) {
		rp_describe(r, e, sizeof(e));
		rp_consume();
		rp_payload(NULL, 0);
		if (rp_obs)
			rp_check(&rp_hist[(rp_taken - 1) % 16], 0);
		snprintf(why, sizeof(why), "reached the recorded end (%s)", e);
		rp_exit(0, why);
	}
	/* the runtime gave up before its first serve/live iteration (main returned: a bad IMEI file, a
	 * device or setup error; exit(): image() or region() could not load or map), and the recording
	 * did not end the same way here: the replay's own environment, not a divergence */
	if (!rr_iters && (reason == RR_END_RETURN || (reason == RR_END_EXIT && detail == -1))) {
		if (reason == RR_END_RETURN)
			snprintf(why, sizeof(why), "during startup (main returned %d) before the first firmware iteration: see the message above", detail);
		else
			snprintf(why, sizeof(why), "during startup (exit()) before the first firmware iteration: see the message above");
		rp_exit(2, why);
	}
	if (!r)
		rp_exit(0, "the replay ends at the end of the recording (no END record)");
	rp_describe(r, e, sizeof(e));
	if (r->kind == RR_END && rp_async_end(r) && (reason == RR_END_RETURN || rr_async(reason, detail))) {
		snprintf(why, sizeof(why), "the recording ends here (%s); the replay: %s", e, g);	/* stopped from outside */
		rp_exit(0, why);
	}
	rp_continue = 0;
	if (rp_wd_fired && r->kind != RR_END) {
		snprintf(why, sizeof(why), "the replay watchdog fired: no input for %u s where the recording goes on "
			 "(a slow host: E5RT_REPLAY_WATCHDOG=<seconds>, 0 = off)", rp_wd);
		rp_diverge(r, rp_taken, why, e, g);
	}
	if (!rp_wd_fired && rr_async(reason, detail)) {	/* SIGTERM to the replay (terminate(), a recorded E5RT_POOL_DUMP) */
		snprintf(why, sizeof(why), "stopped from outside (%s) before the end of the recording", g);
		rp_exit(0, why);
	}
	rp_diverge(r, rp_taken, r->kind == RR_END ? "the run ends otherwise than recorded" : "the replay ends here, the recording goes on", e, g);
}

/* ---- the API ---- */
int e72rr_init(int *argc, char ***argv)
{
	if (*argc == 4 && !strcmp((*argv)[2], "--replay"))
		return rp_init(argc, argv);
	rp_obs_ignored();
	const char *path = getenv("E5RT_REC");
	if (path && *path)
		return rr_start(*argc, *argv, path);
	if (getenv("E5RT_REC_FAKEDEV")) {
		fprintf(stderr, "E5RT_REC_FAKEDEV needs E5RT_REC=<file>\n");
		return 2;
	}
	return 0;
}
int e72rr_fakedev(void) { return rr_fake; }
uint64_t e72rr_virtual_us(void) { return rr_virtual; }
unsigned int e72rr_alarm(unsigned int seconds)
{
	if (e72rr_mode != E72RR_REPLAY)
		return alarm(seconds);
	if (rp_wd) {	/* the replay's own watchdog, where the runtime arms its alarm */
		rp_wd_taken = rp_taken;
		alarm(seconds ? rp_wd : 0);
	}
	return 0;
}
int e72rr_watchdog(void)
{
	if (e72rr_mode != E72RR_REPLAY || !rp_wd)
		return 0;
	if (rp_taken != rp_wd_taken) {	/* records were taken since: slow, not stuck */
		rp_wd_taken = rp_taken;
		alarm(rp_wd);
		return 1;
	}
	rp_wd_fired = 1;
	return 0;
}

int e72rr_clock(unsigned int site, uint64_t *us)
{
	if (e72rr_mode == E72RR_REPLAY) {
		*us = rp_take(RR_CLK, site)->value;
		return 0;
	}
	struct timespec t;
	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	*us = (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
	if (rr_on)
		rec_clk(site, *us);
	return 0;
}
int e72rr_clock_until(unsigned int site, uint64_t end, uint64_t *us)
{
	if (e72rr_mode == E72RR_REPLAY) {
		struct rp_rec *r = rp_take(RR_CLK, site);
		*us = r->value;
		if (*us < end) {
			char e[300], g[120];
			rp_describe(r, e, sizeof(e));
			snprintf(g, sizeof(g), "a busy wait until %llu us", (unsigned long long)end);
			rp_diverge(r, r->index, "the recorded wait ended before its end time", e, g);
		}
		return 0;
	}
	struct timespec t;
	do {
		if (clock_gettime(CLOCK_MONOTONIC, &t))
			return -1;
		*us = (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
	} while (*us < end);
	if (rr_on)
		rec_clk(site, *us);
	return 0;
}
int e72rr_iter(unsigned int site, int go, uint32_t (*checkpoint)(uint32_t crc))
{
	if (e72rr_mode == E72RR_REPLAY) {
		struct rp_rec *r = rp_peek();	/* the recording decides, not the clock or hs_stop */
		if (!r || r->kind == RR_END || (site == RR_S_ITER_LIVE && r->kind == RR_MDI_STATUS && r->site == RR_S_MDI_STATUS_END))
			return 0;
		rr_iters++;
		rp_take(RR_ITER, site);
		if (rr_iters == 1 || !(rr_iters % RR_CKPT_EVERY)) {
			r = rp_take(RR_CKPT, site);
			uint32_t got = checkpoint(0);
			if (got != r->f[0]) {
				const uint64_t f[RR_FIELDS] = {got};
				rp_request(r, f, 0, "checkpoint CRC (task queues, MDI rings, counters, HAL/OS timers)");
			}
		}
		return 1;
	}
	if (!go)
		return 0;
	rr_iters++;
	if (rr_on) {
		rec(RR_ITER, site, NULL, NULL);
		if (rr_iters == 1 || !(rr_iters % RR_CKPT_EVERY)) {
			const uint64_t f[1] = {checkpoint(0)};
			rec(RR_CKPT, site, f, NULL);
		}
	}
	return 1;
}
int e72rr_poll(unsigned int site, struct pollfd *fds, nfds_t nfds, int timeout)
{
	if (e72rr_mode == E72RR_OFF)
		return poll(fds, nfds, timeout);
	if (e72rr_mode == E72RR_REPLAY) {	/* no sleep */
		struct rp_rec *r = rp_take(RR_POLL, site);
		if (r->f[0] != nfds) {
			const uint64_t f[RR_FIELDS] = {nfds, r->f[1], r->f[2], r->f[3], r->f[4], r->f[5]};
			rp_request(r, f, 0, "poll on another number of descriptors");
		}
		for (nfds_t i = 0; i < nfds; i++)
			fds[i].revents = i < 3 ? (short)r->f[3 + i] : 0;
		return (int)rp_ret(r->f[1], r->f[2]);
	}
	int ret = rr_fake ? fake_poll(site, fds, nfds, timeout) : poll(fds, nfds, timeout), err = ret < 0 ? errno : 0;
	if (rr_on) {
		const uint64_t f[6] = {nfds, zz(ret), err, nfds > 0 ? (uint16_t)fds[0].revents : 0,
				       nfds > 1 ? (uint16_t)fds[1].revents : 0, nfds > 2 ? (uint16_t)fds[2].revents : 0};
		rec(RR_POLL, site, f, NULL);
	}
	errno = err;
	return ret;
}
int e72rr_open(unsigned int site, const char *path, int flags)
{
	if (e72rr_mode == E72RR_OFF)
		return open(path, flags);
	if (e72rr_mode == E72RR_REPLAY) {	/* no device is opened: a placeholder fd */
		struct rp_rec *r = rp_take(RR_OPEN, site);
		int64_t ret = rp_ret(r->f[0], r->f[1]);
		return ret < 0 ? -1 : RR_VFD + (int)site;
	}
	int fd = rr_fake ? RR_VFD + (int)site : open(path, flags), err = fd < 0 ? errno : 0;
	if (rr_on) {
		const uint64_t f[2] = {zz(fd), err};
		rec(RR_OPEN, site, f, NULL);
	}
	errno = err;
	return fd;
}
int e72rr_close(int fd)
{
	if ((e72rr_mode == E72RR_REPLAY || rr_fake) && fd >= RR_VFD && fd < RR_VFD + RR_SITES)
		return 0;
	return close(fd);
}
static int64_t rp_ioctl(unsigned site, unsigned long request, void *arg)
{
	struct rp_rec *r;
	switch (request) {
	case RR_IOC_STATUS:
		r = rp_take(RR_MDI_STATUS, site);
		if (!r->f[0])
			memcpy(arg, &r->st, sizeof(r->st));
		return rp_ret(r->f[0], r->f[1]);
	case RR_IOC_BUFFERS: {
		uint32_t mode = *(uint32_t *)arg;
		r = rp_take(RR_MDI_BUFFERS, site);
		if (r->f[0] != mode) {
			const uint64_t f[RR_FIELDS] = {mode, r->f[1], r->f[2], r->f[3]};
			rp_request(r, f, r->n, "BUFFERS mode");
		}
		if (r->n && r->n != DSP_SIZE)
			rp_corrupt("a BUFFERS snapshot of the wrong size");
		if (r->n)
			rp_payload((void *)(uintptr_t)DSP_BUF, DSP_SIZE);
		return rp_ret(r->f[1], r->f[2]);
	}
	case RR_IOC_PUT: {
		const struct rr_mdi_put *p = arg;
		uint32_t crc = e72rr_crc32(0, (const void *)(uintptr_t)p->buffer, p->size);
		r = rp_take(RR_MDI_DSP_PUT, site);
		if (r->f[0] != p->offset || r->f[1] != p->size || r->f[2] != crc) {
			const uint64_t f[RR_FIELDS] = {p->offset, p->size, crc, r->f[3], r->f[4]};
			rp_request(r, f, 0, r->f[0] == p->offset && r->f[1] == p->size ? "DSP_PUT: the uplink transport block's bytes differ (CRC)" :
					    "DSP_PUT request (uplink transport block)");
		}
		return rp_ret(r->f[3], r->f[4]);
	}
	case RR_IOC_GET: {
		const struct rr_mdi_put *g = arg;
		r = rp_take(RR_MDI_DSP_GET, site);
		if (r->f[0] != g->offset || r->f[1] != g->size) {
			const uint64_t f[RR_FIELDS] = {g->offset, g->size, r->f[2], r->f[3], r->f[4]};
			rp_request(r, f, r->n, "DSP_GET range");
		}
		if (r->n)
			rp_payload((void *)(uintptr_t)g->buffer, g->size);
		return rp_ret(r->f[2], r->f[3]);
	}
	}
	uint32_t *q = arg, in[4] = {0};	/* the SIM bridge */
	unsigned nr = _IOC_NR(request);
	memcpy(in, arg, _IOC_SIZE(request) < sizeof(in) ? _IOC_SIZE(request) : sizeof(in));
	r = rp_take(RR_SIM_IOCTL, site);
	if (r->f[0] != nr || r->f[1] != in[0] || r->f[2] != in[1] || r->f[3] != in[2] || r->f[4] != in[3]) {
		const uint64_t f[RR_FIELDS] = {nr, in[0], in[1], in[2], in[3], r->f[5], r->f[6], r->f[7]};
		rp_request(r, f, 0, "SIM bridge request");
	}
	int64_t ret = rp_ret(r->f[5], r->f[6]);
	if (ret >= 0 && (request == ISI_SIM_REG || request == ISI_SIM_PMIC))
		q[2] = (uint32_t)r->f[7];
	else if (ret >= 0 && request == ISI_SIM_ADC)
		q[1] = (uint32_t)r->f[7];
	return ret;
}
int e72rr_ioctl(unsigned int site, int fd, unsigned long request, void *arg)
{
	if (e72rr_mode == E72RR_OFF)
		return ioctl(fd, request, arg);
	if (e72rr_mode == E72RR_REPLAY)
		return (int)rp_ioctl(site, request, arg);
	uint32_t in[4] = {0};
	if (_IOC_TYPE(request) == 'S')	/* the request before the kernel writes .value */
		memcpy(in, arg, _IOC_SIZE(request) < sizeof(in) ? _IOC_SIZE(request) : sizeof(in));
	int ret = rr_fake ? fake_ioctl(request, arg) : ioctl(fd, request, arg), err = ret < 0 ? errno : 0;
	if (rr_on)
		switch (request) {
		case RR_IOC_STATUS: {
			const uint32_t *c = arg, *p = &rr_st.version;
			uint64_t f[8];
			f[0] = zz(ret);
			f[1] = err;
			for (unsigned i = 0; i < 6; i++)
				f[2 + i] = ret ? 0 : zz((int32_t)(c[i] - p[i]));
			if (!ret)
				rr_st = *(const struct rr_mdi_status *)arg;
			rec(RR_MDI_STATUS, site, f, NULL);
			break;
		}
		case RR_IOC_BUFFERS: {
			uint32_t mode = *(uint32_t *)arg;
			const uint64_t f[4] = {mode, zz(ret), err, !ret && mode == 1 ? DSP_SIZE : 0};
			rec(RR_MDI_BUFFERS, site, f, (const void *)(uintptr_t)DSP_BUF);
			break;
		}
		case RR_IOC_PUT: {
			const struct rr_mdi_put *p = arg;
			const uint64_t f[5] = {p->offset, p->size, e72rr_crc32(0, (const void *)(uintptr_t)p->buffer, p->size), zz(ret), err};
			rec(RR_MDI_DSP_PUT, site, f, NULL);
			break;
		}
		case RR_IOC_GET: {
			const struct rr_mdi_put *g = arg;
			const uint64_t f[5] = {g->offset, g->size, zz(ret), err, ret ? 0 : g->size};
			rec(RR_MDI_DSP_GET, site, f, (const void *)(uintptr_t)g->buffer);
			break;
		}
		default: {
			const uint32_t *q = arg;
			uint32_t value = request == ISI_SIM_REG || request == ISI_SIM_PMIC ? q[2] : request == ISI_SIM_ADC ? q[1] : 0;
			const uint64_t f[8] = {_IOC_NR(request), in[0], in[1], in[2], in[3], zz(ret), err, value};
			rec(RR_SIM_IOCTL, site, f, NULL);
		}
		}
	errno = err;
	return ret;
}
ssize_t e72rr_read(unsigned int site, int fd, void *buf, size_t count)
{
	if (e72rr_mode == E72RR_OFF)
		return read(fd, buf, count);
	struct rp_rec *r;
	if (e72rr_mode == E72RR_REPLAY)
		switch (site) {
		case RR_S_MDI_READ: {
			r = rp_take(RR_MDI_READ, site);
			int64_t ret = rp_ret(r->f[0], r->f[1]);
			if (ret == 16 && count >= 16) {
				const uint32_t d[4] = {(uint32_t)r->f[2], (uint32_t)r->f[3], (uint32_t)r->f[4], (uint32_t)r->f[5]};
				uint32_t off = 0;
				if (r->n && rx_payload(d, &off) != r->n)
					rp_corrupt("an rx payload that does not fit its descriptor");
				if (r->n)
					rp_payload((void *)(uintptr_t)(DSP_BUF + off), r->n);	/* the kernel's copy into the window */
				memcpy(buf, d, 16);
			}
			return ret;
		}
		case RR_S_SIM_READ: {
			r = rp_take(RR_SIM_READ, site);
			int64_t ret = rp_ret(r->f[0], r->f[1]);
			uint32_t v = (uint32_t)r->f[2];
			size_t k = ret < 0 ? 0 : ret < 4 ? (size_t)ret : 4;
			memcpy(buf, &v, k < count ? k : count);
			return ret;
		}
		default:
			r = rp_take(RR_ISI_READ, site);
			if (r->n > count)
				rp_corrupt("a backend frame larger than the read");
			if (r->n)
				rp_payload(buf, r->n);
			return rp_ret(r->f[0], r->f[1]);
		}
	ssize_t n = rr_fake ? fake_read(site, buf, count) : read(fd, buf, count);
	int err = n < 0 ? errno : 0;
	if (rr_on)
		switch (site) {
		case RR_S_MDI_READ: {
			uint32_t d[4] = {0}, off = 0, pn = 0;
			if (n == 16) {
				memcpy(d, buf, 16);
				pn = rx_payload(d, &off);
			}
			const uint64_t f[7] = {zz(n), err, d[0], d[1], d[2], d[3], pn};
			rec(RR_MDI_READ, site, f, (const void *)(uintptr_t)(DSP_BUF + off));
			break;
		}
		case RR_S_SIM_READ: {
			uint32_t v = 0;
			if (n > 0)
				memcpy(&v, buf, n < 4 ? (size_t)n : 4);
			const uint64_t f[3] = {zz(n), err, v};
			rec(RR_SIM_READ, site, f, NULL);
			break;
		}
		default: {
			const uint64_t f[3] = {zz(n), err, n > 0 ? n : 0};
			rec(RR_ISI_READ, site, f, buf);
		}
		}
	errno = err;
	return n;
}
ssize_t e72rr_write(unsigned int site, int fd, const void *buf, size_t count)
{
	if (e72rr_mode == E72RR_OFF)
		return write(fd, buf, count);
	uint32_t d[4] = {0}, pn = 0;
	const uint8_t *p = NULL;
	if (site == RR_S_MDI_WRITE && count == 16) {
		memcpy(d, buf, 16);
		pn = tx_payload(d, &p);
	}
	if (e72rr_mode == E72RR_REPLAY) {	/* the firmware's output against the recorded one */
		if (site == RR_S_MDI_WRITE) {
			struct rp_rec *r = rp_take(RR_MDI_WRITE, site);
			long diff = rp_payload_cmp(p, pn);
			if (r->f[0] != d[0] || r->f[1] != d[1] || r->f[2] != d[2] || r->f[3] != d[3] || diff >= 0) {
				char what[160];
				const uint64_t f[RR_FIELDS] = {d[0], d[1], d[2], d[3], r->f[4], r->f[5], pn};
				if (diff >= 0)
					snprintf(what, sizeof(what), "MDI tx to the DSP: the payload differs from byte %ld", diff);
				else
					snprintf(what, sizeof(what), "MDI tx to the DSP: the descriptor differs");
				rp_request(r, f, pn, what);
			}
			return rp_ret(r->f[4], r->f[5]);
		}
		struct rp_rec *r = rp_take(RR_ISI_WRITE, site);
		long diff = rp_payload_cmp(buf, count);
		if (r->f[0] != count || diff >= 0) {
			char what[160];
			const uint64_t f[RR_FIELDS] = {count, r->f[1], r->f[2], count};
			snprintf(what, sizeof(what), "ISI frame to Linux: differs from byte %ld", diff);
			rp_request(r, f, count, what);
		}
		return rp_ret(r->f[1], r->f[2]);
	}
	ssize_t n = rr_fake ? fake_write(site, buf, count) : write(fd, buf, count);
	int err = n < 0 ? errno : 0;
	if (rr_on) {
		if (site == RR_S_MDI_WRITE) {
			const uint64_t f[7] = {d[0], d[1], d[2], d[3], zz(n), err, pn};
			rec(RR_MDI_WRITE, site, f, p);
		} else {
			const uint64_t f[4] = {count, zz(n), err, count};
			rec(RR_ISI_WRITE, site, f, buf);
		}
	}
	errno = err;
	return n;
}
ssize_t e72rr_pread(unsigned int site, int fd, void *buf, size_t count, off_t offset)
{
	if (e72rr_mode == E72RR_OFF)
		return pread(fd, buf, count, offset);
	if (e72rr_mode == E72RR_REPLAY) {
		struct rp_rec *r = rp_take(RR_POOL2_PREAD, site);
		if (r->f[0] != (uint64_t)offset || r->f[1] != count) {
			const uint64_t f[RR_FIELDS] = {(uint64_t)offset, count, r->f[2], r->f[3], r->f[4]};
			rp_request(r, f, r->n, "pool-2 refresh range");
		}
		if (r->n)
			rp_payload(buf, count);
		return rp_ret(r->f[2], r->f[3]);
	}
	ssize_t n = rr_fake ? (ssize_t)count : pread(fd, buf, count, offset);
	int err = n < 0 ? errno : 0;
	if (rr_on) {
		const uint64_t f[5] = {(uint64_t)offset, count, zz(n), err, n > 0 ? n : 0};
		rec(RR_POOL2_PREAD, site, f, buf);
	}
	errno = err;
	return n;
}
int e72rr_sim_mmio(int fd, uint32_t pc, struct isi_sim_reg *q)
{
	if (e72rr_mode == E72RR_OFF)
		return ioctl(fd, ISI_SIM_REG, q);
	if (e72rr_mode == E72RR_REPLAY) {
		struct rp_rec *r = rp_take(RR_SIM_MMIO, RR_S_SIM_TRAP);
		if (r->f[0] != pc || r->f[1] != q->offset || r->f[2] != q->size || r->f[3] != q->write || r->f[4] != q->value) {
			const uint64_t f[RR_FIELDS] = {pc, q->offset, q->size, q->write, q->value, r->f[5], r->f[6], r->f[7]};
			rp_request(r, f, 0, "SIM register access by the firmware");
		}
		int64_t ret = rp_ret(r->f[5], r->f[6]);
		if (ret >= 0)
			q->value = (uint32_t)r->f[7];
		return (int)ret;
	}
	const struct isi_sim_reg in = *q;
	int ret = rr_fake ? fake_reg(q) : ioctl(fd, ISI_SIM_REG, q), err = ret < 0 ? errno : 0;
	if (rr_on) {
		const uint64_t f[8] = {pc, in.offset, in.size, in.write, in.value, zz(ret), err, q->value};
		rec(RR_SIM_MMIO, RR_S_SIM_TRAP, f, NULL);
	}
	errno = err;
	return ret;
}
int e72rr_ramdrives(uint32_t pa, void *dst, uint32_t size)
{
	if (e72rr_mode == E72RR_REPLAY) {
		struct rp_rec *r = rp_take(RR_RAMDRIVES, RR_S_RAMDRIVES);
		if (rp_ret(r->f[0], r->f[1]) < 0) {
			perror("RAM drives (recorded)");
			return -1;
		}
		if (r->n != size)
			rp_corrupt("RAM drives of the wrong size");
		rp_payload(dst, size);
		return 0;
	}
	int ret = 0, err = 0;
	if (rr_fake) {
		if (fake_file("low-11200000.bin", FWL(0, E72_RAMDRIVES_DUMP_OFF), dst, size)) {
			err = errno ? errno : EIO;
			fprintf(stderr, "fake RAM drives: %s/low-11200000.bin: %s\n", rr_imgdir, strerror(err));
			ret = -1;
		}
	} else {
		int fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
		void *phys = MAP_FAILED;
		if (fd < 0) {
			err = errno;
			perror("/dev/mem");
		} else {
			phys = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, pa);	/* the address never reaches the firmware */
			err = phys == MAP_FAILED ? errno : 0;
			close(fd);
			if (phys == MAP_FAILED) {
				errno = err;
				perror("RAM drives");
			}
		}
		if (phys == MAP_FAILED)
			ret = -1;
		else {
			memcpy(dst, phys, size);
			munmap(phys, size);
		}
	}
	if (rr_on) {
		const uint64_t f[3] = {zz(ret), err, ret ? 0 : size};
		rec(RR_RAMDRIVES, RR_S_RAMDRIVES, f, dst);
	}
	errno = err;
	return ret;
}

/* the recorded run ends: the writer thread stops, the rest of the ring and END go out with write()
 * (async-signal-safe), then the summary. A recording cut short (rec_put) keeps its records, no END. */
static void rr_end(int reason, int detail)
{
	int was_on = rr_on;
	rr_on = 0;
	alarm(0);
	atomic_store(&rr_stopping, 1);
	int free_ = 0;
	for (unsigned i = 0; !atomic_compare_exchange_strong(&rr_owner, &free_, 2); i++) {
		free_ = 0;
		if (i >= 5000) {
			rr_msg("the writer thread is stuck, END not written", NULL, 0);
			return;
		}
		struct timespec d = {0, 1000000};
		nanosleep(&d, NULL);
	}
	char text[300];
	int err = rr_write_failed ? EIO : rr_drain();
	if (!err && was_on) {
		static char align[1024];
		uint8_t b[2 + RR_FIELDS * 10] = {RR_END, RR_S_END};
		uint32_t an = read_small("/proc/cpu/alignment", align, sizeof(align)), n = 2;
		const uint64_t f[RR_FIELDS] = {reason, zz(detail), rr_iters, rr_stalls, an};
		for (unsigned i = 0; i < 5; i++)
			n += put_varint(b + n, f[i]);
		err = rr_write_all(b, n);
		if (!err)
			err = rr_write_all(align, an);
		rr_records++;
		rr_bytes += n + an;
	}
	fdatasync(rr_fd);
	uint64_t ms = (mono_ns() - rr_t0) / 1000000;
	int n = snprintf(text, sizeof(text), "e72rr: recording %s (%s %d): %llu records (%llu%% repeats), %llu bytes, %llu iterations in %llu.%03llu s (%llu/s, %llu bytes/s), ring peak %u KB, %llu stalls (%llu ms)\n",
			 err ? "incomplete" : was_on ? "closed" : "cut short, no END", reason == RR_END_RETURN ? "main returned" : reason == RR_END_EXIT ? "exit" : "signal", detail,
			 (unsigned long long)rr_records, (unsigned long long)(rr_records ? rr_same * 100 / rr_records : 0),
			 (unsigned long long)rr_bytes, (unsigned long long)rr_iters, (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000),
			 (unsigned long long)(ms ? rr_iters * 1000 / ms : 0), (unsigned long long)(ms ? rr_bytes * 1000 / ms : 0),
			 (rr_ring_peak > rr_ring_peak_w ? rr_ring_peak : rr_ring_peak_w) >> 10, (unsigned long long)rr_stalls, (unsigned long long)rr_stall_ms);
	if (n > 0)
		write(2, text, n < (int)sizeof(text) ? n : (int)sizeof(text) - 1);
}
/* The end runs on its own stack. A run ends from main, atexit, the signal altstack, the trap stack
 * (e5rt-sim.c: firmware assert, reset, ring panic, SBIF), a hook (hook stack), the DSP_GET veneer and
 * the KASUMI shims (8 KB stacks): the summary and the replay's verdict print 64-bit values, which
 * glibc's printf only reads right with the AAPCS 8-byte stack alignment, and take a few KB. */
static uint64_t rr_end_stack[4096];	/* 32 KB */
__attribute__((naked)) static void rr_on_stack(int reason, int detail, void (*fn)(int, int), void *top)
{
	__asm__ volatile("push {r4, lr}\n"
			 "mov r4, sp\n"
			 "mov sp, r3\n"
			 "blx r2\n"
			 "mov sp, r4\n"
			 "pop {r4, pc}\n");
}
void e72rr_end(int reason, int detail)
{
	static volatile sig_atomic_t ending;
	if (e72rr_mode == E72RR_OFF)
		return;
	sigset_t block;
	sigemptyset(&block);
	sigaddset(&block, SIGALRM);	/* the final flush can take seconds on the SD card */
	sigaddset(&block, SIGTERM);
	if (e72rr_mode == E72RR_RECORD) {	/* a recording also stops on these (e5rt-sim.c stop_signals) */
		sigaddset(&block, SIGINT);
		sigaddset(&block, SIGHUP);
		sigaddset(&block, SIGQUIT);
	}
	sigprocmask(SIG_BLOCK, &block, NULL);
	if (ending || getpid() != rr_pid)	/* once (a fault inside: the caller exits); never in an E5RT_HS_TRACE child */
		return;
	ending = 1;
	rr_on_stack(reason, detail, e72rr_mode == E72RR_REPLAY ? rp_end : rr_end, rr_end_stack + sizeof(rr_end_stack) / sizeof(rr_end_stack[0]));
}
