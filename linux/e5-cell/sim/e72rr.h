// SPDX-License-Identifier: GPL-2.0-only
/* e72-linux: flight recorder and offline replayer for e72rt.
 *
 *   record (phone):  E5RT_REC=<file> e72rt <imgdir> --mdi <dev> ... (the live mode only)
 *   replay (PC):     qemu-arm -cpu arm1176 e72rt <imgdir> --replay <file>
 *
 * One static binary does both. With Part A (fw_entry.h) nothing that depends on the process reaches
 * the firmware, so given the same inputs the firmware takes the same instruction path under qemu as
 * on the phone. The recorder logs every input at the call that delivers it: device syscalls with
 * their results and the memory the kernel writes behind them (DSP window payloads, DSP_GET, pool 2,
 * the BUFFERS snapshot, the RAM drives), the firmware-visible clock (sim_runtime.c now_us(),
 * os_timer_runtime.c sync_clock()) and the serve-loop iterations. Replay opens no device and never
 * sleeps: each wrapper takes the next record, checks its kind and call site (and, for outputs, the
 * request: MDI tx descriptor + payload, ISI frame, DSP_PUT, SIM ioctl request, SIM register access),
 * and returns the recorded result. In replay the runtime's alarm() arms the replay watchdog instead.
 *
 * Phone side: the main thread only encodes into a preallocated ring (4 MB, .bss; no syscall, no
 * stdio, no lock); a writer thread (all signals blocked, nice +10) writes the file and fdatasync()s
 * about once a second. A full ring makes the main thread wait (counted as stalls): nothing is
 * dropped. A card that keeps the ring full for 1 s ends the recording at that record (no END; the
 * runtime's 2 s alarm would end the run otherwise). The writer hands the card at most 64 KB per
 * write() and frees that ring space at once. The remaining ring and an END record are written
 * synchronously (write(), async-signal-safe) when the run ends: main returns (an early return
 * during startup too: END "main returned <status>"), an exit path of the runtime (exit(), the
 * firmware assert/reset/ring-panic traps, SIM/OS timer/SBIF/KASUMI fatal errors), failure() (fatal
 * signals), terminate() (SIGTERM with E5RT_POOL_DUMP). e72rr_end runs on its own 8-byte-aligned
 * stack, whoever calls it. Write errors stop the recording, never the runtime. No size limit
 * (O_LARGEFILE).
 * The clean stop is SIGTERM: the serve loop ends and main returns 0 (with E5RT_POOL_DUMP:
 * terminate(), exit 143); a recording takes SIGINT, SIGHUP and SIGQUIT the same way (without
 * E5RT_REC and in a replay those keep their default action). Any other end (SIGKILL, power loss)
 * leaves the file without END and loses what the writer had not written yet (it writes every
 * 50 ms and fdatasync()s about once a second).
 * E5RT_DSP_DIRECT is refused (the DSP would write the mapped window behind the recorder's back).
 * The recording is private data: SIM card bytes, full MDI/ISI payloads (f0/14 carries Kc),
 * IMEI-derived state, and the IMEISV the firmware sends to the network when asked (MM Identity
 * Response and the like are MDI_WRITE payloads). The IMEI file itself is not in the header: give
 * E5RT_IMEI_FILE again for replay.
 * Nothing here prints payload bytes or checksums of them (SIM FIFO values neither), except what a
 * replay's observers are asked for: their watch lines and dumps show firmware memory and are as
 * private as the recording.
 *
 * Replay applies the recorded E5RT_* settings that change the firmware path (SIM_DEVICE, OS_CLOCK,
 * NO_DSP_GET, NO_UL_PUT, MSG_TRACE, SIM_TRACE, HS_TRACE, DSP_GET_TEST; POOL_DUMP and MEAS_TAP as
 * present/absent, MEAS_TAP's output path from the replay environment or /dev/null, while a replay
 * writes no pool dump at all: its terminate() ends in e72rr_end, which exits first; IMEI_FILE must
 * be present in both or neither) and clears E5RT_DSP_DIRECT / E5RT_REC*. Observers may differ: QUIET,
 * TX_DUMP, RX_DUMP, DUMP_RES, INV_LOG, PERIPH_WATCH, PROBES, OS_TRACE, FIFO, HS_DIR, MEAS_FILTER, and
 * the replay's own WATCH, REPLAY_DUMP, REPLAY_BREAK (OBSERVERS below).
 * It refuses another binary or other images (size + CRC of each file), and pins glibc's stack guard
 * to the recorded value. The binary check is the CRC of .text only (__executable_start..etext, the
 * ELF header page included, so the unstripped twin is refused too): a rebuild that changes only
 * .rodata or .data passes it, which is why the host wrapper also compares the md5 of the binary with
 * the "e72rt md5:" line of the recording's meta.txt. Log-only clocks (e5rt-sim.c now_us/monotonic_ms)
 * return the virtual time = the value of the last CLK record taken (a record the replay only looks
 * at, as e72rr_iter and rp_end do, does not move it). First mismatch: a DIVERGENCE report (record
 * index, file offset, iteration, virtual time, recording vs replay, the last 16 records) and exit 3;
 * E5RT_REPLAY_CONTINUE=1 reports, re-synchronises on the next record of the asked kind and site, and
 * goes on (exit 3 at the end if anything diverged). End of the recording, the replay reaching the
 * recorded END the same way, or a recorded END from outside the firmware's path (SIGTERM, SIGINT,
 * the watchdog's SIGALRM, exit 143) where the replay needs its next input or ends by itself: a
 * summary and exit 0. A replay that gives up on its own before its first serve/live iteration (main
 * returns early: a bad IMEI file, a device or setup error; exit() in image()/region(): a missing
 * file, a VA already taken) where the recording goes on prints "replay failed during startup (main
 * returned N) before the first firmware iteration: see the message above" and exits 2, as a refusal
 * does; the same early END as recorded is a match. The replay watchdog
 * (E5RT_REPLAY_WATCHDOG=<seconds>, default 60, 0 = off) is armed where the runtime arms its alarm
 * and ends a replay that takes no record for that long, as the phone's alarm ended a firmware that
 * spun without input. gdb passes SIGALRM on to the program by default, so a breakpoint pause longer
 * than the watchdog would end the replay with a false divergence: a gdb session sets
 * E5RT_REPLAY_WATCHDOG=0 (the host wrapper does) or uses "handle SIGALRM nopass". A SIGTERM to the
 * replay itself is ignored (the recording decides when the serve loop ends), except with a recorded
 * E5RT_POOL_DUMP: terminate() stops it ("stopped from outside", exit 0).
 *
 * OBSERVERS (replay only; in any other run one line "e72rr: <names> ignored outside --replay" on
 * stderr and nothing else). Never recorded (the header leaves them out), so a replay that sets them
 * lists them as "observers differing". They change neither what the firmware sees nor the verdict:
 * they read memory and write stdout and their files, take no record, call no firmware and run on
 * their own 32 KB stack. A malformed setting refuses the replay (exit 2).
 *   E5RT_WATCH=<addr>:<len>[,<addr>:<len>...]   hex address (0x optional), len decimal or 0x-hex,
 *                                               1..4096 bytes, at most 16 ranges
 *   E5RT_REPLAY_DUMP=<dir>:<when>[,<when>...]   memory dumps into <dir> (made 0700 if missing, files 0600)
 *   E5RT_REPLAY_BREAK=<when>[,<when>...]        calls e72rr_break() (gdb: "break e72rr_break")
 *   <when>: a virtual time in seconds of the phone's CLOCK_MONOTONIC, the base of the CLK records and
 *   of every log time stamp of the runtime (1234.567; fractional part optional, at most 6 digits), or
 *   "#<n>" = record index n (as DIVERGENCE reports and the inspector print it); at most 64 each.
 * Check points: each time the replay takes a record (rp_take; the END too), after it is counted and
 * the virtual time follows it, before its result or payload is applied; and each time a C ->
 * firmware call returns (fw_entry_observer: every fw_enter*, nested calls from hooks included). At a
 * check point "#<record>" is the index of the last record taken, <vt> the virtual time in s with 6
 * decimals (the last CLK taken), <iter> the serve/live iterations so far, and <where> "<KIND>
 * <site>/<name>" of that record at a record check point or "fw <function>[/<name>]" after a
 * firmware call (even address). In this order:
 *   watches: a range is armed (its snapshot taken, nothing printed) at the first check point where
 *   it lies inside the regions the runtime mapped (e72rr_region, from region() in e5rt-sim.c); a
 *   range still outside them when the first serve/live iteration is taken is named on stderr and
 *   dropped. An armed range that differs from its snapshot prints one line on stdout and becomes the
 *   new snapshot:
 *     watch <vt> it <iter> #<record> <where> <addr>+<off>: <old hex> -> <new hex>[ (+<n> more bytes changed, the last at +<off>)]
 *   <off> (hex) = the first changed byte; the line shows at most 32 bytes from there.
 *   REPLAY_DUMP: at the first check point where <when> is reached (a time: <vt> >= it; #<n>: record n
 *   taken), for each of these regions the runtime mapped, whole: firmware data c6800000, the DSP
 *   window with pool 2 cb500000 (1 MB), the secure pool c6b00000, SRAM with the MDI rings c6018000,
 *   the SBIF RAM drives cb600000: <dir>/dump-<when>-<start, 8 hex digits>.bin (<when> as given);
 *   then <dir>/dump-<when>.txt ("when", "virtual time", "iteration", "record" with <where>,
 *   "recording" lines, one "region <start> <size> <file> <name>" line per file), and on stdout
 *     dump <when> at <vt> it <iter> #<record> <where>: <dir>/dump-<when>.txt
 *   REPLAY_BREAK: at the first check point where <when> is reached, on stdout
 *     break #<record> at <vt> it <iter> <where> (<when>)
 *   then, after the dumps of that check point, e72rr_break(record, vt in us) is called on the
 *   caller's stack (a gdb backtrace shows the runtime path). gdb: E5RT_REPLAY_WATCHDOG=0 qemu-arm -g
 *   <port> ...; in gdb "target remote :<port>", then "symbol-file <the unstripped twin>" (after
 *   connecting: gdb takes the stripped file from the target otherwise), "break e72rr_break",
 *   "continue"; at the stop r0 = the record index and r3:r2 = the virtual time in us (the build has
 *   no debug info for argument names); inspect or step, "continue".
 *   A <when> the replay never reaches is named on stderr at its end. Two replays of one recording
 *   with the same observers print the same lines.
 *
 * E5RT_REC_FAKEDEV=1 (record only, offline determinism test): the wrappers emulate the three devices
 * (STATUS version 2 with stable ring headers, every published descriptor consumed by the next STATUS
 * with a tx interrupt; sim reads EAGAIN; PMIC/ADC reads constant; IRQ, DSP_GET/PUT, pool 2 succeed
 * without changing memory; BUFFERS and the RAM drives from <imgdir>/low-10000000.bin and
 * low-11200000.bin; backend: an ISI version request (MTC, NET, GPDS, then the DSP's MTC at dev 0x7c,
 * in turn) at iteration 50 and every 200 after, 12 in all; poll sleeps its timeout), with the real
 * clock. mdi reads EAGAIN, except that the fake DSP answers a message published to it: an ack
 * 0x19020001 for the AP buffer and, for a version request, a version reply (type 0x16, its payload
 * copied into the window at offset 0x7e000 + n * 256, as the driver does), so both payload paths
 * (MDI_WRITE compare, MDI_READ copy) run in the offline test.
 *
 * FILE FORMAT (little-endian; zlib CRC-32 everywhere)
 *   header:
 *     0  char[6] "E72RR1"          6  u16 version (1)          8  u32 header size (records start)
 *    12  u32 flags (bit 0: fake devices)                      16  u32 CRC-32 of .text
 *        (__executable_start..etext)                          20  u32 its size
 *    24  u32 glibc __stack_chk_guard                          28  u32 checkpoint interval (iterations)
 *    32  u64 CLOCK_MONOTONIC ns at start                      40  u64 CLOCK_REALTIME ns at start
 *    48  u32 ring size                                        52  u32 0
 *    56  lists, a string being u16 length + bytes (no NUL):
 *        u16 argc, argc strings (argv)
 *        u16 n, n strings "NAME=value": every E5RT_* variable at start but the replay's observers
 *            (E5RT_WATCH, E5RT_REPLAY_DUMP, E5RT_REPLAY_BREAK)
 *        u16 n, n x {string file name, u32 size, u32 CRC-32}: the image files of <imgdir> the
 *            runtime loads (code, data, secure, pool-2 source, SIM window when present), whole files
 *        string /proc/cpu/alignment at start (empty if unreadable)
 *        string uname: "sysname release version machine"
 *   records, back to back:
 *     u8 kind | 0x80 (SAME), u8 site, then (not SAME) the kind's fields as LEB128 varints (unsigned,
 *     7 bits per byte, low group first), then for kinds with a payload, payload bytes, their count
 *     being the kind's last field. SAME: no fields, no payload; the fields are those of the last
 *     full record at the same site (same kind; a full record with a payload clears that site's
 *     reference, one without sets it). z = zigzag (v << 1 ^ v >> 63), e = errno (0 when ret >= 0).
 *     kind              fields                                   payload (n = last field)
 *      1 CLK            dz                                        -   value = previous CLK + dz (first: 0 + dz), us of CLOCK_MONOTONIC
 *      2 POLL           nfds, z ret, e, revents[0..2]             -
 *      3 MDI_STATUS     z ret, e, dz version, ap, dsp, rx, tx, event: 32-bit differences to the
 *                       previous MDI_STATUS struct (all-zero at start; unchanged by a failed call) -
 *      4 MDI_READ       z ret, e, d0, d1, d2, d3, n               bytes the kernel copied to DSP window offset d3-0x140000
 *                       (ret 16, ((d2>>24)&0x1e)==0x16, n = swab16(d1&0xffff)+10, inside the window; else n = 0)
 *      5 MDI_WRITE      d0, d1, d2, d3, z ret, e, n               type-06 payload (d2>>24 == 6): swab16(d1&0xffff)+6
 *                       bytes at AP data offset d3+0x10000000-0x17d50000 (else n = 0); replay compares
 *      6 MDI_DSP_GET    offset, size, z ret, e, n                 the size bytes now at DSP window offset (ret 0)
 *      7 MDI_DSP_PUT    offset, size, CRC-32 of the bytes, z ret, e   -
 *      8 POOL2_PREAD    offset in pool 2 (cb580000), size, z ret, e, n   ret bytes read (ret > 0)
 *      9 MDI_BUFFERS    mode, z ret, e, n                         the 0x80000-byte window at cb500000 (mode 1, ret 0)
 *     10 RAMDRIVES      z ret, e, n                               0xfc000 bytes at cb600000 (pa 0x11300000)
 *     11 ISI_READ       z ret, e, n                               the frame (ret > 0)
 *     12 ISI_WRITE      size, z ret, e, n                         the frame written; replay compares
 *     13 SIM_READ       z ret, e, value                           -   value = the pending mask (LE u32)
 *     14 SIM_IOCTL      cmd, a0, a1, a2, a3, z ret, e, value      -   cmd = _IOC_NR: 0 REG {offset, size,
 *                       value, write}, 1 PMIC {device, reg, value, write}, 2 IRQ {number, enable, 0, 0},
 *                       3 ADC {channel, value, 0, 0}: a0-a3 = the request, value = .value after the call
 *     15 SIM_MMIO       pc, offset, size, write, value in, z ret, e, value out   (the SIGSEGV SIM trap)
 *     16 OPEN           z ret (the fd), e                         -
 *     17 ITER           -                                         -   a serve/live loop iteration starts
 *     18 CKPT           CRC-32                                    -   after ITER 1 and every 128th: task
 *                       queues (48 x 32 bytes at HOST_QUEUE-0x2f*0x20), the current task byte (SCHED+2),
 *                       both MDI rings (c601bce0, 0x220 bytes), the counters c603334c/c6033350, the
 *                       runtime's forwarded/seen_tx/seen_event, HAL timers, OS timers and OS id states
 *     19 END            reason, z detail, iterations, stalls, n   /proc/cpu/alignment at the end
 *                       reason 1: main returned (detail = status; an early return during startup
 *                       too), 2: _exit path (detail = status:
 *                       1 KASUMI patch or batch, 120 firmware assert, 121 firmware reset, 122 SIM
 *                       fatal, 123 OS timer or MDI ring panic, 124 SBIF, 125 entry nesting, 143
 *                       SIGTERM with E5RT_POOL_DUMP, -1 exit() elsewhere), 3: fatal signal or the
 *                       watchdog's SIGALRM (detail = the signal number)
 *   A file may end without END (power loss, a card that kept the ring full for 1 s): records up to
 *   the last complete one are valid.
 *   Site numbers (enum e72rr_site) and kinds are the format: only ever append. */
#ifndef E72RR_H
#define E72RR_H
#include <stddef.h>
#include <stdint.h>
#include <poll.h>
#include <sys/types.h>

enum e72rr_kind {
	RR_CLK = 1, RR_POLL = 2, RR_MDI_STATUS = 3, RR_MDI_READ = 4, RR_MDI_WRITE = 5, RR_MDI_DSP_GET = 6,
	RR_MDI_DSP_PUT = 7, RR_POOL2_PREAD = 8, RR_MDI_BUFFERS = 9, RR_RAMDRIVES = 10, RR_ISI_READ = 11,
	RR_ISI_WRITE = 12, RR_SIM_READ = 13, RR_SIM_IOCTL = 14, RR_SIM_MMIO = 15, RR_OPEN = 16,
	RR_ITER = 17, RR_CKPT = 18, RR_END = 19,
	RR_KINDS
};

/* call sites (file, function: what) */
enum e72rr_site {
	RR_S_CLK_HAL_WAIT = 1,		/* sim_runtime.c timer_wait: the poll timeout */
	RR_S_CLK_HAL_SERVICE = 2,	/* timer_service: counters, due HAL timers */
	RR_S_CLK_HAL_FIRED = 3,		/* timer_service, after a HAL timer callback */
	RR_S_CLK_HAL_CREATE = 4,	/* firmware HAL timer create */
	RR_S_CLK_HAL_REMAINING = 5,	/* firmware HAL timer remaining */
	RR_S_CLK_DELAY = 6,		/* firmware delay(): its start */
	RR_S_CLK_DELAY_FIRST = 7,	/* delay(): the first counter value (may set the counter epoch) */
	RR_S_CLK_DELAY_END = 8,		/* delay(): the read that ended the busy wait (the loop is not logged) */
	RR_S_CLK_SIM_TRACE = 9,		/* trace_event: the first 96 Gazoo SIM events */
	RR_S_CLK_SIM_EVENT = 10,	/* E5RT_SIM_TRACE: sim_event, run_byte, apdu_trace_flush */
	RR_S_CLK_SIM_DIAG = 11,		/* timer_report, SIM selftests */
	RR_S_CLK_OS_REMAINING = 12,	/* os_timer_runtime.c: firmware timer remaining */
	RR_S_CLK_OS_CANCEL = 13,	/* firmware timer cancel */
	RR_S_CLK_OS_CREATE = 14,	/* firmware timer create */
	RR_S_CLK_OS_NEXT = 15,		/* firmware next_remaining */
	RR_S_CLK_OS_ELAPSED = 16,	/* firmware elapsed */
	RR_S_CLK_OS_REBASE = 17,	/* firmware rebase */
	RR_S_CLK_OS_ATTACH = 18,	/* isi_os_timer_attach: baseline, adopted deadlines */
	RR_S_CLK_OS_SERVICE = 19,	/* isi_os_timer_service: due timers */
	RR_S_CLK_OS_SELFTEST = 20,	/* the live OS timer selftest */
	RR_S_ITER_SERVE = 21,		/* e5rt-sim.c serve(): one iteration */
	RR_S_ITER_LIVE = 22,		/* live() without a backend: one iteration */
	RR_S_POLL_SERVE = 23,
	RR_S_POLL_LIVE = 24,
	RR_S_OPEN_SIM = 25,		/* E5RT_SIM_DEVICE */
	RR_S_OPEN_MDI = 26,
	RR_S_OPEN_BACKEND = 27,
	RR_S_OPEN_POOL2 = 28,		/* e72mem pool2 (lazily, from the first pool-2 invalidate) */
	RR_S_MDI_BUFFERS = 29,
	RR_S_MDI_STATUS_SETUP = 30,
	RR_S_MDI_STATUS_PUMP = 31,
	RR_S_MDI_STATUS_END = 32,	/* live() without a backend, after the loop */
	RR_S_MDI_READ = 33,
	RR_S_MDI_WRITE = 34,
	RR_S_DSP_GET = 35,		/* the firmware's invalidate trap */
	RR_S_DSP_GET_TAGS = 36,		/* dealloc_tags_refresh */
	RR_S_DSP_PUT = 37,
	RR_S_POOL2 = 38,
	RR_S_RAMDRIVES = 39,
	RR_S_ISI_READ = 40,
	RR_S_ISI_WRITE = 41,
	RR_S_SIM_PROBE = 42,		/* the ADC channel 19 probe at open */
	RR_S_SIM_READ = 43,		/* pending interrupt mask */
	RR_S_SIM_TRAP = 44,		/* SIM register access by firmware code (SIGSEGV) */
	RR_S_REG_TRACE = 45,		/* trace_event FIFO status */
	RR_S_REG_RX_BATCH = 46,		/* rx_batch_ready FIFO status */
	RR_S_REG_DIAG = 47,		/* hardware_snapshot */
	RR_S_PMIC_READ = 48,		/* firmware PMIC read */
	RR_S_PMIC_WRITE = 49,		/* firmware PMIC write, attach write */
	RR_S_PMIC_GAZOO_MASK = 50,
	RR_S_PMIC_GAZOO_PENDING = 51,
	RR_S_ADC = 52,
	RR_S_IRQ = 53,			/* firmware IRQ enable/disable/bind */
	RR_S_IRQ_REENABLE = 54,		/* isi_sim_service, after a SIM handler */
	RR_S_END = 55,
	RR_SITES
};

enum { RR_END_RETURN = 1, RR_END_EXIT = 2, RR_END_SIGNAL = 3 };

#define E72RR_OFF 0
#define E72RR_RECORD 1
#define E72RR_REPLAY 2
extern int e72rr_mode;
static inline int e72rr_replaying(void) { return e72rr_mode == E72RR_REPLAY; }

/* first thing in main: E5RT_REC starts the recorder; "--replay <file>" reads the header, checks the
 * binary and the images, applies the recorded environment and replaces argc/argv by the recorded
 * ones (imgdir from the command line). Nonzero: exit with that status. */
int e72rr_init(int *argc, char ***argv);
int e72rr_fakedev(void);		/* recording or replaying a fake-device run */
uint64_t e72rr_virtual_us(void);	/* replay: the last recorded firmware clock */
uint32_t e72rr_crc32(uint32_t crc, const void *p, size_t n);

/* CLOCK_MONOTONIC in us; 0, or -1 if clock_gettime failed */
int e72rr_clock(unsigned int site, uint64_t *us);
/* busy-waits until the clock reaches end (replay: does not wait); the last reading in *us */
int e72rr_clock_until(unsigned int site, uint64_t end, uint64_t *us);
/* loop test of serve()/live(): returns go (record), the recording's answer (replay) */
int e72rr_iter(unsigned int site, int go, uint32_t (*checkpoint)(uint32_t crc));
int e72rr_poll(unsigned int site, struct pollfd *fds, nfds_t nfds, int timeout);
int e72rr_open(unsigned int site, const char *path, int flags);
int e72rr_close(int fd);
int e72rr_ioctl(unsigned int site, int fd, unsigned long request, void *arg);
ssize_t e72rr_read(unsigned int site, int fd, void *buf, size_t count);
ssize_t e72rr_write(unsigned int site, int fd, const void *buf, size_t count);
ssize_t e72rr_pread(unsigned int site, int fd, void *buf, size_t count, off_t offset);
struct isi_sim_reg;
int e72rr_sim_mmio(int fd, uint32_t pc, struct isi_sim_reg *request);
/* the SBIF RAM drives: /dev/mem at pa into dst (record: + the bytes; replay: from the recording) */
int e72rr_ramdrives(uint32_t pa, void *dst, uint32_t size);
unsigned int e72rr_alarm(unsigned int seconds);	/* replay: the replay watchdog instead */
/* SIGALRM handler, first: 1 = a replay that is only slow (re-armed, carry on), 0 = end the run */
int e72rr_watchdog(void);
/* the run ends: record: flush the ring + END (once, async-signal-safe); replay: compare with the
 * recorded END and exit (0 = the same end, 3 = divergence, 2 = the replay failed during startup) */
void e72rr_end(int reason, int detail);
/* region() mapped a fixed region: the region table the replay's observers watch and dump in */
void e72rr_region(uint32_t start, uint32_t size);
/* E5RT_REPLAY_BREAK reached (OBSERVERS above): noinline, for gdb's "break e72rr_break" */
void e72rr_break(unsigned int idx, uint64_t vt_us);
#endif
