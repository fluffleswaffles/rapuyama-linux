/* e5rt: the Nokia E5's own modem firmware (ISASW, fw 101.003) as an ordinary
 * ARM process, ported from upstream's E6 runtime (linux/isi-runtime) to the E5
 * addresses in docs/devices/e5-00/cellular-map.md. Development only: no SIM,
 * no OS timers, no radio yet. Needs the firmware VAs in user space: qemu-arm on
 * the PC or the VMSPLIT_3G25 kernel (build-e5.sh with E5_CELL=1) on the phone.
 * The images come from the SAME boot (e5mem module): code 10480000.bin, data
 * 1fd50000.bin, secure pool 1ffe0000.bin, top area 1fb60000.bin.
 *   e5rt <dir>                       100 MTC version request/reply cycles
 *   e5rt <dir> --dsp-selftest        100 synthetic DSP->AP deliveries (needs low-10000000.bin)
 *   e5rt <dir> --dsp-tx-selftest     100 AP->DSP publishes + acks
 *   e5rt <dir> --replay d0 d1 d2 d3  one DSP descriptor from the dump (needs low-11200000.bin)
 *   e5rt <dir> --mdi /dev/rapuyama-mdi [--probe dev:res] [--seconds n, 0 = forever]
 *                [--backend /dev/rapuyama-isi]   live: real MDI rings, Phonet backend
 *                (E5RT_SIM_DEVICE=/dev/rapuyama-sim: embedded SIM backend, PMIC/ADC/IRQs via the bridge;
 *                 E5RT_OS_CLOCK=1: firmware OS timers on the Linux clock, needs the SIM backend)
 *   e5rt <dir> --sim-backend-selftest   embedded SIM backend against the simulated card
 *   E5RT_IMEI_FILE=<file with the 15-digit IMEI>: the firmware's identity reader answers from it
 *   e5rt <dir> --identity-selftest      (needs E5RT_IMEI_FILE, use a test IMEI)
 *   e5rt <dir> --kasumi-selftest        software UMTS f8 (ETSI vector) instead of the crypto hardware
 *   e5rt <dir> --os-soak <seconds>      offline: simulated embedded SIM + OS timers on the real clock +
 *                                       scheduler, no MDI (needs low-11200000.bin for the RAM drives)
 *   e5rt <dir> --os-timer-selftest | --os-timer-live-selftest   upstream OS timer tests
 *   E5RT_REC=<file> e5rt <dir> --mdi ...   e72-linux: record every input of the live run (e72rr.h);
 *                                       SIGTERM (recording: also INT, HUP, QUIT) stops it cleanly
 *   e5rt <dir> --replay <file>          e72-linux: replay a recording (qemu-arm -cpu arm1176, same binary);
 *                                       E5RT_REPLAY_WATCHDOG=<s> (default 60, 0 = off) ends a replay that
 *                                       takes no record for that long: a gdb session sets it to 0 (the
 *                                       host wrapper does) or uses "handle SIGALRM nopass".
 *                                       Observers (replay only, e72rr.h): E5RT_WATCH=<addr>:<len>,..
 *                                       prints changes, E5RT_REPLAY_DUMP=<dir>:<when>,.. dumps memory,
 *                                       E5RT_REPLAY_BREAK=<when>,.. calls e72rr_break (gdb); <when> =
 *                                       seconds of the phone's CLOCK_MONOTONIC (1234.567) or #<record>
 * One live start per Linux boot (the DSP ring state moves on). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <ucontext.h>
#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/ioctl.h>
#include "sim_runtime.h"
#include "os_timer_runtime.h"
#include "identity_runtime.h"
#include "kasumi_runtime.h"
#include "meas_tap.h"
#include "thumb_redirect.h"
#include "fw_entry.h"
#include "e72rr.h"
#include <ctype.h>
#include <elf.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CODE 0xc6300000u	/* phys 0x10480000 */
#define CODE_SIZE FW(0x3ae000u, E72_CODE_SIZE)
#define DATA 0xc6800000u	/* phys 0x1fd50000 */
#define DATA_SIZE 0x280000u
#define SECURE 0xc6b00000u	/* phys 0x1ffe0000 */
#define SECURE_SIZE 0x10000u

/* E5 firmware entry points (thumb, bit 0 set) */
#define FW_ALLOCATE FW(0xc63c646du, E72_FW_ALLOCATE)
#define FW_SEND FW(0xc635b4e3u, E72_FW_SEND)	/* frame from the host -> router task 0x21 */
static int quiet;	/* E5RT_QUIET=1: no per-frame MDI / host frame lines (each was dozens of unbuffered writes) */
#define FW_RECEIVE FW(0xc63bef51u, E72_FW_RECEIVE)
#define FW_RELEASE FW(0xc63c69bfu, E72_FW_RELEASE)
#define FW_SCHEDULE FW(0xc63bca37u, E72_FW_SCHEDULE)
#define FW_MDI_RX_IRQ FW(0xc63c8f6du, E72_FW_MDI_RX_IRQ)	/* IRQ 0x13 handler */
#define FW_MDI_TX_IRQ FW(0xc63c9031u, E72_FW_MDI_TX_IRQ)	/* IRQ 0x15: AP descriptors consumed */
#define FW_MDI_EVENT_IRQ FW(0xc63c8e0du, E72_FW_MDI_EVENT_IRQ)	/* IRQ 0x17 */
#define SWD_STACK FW(0xd2000u, E72_SWD_STACK)		/* PA_SWD borrowed stack inside the ISASW data (sp c68d7e6c) */
#define MDI_AP 0xc601bce0u	/* AP->DSP ring header + 16 x 4-word slots (pa 0x30003ce0) */
#define MDI_DSP 0xc601bdf0u	/* DSP->AP ring (pa 0x30003df0) */
#define DSP_BUF 0xcb500000u	/* DSP shared buffers, pa 0x10140000 (dsp address = pa - 0x10000000) */
#define DATA_PA FW(0x1fd50000u, E72_DATA_PA)
#define FW_ASSERT FW(0xc63d8864u, E72_FW_ASSERT)	/* thumb handler (expr, file, line) */
#define FW_RESET FW(0xc63d7be4u, E72_FW_RESET)	/* reset(reason) */
#define HOST_QUEUE FW(0xc6836838u, E72_HOST_QUEUE)	/* queue of task 0x2f (E6: 0xc681c11c, task 0x30) */
#define SCHED FW(0xc6835c3cu, E72_SCHED)	/* +2 = current task, 0x2f when idle */
#define STACK_GUARDS FW(0xc6672564u, E72_STACK_GUARDS)	/* per task: address of its stack guard word, must hold 0xaaaaaaaa (task switch c6658af4) */
#if FW_071
#include "e5_fw071003_check.h"
#endif
#if FW_E72
#include "e72_fw091004_check.h"
/* E72: every mapped fw 091.004 code address must hold the bytes of the fw 091.004 dump before e5rt
 * patches or calls anything; otherwise refuse to start (no firmware code has run yet) */
__attribute__((noinline)) static int e72_fw_check(const struct fw_check *c, unsigned n)
{
	unsigned bad = 0;
	for (unsigned i = 0; i < n; i++)
		if (memcmp((const void *)(uintptr_t)c[i].address, c[i].bytes, sizeof(c[i].bytes)) && bad++ < 4)
			fprintf(stderr, "unsupported firmware: %s at %08x differs from E72 fw 091.004\n", c[i].name, c[i].address);
	if (bad)
		fprintf(stderr, "unsupported firmware: %u of %u checks failed, not starting\n", bad, n);
	return bad != 0;
}
#endif
#if FW_071
/* fw 071.003: every derived code address must hold the bytes of your image (taken by the generator from the
 * same firmware) before e5rt patches or calls anything; otherwise refuse to start */
__attribute__((noinline)) static int fw071_check(void)
{
	unsigned bad = 0;
	for (unsigned i = 0; i < sizeof(fw071_code_checks) / sizeof(fw071_code_checks[0]); i++) {
		const struct fw071_check *c = &fw071_code_checks[i];
		if (memcmp((const void *)(uintptr_t)c->address, c->bytes, sizeof(c->bytes)) && bad++ < 8)
			fprintf(stderr, "unsupported firmware: %s at %08x differs from fw 071.003\n", c->name, c->address);
	}
	if (bad)
		fprintf(stderr, "unsupported firmware: %u checks failed, not starting\n", bad);
	return bad != 0;
}
#endif
static int stack_guard_broken(unsigned t)
{
	uint32_t g = ((const uint32_t *)(uintptr_t)STACK_GUARDS)[t];
	return g >= DATA && g + 4 <= DATA + DATA_SIZE && *(volatile uint32_t *)(uintptr_t)g != 0xaaaaaaaau;
}

static void region(uint32_t address, size_t length)
{
	void *p = mmap((void *)(uintptr_t)address, length, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (p != (void *)(uintptr_t)address) {	/* e72-linux: a kernel without the flag takes it as a hint */
		fprintf(stderr, "map %08x+%zx: %s\n", address, length, p == MAP_FAILED ? strerror(errno) : "placed elsewhere");
		exit(1);
	}
	e72rr_region(address, length);	/* e72-linux: the region table of the replay's observers (e72rr.h) */
}

/* ---- e72-linux: the firmware <-> C boundary, the same in every run (fw_entry.h) ---- */
#define FW_STR_(x) #x
#define FW_STR(x) FW_STR_(x)
#define FW_NEST 8	/* C -> firmware -> C hook -> firmware ...: levels with a save slot */
/* [0] firmware calls active, [1] the C lr while the slot is looked up; level d (1..FW_NEST) at
 * [16 * d]: r4-r11, sp, lr of the C caller, fn. A static area instead of pushes: a nested call can
 * come from C code that runs on a small firmware task stack. */
__attribute__((used)) uint32_t fw_entry_ctl[16 * (FW_NEST + 1)] __attribute__((aligned(8)));
__attribute__((used)) void (*fw_entry_observer)(uint32_t fn);	/* fw_entry.h */
__attribute__((used, noreturn)) void fw_entry_overflow(void)
{
	static const char text[] = "firmware entry: more than " FW_STR(FW_NEST) " nested calls\n";
	write(2, text, sizeof(text) - 1);
	e72rr_end(RR_END_EXIT, 125);
	_exit(125);
}
/* r0-r3 = a0-a3, [sp] = fn, more, n. The firmware must not see where the C caller's stack is
 * (phone ~cf000000, qemu ~407ff000; the scheduler stores the idle sp at c68366a4) nor what its
 * registers held: outermost call on FW_ENTRY_STACK, every call with r4-r12 = 0, NZCV clear and
 * lr = fw_entry_return. */
#if FW_E72
/* e72-linux: the exit of Symbian's modem interrupt wrapper (ROM 081.003, 8009d390..8009d46c) for a task
 * the snapshot caught preempted (main(): its E72_PREEMPT return pops into this instead of 8009d3e8).
 * The wrapper copied the 21-word IRQ stack frame onto the task (mode 0x1b) stack, pushed the SVC lr/sp/
 * cpsr and the task's lr, and called the preemption entry; its exit copies the frame back and returns
 * from the exception: pop {r0-r12}; skip one; ldm {r0-r3, r12, pc}^ with cpsr = the saved SPSR. Here,
 * at entry sp = the frame F (words; W = the IRQ stack frame, W0 = SPSR, W1..13 = r0..r12 of the
 * handler's push, W14 skipped, W15..20 = the task's r0-r3, r12, pc):
 *   F[0] = the task's lr, F[1..3] = SVC lr, sp, cpsr (dropped), F[4..13] = W11..W20, F[14..24] = W0..W10
 * so r4..r9 = F[19..24], r10 = F[4], r11 = F[5], r0..r3 = F[8..11], r12 = F[12], pc = F[13], flags and
 * the Thumb bit from F[14]; the task's sp = F + 25 words. Checked on rec/013: pc c6660490 (ARM, the
 * bx lr of c6660484), cpsr 6000001b, lr c63ddd63.
 * Only the condition flags are restored (user mode); the mode is the task mode the runtime runs in. */
__asm__(".text\n.balign 4\n.arm\n.global symbian_irq_exit\n.type symbian_irq_exit,%function\nsymbian_irq_exit:\n"
	"mov ip, sp\n"
	"ldr lr, [ip]\n"			/* F[0] */
	"ldr r0, [ip, #56]\n"			/* F[14] = SPSR */
	"ldr r1, [ip, #52]\n"			/* F[13] = pc */
	"tst r0, #0x20\n"
	"orrne r1, r1, #1\n"			/* Thumb */
	"str r1, [ip, #52]\n"
	"add r2, ip, #76\n"
	"ldm r2, {r4-r9}\n"			/* F[19..24] */
	"ldr r10, [ip, #16]\n"			/* F[4] */
	"ldr r11, [ip, #20]\n"			/* F[5] */
	"msr APSR_nzcvq, r0\n"			/* flags; nothing below sets them */
	"add sp, ip, #100\n"			/* F + 25 words */
	"add ip, ip, #32\n"
	"ldm ip, {r0, r1, r2, r3, ip, pc}\n"	/* F[8..13]: r0-r3, r12, pc (interworking) */
	".size symbian_irq_exit, .-symbian_irq_exit\n");
void symbian_irq_exit(void);
#endif
__asm__(".text\n.balign 4\n.arm\n.global fw_entry\n.type fw_entry,%function\nfw_entry:\n"
	"ldr r12, =fw_entry_ctl\n"
	"str lr, [r12, #4]\n"		/* park the C lr: the second scratch register */
	"ldr lr, [r12]\n"
	"cmp lr, #" FW_STR(FW_NEST) "\n"
	"bhs fw_entry_overflow\n"
	"add lr, lr, #1\n"
	"str lr, [r12]\n"
	"add r12, r12, lr, lsl #6\n"	/* this level's slot */
	"stmia r12, {r4-r11}\n"
	"str sp, [r12, #32]\n"
	"ldr r4, =fw_entry_ctl\n"
	"ldr r4, [r4, #4]\n"
	"str r4, [r12, #36]\n"
	"ldmia sp, {r4-r6}\n"		/* fn, more, n from the caller's stack */
	"str r4, [r12, #40]\n"		/* fn, for fw_entry_observer */
	"cmp lr, #1\n"
	"ldreq sp, =" FW_STR(FW_ENTRY_TOP) "\n"	/* outermost: the fixed entry stack; nested: stay */
	"sub sp, sp, r6, lsl #2\n"	/* more[0..n-1] as stack arguments, sp 8-byte aligned */
	"bic sp, sp, #7\n"
	"mov r7, #0\n"
	"1: cmp r7, r6\n"
	"ldrlo r8, [r5, r7, lsl #2]\n"
	"strlo r8, [sp, r7, lsl #2]\n"
	"addlo r7, r7, #1\n"
	"blo 1b\n"
	"mov lr, r4\n"
	"mov r4, #0\nmov r5, #0\nmov r6, #0\nmov r7, #0\nmov r8, #0\nmov r9, #0\nmov r10, #0\nmov r11, #0\nmov r12, #0\n"
	"msr cpsr_f, #0\n"
	"blx lr\n"			/* fn returns (bx lr / pop {pc}) in ARM state to: */
	"fw_entry_return:\n"
	"ldr r12, =fw_entry_ctl\n"
	"ldr r3, [r12]\n"
	"sub r2, r3, #1\n"
	"str r2, [r12]\n"
	"add r12, r12, r3, lsl #6\n"
	"ldr sp, [r12, #32]\n"
	"ldr lr, [r12, #36]\n"
	"ldr r1, [r12, #40]\n"
	"ldmia r12, {r4-r11}\n"
	"ldr r12, =fw_entry_observer\n"	/* e72-linux: the replay's observers (NULL: return at once) */
	"ldr r12, [r12]\n"
	"cmp r12, #0\n"
	"bxeq lr\n"
	"push {r0, lr}\n"		/* the result and the C lr; sp stays 8-byte aligned */
	"mov r0, r1\n"
	"blx r12\n"			/* observer(fn) on the C caller's stack */
	"pop {r0, lr}\n"
	"bx lr\n.ltorg\n");

/* firmware -> C hooks: one copy of hook_tpl per hook in HOOK_PAGE, entered in ARM state from the
 * redirect's "bx pc; ldr pc" with the firmware's r0-r3 and lr. Nothing goes on the firmware stack:
 * lr is parked in hook_ctl, the outermost hook switches to HOOK_STACK and keeps the firmware lr and
 * sp there; a hook the firmware calls inside another hook's firmware call is already on it.
 * hook_ctl: [0] hooks active, [1] firmware sp of the outermost (shown by failure()), [2] parked lr */
__attribute__((used)) uint32_t hook_ctl[4];
extern const uint32_t hook_tpl[], hook_tpl_r0[], hook_tpl_r1[], hook_tpl_fn[], hook_tpl_end[];
__asm__(".text\n.balign 4\n.arm\n.global hook_tpl, hook_tpl_r0, hook_tpl_r1, hook_tpl_fn, hook_tpl_end\nhook_tpl:\n"
	"ldr r12, 3f\n"
	"str lr, [r12, #8]\n"
	"ldr lr, [r12]\n"
	"add lr, lr, #1\n"
	"str lr, [r12]\n"
	"cmp lr, #1\n"
	"mov lr, sp\n"
	"streq lr, [r12, #4]\n"
	"ldreq sp, 2f\n"		/* outermost: the hook stack; nested: stay, 8-byte aligned */
	"bicne sp, sp, #7\n"
	"ldr r12, [r12, #8]\n"
	"push {r12, lr}\n"		/* firmware lr, the sp to go back to */
	"ldr r12, 1f\n"
	"blx r12\n"			/* the C hook with r0-r3 as the firmware passed them */
	"pop {r12, lr}\n"
	"mov sp, lr\n"
	"mov lr, r12\n"
	"ldr r12, 3f\n"
	"ldr r2, [r12]\n"
	"sub r2, r2, #1\n"
	"str r2, [r12]\n"
	"hook_tpl_r0: mov r0, r0\n"	/* mov r0, #0 for ISI_HOOK_VOID */
	"hook_tpl_r1: mov r1, #0\n"	/* nop for ISI_HOOK_R1 */
	"mov r2, #0\nmov r3, #0\nmov r12, #0\n"
	"msr cpsr_f, #0\n"
	"bx lr\n"
	"hook_tpl_fn: 1: .word 0\n"	/* the C hook, per copy */
	"2: .word " FW_STR(HOOK_TOP) "\n"
	"3: .word hook_ctl\n"
	"hook_tpl_end:\n");
static unsigned hook_n, hook_page_mapped;
unsigned int isi_hook_redirect(void *code, uintptr_t target, unsigned int flags)
{
	uint32_t size = (uintptr_t)hook_tpl_end - (uintptr_t)hook_tpl;
	if (!hook_page_mapped || hook_n >= 0x1000 / HOOK_SLOT || size > HOOK_SLOT) {
		fprintf(stderr, "hook veneer for %p: %s\n", code, hook_page_mapped ? "page full" : "no page yet");
		exit(1);
	}
	uint32_t *v = (uint32_t *)(uintptr_t)(HOOK_PAGE + hook_n++ * HOOK_SLOT);
	memcpy(v, hook_tpl, size);
	v[((uintptr_t)hook_tpl_fn - (uintptr_t)hook_tpl) / 4] = target;
	if (flags & ISI_HOOK_R1)
		v[((uintptr_t)hook_tpl_r1 - (uintptr_t)hook_tpl) / 4] = 0xe1a00000;	/* mov r0, r0 */
	if (flags & ISI_HOOK_VOID)
		v[((uintptr_t)hook_tpl_r0 - (uintptr_t)hook_tpl) / 4] = 0xe3a00000;	/* mov r0, #0 */
	__builtin___clear_cache((char *)v, (char *)v + size);
	return isi_thumb_redirect(code, (uintptr_t)v);
}
void fw_entry_init(void)
{
	/* e72-linux: no access below the entry stack (the probe page is under it) */
	if (mmap((void *)(uintptr_t)FW_ENTRY_GUARD, 0x1000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
		 -1, 0) != (void *)(uintptr_t)FW_ENTRY_GUARD) {
		fprintf(stderr, "map %08x (entry stack guard): %s\n", FW_ENTRY_GUARD, strerror(errno));
		exit(1);
	}
	region(FW_ENTRY_STACK, FW_ENTRY_TOP - FW_ENTRY_STACK);
	region(HOOK_STACK, HOOK_TOP - HOOK_STACK);
	if (mmap((void *)(uintptr_t)HOOK_PAGE, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)(uintptr_t)HOOK_PAGE) {
		fprintf(stderr, "map %08x (hook veneers): %s\n", HOOK_PAGE, strerror(errno));
		exit(1);
	}
	hook_page_mapped = 1;
}
void fw_entry_seal(void)
{
	if (mprotect((void *)(uintptr_t)HOOK_PAGE, 0x1000, PROT_READ | PROT_EXEC)) {
		perror("mprotect hook veneers");
		exit(1);
	}
}
void e72_pin_stack_guard(uint32_t value)
{
	extern uintptr_t __stack_chk_guard;
	uintptr_t page = (uintptr_t)&__stack_chk_guard & ~(uintptr_t)4095;
	const Elf32_Phdr *ph = (const Elf32_Phdr *)getauxval(AT_PHDR);
	int relro = 0;
	for (unsigned long i = 0, n = getauxval(AT_PHNUM); ph && i < n; i++)	/* as _dl_protect_relro: whole pages */
		if (ph[i].p_type == PT_GNU_RELRO && page >= (ph[i].p_vaddr & ~4095u) &&
		    page < ((ph[i].p_vaddr + ph[i].p_memsz) & ~4095u))
			relro = 1;
	if (relro && mprotect((void *)page, 4096, PROT_READ | PROT_WRITE)) {
		perror("stack guard");
		exit(1);
	}
	__stack_chk_guard = value;
	if (relro)
		mprotect((void *)page, 4096, PROT_READ);
}

static void image(const char *dir, const char *name, uint32_t address, size_t size)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) || (size_t)st.st_size != size) {
		fprintf(stderr, "image %s: missing or not %zu bytes\n", path, size);
		exit(1);
	}
	region(address, size);
	size_t off = 0;
	ssize_t n;
	while (off < size && (n = read(fd, (void *)(uintptr_t)(address + off), size - off)) > 0)
		off += n;
	close(fd);
	if (off != size) {
		fprintf(stderr, "image %s: short read\n", path);
		exit(1);
	}
}

/* part of a dump file at an offset (no mmap: the region is already mapped) */
static void fill(const char *dir, const char *name, off_t offset, uint32_t address, size_t size)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	int fd = open(path, O_RDONLY);
	if (fd < 0 || pread(fd, (void *)(uintptr_t)address, size, offset) != (ssize_t)size) {
		fprintf(stderr, "fill %s+%lx: failed\n", path, (long)offset);
		exit(1);
	}
	close(fd);
}

/* e72-linux: the firmware's assert, reset and MDI ring dump traps (trap() below, entered in ARM
 * state) come on a firmware task stack: 4-byte aligned, inside DATA, a few hundred bytes. Their
 * reports run on trap_stack instead: glibc's printf reads 64-bit arguments (the recorder's summary,
 * the replay's verdict in e72rr_end) from the wrong slots without the AAPCS 8-byte alignment and
 * takes ~10 KB for stderr, and frames under the firmware sp would overwrite the DATA the reset
 * report shows (task stack guards, the caller's buffers). The stub parks the firmware's r4-r7, sp
 * and lr in trap_regs, keeps r0-r3 (the handler's arguments) and jumps to the handler, which never
 * returns. sbif_invalid goes the same way (sbif_write is a callback on the SBIF task's stack). */
__attribute__((used)) uint32_t trap_regs[6];	/* r4-r7, sp, lr of the trapped code */
__attribute__((used)) uint64_t trap_stack[4096];	/* 32 KB */
#define TRAP_STUB(stub, handler) \
	".arm\n.type " #stub ",%function\n" #stub ":\n" \
	"ldr r12, =trap_regs\n" \
	"stmia r12, {r4-r7}\n" \
	"str sp, [r12, #16]\n" \
	"str lr, [r12, #20]\n" \
	"ldr sp, =trap_stack+32768\n" \
	"b " #handler "\n.ltorg\n"
void assert_entry(void), reset_entry(void), ring_panic_entry(void);
_Noreturn void sbif_invalid(const char *reason);
__asm__(".text\n.balign 4\n" TRAP_STUB(assert_entry, firmware_assert) TRAP_STUB(reset_entry, e5rt_firmware_reset)
	TRAP_STUB(ring_panic_entry, ring_panic) TRAP_STUB(sbif_invalid, sbif_report));

__attribute__((used, noreturn)) void firmware_assert(uint32_t expression, uint32_t file, uint32_t line)
{
	fprintf(stderr, "firmware assertion: expr=%08x file=%08x line=%u\n", expression, file, line);
	if (expression >= CODE && expression < CODE + CODE_SIZE && file >= CODE && file < CODE + CODE_SIZE)
		fprintf(stderr, "%.192s: %u: %.192s\n", (char *)(uintptr_t)file, line, (char *)(uintptr_t)expression);
	e72rr_end(RR_END_EXIT, 120);
	_exit(120);
}

/* reset(reason): the caller is the firmware lr, r4-r7 what it was working on (trap_regs) */
__attribute__((used, noreturn)) void e5rt_firmware_reset(uint32_t reason)
{
	fprintf(stderr, "firmware reset requested: %08x (called from %08x)\n", reason, trap_regs[5]);
	if (reason == 6)	/* task switch c6658af4: a task stack guard lost its 0xaaaaaaaa canary */
		for (unsigned t = 0; t < 48; t++) {
			if (stack_guard_broken(t)) {
				uint32_t g = ((const uint32_t *)(uintptr_t)STACK_GUARDS)[t];
				fprintf(stderr, "task %u (0x%02x) stack guard %08x overwritten; deepest frames (code-like words above the guard):\n", t, t, g);
				/* leftovers of the deepest frames: firmware return addresses (thumb, c63..c66 / c60f patch
				   window) and e5rt's own text (our hooks), offset from the guard */
				for (unsigned i = 0; i < 96 && g + 4 * i + 4 <= DATA + DATA_SIZE; i++) {
					uint32_t v = ((const uint32_t *)(uintptr_t)g)[i];
					extern char __executable_start[], etext[];
					int fw = (v >= 0xc6300000 && v < FW(0xc66ae000, E72_CODE_END)) || (v >= 0xc60f0000 && v < 0xc60f1000);
					int ours = v >= (uintptr_t)__executable_start && v < (uintptr_t)etext;
					if (fw || ours || i < 4)
						fprintf(stderr, "  +%03x %08x%s\n", 4 * i, v, ours ? " (e5rt)" : "");
				}
			}
		}
	for (unsigned r = 0; r < 4; r++) {	/* what the caller was working on (e.g. the parsed message) */
		uint32_t v = trap_regs[r];
		fprintf(stderr, "r%u=%08x", r + 4, v);
		if (v >= DATA + 16 && v + 112 <= DATA + DATA_SIZE)
			for (unsigned i = 0; i < 112; i++)
				fprintf(stderr, "%s%02x", i % 16 ? " " : "\n  ", ((unsigned char *)(uintptr_t)(v - 16))[i]);
		fprintf(stderr, "\n");
	}
	e72rr_end(RR_END_EXIT, 121);
	_exit(121);
}

__attribute__((used, noreturn)) void ring_panic(uint32_t text)
{
	volatile uint32_t *ap = (void *)(uintptr_t)0xc601bce0u, *dsp = (void *)(uintptr_t)0xc601bdf0u;
	fprintf(stderr, "MDI ring panic from %08lx: %.80s (ap hdr %08x, dsp hdr %08x)\n",
		(unsigned long)trap_regs[5], (char *)(uintptr_t)text, ap[0], dsp[0]);
	e72rr_end(RR_END_EXIT, 123);
	_exit(123);
}

static void thumb16(uint32_t address, uint16_t value) { memcpy((void *)(uintptr_t)address, &value, 2); }
static void word(uint32_t address, uint32_t value) { memcpy((void *)(uintptr_t)address, &value, 4); }

/* thumb "ldr r3,[pc,#0]; bx r3" + handler word: the site must be 4-byte aligned */
static void trap(uint32_t site, void (*handler)())
{
	thumb16(site, 0x4b00);
	thumb16(site + 2, 0x4718);
	word(site + 4, (uint32_t)(uintptr_t)handler);
}

/* E5RT_MSG_TRACE=1: firmware inter-task messages (send to task c63bdbe4), armed by the first host
 * frame to GPDS (0x31). Per message: destination task, current task and the first 10 bytes (the
 * Phonet-like header). The hook keeps to a few words of stack (firmware task stacks are small);
 * printing happens in the serve loop. Trampoline = the 8 original bytes + jump back to the bl. */
#define FW_SEND_TASK FW(0xc63bdbe4u, E72_FW_SEND_TASK)
static int msg_trace, msg_armed;
static int hs_trace;	/* E5RT_HS_TRACE, below */
static uint32_t hs_d8_ms;
static unsigned dch_d8, dch_e8, dch_e8_tb, dch_ul61;	/* armed: d8 slot reports, e8 indications (with a TB field not ff), uplink 61 naming a buffer */
static struct { uint32_t ms; uint8_t to, from, n, head[64]; } msgs[2048];
static unsigned msgs_l1;	/* L1 transport-block messages captured at 64 bytes (first 400) */
static unsigned msgs_head, msgs_tail, msgs_printed, msgs_dropped;
/* e72-linux: both called straight from the hook, not through fw_enter: the hook is an observer
 * that runs on the firmware task stack (its frame there already depends on E5RT_MSG_TRACE, which
 * must be the same in record and replay), and fw_enter's stack arguments would deepen that frame */
static uint32_t (*send_task_original)(uint32_t, uint32_t);
static uint32_t (*const current_task)(void) = (void *)(uintptr_t)FW(0xc63bdbc9u, E72_FW_CURRENT_TASK);
static uint64_t monotonic_ms(void);
/* e72-linux: the time stamp of the hook and of probe_c, taken once per serve iteration: no
 * clock_gettime on a firmware stack (its frame there would differ between the phone and a replay) */
static uint32_t log_ms;
static uint32_t send_task_hook(uint32_t task, uint32_t message)
{
	if (msg_armed) {
		if (message >= DATA && message + 30 <= DATA + DATA_SIZE && ((const uint8_t *)(uintptr_t)message)[3] == 0xed) {
			const uint8_t *m = (const uint8_t *)(uintptr_t)message;
			if (m[9] == 0xd8)
				dch_d8++;
			else if (m[9] == 0xe8) {
				dch_e8++;
				if ((m[24] & m[25] & m[26] & m[27]) != 0xff)
					dch_e8_tb++;
			} else if (m[9] == 0x61 && m[7] == 0x3b && (m[26] | m[27] | m[28] | m[29]))
				dch_ul61++;
		}
		if (hs_trace && !hs_d8_ms && message >= DATA && message + 10 <= DATA + DATA_SIZE &&
		    ((const uint8_t *)(uintptr_t)message)[3] == 0xed && ((const uint8_t *)(uintptr_t)message)[9] == 0xd8)
			hs_d8_ms = log_ms;	/* first CELL_DCH slot report */
		if (msgs_head - msgs_tail < 2048) {
			typeof(msgs[0]) *r = &msgs[msgs_head % 2048];
			r->ms = log_ms;
			r->to = task;
			r->from = current_task();
			r->n = message >= DATA && message + 64 <= DATA + DATA_SIZE ? 10 : 0;
			r->head[0] = r->head[3] = r->head[9] = 0;
			if (r->n) {
				memcpy(r->head, (void *)(uintptr_t)message, 64);
				if (r->head[3] == 0x31 || r->head[3] == 0xc3)	/* GPDS: 24 bytes (no identities) */
					r->n = 24;
				/* DSP link transport-block indications d8/e8 and the uplink 61: 64 bytes, to find
				   DSP buffer addresses the copied-buffer driver mode does not refresh */
				else if (r->head[3] == 0xed && (r->head[9] == 0xd8 || r->head[9] == 0xe8 || r->head[9] == 0x61) && msgs_l1 < 400) {
					msgs_l1++;
					r->n = 64;
				}
			}
			msgs_head++;
		} else
			msgs_dropped++;
	}
	return send_task_original(task, message);
}
static void msg_trace_install(void)
{
	const unsigned char entry[] = {0xf0, 0xb5, 0x85, 0xb0, 0x04, 0x46, 0x0d, 0x46};
	if (memcmp((void *)(uintptr_t)FW_SEND_TASK, entry, sizeof(entry))) {
		fprintf(stderr, "message trace: unexpected send-to-task entry, not installed\n");
		return;
	}
	/* e72-linux: a fixed page, not mmap(NULL): send_task_hook tail-calls the trampoline, so the
	   firmware body starts with its address in r3 (the phone and qemu place mmap(NULL) apart) */
	unsigned char *t = mmap((void *)(uintptr_t)MSG_TRACE_PAGE, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (t != (void *)(uintptr_t)MSG_TRACE_PAGE) {
		fprintf(stderr, "message trace: page %08x: %s\n", MSG_TRACE_PAGE, t == MAP_FAILED ? strerror(errno) : "placed elsewhere");
		if (t != MAP_FAILED)
			munmap(t, 4096);
		return;
	}
	memcpy(t, entry, 8);
	const uint16_t back[] = {0x4f00, 0x4738};	/* ldr r7,[pc,#0]; bx r7 */
	memcpy(t + 8, back, 4);
	uint32_t resume = (FW_SEND_TASK + 8) | 1;
	memcpy(t + 12, &resume, 4);
	__builtin___clear_cache((char *)t, (char *)t + 16);
	send_task_original = (void *)((uintptr_t)t | 1);
	trap(FW_SEND_TASK, (void (*)())send_task_hook);
	msg_trace = getenv("E5RT_MSG_TRACE") && !strcmp(getenv("E5RT_MSG_TRACE"), "data") ? 2 : 1;
	fprintf(stderr, "message trace installed (armed by the first %s)\n", msg_trace == 2 ? "uplink user-data frame" : "GPDS request");
}
/* E5RT_PERIPH_WATCH=1: writes to the peripheral pages e5rt only fakes as RAM (SRAM/MDI, crypto,
 * timers, doorbells/semaphores, INTC), armed with the message trace (E5RT_MSG_TRACE=data: first
 * uplink packet). A register the CELL_DCH setup writes there never reaches the hardware. */
static const struct { uint32_t base, size; } periph[] = {
	{0xc6018000u, 0x4000}, {0xc6024000u, 0x2000}, {0xc6033000u, 0x1000}, {0xc6040000u, 0x1000}, {0xc6060000u, 0x1000},
};
static uint32_t *periph_shadow[5];
static uint16_t *periph_count[5];
static unsigned periph_lines, periph_watch;
static uint64_t periph_summary;
static void periph_init(void)
{
	for (unsigned i = 0; i < 5; i++) {
		periph_shadow[i] = malloc(periph[i].size);
		periph_count[i] = calloc(periph[i].size / 4, 2);
		memcpy(periph_shadow[i], (void *)(uintptr_t)periph[i].base, periph[i].size);
	}
	periph_watch = 1;
}
static uint64_t monotonic_ms(void);
static void periph_check(int armed)
{
	for (unsigned i = 0; i < 5; i++) {
		const uint32_t *now = (const uint32_t *)(uintptr_t)periph[i].base;
		for (unsigned w = 0; w < periph[i].size / 4; w++) {
			if (now[w] == periph_shadow[i][w])
				continue;
			uint32_t a = periph[i].base + 4 * w, old = periph_shadow[i][w];
			periph_shadow[i][w] = now[w];
			if ((a >= 0xc601bce0u && a < 0xc601bf00u) || a == 0xc603334cu || a == 0xc6033350u)
				continue;	/* MDI rings and the emulated counters: e5rt's own */
			if (!armed)
				continue;
			if (periph_count[i][w] < 0xffff)
				periph_count[i][w]++;
			if (periph_count[i][w] <= 20 && periph_lines < 5000) {
				periph_lines++;
				printf("periph %u %08x %08x -> %08x\n", (uint32_t)monotonic_ms(), a, old, now[w]);
			}
		}
	}
	if (armed && monotonic_ms() >= periph_summary) {
		periph_summary = monotonic_ms() + 10000;
		printf("periph summary %u:", (uint32_t)monotonic_ms());
		for (unsigned i = 0; i < 5; i++)
			for (unsigned w = 0; w < periph[i].size / 4; w++)
				if (periph_count[i][w])
					printf(" %08x=%u", periph[i].base + 4 * w, periph_count[i][w]);
		printf("\n");
	}
}
/* CELL_DCH downlink blocks: the d8 slot report of every 4th frame (40 ms TTI) carries a decoded
 * transport block inline: 00 18 00 01 <bits> 00 10 <seq> ff ff ff ff <bytes> <data> (xg32: 148-bit
 * signalling blocks, RLC AM on SRB2 with polls the network repeats). Printed for the whole run as
 * "dltb" lines (the full message trace stops at 6000), first 24 data bytes. */
static int inv_log_on;	/* E5RT_INV_LOG=1: inv / dltb / ultb lines (heavy at HSDPA rates) */
static unsigned dl_tbs, dl_tb_lines;
static void dl_tb_line(const uint8_t *h, uint32_t ms)
{
	for (unsigned i = 10; i + 16 <= 64; i += 2) {
		if (h[i] || h[i + 1] != 0x18 || h[i + 2] || h[i + 3] != 0x01)
			continue;
		unsigned bits = h[i + 4] << 8 | h[i + 5], bytes = h[i + 14] << 8 | h[i + 15];
		if (!bits)
			return;
		dl_tbs++;
		if (!inv_log_on || dl_tb_lines++ >= 4000)
			return;
		printf("dltb %u bits %u bytes %u:", ms, bits, bytes);
		for (unsigned j = i + 16; j < 64 && j < i + 16 + bytes && j < i + 40; j++)
			printf(" %02x", h[j]);
		printf("\n");
		return;
	}
}

/* E5RT_PROBES=<file> (e72-linux): function-entry probes, from tools/isasw/probes.py. Each line:
 * <va> <n> <16 hex bytes> <relocs l:off:literal,b:off:target|-> <module>. The entry's n (12 or 14)
 * bytes are moved into a Thumb trampoline after the firmware code (pc loads turned into loads of
 * the trampoline's own literals, bl re-encoded) and replaced by a register-preserving jump to an ARM
 * stub: push {r0-r3,r12,lr}; probe_c(id, regs); pop; continue in the trampoline. Records (time,
 * function, r0-r3, lr) go into a ring, printed by the serve loop while the message trace is armed. */
#define PROBE_MAX 512
#define PROBE_PAGE 0xc66c0000u	/* free, within bl range of all firmware code */
#define PROBE_SLOT 128u
static struct { uint32_t va, hits, logged, tramp; char mod[24]; } probes[PROBE_MAX];
static unsigned probe_n;
static struct { uint32_t ms, id, r[4], lr; } probe_ring[4096];
static volatile unsigned probe_head, probe_tail, probe_dropped;
static unsigned probe_printed;
/* the stub keeps the firmware stack untouched (task 0x2f has 0x68 bytes; a C frame there broke a
 * stack: pc 8009d3e8 from a stale frame, phone 2026-12-04, as upstream's xg36): registers go to a
 * static area, probe_c runs on a private stack. The firmware runs single-threaded here. */
static uint32_t probe_save[8];
static uint32_t probe_stack_mem[2048] __attribute__((aligned(8)));
__attribute__((used)) uint32_t probe_c(uint32_t id, const uint32_t *regs)
{
	if (id < probe_n) {
		probes[id].hits++;
		if (msg_armed && probes[id].logged < 300 && probe_head - probe_tail < 4096) {
			probes[id].logged++;
			typeof(probe_ring[0]) *r = &probe_ring[probe_head % 4096];
			r->ms = log_ms;
			r->id = id;
			r->r[0] = regs[0]; r->r[1] = regs[1]; r->r[2] = regs[2]; r->r[3] = regs[3];
			r->lr = regs[5];
			probe_head++;
		} else if (msg_armed && probes[id].logged < 300)
			probe_dropped++;
		return probes[id].tramp | 1;
	}
	return 0;
}
static void probe_flush(void)
{
	while (probe_tail != probe_head) {
		typeof(probe_ring[0]) *r = &probe_ring[probe_tail++ % 4096];
		if (probe_printed++ >= 40000)
			continue;
		printf("probe %u %08x %s r0=%08x r1=%08x r2=%08x r3=%08x lr=%08x\n", r->ms, probes[r->id].va,
		       probes[r->id].mod, r->r[0], r->r[1], r->r[2], r->r[3], r->lr);
	}
}
static void probe_counts(void)
{
	static uint32_t last[PROBE_MAX];
	printf("probecounts:");
	for (unsigned i = 0; i < probe_n; i++)
		if (probes[i].hits != last[i]) {
			printf(" %08x+%u", probes[i].va, probes[i].hits - last[i]);
			last[i] = probes[i].hits;
		}
	printf("\n");
}
static uint16_t probe_bl_hi(int32_t off) { return 0xf000 | ((off >> 12) & 0x7ff); }
static uint16_t probe_bl_lo(int32_t off) { return 0xf800 | ((off >> 1) & 0x7ff); }
static void probes_install(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		perror(path);
		return;
	}
	uint8_t *page = mmap((void *)(uintptr_t)PROBE_PAGE, PROBE_MAX * PROBE_SLOT, PROT_READ | PROT_WRITE | PROT_EXEC,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (page == MAP_FAILED) {
		perror("probe page");
		fclose(f);
		return;
	}
	char line[256];
	unsigned skipped = 0;
	while (fgets(line, sizeof(line), f) && probe_n < PROBE_MAX) {
		uint32_t va, n;
		char hex[40], rel[64], mod[24];
		if (line[0] == '#' || sscanf(line, "%x %u %39s %63s %23s", &va, &n, hex, rel, mod) != 5)
			continue;
		uint8_t want[16];
		for (unsigned i = 0; i < 16; i++)
			sscanf(hex + 2 * i, "%2hhx", &want[i]);
		if ((n != 12 && n != 14) || va < CODE || va + 16 > CODE + CODE_SIZE || memcmp((void *)(uintptr_t)va, want, n)) {
			skipped++;
			continue;
		}
		unsigned id = probe_n;
		uint8_t *slot = page + id * PROBE_SLOT;
		uint32_t stub = (uint32_t)(uintptr_t)slot;
		/* ARM stub: firmware registers to probe_save (r0-r3, sp, lr), private stack, probe_c,
		   restore, continue in the trampoline (address left in probe_save[6]) */
		uint32_t *a = (uint32_t *)slot;
		a[0] = 0xe59fc028;	/* ldr r12, [pc, #40] = probe_save */
		a[1] = 0xe88c600f;	/* stmia r12, {r0-r3, sp, lr} */
		a[2] = 0xe59fd024;	/* ldr sp, [pc, #36] = private stack top */
		a[3] = 0xe59f0024;	/* ldr r0, [pc, #36] = id */
		a[4] = 0xe1a0100c;	/* mov r1, r12 */
		a[5] = 0xe59f2020;	/* ldr r2, [pc, #32] = probe_c */
		a[6] = 0xe12fff32;	/* blx r2 */
		a[7] = 0xe59fc00c;	/* ldr r12, [pc, #12] = probe_save */
		a[8] = 0xe58c0018;	/* str r0, [r12, #24] */
		a[9] = 0xe89c600f;	/* ldmia r12, {r0-r3, sp, lr} */
		a[10] = 0xe59cc018;	/* ldr r12, [r12, #24] */
		a[11] = 0xe12fff1c;	/* bx r12 */
		a[12] = (uint32_t)(uintptr_t)probe_save;
		a[13] = (uint32_t)(uintptr_t)(probe_stack_mem + 2048);
		a[14] = id;
		a[15] = (uint32_t)(uintptr_t)probe_c;
		/* Thumb trampoline: the moved instructions, then back to va + n */
		uint8_t *t = slot + 64;
		memcpy(t, (void *)(uintptr_t)va, n);
		uint32_t lit = (uint32_t)(uintptr_t)t + n + 16;	/* literals after the jump back */
		lit = (lit + 3) & ~3u;
		unsigned nlit = 0;
		int bad = 0;
		for (char *r = rel; *r && *r != '-';) {
			char kind;
			uint32_t off, val;
			if (sscanf(r, "%c:%x:%x", &kind, &off, &val) != 3) { bad = 1; break; }
			uint32_t at = (uint32_t)(uintptr_t)t + off;
			if (kind == 'l') {
				uint16_t ins = *(uint16_t *)(uintptr_t)at;
				uint32_t slotlit = lit + 4 * nlit++;
				memcpy((void *)(uintptr_t)slotlit, &val, 4);
				uint32_t base = (at + 4) & ~3u;
				uint32_t imm = (slotlit - base) / 4;
				if (slotlit < base || imm > 255) { bad = 1; break; }
				*(uint16_t *)(uintptr_t)at = (uint16_t)((ins & 0xff00) | imm);
			} else if (kind == 'b') {
				int32_t d = (int32_t)(val - (at + 4));
				if (d < -0x400000 || d >= 0x400000) { bad = 1; break; }
				*(uint16_t *)(uintptr_t)at = probe_bl_hi(d);
				*(uint16_t *)(uintptr_t)(at + 2) = probe_bl_lo(d);
			} else { bad = 1; break; }
			char *c = strchr(r, ',');
			if (!c)
				break;
			r = c + 1;
		}
		if (bad) {
			skipped++;
			continue;
		}
		isi_thumb_redirect(t + n, (va + n) | 1);
		__builtin___clear_cache((char *)slot, (char *)slot + PROBE_SLOT);
		probes[id].va = va;
		probes[id].tramp = (uint32_t)(uintptr_t)t;
		snprintf(probes[id].mod, sizeof(probes[id].mod), "%s", mod);
		probe_n++;
		unsigned used = isi_thumb_redirect((void *)(uintptr_t)va, stub);
		if (used != n)
			fprintf(stderr, "probe %08x: redirect used %u bytes, moved %u\n", va, used, n);
		__builtin___clear_cache((char *)(uintptr_t)va, (char *)(uintptr_t)va + 16);
	}
	fclose(f);
	fprintf(stderr, "probes installed: %u (skipped %u)\n", probe_n, skipped);
}
static void msg_trace_flush(void)
{
	while (msgs_tail != msgs_head) {
		typeof(msgs[0]) *r = &msgs[msgs_tail++ % 2048];
		if (r->head[3] == 0xed && r->head[9] == 0xd8 && r->head[0] == 0x12)
			dl_tb_line(r->head, r->ms);
		if (msgs_printed++ >= 40000)	/* e72-linux: long GPRS sessions (was 6000) */
			continue;
		printf("msg %u %02x<%02x:", r->ms, r->to, r->from);
		for (unsigned i = 0; i < r->n; i++)
			printf(" %02x", r->head[i]);
		printf("\n");
	}
}

/* E5RT_HS_TRACE=1 (with E5RT_MSG_TRACE=data): what the firmware shares with the DSP outside MDI
 * descriptor payloads, to compare a CELL_DCH setup with HSDPA on and off.
 * - The 5 Symbian cache services (host slots 0x58..0x68, bse_sisa.c sos_dispatcher: CleanDCache,
 *   InvalidateICache, InvalidateDCache, CleanDCacheArea, CleanInvalidateDCacheArea) are bx-lr stubs:
 *   here they count and log their arguments (an area the firmware cleans is one the DSP will read).
 * - tx descriptor type 06 payloads (first 64 bytes).
 * - Snapshots (fork: copy-on-write view of e5rt's private copies + the real memory read at once):
 *   private ISASW data / DSP window and the real ones (pa FW(0x1fd50000, E72_DATA_PA) via /dev/mem, pa 0x10140000 via
 *   the mdi mmap, read-only) at arming, 1 s and 3 s after the first CELL_DCH slot report (d8)
 *   or 20 s after arming without one. Files in E5RT_HS_DIR (default /tmp/hs). */
static volatile sig_atomic_t hs_stop;	/* SIGTERM: leave the serve loop, print the summary */
static void hs_term(int sig) { (void)sig; hs_stop = 1; }
/* e72-linux: SIGTERM is the clean stop, its handler on the altstack (it can come while firmware runs
 * on a task stack in DATA; task 0x2f has 0x68 bytes, a frame would land under the firmware sp). A
 * recording stops the same way on SIGINT, SIGHUP and SIGQUIT (the ring flushed, END written:
 * e72rr.h); without E5RT_REC and in a replay those keep their default action. */
static void stop_signals(void (*handler)(int))
{
	struct sigaction st = {.sa_handler = handler, .sa_flags = SA_ONSTACK};
	sigaction(SIGTERM, &st, NULL);
	if (e72rr_mode == E72RR_RECORD) {
		sigaction(SIGINT, &st, NULL);
		sigaction(SIGHUP, &st, NULL);
		sigaction(SIGQUIT, &st, NULL);
	}
}
static const char *hs_dir = "/tmp/hs";
static uint32_t hs_arm_ms, hs_done;	/* hs_done bits: 1 base, 2 dch1, 4 dch3, 8 no-d8 */
static struct { uint32_t ms, a, b, c; uint8_t op; } hs_ops[1024];
static unsigned hs_head, hs_tail, hs_dropped, hs_printed, hs_txp;
static unsigned hs_count[5];
static const char *const hs_name[5] = {"CleanDCache", "InvalidateICache", "InvalidateDCache", "CleanDCacheArea", "CleanInvalidateDCacheArea"};
static void hs_record(uint8_t op, uint32_t a, uint32_t b, uint32_t c)
{
	hs_count[op]++;
	if (hs_head - hs_tail < 1024) {
		typeof(hs_ops[0]) *r = &hs_ops[hs_head++ % 1024];
		r->ms = (uint32_t)monotonic_ms();
		r->op = op; r->a = a; r->b = b; r->c = c;
	} else
		hs_dropped++;
}
/* entered by "ldr r3,[pc,#0]; bx r3" (r0..r2 = the caller's arguments). The bx-lr stubs changed
 * nothing, so the veneers keep every register and the flags and record on a private 8 KB stack
 * (28 bytes of the firmware task stack; first phone run of a plain C hook died, xg26). */
__attribute__((used)) void hs_record_c(uint32_t op, uint32_t a, uint32_t b, uint32_t c) { hs_record(op, a, b, c); }
__attribute__((used)) char hs_stack[8192] __attribute__((aligned(8)));
#define HS_VENEER(n) \
	".arm\n.type hs_v" #n ",%function\nhs_v" #n ":\n" \
	"push {r0-r2, r4, r5, r12, lr}\n" \
	"mrs r5, cpsr\n" \
	"mov r4, sp\n" \
	"ldr sp, =hs_stack+8192\n" \
	"mov r3, r2\nmov r2, r1\nmov r1, r0\nmov r0, #" #n "\n" \
	"bl hs_record_c\n" \
	"mov sp, r4\n" \
	"msr cpsr_f, r5\n" \
	"pop {r0-r2, r4, r5, r12, lr}\n" \
	"bx lr\n.ltorg\n"
__asm__(".text\n.balign 4\n" HS_VENEER(0) HS_VENEER(1) HS_VENEER(2) HS_VENEER(3) HS_VENEER(4));
void hs_v0(void), hs_v1(void), hs_v2(void), hs_v3(void), hs_v4(void);
static void hs_install(void)
{
	static const uint32_t site[5] = {FW(0xc63ec10c, E72_HOST_SVC_58), FW(0xc63ec13e, E72_HOST_SVC_5C), FW(0xc63ec17c, E72_HOST_SVC_60), FW(0xc63ec1ba, E72_HOST_SVC_64), FW(0xc63ec1f8, E72_HOST_SVC_68)};
	static void (*const hook[5])(void) = {hs_v0, hs_v1, hs_v2, hs_v3, hs_v4};
	for (unsigned i = 0; i < 5; i++) {	/* patches() wrote bx lr over the push: check it + the next insn */
		const unsigned char *s = (const unsigned char *)(uintptr_t)site[i];
		if (s[0] != 0x70 || s[1] != 0x47 || s[3] != (i ? 0x46 : 0x4c)) {
			fprintf(stderr, "hs trace: unexpected cache wrapper at %08x, not installed\n", site[i]);
			return;
		}
	}
	for (unsigned i = 0; i < 5; i++) {
		uint32_t s = site[i];
		if (s & 2) {
			thumb16(s, 0x46c0);	/* nop, then the trap on the next word */
			s += 2;
		}
		trap(s, hook[i]);
	}
	hs_trace = 1;
	if (getenv("E5RT_HS_DIR"))
		hs_dir = getenv("E5RT_HS_DIR");
	mkdir(hs_dir, 0700);
	signal(SIGCHLD, SIG_IGN);
	stop_signals(hs_term);	/* e72-linux: as in main */
	fprintf(stderr, "hs trace installed (cache services, tx 06 payloads, snapshots in %s)\n", hs_dir);
}
static void hs_file(const char *tag, const char *what, const void *p, size_t size)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/%s-%s.bin", hs_dir, tag, what);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	for (size_t done = 0; done < size;) {
		ssize_t n = write(fd, (const char *)p + done, size - done);
		if (n <= 0)
			break;
		done += n;
	}
	close(fd);
}
/* real memory, read only inside the snapshot child: a mapping of the DSP window kept for the whole
 * run (os24/os25, like E5RT_DSP_DIRECT in xg19) killed the DSP within a second with HSDPA on
 * (tag-0 type 16 buffer 1600b039 at dsp 0x140000, then silence, reset 9; xg27 x2). pa != 0: an
 * uncached /dev/mem mapping (below Linux RAM), else / on failure the e5mem debugfs blob at off. */
static void hs_real(const char *tag, const char *what, const char *blob, size_t off, size_t size, uint32_t pa)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/%s-%s.bin", hs_dir, tag, what);
	if (pa) {
		int fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
		void *p = fd < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ, MAP_SHARED, fd, pa);
		if (fd >= 0)
			close(fd);
		if (p != MAP_FAILED) {
			hs_file(tag, what, p, size);
			munmap(p, size);
			return;
		}
	}
	static char buf[65536];
	snprintf(buf, sizeof(buf), FWL("/sys/kernel/debug/e5mem/%s", "/sys/kernel/debug/e72mem/%s"), blob);
	int in = open(buf, O_RDONLY), out = in < 0 ? -1 : open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (in >= 0 && off && lseek(in, off, SEEK_SET) != (off_t)off) {
		close(in);
		in = -1;
	}
	for (size_t done = 0; in >= 0 && out >= 0 && done < size;) {
		ssize_t n = read(in, buf, size - done < sizeof(buf) ? size - done : sizeof(buf));
		if (n <= 0 || write(out, buf, n) != n)
			break;
		done += n;
	}
	if (in >= 0)
		close(in);
	if (out >= 0)
		close(out);
}
static void hs_snapshot(const char *tag)
{
	printf("hs snapshot %s at %u ms (d8 %u, armed %u)\n", tag, (uint32_t)monotonic_ms(), hs_d8_ms, hs_arm_ms);
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {	/* child: private copies frozen at the fork, real memory read now */
		alarm(0);
		hs_file(tag, "priv-ap", (const void *)(uintptr_t)DATA, DATA_SIZE);
		hs_file(tag, "priv-dsp", (const void *)(uintptr_t)DSP_BUF, 0x80000);
		if (!e72rr_replaying()) {	/* e72-linux: a replay has no real memory */
			hs_real(tag, "real-ap", FWL("1fd50000", "17d50000"), 0, DATA_SIZE, 0);	/* /dev/mem refuses it: e5mem */
			hs_real(tag, "real-dsp", "10000000", 0x140000, 0x80000, 0);	/* e5mem too: no new mapping of the DSP window (its kernel alias already existed in the good xg28) */
		}
		_exit(0);
	}
	if (pid < 0)
		perror("hs snapshot fork");
}
static void hs_service(int armed)
{
	uint32_t now = (uint32_t)monotonic_ms();
	if (armed && !(hs_done & 1)) {
		hs_done |= 1;
		hs_arm_ms = now;
		hs_snapshot("base");
	}
	if (hs_d8_ms && !(hs_done & 2) && now >= hs_d8_ms + 1000) {
		hs_done |= 2;
		hs_snapshot("dch1");
	}
	if (hs_d8_ms && !(hs_done & 4) && now >= hs_d8_ms + 3000) {
		hs_done |= 4;
		hs_snapshot("dch3");
	}
	if (hs_arm_ms && !hs_d8_ms && !(hs_done & 8) && now >= hs_arm_ms + 20000) {
		hs_done |= 8;
		hs_snapshot("nod8");
	}
	while (hs_tail != hs_head) {
		typeof(hs_ops[0]) *r = &hs_ops[hs_tail++ % 1024];
		if (hs_printed++ < 4000)
			printf("cache %u %s %08x %08x %08x\n", r->ms, hs_name[r->op], r->a, r->b, r->c);
	}
}
static void hs_summary(void)
{
	printf("cache services:");
	for (unsigned i = 0; i < 5; i++)
		printf(" %s=%u", hs_name[i], hs_count[i]);
	printf(" (dropped %u, printed %u, tx06 payloads %u)\n", hs_dropped, hs_printed, hs_txp);
}

/* upstream prepare.py's code patches, at the E5 addresses (core-map.md) */
static void patches(void)
{
	static const uint32_t bx_lr[] = {
		FW(0xc63d83cc, E72_CRIT_EXIT), FW(0xc63d83da, E72_CRIT_ENTER),		/* critical section enter/exit: INTC writes */
#ifndef E72_FW091004
		FW(0xc63b9d16, E72_C6033340_HELPER),			/* c6033340 timer helper */
#endif
		/* e72-linux: not on the E72. As bx lr it froze the firmware's 32 kHz sum at the Symbian value, so
		   the ms clock c63c19c8 stood still: the GPRS MAC timer list of task 6 re-armed T3192 (OS id 0x47)
		   every 540 ms for ever and the phone never went back to packet idle after a downlink TBF.
		   sim_runtime.c counter() goes on from the Symbian count (E72_CLK32_LAST) */
		FW(0xc6658dcc, E72_DSP_INVALIDATE),			/* veneer */
		FW(0xc63ec10c, E72_HOST_SVC_58), FW(0xc63ec13e, E72_HOST_SVC_5C), FW(0xc63ec17c, E72_HOST_SVC_60), FW(0xc63ec1ba, E72_HOST_SVC_64), FW(0xc63ec1f8, E72_HOST_SVC_68),
	};
	for (unsigned i = 0; i < sizeof(bx_lr) / sizeof(bx_lr[0]); i++)
		thumb16(bx_lr[i], 0x4770);
	thumb16(FW(0xc63ec494, E72_HOST_SVC_MOVS0), 0x2000);	/* movs r0,#0; bx lr */
	thumb16(FW(0xc63ec496, (E72_HOST_SVC_MOVS0+2u)), 0x4770);
	/* E6 had INTC wrappers, the E5 inlines them: NOP the two bl's */
	thumb16(FW(0xc63b9bba, E72_INTC_NOP_1), 0x46c0); thumb16(FW(0xc63b9bbc, (E72_INTC_NOP_1+2u)), 0x46c0);
	thumb16(FW(0xc63b9cfa, E72_INTC_NOP_2), 0x46c0); thumb16(FW(0xc63b9cfc, (E72_INTC_NOP_2+2u)), 0x46c0);
	word(FW(0xc6658ce4, E72_GET_CPSR), 0xe3a00013);	/* get CPSR -> SVC mode */
	word(FW(0xc6658ce8, (E72_GET_CPSR+4u)), 0xe12fff1e);
	word(FW(0xc6658da4, E72_CACHE_BARRIER), 0xe12fff1e);	/* cache barrier -> bx lr */
	trap(FW_ASSERT, assert_entry);	/* e72-linux: the handlers on trap_stack */
	trap(FW_RESET, reset_entry);
	trap(FW(0xc63c9d30, E72_FW_RING_DUMP), ring_panic_entry);	/* MDI ring dump + reset 0xd (diagnostic) */
	/* DSP measurement frames (res 0x38 msg 0x15, from dev 0x7c) with a type-1 sub-block whose u16 at +6
	 * is 0 make the sub-block parser c635492c call reset 0xa after it has already handled the block
	 * (phone xo2/xo5: the DSP keeps the radio session it had under Symbian). Development patch: NOP the
	 * reset call, the parser continues with the next sub-block (no E6 twin, upstream never met it) */
	static const unsigned char reset_a[] = {0x0a, 0x20, 0x83, 0xf0, FWB(0xee, 0x36, RESET_A_4), FWB(0xf8, 0xfd, RESET_A_5)};	/* movs r0,#0xa; bl c63d7be4 at c6354a02 */
#if FW_E72 || FW_071	/* the charger I2C bus belongs to Linux (i2c3, bq2415x): every HAL I2C request = "queue full" (2) */
	static const uint32_t i2c_req[] = {E72_I2C_REQ_1, E72_I2C_REQ_2, E72_I2C_REQ_3, E72_I2C_REQ_4, E72_I2C_REQ_5, E72_I2C_REQ_6};
	for (unsigned i = 0; i < sizeof(i2c_req) / sizeof(i2c_req[0]); i++) {	/* bytes checked by e72_fw_check */
		thumb16(i2c_req[i], 0x2000 | E72_I2C_QUEUE_FULL);	/* movs r0, #2 */
		thumb16(i2c_req[i] + 2, 0x4770);	/* bx lr */
	}
#endif
	if (!memcmp((void *)FW(0xc6354a02u, E72_RESET_A_SITE), reset_a, sizeof(reset_a))) {
		thumb16(FW(0xc6354a04, (E72_RESET_A_SITE+2u)), 0x46c0);
		thumb16(FW(0xc6354a06, (E72_RESET_A_SITE+4u)), 0x46c0);
	}
#ifdef E72_FW091004
	/* e72-linux: simlock_storage.c:1201 (c636c546). There is no secure world under Linux: the runtime
	 * answers every secure service with -1 (identity_runtime.c). c636c4xx calls c6366628(.., mode 2),
	 * which then returns the -1 of c6370580, and asserts on it: assert c63de19c = reset 0xd. The code after
	 * the assert takes the error path (r5 = 2), the result every other call of c6366628 gives at boot (112
	 * secure item queries, mode != 2 returns 0xa) and that its 4 other callers handle without an assert.
	 * Seen once per boot about 15 min after the GPRS attach (rec/008: task 0e asked secure item 1 at
	 * 1072.96 s, task 1b asserted at 1073.275 s, e72rt exit 120; earlier recordings were shorter or had
	 * lost the SIM link before it). NOP the bl to the assert, keep the error path. */
	static const unsigned char simlock_assert[] = {
		0xfa, 0xf7, 0x76, 0xf8,	/* c636c538 bl c6366628 */
		0x41, 0x1c, 0x06, 0xd1,	/* adds r1, r0, #1; bne c636c54e */
		0x69, 0x4a, 0x6a, 0xa1, 0x6e, 0xa0,	/* ldr r2, =0x4b1; adr r1, file; adr r0, expr */
		0x71, 0xf0, 0x29, 0xfe,	/* c636c546 bl c63de19c (assert) */
		0x08, 0xe0,		/* b c636c55e: r5 = 2 */
	};
	if (!memcmp((void *)0xc636c538u, simlock_assert, sizeof(simlock_assert))) {
		thumb16(0xc636c546u, 0x46c0);
		thumb16(0xc636c548u, 0x46c0);
	} else {
		fprintf(stderr, "simlock assert site c636c546: unexpected code, not patched\n");
	}
#endif
}

static char altstack[65536];
/* E5RT_POOL_DUMP=<file>: on SIGTERM write e5rt's private copy of the second DSP pool (va cb580000,
 * pa 0x1fc90000, 320 KB, filled once from 1fb60000.bin) to <file>: compared with the real memory
 * before/after a session it shows what the firmware wrote there that the DSP never saw */
static const char *pool_dump;
static void terminate(int sig)
{
	(void)sig;
	e72rr_end(RR_END_EXIT, 143);
	if (pool_dump) {
		int fd = open(pool_dump, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd >= 0) {
			const char *p = (const char *)(uintptr_t)(DSP_BUF + 0x80000);
			for (size_t done = 0; done < 0x50000;) {
				ssize_t n = write(fd, p + done, 0x50000 - done);
				if (n <= 0)
					break;
				done += n;
			}
			close(fd);
		}
	}
	_exit(143);
}
static void failure(int sig, siginfo_t *info, void *context)
{
	if (sig == SIGSEGV && isi_sim_fault(info, context))
		return;	/* a trapped SIM register access, forwarded to the bridge */
	if (sig == SIGALRM && e72rr_watchdog())
		return;	/* e72-linux: a replay that is slow, not stuck (e72rr.h) */
	ucontext_t *uc = context;
	char text[200];
	int n = snprintf(text, sizeof(text), "signal %d at %08lx pc %08lx lr %08lx sp %08lx\n", sig,
			 (unsigned long)(uintptr_t)info->si_addr, (unsigned long)uc->uc_mcontext.arm_pc,
			 (unsigned long)uc->uc_mcontext.arm_lr, (unsigned long)uc->uc_mcontext.arm_sp);
	write(2, text, n);
	if (sig == SIGBUS && info->si_code == BUS_ADRALN) {	/* e72-linux: qemu-arm; the phone's kernel fixes these up */
		n = snprintf(text, sizeof(text), "unaligned access at pc %08lx (fixed up on the phone: /proc/cpu/alignment)\n",
			     (unsigned long)uc->uc_mcontext.arm_pc);
		write(2, text, n);
	}
	if (hs_trace) {	/* the last cache-service calls before the fault */
		n = snprintf(text, sizeof(text), "hs counts %u %u %u %u %u, task %02x, last:", hs_count[0], hs_count[1], hs_count[2], hs_count[3], hs_count[4], ((uint8_t *)(uintptr_t)SCHED)[2]);
		for (unsigned i = hs_head > 4 ? hs_head - 4 : 0; i < hs_head && n < 180; i++)
			n += snprintf(text + n, sizeof(text) - n, " %u:%08x/%x", hs_ops[i % 1024].op, hs_ops[i % 1024].a, hs_ops[i % 1024].b);
		text[n++] = '\n';
		write(2, text, n);
	}
	uint32_t sp = uc->uc_mcontext.arm_sp, end = 0;
	if (hook_ctl[0] && sp - HOOK_STACK < HOOK_TOP - HOOK_STACK) {	/* e72-linux: in a hook: show the firmware stack it came from */
		n = snprintf(text, sizeof(text), "in a hook (sp %08x), firmware sp %08x\n", sp, hook_ctl[1]);
		write(2, text, n);
		sp = hook_ctl[1];
	}
	if (sp >= DATA && sp < DATA + DATA_SIZE)
		end = DATA + DATA_SIZE;
	else if (sp >= FW_ENTRY_STACK && sp < FW_ENTRY_TOP)	/* e72-linux: firmware entered from C */
		end = FW_ENTRY_TOP;
	if (end && !(sp & 3)) {	/* return addresses for the diagnosis */
		n = snprintf(text, sizeof(text), "stack:");
		for (unsigned i = 0; i < 16 && sp + 4 * i < end; i++)
			n += snprintf(text + n, sizeof(text) - n, " %08x", ((uint32_t *)(uintptr_t)sp)[i]);
		text[n++] = '\n';
		write(2, text, n);
	}
	e72rr_end(RR_END_SIGNAL, sig);
	_exit(122);
}

/* e72-linux: through fw_enter (fixed entry stack, cleared registers), not as C function pointers */
static void *allocate(unsigned size) { return (void *)(uintptr_t)fw_enter1(FW_ALLOCATE, size); }
static void send(void *p) { fw_enter1(FW_SEND, (uintptr_t)p); }
static unsigned char *receive(void) { return (unsigned char *)(uintptr_t)fw_enter0(FW_RECEIVE); }
static void release(void *p) { fw_enter1(FW_RELEASE, (uintptr_t)p); }
static void schedule(void)
{
	fw_enter0(FW_SCHEDULE);
	isi_sim_rx_service();	/* e72-linux: SIM RX FIFO portions between firmware runs (sim_runtime.c sim_dispatch) */
}
static void mdi_rx_irq(void) { fw_enter0(FW_MDI_RX_IRQ); }

/* upstream dsp_selftest: 100 synthetic DSP->AP messages through the rx ring */
static int dsp_selftest(void)
{
	volatile uint32_t *ap = (void *)(uintptr_t)MDI_AP, *dsp = (void *)(uintptr_t)MDI_DSP;
	unsigned char *buffer = (void *)(uintptr_t)(DSP_BUF + 0x1000);	/* dsp address 0x141000 */
	const unsigned char message[] = {0x11, 0x22, 0x33, 0x44, 0x12, 0x6c, 0x7c, 0x15, 0, 10, 0xa1, 0x1e, 0x33, 0xf0, 0x13, 18, 2, 0, 0, 0};
	const unsigned char expected[] = {0x15, 0x6c, 0x7c, 0x15, 10, 0, 0xa1, 0x1e, 0x33, 0xf0, 0x13, 18, 2, 0, 0, 0};
	volatile unsigned char *q = (void *)(uintptr_t)HOST_QUEUE;
	*ap = 0;
	*dsp = 0;
	for (unsigned t = 0; t < 100; t++) {
		unsigned char *current = buffer + t * 256;
		uint32_t tag = 0x11223344 + t;
		memcpy(current, message, sizeof(message));
		current[0] = tag >> 24; current[1] = tag >> 16; current[2] = tag >> 8; current[3] = tag;
		current[12] = t;
		unsigned producer = t & 31;
		*dsp = ((t + 1) & 31) | ((*ap & 31) << 16);
		volatile uint32_t *slot = dsp + 1 + (producer & 15) * 4;
		slot[0] = tag;
		slot[1] = 0x1ea10a00;
		slot[2] = 0x1600f000 | t;
		slot[3] = 0x141000 + t * 256;
		mdi_rx_irq();
		schedule();
		if (q[16] == q[17] || q[28] != 1) {
			fprintf(stderr, "dsp %u: host queue %u/%u/%u\n", t, q[16], q[17], q[28]);
			return 1;
		}
		unsigned char *reply = receive();
		unsigned char answer[sizeof(expected)];
		memcpy(answer, expected, sizeof(answer));
		answer[8] = t;
		if ((uintptr_t)reply < DATA || (uintptr_t)reply + sizeof(answer) > DATA + DATA_SIZE || memcmp(reply, answer, sizeof(answer))) {
			fprintf(stderr, "dsp %u: packet mismatch at %p:", t, (void *)reply);
			for (unsigned i = 0; i < 16; i++)
				fprintf(stderr, " %02x", reply[i]);
			fprintf(stderr, "\n");
			return 1;
		}
		release(reply);
		if (q[28]) {
			fprintf(stderr, "dsp %u: host queue not empty\n", t);
			return 1;
		}
	}
	puts("E5 native ARM firmware: 100 synthetic DSP deliveries, wraps and frees passed");
	return 0;
}

/* upstream dsp_tx_selftest: 100 host->DSP frames published on the tx ring, acked, freed */
static int dsp_tx_selftest(void)
{
	volatile uint32_t *ap = (void *)(uintptr_t)MDI_AP, *dsp = (void *)(uintptr_t)MDI_DSP;
	unsigned char *first = NULL;
	*ap = 0;
	*dsp = 0;
	for (unsigned t = 0; t < 100; t++) {
		unsigned char message[] = {0x15, 0x7c, 0x6c, 0x15, 10, 0, 0, 0xa1, t, 0xf0, 0x12, 0, 0, 0, 0, 0};
		unsigned producer = *ap & 31;
		void *p = allocate(sizeof(message));
		if (!p) {
			fprintf(stderr, "tx %u: allocator exhausted\n", t);
			return 1;
		}
		memcpy(p, message, sizeof(message));
		send(p);
		if ((*ap & 31) != ((producer + 1) & 31)) {
			fprintf(stderr, "tx %u: no MDI publish (ap %08x)\n", t, *ap);
			return 1;
		}
		volatile uint32_t *sent = ap + 1 + (producer & 15) * 4;
		/* type 06 descriptors carry AP physical minus 0x10000000 */
		unsigned char *packet = (void *)(uintptr_t)(sent[3] + 0x10000000 - DATA_PA + DATA);
		if (t == 0)
			printf("first tx descriptor %08x %08x %08x %08x\n", sent[0], sent[1], sent[2], sent[3]);
		if (sent[2] >> 24 != 6 || (uintptr_t)packet < DATA || (uintptr_t)packet + sizeof(message) > DATA + DATA_SIZE) {
			fprintf(stderr, "tx %u: invalid MDI descriptor %08x %08x %08x %08x\n", t, sent[0], sent[1], sent[2], sent[3]);
			return 1;
		}
		message[0] = 0x12;
		message[4] = 0;
		message[5] = 10;
		if (memcmp(packet, message, sizeof(message))) {
			fprintf(stderr, "tx %u: MDI packet mismatch\n", t);
			return 1;
		}
		unsigned consumer = *dsp & 31;
		*dsp = ((consumer + 1) & 31) | ((*ap & 31) << 16);
		volatile uint32_t *slot = dsp + 1 + (consumer & 15) * 4;
		slot[0] = sent[3];
		slot[1] = 0;
		slot[2] = 0x19020001;
		slot[3] = 0;
		mdi_rx_irq();
		schedule();
		/* a freed packet is handed out again by the next allocation */
		if (!first)
			first = packet;
		else if (packet != first) {
			fprintf(stderr, "tx %u: AP packet not freed\n", t);
			return 1;
		}
	}
	puts("E5 native ARM firmware: 100 DSP publishes and acknowledgement frees passed");
	return 0;
}

/* SBIF consumer (upstream sbif_runtime.h, E5 addresses): the firmware queues
 * sector writes for the host; api(13, callback) hands them over. They go to a
 * private volatile store, the physical RAM drives are never written. Without it
 * a firmware task that writes a sector waits forever. */
#define SBIF_API FW(0xc6346c37u, E72_SBIF_API)		/* E6 c623ae0f: cmd 13 = drain to callback */
#define SBIF_CONTROL FW(0xc682baa4u, E72_SBIF_CONTROL)	/* E6 c6813f48/58, same layout */
static unsigned char sbif_store[0xfc000];
static int sbif_attached;
static unsigned sbif_writes;
/* sbif_invalid(reason): the trap stub above, then this on trap_stack */
__attribute__((used, noreturn)) void sbif_report(const char *reason)
{
	fprintf(stderr, "private SBIF: %s\n", reason);
	e72rr_end(RR_END_EXIT, 124);
	_exit(124);
}
static int sbif_guest(uintptr_t p, unsigned size)
{
	return p >= DATA && size <= DATA_SIZE && p <= DATA + DATA_SIZE - size;
}
static uint32_t sbif_write(uint32_t status, uint32_t sector, uint32_t size, uint32_t reserved, const void *data)
{
	if (status || reserved || !size || size % 512 || size > sizeof(sbif_store) || sector >= 2016 ||
	    size / 512 > 2016 - sector || !sbif_guest((uintptr_t)data, size))
		sbif_invalid("invalid sector callback");
	memcpy(sbif_store + sector * 512, data, size);
	sbif_writes += size / 512;	/* printed by sbif_service: this runs on the SBIF task's small stack
					   (phone xg18: printf here broke task 0x23's stack guard) */
	return 0;
}
static void sbif_validate_queue(void)
{
	uint32_t queue = *(const uint32_t *)(uintptr_t)(SBIF_CONTROL + 8);
	if (!queue)
		return;
	if (!sbif_guest(queue, 8))
		sbif_invalid("queue range");
	uint32_t node = *(const uint32_t *)(uintptr_t)queue;
	unsigned count = 0;
	while (node) {
		if (++count > 256 || !sbif_guest(node, 8))
			sbif_invalid("queue bound or cycle");
		const uint32_t *entry = (void *)(uintptr_t)node;
		if (!sbif_guest(entry[0], 515))
			sbif_invalid("queued sector range");
		const unsigned char *d = (void *)(uintptr_t)entry[0];
		unsigned sector = d[512] | (unsigned)d[513] << 8;
		if (d[514] > 1 || sector >= 1008)
			sbif_invalid("queued sector metadata");
		node = entry[1];
	}
}
static void sbif_service(void)
{
	if (!sbif_attached)
		return;
	static unsigned sbif_reported;
	if (sbif_writes != sbif_reported) {
		printf("SBIF: %u sector(s) -> private store (%u total)\n", sbif_writes - sbif_reported, sbif_writes);
		sbif_reported = sbif_writes;
	}
	sbif_validate_queue();
	if (fw_enter2(SBIF_API, 13, (uintptr_t)sbif_write))
		sbif_invalid("register/drain failed");
}
static void sbif_attach(void)
{
	memcpy(sbif_store, (void *)(uintptr_t)0xcb600000u, sizeof(sbif_store));
	sbif_attached = 1;
	sbif_service();
	puts("SBIF consumer: volatile private backing; physical disks unchanged");
}

/* ---- live mode: the kernel's MDI driver (drivers/soc/rapuyama/mdi.c, nokia,e5-mdi) ---- */
struct rapuyama_mdi_status {
	uint32_t version, ap, dsp, rx_interrupts, tx_interrupts, event_interrupts;
};
#define RAPUYAMA_MDI_STATUS _IOR('M', 0, struct rapuyama_mdi_status)
#define RAPUYAMA_MDI_BUFFERS _IOW('M', 1, uint32_t)
struct rapuyama_mdi_put { uint32_t offset, size; uint64_t buffer; };
#define RAPUYAMA_MDI_DSP_PUT _IOW('M', 2, struct rapuyama_mdi_put)
/* CELL_DCH uplink: the firmware writes each transport block into one of 4 buffers of 0xa84 bytes
 * in its DSP window copy (dsp 0x171834 + n * 0xa84) and names the buffer in a type 06 message to
 * the DSP (resource 0x3b, message 0x61, big-endian DSP address at payload +26). Copy mode never
 * wrote them to the real window: the DSP sent empty blocks, so on DCH no RRC completion or RLC
 * status reached the network (xg29 snapshots). Written through the kernel (RAPUYAMA_MDI_DSP_PUT)
 * before the message goes out. E5RT_NO_UL_PUT=1 turns it off. */
/* e72-linux: write-back emulation for the private DSP window copy. The firmware's clean+invalidate
 * (c6658dcc) on a window range means "my writes go to the DSP, then I read what the DSP has"; the
 * copy mode only did the read, so whatever the firmware wrote there for the DSP was lost and the
 * real bytes replaced it. Switching the audio path on, the firmware writes 0x71a bytes of
 * parameters at dsp 0x140280 and cleans them: the DSP got none (all 0xff), and the first downlink
 * TBF added to an uplink one after that made the DSP fault (report e4 00 12, rec/047..057).
 * win_shadow holds the window as last synchronised with the real one (the snapshot at setup, the
 * driver's rx copies, our gets and puts); words the firmware changed since are pushed
 * (RAPUYAMA_MDI_DSP_PUT) before the range is read back. E5RT_NO_DSP_CLEAN=1 turns it off. */
static uint8_t *win_shadow;
static unsigned clean_calls, clean_puts, clean_errors;
static uint64_t clean_bytes;
static void win_shadow_sync(uint32_t offset, uint32_t size)
{
	if (win_shadow && offset < 0x80000u && size <= 0x80000u - offset)
		memcpy(win_shadow + offset, (const void *)(uintptr_t)(DSP_BUF + offset), size);
}
#define UL_TB_SIZE 0xa84u
static int ul_put = 1;
static unsigned ul_puts, ul_put_errors;
static void ul_tb_put(int fd, const uint8_t *payload, uint32_t size)
{
	if (!ul_put || size < 30 || payload[7] != 0x3b || payload[9] != 0x61)
		return;
	uint32_t dsp = (uint32_t)payload[26] << 24 | payload[27] << 16 | payload[28] << 8 | payload[29];
	if (dsp < 0x140000u || dsp >= 0x1c0000u)
		return;
	/* payload +22: block size in bits (0x162 = 354 -> the 44-byte block of xg29, 0x402 = 1026 ->
	   128 bytes); the block is 16-bit words plus one trailer word. os27 copied the whole 0xa84
	   buffer over words the DSP writes itself (xg30: DCH, no data). */
	uint32_t bits = (uint32_t)payload[22] << 8 | payload[23];
	if (!bits)
		return;
	uint32_t offset = dsp - 0x140000u, n = ((bits + 15) / 16 * 2 + 2 + 3) & ~3u;
	if (n > UL_TB_SIZE)
		n = UL_TB_SIZE;
	if (n > 0x80000u - offset)
		n = 0x80000u - offset;
	struct rapuyama_mdi_put put = {.offset = offset, .size = n, .buffer = (uintptr_t)(DSP_BUF + offset)};
	if (e72rr_ioctl(RR_S_DSP_PUT, fd, RAPUYAMA_MDI_DSP_PUT, &put)) {
		if (ul_put_errors++ < 3)
			fprintf(stderr, "uplink TB put dsp %06x: %s\n", dsp, strerror(errno));
		if (errno == ENOTTY) {
			fprintf(stderr, "kernel without RAPUYAMA_MDI_DSP_PUT: DCH uplink blocks stay empty\n");
			ul_put = 0;
		}
		return;
	}
	win_shadow_sync(offset, n);
	if (inv_log_on && ul_puts < 3000) {
		printf("ultb %u dsp %06x bits %u msg:", (uint32_t)monotonic_ms(), dsp, bits);
		for (uint32_t i = 10; i < 30; i++)
			printf(" %02x", payload[i]);
		printf(" data:");
		for (uint32_t i = 0; i < n && i < 48; i++)
			printf(" %02x", ((const uint8_t *)(uintptr_t)(DSP_BUF + offset))[i]);
		printf("\n");
	}
	if (ul_puts++ < 5) {
		/* first few: read the real window back through e5mem (debugfs, no lasting mapping; e72-linux:
		   only printed, not recorded: a replay says "unavailable") */
		static uint8_t back[UL_TB_SIZE];
		int in = e72rr_replaying() ? -1 : open(FWL("/sys/kernel/debug/e5mem/10000000", "/sys/kernel/debug/e72mem/10000000"), O_RDONLY);
		ssize_t got = in < 0 ? -1 : pread(in, back, n, 0x140000 + offset);
		if (in >= 0)
			close(in);
		printf("uplink TB put dsp %06x (%u bits, %u bytes): readback %s\n", dsp, bits, n,
		       got != (ssize_t)n ? "unavailable" : memcmp(back, (void *)(uintptr_t)(DSP_BUF + offset), n) ? "MISMATCH" : "ok");
	}
}
/* E5RT_TX_DUMP=1: every firmware -> DSP payload of a resource other than 3b in full (first 1024
 * bytes, 1500 lines: the DCH setup messages were only ever logged to 64 bytes), and any 32-bit
 * value in any payload that looks like an address the DSP could follow into memory copy mode does
 * not refresh (AP data as the DSP sees it 0fd50000.., the DSP window 140000.. big-endian, or a
 * firmware virtual address in DATA / DSP_BUF). */
static int tx_dump;
static unsigned tx_dumped, tx_ptrs;
/* E5RT_DUMP_RES=<hex> (e72-linux): TX/RX dumps only for that DSP resource (e.g. fd = GPRS), with a
 * larger line budget; -1 = all */
static int dump_res = -2;	/* -1 = all, else 0: use dump_res_set */
static unsigned char dump_res_set[256];
static int dump_res_get(void)
{
	if (dump_res == -2) {
		const char *e = getenv("E5RT_DUMP_RES");	/* hex list: fd,f0 */
		dump_res = -1;
		while (e && *e) {
			char *end;
			long r = strtol(e, &end, 16);
			if (end == e)
				break;
			dump_res_set[r & 255] = 1;
			dump_res = 0;
			e = *end == ',' ? end + 1 : end;
		}
	}
	return dump_res;
}
static int dump_res_ok(unsigned r) { return dump_res_get() < 0 || dump_res_set[r & 255]; }
static void tx_scan(const uint8_t *b, uint32_t size)
{
	uint32_t ms = (uint32_t)monotonic_ms();
	if (size > 10 && b[7] != 0x3b && dump_res_ok(b[3]) &&
	    tx_dumped < (dump_res_get() < 0 ? 1500u : 20000u)) {
		tx_dumped++;
		printf("txfull %u %u:", ms, size);
		for (uint32_t i = 0; i < size && i < 1024; i++)
			printf(" %02x", b[i]);
		printf("\n");
	}
	for (uint32_t o = 10; o + 4 <= size && tx_ptrs < 300; o += 2) {
		uint32_t be = (uint32_t)b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3];
		uint32_t le = (uint32_t)b[o + 3] << 24 | b[o + 2] << 16 | b[o + 1] << 8 | b[o];
		const char *what = NULL;
		uint32_t v = 0;
		if (be - FW(0x0fd50000u, (E72_DATA_PA-0x10000000u)) < DATA_SIZE) what = "ap-be", v = be;
		else if (le - FW(0x0fd50000u, (E72_DATA_PA-0x10000000u)) < DATA_SIZE) what = "ap-le", v = le;
		else if (be - DATA < DATA_SIZE || le - DATA < DATA_SIZE) what = "virt-data", v = be - DATA < DATA_SIZE ? be : le;
		else if (be - DSP_BUF < 0x80000u || le - DSP_BUF < 0x80000u) what = "virt-dsp", v = be - DSP_BUF < 0x80000u ? be : le;
		else if (be - 0x140000u < 0x80000u && !(b[7] == 0x3b && b[9] == 0x61 && o == 26)) what = "dsp-be", v = be;
		if (what) {
			tx_ptrs++;
			printf("txptr %u res %02x msg %02x size %u off %u %s %08x\n", ms, b[7], b[9], size, o, what, v);
		}
	}
}
/* DCH timing (os31): the firmware answers each DSP e8 with the uplink 61 for the next frame; a
 * late answer leaves the frame empty. Microsecond histograms: rx descriptor read -> 61 published
 * (after the ring write), poll wake -> first rx read, gaps between rx reads (the DSP reports every
 * 10 ms on DCH). */
static uint64_t t_wake, t_last_rx;
static int rx_since_wake;
static unsigned lat61[6], wake_rx[6], rx_gap_long;
static uint32_t lat61_max, wake_rx_max, rx_gap_max;
static uint64_t now_us(void)
{
	if (e72rr_replaying())	/* e72-linux: log clocks follow the recorded firmware clock */
		return e72rr_virtual_us();
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000;
}
static void lat_add(unsigned *h, uint32_t *max, uint32_t us)
{
	h[us < 1000 ? 0 : us < 2000 ? 1 : us < 4000 ? 2 : us < 8000 ? 3 : us < 16000 ? 4 : 5]++;
	if (us > *max)
		*max = us;
}
/* E5RT_FW_TRACE=all | id,id,.. (hex 0xa0..0xff): the firmware's own debug prints. Every trace site
 * is `if (flags[id - 0xa0]) { set id; vsnprintf-style print }` with the flag bytes at
 * *(void **)FW(0xc685978c, E72_FW_TRACE_FLAGS) + 0xa0 (all 0 in a Symbian boot); the formatted text goes to the output
 * hook c63552d4 (r0 = length, r1 = id << 16, r2 = text). The runtime sets the flags in its
 * private data and redirects c63552d4 into a ring (firmware stack: copy only), printed as
 * "fw <ms> <id>: text" by the serve loop. E5RT_FW_TRACE_OFF=id,.. clears chosen ids. */
#define FW_DSP_INVALIDATE FW(0xc6658dccu, E72_DSP_INVALIDATE)	/* DSP get hook, defined with mdi below */
static unsigned dsp_get_calls;
static uint32_t dsp_get_last[2];
void dsp_get_veneer(void);
#define FW_TRACE_FLAGS FW(0xc685978cu, E72_FW_TRACE_FLAGS)
#define FW_TRACE_SINK FW(0xc63552d4u, E72_FW_TRACE_SINK)
static uint8_t fw_on[96];
static int fw_trace;
static struct { uint32_t ms; uint16_t id, n; char text[156]; } fw_ring[1024];
static volatile unsigned fw_head, fw_tail, fw_dropped;
static unsigned fw_printed, fw_count[96];
__attribute__((used)) void fw_sink_c(uint32_t length, uint32_t id, const char *text)
{
	if (fw_head - fw_tail < 1024) {
		typeof(fw_ring[0]) *r = &fw_ring[fw_head % 1024];
		r->ms = (uint32_t)monotonic_ms();
		r->id = (uint16_t)(id >> 16);
		r->n = length > sizeof(r->text) ? sizeof(r->text) : (uint16_t)length;
		if ((uintptr_t)text >= 0xc0000000u)
			memcpy(r->text, text, r->n);
		else
			r->n = 0;
		fw_head++;
	} else
		fw_dropped++;
}
/* entered by isi_thumb_redirect's "bx pc; ldr pc" from firmware code on a firmware task stack:
 * like the hs veneers (xg26, and xg36 died the same way with a plain C sink: pc 8009c3e8 from a
 * stale frame), keep registers and flags and run the C part on a private stack. Returns 0. */
__attribute__((used)) char fw_stack[8192] __attribute__((aligned(8)));
__asm__(".text\n.balign 4\n.arm\n.type fw_veneer,%function\nfw_veneer:\n"
	"push {r1-r5, r12, lr}\n"
	"mrs r5, cpsr\n"
	"mov r4, sp\n"
	"ldr sp, =fw_stack+8192\n"
	"bl fw_sink_c\n"
	"mov sp, r4\n"
	"msr cpsr_f, r5\n"
	"pop {r1-r5, r12, lr}\n"
	"mov r0, #0\n"
	"bx lr\n.ltorg\n");
void fw_veneer(void);
static void fw_flags(void)
{
	uint32_t base = *(volatile uint32_t *)(uintptr_t)FW_TRACE_FLAGS;
	if (base - DATA >= DATA_SIZE - 0x100)
		return;
	for (unsigned i = 0; i < 96; i++)
		((volatile uint8_t *)(uintptr_t)(base + 0xa0))[i] = fw_on[i];
}
static void fw_flush(void)
{
	while (fw_tail != fw_head) {
		typeof(fw_ring[0]) *r = &fw_ring[fw_tail++ % 1024];
		if (r->id >= 0xa0 && r->id < 0x100)
			fw_count[r->id - 0xa0]++;
		if (fw_printed++ >= 60000)
			continue;
		printf("fw %u %02x:", r->ms, r->id);
		if (r->n && (unsigned char)r->text[0] >= 0x20) {
			for (unsigned i = 0; i < r->n && r->text[i]; i++)
				putchar(r->text[i] >= 0x20 && r->text[i] < 0x7f ? r->text[i] : '.');
		} else {	/* binary trace record */
			printf(" [%u]", r->n);
			for (unsigned i = 0; i < r->n && i < 32; i++)
				printf(" %02x", (unsigned char)r->text[i]);
		}
		putchar('\n');
	}
}
static void fw_summary(void)
{
	printf("fw trace: %u lines, %u dropped; per id:", fw_printed, fw_dropped);
	for (unsigned i = 0; i < 96; i++)
		if (fw_count[i])
			printf(" %02x=%u", 0xa0 + i, fw_count[i]);
	printf("\n");
}
static void fw_soak_report(void)
{
	if (getenv("E5RT_SECURE_TEST")) {	/* the late-session crash path: "PA_DEVLOCK" read c636b106 */
		uint32_t r = fw_enter2(FW(0xc636b107u, E72_SOAK_DEVLOCK), 0xc6b0002cu, 0xc6b00044u);
		printf("secure selftest: PA_DEVLOCK read returned %08x\n", r);
		isi_identity_report();
	}
	if (getenv("E5RT_DSP_GET_TEST")) {	/* the firmware's own invalidate path: c6564082(ptr, len) */
		fw_enter2(FW(0xc6564083u, E72_SOAK_INVALIDATE), DSP_BUF + 0x5bd00, 0x40);
		printf("dsp get selftest: calls %u, last %08x..%08x\n", dsp_get_calls, dsp_get_last[0], dsp_get_last[1]);
	}
	/* end-to-end check: the firmware's own id-0xa5 print wrapper (vsnprintf + output hook) */
	static const char fmt[] = "fw trace selftest %d %s";
	fw_enter3(FW(0xc6563b85u, E72_SOAK_PRINT_A5), (uintptr_t)fmt, 42, (uintptr_t)"ok");	/* variadic: same registers */
	fw_flush();
	fw_summary();
}
static void fw_trace_install(const char *spec)
{
	const unsigned char entry[] = {0xf8, 0xb5, 0x05, 0x46, 0x0e, 0x46, 0x17, 0x46};
	if (memcmp((void *)(uintptr_t)FW_TRACE_SINK, entry, sizeof(entry))) {
		fprintf(stderr, "fw trace: unexpected output hook entry, not installed\n");
		return;
	}
	if (!strcmp(spec, "all"))
		memset(fw_on, 1, sizeof(fw_on));
	else
		for (const char *p = spec; *p;) {
			unsigned long id = strtoul(p, (char **)&p, 16);
			if (id >= 0xa0 && id < 0x100)
				fw_on[id - 0xa0] = 1;
			while (*p == ',' || *p == ' ')
				p++;
			if (*p && !isxdigit((unsigned char)*p))
				break;
		}
	const char *off = getenv("E5RT_FW_TRACE_OFF");
	for (const char *p = off ? off : ""; *p;) {
		unsigned long id = strtoul(p, (char **)&p, 16);
		if (id >= 0xa0 && id < 0x100)
			fw_on[id - 0xa0] = 0;
		while (*p == ',' || *p == ' ')
			p++;
		if (*p && !isxdigit((unsigned char)*p))
			break;
	}
	isi_thumb_redirect((void *)(uintptr_t)FW_TRACE_SINK, (uintptr_t)fw_veneer);
	fw_trace = 1;
	fw_flags();
	printf("fw trace installed (flags at %08x)\n", *(volatile uint32_t *)(uintptr_t)FW_TRACE_FLAGS);
}
static int mdi = -1;
/* DSP -> firmware buffers named by address (HSDPA: the HS data indication handler c65832ee reads a
 * big-endian DSP address per MAC-hs PDU, converts it (c63c8a02) and invalidates the range
 * (c6564082 -> c63c983c, window bounds -> c6658dcc(start, end)) before mhs_pdu_create_from_raw
 * parses it). patches() made c6658dcc a bx lr, so the firmware parsed its stale private copy:
 * xg40 "vf field is invalid" x152, "queue id 0/4 is not active". Now c6658dcc (through a
 * private-stack veneer) copies the real window bytes over the private copy for any range inside
 * the window (kernel RAPUYAMA_MDI_DSP_GET). E5RT_NO_DSP_GET=1 turns it off. */
struct rapuyama_mdi_get { uint32_t offset, size; uint64_t buffer; };
#define RAPUYAMA_MDI_DSP_GET _IOW('M', 3, struct rapuyama_mdi_get)
static int dsp_get = 1;
static struct { uint32_t ms, start, end; uint8_t head[16]; } inv_log[4096];
static volatile unsigned inv_log_n;
static unsigned inv_log_printed;
static unsigned dsp_gets, dsp_get_errors, dsp_get_outside, dsp_get_ul_skips;
/* e72-linux: the DSP's second pool (V cb580000, pa 0x17c90000, 0x50000): GSM/GPRS invalidates
 * ranges there; refreshed from e72mem's uncached "pool2" view (read-only, pread) */
static int pool2_fd = -2;
static unsigned pool2_gets, pool2_errors;
static uint32_t outside_last[2];
static uint64_t dsp_get_bytes;
static unsigned dsp_get_site = RR_S_DSP_GET;	/* e72-linux: the recorder's call site (firmware trap or dealloc tags) */
__attribute__((used)) void dsp_get_c(uint32_t start, uint32_t end)
{
	dsp_get_calls++;
	dsp_get_last[0] = start;
	dsp_get_last[1] = end;
	if (inv_log_on && inv_log_n < 4096 && start >= DSP_BUF && end < DSP_BUF + 0x80000u) {	/* printed by the serve loop ("inv" lines) */
		inv_log[inv_log_n].ms = (uint32_t)monotonic_ms();
		inv_log[inv_log_n].start = start;
		inv_log[inv_log_n].end = end;
		inv_log_n++;
	}
	if (!dsp_get || mdi < 0)
		return;
	if (end >= start && start >= DSP_BUF + 0x80000u && end < DSP_BUF + 0xd0000u) {
		if (pool2_fd == -2)
			pool2_fd = e72rr_open(RR_S_OPEN_POOL2, "/sys/kernel/debug/e72mem/pool2", O_RDONLY | O_CLOEXEC);
		uint32_t n = end - start + 1;
		if (pool2_fd < 0 || e72rr_pread(RR_S_POOL2, pool2_fd, (void *)(uintptr_t)start, n, start - (DSP_BUF + 0x80000u)) != (ssize_t)n)
			pool2_errors++;
		else
			pool2_gets++;
		return;
	}
	if (end < start || start < DSP_BUF || end >= DSP_BUF + 0x80000u) {
		dsp_get_outside++;
		outside_last[0] = start;
		outside_last[1] = end;
		return;
	}
	/* c6658dcc is CleanInvalidate (host slot c63ec1f8): the firmware also calls it on the HSUPA
	 * MAC-e uplink buffers it has just written (the ones 3b/61 names, dsp 0x171834 + n*0xa84; xg42:
	 * a copy there replaced each fresh uplink block with the old one -> RLC resets on rb9). Those
	 * are firmware -> DSP: the 61 put handles them, never copy the window over them. */
	if (start < DSP_BUF + 0x34400u && end >= DSP_BUF + 0x31800u) {
		dsp_get_ul_skips++;
		return;
	}
	/* E5RT_GET_LOG=1: what the private copy held before the real window replaces it (does the
	 * firmware write something for the DSP there and clean it?), at most 200 calls */
	static int get_log = -1;
	static unsigned get_logged;
	if (get_log < 0)
		get_log = getenv("E5RT_GET_LOG") != NULL;
	if (get_log && get_logged < 200) {
		const uint8_t *p = (const uint8_t *)(uintptr_t)start;
		uint32_t len = end - start + 1, nonff = 0, nonzero = 0;
		for (uint32_t i = 0; i < len; i++) {
			nonff += p[i] != 0xff;
			nonzero += p[i] != 0;
		}
		get_logged++;
		printf("getlog %u %06x+%x before: non-ff %u non-zero %u:", (uint32_t)monotonic_ms(),
		       start - DSP_BUF + 0x140000u, len, nonff, nonzero);
		for (uint32_t i = 0; i < len && i < 48; i++)
			printf(" %02x", p[i]);
		printf("\n");
	}
	if (win_shadow && dsp_get_site == RR_S_DSP_GET) {	/* the clean half (the firmware's call, not the tag refresh) */
		const uint32_t *now = (const uint32_t *)(uintptr_t)(start & ~3u);
		const uint32_t *old = (const uint32_t *)(void *)(win_shadow + ((start & ~3u) - DSP_BUF));
		uint32_t words = ((end & ~3u) - (start & ~3u)) / 4 + 1, pushed = 0;
		clean_calls++;
		for (uint32_t w = 0; w < words;) {
			if (now[w] == old[w]) {
				w++;
				continue;
			}
			uint32_t first = w;
			while (w < words && now[w] != old[w] && w - first < 1024)
				w++;
			uint32_t a = (start & ~3u) + 4 * first;
			struct rapuyama_mdi_put put = {.offset = a - DSP_BUF, .size = 4 * (w - first), .buffer = a};
			if (e72rr_ioctl(RR_S_DSP_PUT, mdi, RAPUYAMA_MDI_DSP_PUT, &put)) {
				if (clean_errors++ < 3)
					fprintf(stderr, "dsp clean put %06x+%x: %s\n", a - DSP_BUF + 0x140000u, put.size, strerror(errno));
				continue;
			}
			clean_puts++;
			clean_bytes += put.size;
			pushed += put.size;
		}
		if (pushed && clean_puts < 50)
			printf("dsp clean %u: %06x+%x, %u bytes to the DSP\n", (uint32_t)monotonic_ms(),
			       start - DSP_BUF + 0x140000u, end - start + 1, pushed);
	}
	for (uint32_t a = start; a <= end;) {
		uint32_t n = end - a + 1 > 8192 ? 8192 : end - a + 1;
		struct rapuyama_mdi_get get = {.offset = a - DSP_BUF, .size = n, .buffer = a};
		if (e72rr_ioctl(dsp_get_site, mdi, RAPUYAMA_MDI_DSP_GET, &get)) {
			dsp_get_errors++;
			if (errno == ENOTTY)
				dsp_get = 0;
			return;
		}
		dsp_gets++;
		dsp_get_bytes += n;
		win_shadow_sync(a - DSP_BUF, n);
		a += n;
	}
	if (get_log && get_logged <= 200) {
		const uint8_t *p = (const uint8_t *)(uintptr_t)start;
		printf("getlog after:");
		for (uint32_t i = 0; i < end - start + 1 && i < 48; i++)
			printf(" %02x", p[i]);
		printf("\n");
	}
	if (inv_log_n && inv_log[inv_log_n - 1].start == start)
		memcpy(inv_log[inv_log_n - 1].head, (const void *)(uintptr_t)start, end - start + 1 < 16 ? end - start + 1 : 16);
}
__attribute__((used)) char dsp_get_stack[8192] __attribute__((aligned(8)));
__asm__(".text\n.balign 4\n.arm\n.type dsp_get_veneer,%function\ndsp_get_veneer:\n"
	"push {r0-r5, r12, lr}\n"
	"mrs r5, cpsr\n"
	"mov r4, sp\n"
	"ldr sp, =dsp_get_stack+8192\n"
	"bl dsp_get_c\n"
	"mov sp, r4\n"
	"msr cpsr_f, r5\n"
	"pop {r0-r5, r12, lr}\n"
	"bx lr\n.ltorg\n");
void dsp_get_veneer(void);
static unsigned forwarded;
static uint32_t seen_tx, seen_event;

/* hal_mdi_send_deallocated_blocks packs three tags per 19020007 message; each tag is the big-endian
 * word before a DSP buffer whose pointer sits in the pending list (MDI state + 0x23c, 128 entries).
 * In copy mode that header word can be stale in the private window when the DSP allocated the
 * buffer after the runtime's copy (E72 on GSM: the DSP is busy from the handoff on). Find the
 * message's buffers by the tags that are set, re-read their headers from the real window and
 * fill the empty ones. 1 = all three tags set now (e72-linux patches/cell). */
#define MDI_STATE_VA FW(0xc683a440u, E72_MDI_STATE)
static int dealloc_tags_refresh(uint32_t *d)
{
	static const int field[3] = {0, 1, 3};
	const volatile uint32_t *list = (const volatile uint32_t *)(uintptr_t)(MDI_STATE_VA + 0x23c);
	int found = -1;
	for (int i = 0; i < 128 && found < 0; i++) {
		int hit = 1;
		for (int k = 0; k < 3; k++) {
			uint32_t p = list[(i + k) & 127];
			if (p < DSP_BUF + 4 || p >= DSP_BUF + 0x80000u) { hit = 0; break; }
			uint32_t tag = __builtin_bswap32(*(const volatile uint32_t *)(uintptr_t)(p - 4));
			if (d[field[k]] && tag != d[field[k]]) { hit = 0; break; }
		}
		if (hit) found = i;
	}
	if (found < 0) {
		fprintf(stderr, "mdi dealloc tags: buffers not found in the pending list\n");
		return 0;
	}
	for (int k = 0; k < 3; k++) {
		uint32_t p = list[(found + k) & 127];
		if (!d[field[k]]) {
			dsp_get_site = RR_S_DSP_GET_TAGS;
			dsp_get_c(p - 4, p - 1);
			dsp_get_site = RR_S_DSP_GET;
			d[field[k]] = __builtin_bswap32(*(const volatile uint32_t *)(uintptr_t)(p - 4));
		}
		fprintf(stderr, "mdi dealloc tag %d: buffer %08x tag %08x\n", k, p, d[field[k]]);
	}
	return d[0] && d[1] && d[3];
}

/* firmware -> DSP: publish what the firmware wrote to its private AP ring */
static int mdi_forward(void)
{
	volatile uint32_t *ap = (void *)(uintptr_t)MDI_AP;
	while (forwarded != (*ap & 31)) {
		volatile uint32_t *slot = ap + 1 + (forwarded & 15) * 4;
		uint32_t d[4] = {slot[0], slot[1], slot[2], slot[3]};
		if (d[2] >> 24 == 6 && d[3] + 0x10000000u - DATA_PA - SWD_STACK < 0x6000) {
			fprintf(stderr, "mdi publish into the PA_SWD stack blocked: %08x %08x %08x %08x\n", d[0], d[1], d[2], d[3]);
			return 1;
		}
		if (d[2] == 0x19020007 && (!d[0] || !d[1] || !d[3]) && !dealloc_tags_refresh(d)) {
			fprintf(stderr, "mdi dealloc with an empty tag blocked: %08x %08x %08x %08x\n", d[0], d[1], d[2], d[3]);
			return 1;
		}
		int is61 = 0;
		if (d[2] >> 24 == 6) {	/* DCH uplink transport block named in the payload: real window first */
			uint32_t off = d[3] + 0x10000000u - DATA_PA, size = __builtin_bswap16(d[1] & 0xffff) + 6;
			if (off < DATA_SIZE && size <= DATA_SIZE - off)
			{
				const uint8_t *pl = (const uint8_t *)(uintptr_t)(DATA + off);
				is61 = size >= 30 && pl[7] == 0x3b && pl[9] == 0x61;
				ul_tb_put(mdi, (const uint8_t *)(uintptr_t)(DATA + off), size);
				if (tx_dump)
					tx_scan((const uint8_t *)(uintptr_t)(DATA + off), size);
			}
		}
		ssize_t n = e72rr_write(RR_S_MDI_WRITE, mdi, d, sizeof(d));
		if (n == sizeof(d) && is61 && msg_armed && t_last_rx)
			lat_add(lat61, &lat61_max, (uint32_t)(now_us() - t_last_rx));
		if (n < 0 && errno == EAGAIN)
			return 0;
		if (n != sizeof(d)) {
			fprintf(stderr, "mdi publish failed: %s\n", strerror(errno));
			return 1;
		}
		if (!quiet)
			printf("mdi tx %08x %08x %08x %08x\n", d[0], d[1], d[2], d[3]);
		if (hs_trace && msg_armed && d[2] >> 24 == 6 && hs_txp < 6000) {
			uint32_t off = d[3] + 0x10000000u - DATA_PA, size = __builtin_bswap16(d[1] & 0xffff) + 6;
			if (off < DATA_SIZE && size <= DATA_SIZE - off) {
				const uint8_t *p = (const uint8_t *)(uintptr_t)(DATA + off);
				hs_txp++;
				printf("mdi txp %u %u:", (uint32_t)monotonic_ms(), size);
				for (uint32_t i = 0; i < size && i < 64; i++)
					printf(" %02x", p[i]);
				printf("\n");
			}
		}
		forwarded = (forwarded + 1) & 31;
	}
	return 0;
}

/* DSP -> firmware: completions, events, received descriptors */
static int mdi_pump(void)
{
	volatile uint32_t *dsp = (void *)(uintptr_t)MDI_DSP;
	struct rapuyama_mdi_status st;
	uint32_t d[4];
	ssize_t n;
	if (e72rr_ioctl(RR_S_MDI_STATUS_PUMP, mdi, RAPUYAMA_MDI_STATUS, &st)) {
		fprintf(stderr, "mdi status failed: %s\n", strerror(errno));
		return 1;
	}
	*dsp = (*dsp & 0xffff) | (st.dsp & 0xffff0000);
	if (st.tx_interrupts != seen_tx) {
		seen_tx = st.tx_interrupts;
		fw_enter0(FW_MDI_TX_IRQ);	/* AP descriptors consumed */
		schedule();
	}
	if (st.event_interrupts != seen_event) {
		seen_event = st.event_interrupts;
		printf("mdi event %u\n", seen_event);
		fw_enter0(FW_MDI_EVENT_IRQ);
		schedule();
	}
	while ((n = e72rr_read(RR_S_MDI_READ, mdi, d, sizeof(d))) == sizeof(d)) {
		if (msg_armed) {
			uint64_t t = now_us();
			if (!rx_since_wake++ && t_wake)
				lat_add(wake_rx, &wake_rx_max, (uint32_t)(t - t_wake));
			if (t_last_rx) {
				uint32_t gap = (uint32_t)(t - t_last_rx);
				if (gap > 15000 && gap < 200000)
					rx_gap_long++;
				if (gap < 200000 && gap > rx_gap_max)
					rx_gap_max = gap;
			}
			t_last_rx = t;
		}
		if (!quiet)
			printf("mdi rx %08x %08x %08x %08x\n", d[0], d[1], d[2], d[3]);
		if (((d[2] >> 24) & 0x1e) == 0x16)	/* the driver copied len + 10 bytes of the named buffer (mdi_rx_buffer) */
			win_shadow_sync(d[3] - 0x140000u, (uint32_t)__builtin_bswap16(d[1] & 0xffff) + 10);
		/* E5RT_RX_DUMP=1 (e72-linux): payload of DSP -> AP messages (type 16/17, already copied
		 * into the window by the driver), first 64 bytes, at most 4000 lines */
		{
			static int rx_dump = -1;
			static unsigned rx_dumped;
			if (rx_dump < 0)
				rx_dump = getenv("E5RT_RX_DUMP") != NULL;
			uint32_t off = d[3] - 0x140000u, len = (uint32_t)__builtin_bswap16(d[1] & 0xffff) + 10;
			if (rx_dump && rx_dumped < (dump_res_get() < 0 ? 4000u : 20000u) && ((d[2] >> 24) & 0x1e) == 0x16 &&
			    off < 0x80000u && len <= 0x80000u - off && len > 8 &&
			    dump_res_ok(((const uint8_t *)(uintptr_t)(DSP_BUF + off))[7])) {
				const uint8_t *pl = (const uint8_t *)(uintptr_t)(DSP_BUF + off);
				rx_dumped++;
				printf("rxfull %u %u:", (uint32_t)monotonic_ms(), len);
				for (uint32_t i = 0; i < len && i < 64; i++)
					printf(" %02x", pl[i]);
				printf("\n");
			}
		}
#if MEAS_TAP	/* copy before the firmware sees the frame; payload = the driver's copy in our DSP window */
		{
			uint32_t off = d[3] - 0x140000u;
			meas_tap_frame(d, off < 0x80000u ? (const uint8_t *)(uintptr_t)(DSP_BUF + off) : NULL,
				       off < 0x80000u ? 0x80000u - off : 0, now_us());
		}
#endif
		unsigned producer = *dsp & 31;
		volatile uint32_t *slot = dsp + 1 + (producer & 15) * 4;
		slot[0] = d[0]; slot[1] = d[1]; slot[2] = d[2]; slot[3] = d[3];
		*dsp = (*dsp & 0xffff0000) | ((producer + 1) & 31);
		mdi_rx_irq();
		schedule();
		sbif_service();
		if (mdi_forward())
			return 1;
	}
	if (n >= 0 || errno != EAGAIN) {
		fprintf(stderr, "mdi receive failed: %s\n", n < 0 ? strerror(errno) : "short read");
		return 1;
	}
	return mdi_forward();
}

/* firmware -> host: to the Phonet backend (/dev/rapuyama-isi) or printed */
static int backend = -1;
static int drain(void)
{
	volatile unsigned char *q = (void *)(uintptr_t)HOST_QUEUE;
	for (unsigned i = 0; i < 64 && q[16] != q[17]; i++) {
		unsigned char *r = receive();
		if ((uintptr_t)r < DATA || (uintptr_t)r > DATA + DATA_SIZE - 16)
			return 1;
		unsigned size = ((unsigned)r[4] | (unsigned)r[5] << 8) + 6;
		if (size < 10 || (uintptr_t)r + size > DATA + DATA_SIZE)
			return 1;
		if (!quiet) {
			printf("host rx (%u):", size);
			for (unsigned j = 0; j < size && j < 48; j++)
				printf(" %02x", r[j]);
			printf("\n");
		}
		if (backend >= 0 && e72rr_write(RR_S_ISI_WRITE, backend, r, size) != (ssize_t)size) {
			static unsigned dropped;	/* phonet0 down (nobody up yet) or full: drop, like a radio link */
			if (errno != ENETDOWN && errno != ENOBUFS && errno != EAGAIN) {
				fprintf(stderr, "backend write failed: %s\n", strerror(errno));
				return 1;
			}
			if (!dropped++ || !(dropped % 100))
				fprintf(stderr, "backend: %u host frame(s) dropped (%s)\n", dropped, strerror(errno));
		}
		release(r);
	}
	return 0;
}

/* SBIF RAM drives 9/10 (va cb600000 + cb67e000, 2 x 0x7e000) live at pa 0x11200000
 * (probe e5l2pt), below Linux RAM: map them read-only from /dev/mem and give the
 * firmware a private copy, the physical drives are never written (upstream
 * ramdrives_private) */
#define RAMDRIVES 0xcb600000u
#define RAMDRIVES_PA FW(0x11200000u, E72_RAMDRIVES_PA)
#define RAMDRIVES_SIZE 0xfc000u
static int ramdrives(void)
{
	const uint32_t expected[] = {RAMDRIVES, 0x200, 0x7e000, 0, RAMDRIVES + 0x7e000, 0x200, 0x7e000, 1};
	if (memcmp((void *)(uintptr_t)FW(0xc6823f3cu, E72_RAMDRIVE_TABLE), expected, sizeof(expected))) {
		fprintf(stderr, "unsupported SBIF RAM drive table\n");
		return 1;
	}
	/* e72-linux: /dev/mem -> the copy in e72rr.c (recorded; a replay takes the recorded bytes) */
	region(RAMDRIVES, RAMDRIVES_SIZE);
	if (e72rr_ramdrives(RAMDRIVES_PA, (void *)(uintptr_t)RAMDRIVES, RAMDRIVES_SIZE))
		return 1;
	const unsigned char *d = (void *)(uintptr_t)RAMDRIVES;
	printf("SBIF RAM drives 9/10: private copy of pa %08x, headers %02x%02x%02x%02x / %02x%02x%02x%02x\n", RAMDRIVES_PA,
	       d[0], d[1], d[2], d[3], d[0x7e000], d[0x7e001], d[0x7e002], d[0x7e003]);
	return 0;
}

static int serve(unsigned seconds);
static uint64_t monotonic_ms(void)
{
	if (e72rr_replaying())	/* e72-linux: as now_us */
		return e72rr_virtual_us() / 1000;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* e72-linux: the replay compares this CRC with the recorded one at checkpoint iterations (e72rr.h) */
static uint32_t checkpoint(uint32_t crc)
{
	const uint32_t own[3] = {forwarded, seen_tx, seen_event};
	crc = e72rr_crc32(crc, (const void *)(uintptr_t)(HOST_QUEUE - 0x2fu * 0x20u), 0x30 * 0x20);	/* 48 task queues */
	crc = e72rr_crc32(crc, (const void *)(uintptr_t)(SCHED + 2), 1);	/* current task */
	crc = e72rr_crc32(crc, (const void *)(uintptr_t)MDI_AP, 0x220);	/* both MDI rings */
	crc = e72rr_crc32(crc, (const void *)(uintptr_t)0xc603334cu, 8);	/* emulated counters */
	crc = e72rr_crc32(crc, own, sizeof(own));
	return isi_os_timer_checkpoint(isi_sim_checkpoint(crc));
}
static unsigned os_fired;	/* firmware timers expired on the Linux clock (E5RT_OS_CLOCK=1) */
/* offline: RAM drives from the low-memory dump (pa 0x11200000) */
static void ramdrives_from_dump(const char *dir)
{
	region(0xcb600000u, 0xfc000);
	fill(dir, "low-11200000.bin", FWL(0, E72_RAMDRIVES_DUMP_OFF), 0xcb600000u, 0xfc000);
}
static int live(const char *device, int probe_dev, int probe_res, unsigned seconds, const char *packet_device)
{
	if (ramdrives())
		return 1;
	sbif_attach();
	struct rapuyama_mdi_status st;
	uint32_t buffers = 1;
	mdi = e72rr_open(RR_S_OPEN_MDI, device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (mdi < 0) {
		perror(device);
		return 1;
	}
	/* copied buffers: the driver copies DSP rx payloads into our cb500000 window
	 * (and snapshots the whole window now) and our tx payloads into real RAM */
	/* E5RT_DSP_DIRECT=1: the real DSP buffer window (kernel mdi mmap, buffers mode 2) instead of the
	 * copy: on CELL_DCH the DSP reads/writes transport-block buffers no descriptor names (ring of
	 * 0xa84-byte buffers from cb531874, firmware structures c68628f0 + n*0x168); with the copy
	 * nothing passes on DCH (phone xg14..xg17), only FACH data inside descriptor payloads */
	if (getenv("E5RT_DSP_DIRECT")) {
		if (mmap((void *)(uintptr_t)DSP_BUF, 0x80000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, mdi, 0) == MAP_FAILED) {
			perror("mdi dsp window mmap");
			return 1;
		}
		buffers = 2;
		printf("DSP buffer window mapped directly\n");
	}
	if (e72rr_ioctl(RR_S_MDI_BUFFERS, mdi, RAPUYAMA_MDI_BUFFERS, &buffers) ||
	    e72rr_ioctl(RR_S_MDI_STATUS_SETUP, mdi, RAPUYAMA_MDI_STATUS, &st) || st.version != 2) {
		perror("mdi setup");
		return 1;
	}
	if (buffers != 1)
		dsp_get = 0;	/* direct window: nothing to copy */
	else if (!getenv("E5RT_NO_DSP_CLEAN") && (win_shadow = malloc(0x80000u)) != NULL) {
		memcpy(win_shadow, (const void *)(uintptr_t)DSP_BUF, 0x80000u);	/* the driver's snapshot */
		printf("DSP window write-back on clean (E5RT_NO_DSP_CLEAN=1 turns it off)\n");
	}
	*(volatile uint32_t *)(uintptr_t)MDI_AP = st.ap;
	*(volatile uint32_t *)(uintptr_t)MDI_DSP = (st.dsp & 0xffff0000) | (st.ap >> 16);
	forwarded = st.ap & 31;
	seen_tx = st.tx_interrupts;
	seen_event = st.event_interrupts;
	printf("mdi status ap=%08x dsp=%08x rx=%u tx=%u event=%u\n", st.ap, st.dsp, st.rx_interrupts, st.tx_interrupts, st.event_interrupts);
	if (probe_dev >= 0) {
		unsigned char m[] = {0x15, probe_dev, 0x6c, probe_res, 6, 0, 0, 0xa1, 1, 0xf0, 0x12, 0};
		void *p = allocate(sizeof(m));
		if (!p)
			return 1;
		memcpy(p, m, sizeof(m));
		printf("probe: version request to dev %02x resource %02x\n", probe_dev, probe_res);
		e72rr_alarm(2);
		send(p);
		e72rr_alarm(0);
	}
	if (getenv("E5RT_PERIPH_WATCH"))
		periph_init();
	if (packet_device) {
		backend = e72rr_open(RR_S_OPEN_BACKEND, packet_device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (backend < 0) {
			perror(packet_device);
			return 1;
		}
		printf("backend %s attached, serving %s\n", packet_device, seconds ? "a while" : "until killed");
		return serve(seconds);
	}
	for (uint64_t end = monotonic_ms() + seconds * 1000ull; e72rr_iter(RR_S_ITER_LIVE, monotonic_ms() < end, checkpoint);) {
		struct pollfd w[2] = {{.fd = mdi, .events = POLLIN | POLLPRI}, {.fd = isi_sim_fd(), .events = POLLIN}};
		log_ms = (uint32_t)monotonic_ms();
		if (e72rr_poll(RR_S_POLL_LIVE, w, isi_sim_embedded() ? 2 : 1, isi_sim_embedded() ? (int)isi_sim_timeout() : 100) < 0 && errno != EINTR)
			return 1;
		e72rr_alarm(2);
		sbif_service();
		isi_sim_service();
		isi_identity_report();
		os_fired += isi_os_timer_service();
		schedule();
		if (mdi_pump() || drain())
			return 1;
		e72rr_alarm(0);
	}
	if (e72rr_ioctl(RR_S_MDI_STATUS_END, mdi, RAPUYAMA_MDI_STATUS, &st))
		return 1;
	printf("mdi status ap=%08x dsp=%08x rx=%u tx=%u event=%u\n", st.ap, st.dsp, st.rx_interrupts, st.tx_interrupts, st.event_interrupts);
	printf("os timers fired %u\n", os_fired);
	return 0;
}

/* Phonet backend: frames from phonet0 (one per read, media 0x15, little endian length
 * at 4 counting the bytes after the first 6) into the firmware, host queue back out.
 * seconds 0 = until killed */
static int serve(unsigned seconds)
{
	static unsigned char frame[65541];
	/* e72-linux: in a replay the recording decides when the loop ends (e72rr_iter) */
	for (uint64_t end = monotonic_ms() + seconds * 1000ull;
	     e72rr_iter(RR_S_ITER_SERVE, (!seconds || monotonic_ms() < end) && !hs_stop, checkpoint);) {
		struct pollfd w[3] = {{.fd = mdi, .events = POLLIN | POLLPRI}, {.fd = backend, .events = POLLIN}, {.fd = isi_sim_fd(), .events = POLLIN}};
		if (e72rr_poll(RR_S_POLL_SERVE, w, isi_sim_embedded() ? 3 : 2, isi_sim_embedded() ? (int)isi_sim_timeout() : 100) < 0 && errno != EINTR)
			return 1;
		t_wake = now_us();
		log_ms = (uint32_t)(t_wake / 1000);
		rx_since_wake = 0;
		e72rr_alarm(2);
		sbif_service();
		isi_sim_service();
		isi_identity_report();
		os_fired += isi_os_timer_service();
		schedule();
		if (mdi_pump())
			return 1;
		if (w[1].revents & POLLIN) {
			ssize_t n = e72rr_read(RR_S_ISI_READ, backend, frame, sizeof(frame));
			if (n < 0 && errno != EAGAIN && errno != EINTR)
				return 1;
			if (n > 0) {
				if (n < 10 || ((unsigned)frame[4] | (unsigned)frame[5] << 8) + 6 != (unsigned)n) {
					fprintf(stderr, "backend: bad frame of %zd bytes\n", n);
					return 1;
				}
				if (!quiet) {
					printf("host tx (%zd):", n);
					for (ssize_t j = 0; j < n && j < 48; j++)
						printf(" %02x", frame[j]);
					printf("\n");
				}
				void *p = allocate(n);
				if (!p)
					return 1;
				if (msg_trace && (msg_trace == 2 ? frame[3] == 0xd9 && frame[9] == 0x20 : frame[3] == 0x31))
					msg_armed = 1;	/* E5RT_MSG_TRACE=data: from the first uplink user-data frame */
				memcpy(p, frame, n);
				send(p);
				if (mdi_pump())
					return 1;
			}
		}
		if (drain())
			return 1;
		e72rr_alarm(0);
		if (msg_trace)
			msg_trace_flush();
		probe_flush();	/* the probe ring is only filled while the message trace is armed */
		if (periph_watch)
			periph_check(msg_armed);
		if (hs_trace)
			hs_service(msg_armed);
		while (inv_log_printed < inv_log_n) {
			typeof(inv_log[0]) *v = &inv_log[inv_log_printed++];
			int in = v->start >= DSP_BUF && v->end < DSP_BUF + 0x80000u;
			printf("inv %u %08x..%08x %u%s", v->ms, v->start, v->end, v->end - v->start + 1, in ? " dsp:" : "");
			for (unsigned i = 0; in && i < 16 && i < v->end - v->start + 1; i++)
				printf(" %02x", v->head[i]);
			printf("\n");
		}
		if (fw_trace) {
			static uint64_t fw_next;
			fw_flush();
			if (monotonic_ms() >= fw_next) {	/* keep the flags on if the firmware rewrites them */
				fw_next = monotonic_ms() + 1000;
				fw_flags();
			}
		}
		static uint64_t dch_next;
		if (msg_armed && monotonic_ms() >= dch_next) {
			dch_next = monotonic_ms() + 5000;
			printf("dch %u ms: dsp gets %u (%llu bytes, errors %u, outside %u, ul skips %u); d8 %u, dl tb %u, e8 %u, ul 61 %u, puts %u; rx->61 ms <1/<2/<4/<8/<16/more %u/%u/%u/%u/%u/%u max %u us; wake->rx %u/%u/%u/%u/%u/%u max %u us; rx gaps >15 ms %u, max %u us\n",
			       (uint32_t)monotonic_ms(), dsp_gets, (unsigned long long)dsp_get_bytes, dsp_get_errors, dsp_get_outside, dsp_get_ul_skips, dch_d8, dl_tbs, dch_e8, dch_ul61, ul_puts,
			       lat61[0], lat61[1], lat61[2], lat61[3], lat61[4], lat61[5], lat61_max,
			       wake_rx[0], wake_rx[1], wake_rx[2], wake_rx[3], wake_rx[4], wake_rx[5], wake_rx_max, rx_gap_long, rx_gap_max);
			printf("pool2 gets %u, errors %u; last outside %08x..%08x\n", pool2_gets, pool2_errors, outside_last[0], outside_last[1]);
			{	/* e72-linux: task queues that are not empty (head/tail/count) + active timers */
				volatile unsigned char *q0 = (void *)(uintptr_t)(HOST_QUEUE - 0x2fu * 0x20u);
				printf("queues:");
				for (unsigned i = 0; i < 0x30; i++) {
					volatile unsigned char *qq = q0 + i * 0x20u;
					if (qq[16] != qq[17] || qq[28])
						printf(" %02x:%u/%u/%u", i, qq[16], qq[17], qq[28]);
				}
				printf("\n");
				isi_os_timer_dump();
				if (probe_n)
					probe_counts();
			}
			lat61_max = wake_rx_max = rx_gap_max = 0;
		}
	}
	if (msg_trace)
		printf("messages traced %u, dropped %u\n", msgs_printed, msgs_dropped);
	printf("uplink TB puts %u, errors %u%s\n", ul_puts, ul_put_errors, ul_put ? "" : " (off)");
	printf("dsp gets %u (%llu bytes), errors %u, outside window %u, uplink buffers skipped %u, invalidate calls %u%s\n", dsp_gets,
	       (unsigned long long)dsp_get_bytes, dsp_get_errors, dsp_get_outside, dsp_get_ul_skips, dsp_get_calls, dsp_get ? "" : " (off)");
	if (hs_trace)
		hs_summary();
	if (fw_trace) {
		fw_flush();
		fw_summary();
	}
	printf("os timers fired %u\n", os_fired);
	return 0;
}

static int e5rt_main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);	/* e72-linux: a log file keeps the last lines before a fault */
	/* e72-linux: E5RT_REC=<file> records the live mode, "--replay <file>" replays a recording with
	   the recorded argv and settings (e72rr.h); first, so the replay pins glibc's guard before use */
	int rr = e72rr_init(&argc, &argv);
	if (rr)
		return rr;
	if (getenv("E5RT_FIFO")) {	/* e72-linux: GSM/GPRS answers the DSP every 20 ms block */
		struct sched_param sp = {.sched_priority = atoi(getenv("E5RT_FIFO"))};
		if (sp.sched_priority < 1 || sp.sched_priority > 50 || sched_setscheduler(0, SCHED_FIFO, &sp))
			fprintf(stderr, "E5RT_FIFO: %s\n", strerror(errno));
		else
			fprintf(stderr, "SCHED_FIFO priority %d\n", sp.sched_priority);
	}
	int link = argc >= 4 && !strcmp(argv[2], "--mdi");
	quiet = getenv("E5RT_QUIET") != NULL;
	if (getenv("E5RT_NO_UL_PUT"))
		ul_put = 0;
	tx_dump = getenv("E5RT_TX_DUMP") != NULL;
	inv_log_on = getenv("E5RT_INV_LOG") != NULL;
	int os_test = argc == 3 && !strcmp(argv[2], "--os-timer-selftest") ? 1 :
		      argc == 3 && !strcmp(argv[2], "--os-timer-live-selftest") ? 2 : 0;
	const char *os_clock = getenv("E5RT_OS_CLOCK");
	int os_live = link && os_clock && !strcmp(os_clock, "1");
	const char *sim_device = link ? getenv("E5RT_SIM_DEVICE") : NULL;
	int identity_test = argc == 3 && !strcmp(argv[2], "--identity-selftest");
	int gea_test = argc == 3 && !strcmp(argv[2], "--gea-selftest");	/* e72-linux */
	int kasumi_test = (argc == 3 && !strcmp(argv[2], "--kasumi-selftest")) || gea_test;
	if (isi_identity_load(getenv("E5RT_IMEI_FILE"))) {
		fprintf(stderr, "invalid E5RT_IMEI_FILE (15 digits, Luhn)\n");
		return 2;
	}
	int soak = argc == 4 && !strcmp(argv[2], "--os-soak");
	int sim_backend_test = (argc == 3 && !strcmp(argv[2], "--sim-backend-selftest")) || soak;
	if (sim_device && !*sim_device)
		sim_device = NULL;
	if (os_live && !sim_device) {
		fprintf(stderr, "E5RT_OS_CLOCK=1 needs E5RT_SIM_DEVICE (firmware PMIC access spins on the hardware semaphore otherwise)\n");
		return 2;
	}
	/* upstream's SIM modes: simulated card (selftests) or the bridge (--sim-probe/--sim-reset <dev>) */
	int sim_mode = argc == 3 && !strcmp(argv[2], "--sim-selftest") ? 1 :
		       argc == 3 && !strcmp(argv[2], "--sim-reset-selftest") ? 2 :
		       argc == 4 && !strcmp(argv[2], "--sim-probe") ? 3 :
		       argc == 4 && !strcmp(argv[2], "--sim-reset") ? 4 : 0;
	if (argc != 2 && !link && !sim_mode && !os_test && !sim_backend_test && !identity_test && !kasumi_test && !(argc == 7 && !strcmp(argv[2], "--replay")) && !(argc == 3 && (!strcmp(argv[2], "--dsp-selftest") || !strcmp(argv[2], "--dsp-tx-selftest")))) {
		fprintf(stderr, "usage: e5rt <images dir> [--dsp-selftest | --dsp-tx-selftest | --mdi <dev> [--probe dev:res] [--seconds n, 0 = forever] [--backend /dev/rapuyama-isi]]\n");
		return 2;
	}
	/* e72-linux: stdout stays line-buffered (above; upstream made it unbuffered here: one write()
	   per printf piece on the phone) */
	stack_t alt = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
	sigaltstack(&alt, NULL);
	struct sigaction sa = {.sa_sigaction = failure, .sa_flags = SA_SIGINFO | SA_ONSTACK};
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGALRM, &sa, NULL);
	pool_dump = getenv("E5RT_POOL_DUMP");
	stop_signals(pool_dump ? terminate : hs_term);	/* else: leave the serve loop and print the summary */
	e72rr_alarm(15);

	image(argv[1], "10480000.bin", CODE, CODE_SIZE);
#if FW_E72
	if (e72_fw_check(e72_code_checks, sizeof(e72_code_checks) / sizeof(e72_code_checks[0])))
		return 2;
#endif
#if FW_071
	if (fw071_check())
		return 2;
#endif
	image(argv[1], FWL("1fd50000.bin", "17d50000.bin"), DATA, DATA_SIZE);
	image(argv[1], FWL("1ffe0000.bin", "17fe0000.bin"), SECURE, SECURE_SIZE);
	if (((uint8_t *)(uintptr_t)SCHED)[2] != 0x2f) {
		fprintf(stderr, "snapshot not idle (current task %02x)\n", ((uint8_t *)(uintptr_t)SCHED)[2]);
		return 1;
	}
#if FW_E72
	/* e72-linux: a task an interrupt preempted under Symbian at the moment of the snapshot. Its saved
	 * stack goes switch -> schedule -> E72_PREEMPT (c63c1a0a, the preemption entry), and that returns
	 * into Symbian's interrupt exit code, which is not here: the first time the task runs, it jumps
	 * there (rec/013: task 04, rec/017: task 09; return 8009d3e8, SIGSEGV when the task first runs).
	 * When the frame is the one of Symbian's modem interrupt wrapper (ROM 8009d390..8009d46c, see
	 * symbian_irq_exit), the return goes to symbian_irq_exit instead, which resumes the interrupted
	 * task code as that wrapper's exit would. Anything else: refuse the snapshot (reboot). */
	{
		unsigned bad = 0;
		for (unsigned t = 0; t < 48; t++) {
			uint32_t sp = *(const uint32_t *)(uintptr_t)(E72_TCB + t * 0x14 + 8);
			if (sp < DATA || sp > DATA + DATA_SIZE - 26 * 4 || (sp & 3))
				continue;	/* 0x2f: the Symbian SP; unused slots */
			const uint32_t *w = (const uint32_t *)(uintptr_t)sp;
			for (unsigned k = 0; k < 24; k++) {
				if (w[k] != ((E72_PREEMPT + 0xa) | 1))	/* the return after bl schedule */
					continue;
				uint32_t ret = w[k + 2];	/* pop {r4, pc} of E72_PREEMPT */
				int fw = ret >= 0xc6300000u && ret < E72_CODE_END;
				const uint32_t *f = w + k + 3;	/* the wrapper's frame, see symbian_irq_exit */
				uint32_t ipc = f[13], spsr = f[14];
				int wrapper = ret == E72_SYM_IRQ_EXIT && (uint32_t)(uintptr_t)(f + 25) <= DATA + DATA_SIZE &&
					      (spsr & 0x1f) == 0x1b && ipc >= 0xc6300000u && ipc < E72_CODE_END;
				fprintf(stderr, "snapshot: task %02x was preempted by an interrupt (sp %08x), it resumes at %08x%s\n",
					t, sp, ret, fw ? "" : wrapper ? " (Symbian interrupt exit: emulated)" : " outside the firmware (Symbian interrupt exit)");
				if (wrapper) {
					fprintf(stderr, "snapshot: task %02x interrupted at pc %08x%s cpsr %08x lr %08x sp %08x\n", t, ipc,
						spsr & 0x20 ? " (Thumb)" : "", spsr, f[0], (uint32_t)(uintptr_t)(f + 25));
					((uint32_t *)(uintptr_t)sp)[k + 2] = (uint32_t)(uintptr_t)symbian_irq_exit;
				} else if (!fw)
					bad++;
				break;
			}
		}
		if (bad) {
			fprintf(stderr, "snapshot unusable: %u task(s) would return into Symbian code; reboot the phone for a new snapshot\n", bad);
			return 3;
		}
		/* the snapshot caught the firmware inside an interrupt handler: the first schedule asserts
		 * "THIS_FUNCTION_CANNOT_BE_CALLED_FROM_INTERRUPT_CONTEXT" (os_rap.c:1400, rec/016: flag 1,
		 * rec/001..015 all 0) */
		if (*(const uint8_t *)(uintptr_t)E72_IN_IRQ) {
			fprintf(stderr, "snapshot unusable: taken inside a firmware interrupt handler (%08x = %u); reboot the phone for a new snapshot\n",
				E72_IN_IRQ, *(const uint8_t *)(uintptr_t)E72_IN_IRQ);
			return 3;
		}
	}
#endif
	/* I/O windows the firmware may touch: private anonymous pages, no hardware */
	region(0xc6018000, 0x4000);	/* SRAM, MDI rings */
	region(0xc6024000, 0x2000);	/* crypto */
	region(0xc6033000, 0x1000);	/* timers */
	if (!sim_mode && !sim_device && !sim_backend_test)
		region(0xc6038000, 0x1000);	/* SIM (sim modes: isi_sim_map traps it) */
	region(0xc6040000, 0x1000);	/* doorbells */
	region(0xc6060000, 0x1000);	/* INTC */
	region(0xc6e00000, 0x100000);
	region(0xc6f00000, 0x100000);	/* modem FIFO window */
	region(DSP_BUF, 0x100000);	/* DSP buffer window (cb500000..cb5fffff) */
	fw_entry_init();	/* e72-linux: firmware entry stack, hook veneers + stack, before any patch or call */
	/* its snapshot contents (probe e5l2pt): the firmware reads the DSP's allocation tags
	 * from these buffers, e.g. for tags still waiting to be returned */
	if (!(argc >= 4 && !strcmp(argv[2], "--mdi")) && !sim_mode && !os_test && !sim_backend_test && !identity_test && !kasumi_test)
		fill(argv[1], "low-10000000.bin", 0x140000, DSP_BUF, 0x80000);	/* pa 10140000 (live: the driver fills it) */
	fill(argv[1], FWL("1fb60000.bin", "17b60000.bin"), 0x130000, DSP_BUF + 0x80000, 0x50000);	/* pa 1fc90000 */
	if (sim_mode && isi_sim_open(sim_mode >= 3 ? argv[3] : NULL, 0)) {
		perror("SIM bridge");
		return 1;
	}
	if ((sim_device || sim_backend_test) && isi_sim_open(sim_device, 1)) {
		perror("SIM backend");
		return 1;
	}
	patches();
	if (getenv("E5RT_PROBES"))
		probes_install(getenv("E5RT_PROBES"));
	if (getenv("E5RT_MSG_TRACE") && (link || !strcmp(getenv("E5RT_MSG_TRACE"), "all"))) {
		msg_trace_install();
		if (!strcmp(getenv("E5RT_MSG_TRACE"), "all")) {	/* offline check: armed at once, printed at exit */
			msg_armed = 1;
			atexit(msg_trace_flush);
		}
	}
	if (getenv("E5RT_HS_TRACE") && (link || soak)) {
		hs_install();
		if (soak)	/* offline check of the cache-service traps */
			atexit(hs_summary);
	}
	if (os_test || os_live || soak)
		isi_os_timer_patches();
	if (link || soak || kasumi_test)
		isi_kasumi_patches();	/* no crypto accelerator in e5rt: software KASUMI */
	if (isi_identity_attach()) {
		fprintf(stderr, "unsupported identity reader\n");
		return 2;
	}
#if FW_E72 || FW_071	/* debug hook not mapped on the E72 / fw 071.003 (trace flag table, soak diagnostics) */
	if (getenv("E5RT_FW_TRACE"))
		fprintf(stderr, "E5RT_FW_TRACE: not available on the E72, ignored\n");
#else
	if (getenv("E5RT_FW_TRACE") && (link || soak)) {
		fw_trace_install(getenv("E5RT_FW_TRACE"));
		if (soak && fw_trace)
			atexit(fw_soak_report);
	}
#endif
	if (isi_sim_active()) {
		/* E5 SIM patch window: va c60f0000 = pa 0x100ec000 (Symbian page tables), executable */
		region(0xc60f0000u, 0x1000);
		fill(argv[1], FWL("100ec000.bin", "100db000.bin"), 0, 0xc60f0000u, 0x1000);
#if FW_E72
		if (e72_fw_check(e72_sim_checks, sizeof(e72_sim_checks) / sizeof(e72_sim_checks[0])))
			return 2;
#endif
		isi_sim_patches();
		if (isi_sim_map()) {
			perror("SIM register page");
			return 1;
		}
	}
	/* c6658dcc (bx-lr stub from patches(), 4-aligned): DSP buffer invalidate -> real window copy */
	if (getenv("E5RT_NO_DSP_GET") || getenv("E5RT_DSP_DIRECT"))
		dsp_get = 0;
	else if (link || getenv("E5RT_DSP_GET_TEST")) {
		trap(FW_DSP_INVALIDATE, (void (*)())dsp_get_veneer);
		printf("DSP buffer invalidate -> real window copy (RAPUYAMA_MDI_DSP_GET)\n");
	}
	__builtin___clear_cache((char *)(uintptr_t)CODE, (char *)(uintptr_t)(CODE + CODE_SIZE));
	if (mprotect((void *)(uintptr_t)CODE, CODE_SIZE, PROT_READ | PROT_EXEC)) {
		perror("mprotect");
		return 1;
	}
	fw_entry_seal();	/* all hook veneers are written */
	if (isi_sim_active()) {
		__builtin___clear_cache((char *)0xc60f0000u, (char *)0xc60f1000u);
		if (mprotect((void *)0xc60f0000u, 0x1000, PROT_READ | PROT_EXEC)) {
			perror("mprotect SIM patch");
			return 1;
		}
	}

	volatile unsigned char *q = (void *)(uintptr_t)HOST_QUEUE;
	if (link) {
		int probe_dev = -1, probe_res = 0;
		unsigned seconds = 10;
		const char *packet_device = NULL;
		for (int i = 4; i + 1 < argc; i += 2) {
			if (!strcmp(argv[i], "--probe") && sscanf(argv[i + 1], "%x:%x", &probe_dev, &probe_res) == 2)
				continue;
			if (!strcmp(argv[i], "--seconds"))
				seconds = atoi(argv[i + 1]);
			if (!strcmp(argv[i], "--backend"))
				packet_device = argv[i + 1];
		}
		e72rr_alarm(0);
		if (isi_sim_embedded())
			isi_sim_attach();
		if (os_live)
			isi_os_timer_attach();
#if MEAS_TAP
		meas_tap_init();	/* E5RT_MEAS_TAP=<file|fifo>, off by default */
#endif
		return live(argv[3], probe_dev, probe_res, seconds, packet_device);	/* e72-linux: END in main */
	}
	if (identity_test)
		return isi_identity_selftest();
#ifdef E72_FW091004
	if (gea_test)
		return isi_gea_selftest();
#endif
	if (kasumi_test)
		return isi_kasumi_selftest();
	if (soak) {
		if (hs_trace) {	/* each cache wrapper once through its trap: counts + arguments */
			static const uint32_t site[5] = {FW(0xc63ec10c, E72_HOST_SVC_58), FW(0xc63ec13e, E72_HOST_SVC_5C), FW(0xc63ec17c, E72_HOST_SVC_60), FW(0xc63ec1ba, E72_HOST_SVC_64), FW(0xc63ec1f8, E72_HOST_SVC_68)};
			for (unsigned i = 0; i < 5; i++)
				fw_enter3(site[i] | 1, 0xc6800000u + i, 0x100u + i, 7);
			hs_service(0);
			for (unsigned i = 0; i < 5; i++)
				if (hs_count[i] != 1) {
					fprintf(stderr, "hs trace selftest: wrapper %u counted %u\n", i, hs_count[i]);
					return 1;
				}
			printf("hs trace selftest: 5 cache wrappers trapped, arguments above\n");
			uint32_t r[8];	/* registers + flags across a trapped call, from assembly (not fw_enter:
					   it clears the very registers this checks; the trap stub runs no firmware code) */
			__asm__ volatile(
				"push {r4-r11}\n"
				"mov r7, %0\n"
				"ldr r0, =0x11111111\nldr r1, =0x22222222\nldr r2, =0x33333333\n"
				"ldr r4, =0x44444444\nldr r5, =0x55555555\nldr r12, =0xcccccccc\n"
#if FW_E72
				"ldr r6, =0xc63f117b\n"	/* E72_HOST_SVC_64 | 1 */
#elif FW_071
				"ldr r6, =" FW071_SVC64_STR "\n"	/* HOST_SVC_64 | 1, e5_fw071003.h */
#else
				"ldr r6, =0xc63ec1bb\n"
#endif
				"msr cpsr_f, #0xa0000000\n"	/* N and C set */
				"blx r6\n"
				"mrs r3, cpsr\n"
				"str r0, [r7]\nstr r1, [r7, #4]\nstr r2, [r7, #8]\nstr r3, [r7, #12]\n"
				"str r4, [r7, #16]\nstr r5, [r7, #20]\nstr r12, [r7, #24]\n"
				"pop {r4-r11}\n"
				"b 1f\n.ltorg\n1:\n"
				: : "r"(r) : "r0", "r1", "r2", "r3", "r12", "lr", "memory", "cc");
			if (r[0] != 0x11111111 || r[1] != 0x22222222 || r[2] != 0x33333333 || (r[3] & 0xf0000000) != 0xa0000000 ||
			    r[4] != 0x44444444 || r[5] != 0x55555555 || r[6] != 0xcccccccc) {
				fprintf(stderr, "hs trace selftest: veneer changed state: %08x %08x %08x cpsr %08x %08x %08x %08x\n", r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
				return 1;
			}
			printf("hs trace selftest: veneer keeps r0-r2 r4 r5 r12 and the flags\n");
			hs_snapshot("selftest");	/* private files only (no real windows offline) */
		}
		ramdrives_from_dump(argv[1]);
		sbif_attach();
		isi_sim_attach();
		isi_os_timer_offline();
		isi_os_timer_attach();
		alarm(0);
		uint64_t end = monotonic_ms() + atoi(argv[3]) * 1000ull;
		unsigned rounds = 0, guards = 0;
		for (unsigned t = 0; t < 48; t++)
			guards += !stack_guard_broken(t);
		printf("os soak: %u of 48 task stack guards intact\n", guards);
		while (monotonic_ms() < end) {
			poll(NULL, 0, isi_sim_timeout());
			alarm(2);
			sbif_service();
			isi_sim_service();
			isi_identity_report();
			os_fired += isi_os_timer_service();
			schedule();
			if (drain())
				return 1;
			alarm(0);
			rounds++;
			for (unsigned t = 0; t < 48; t++) {
				if (stack_guard_broken(t)) {
					fprintf(stderr, "os soak: task %u stack guard overwritten after %u rounds\n", t, rounds);
					return 1;
				}
			}
		}
		printf("os soak: %u rounds, os timers fired %u, no hang\n", rounds, os_fired);
		return 0;
	}
	if (sim_backend_test) {
		isi_sim_attach();
		return isi_sim_backend_selftest();
	}
	if (os_test)
		return os_test == 2 ? isi_os_timer_live_selftest() : isi_os_timer_selftest();
	if (sim_mode)
		return isi_sim_run(sim_mode == 2 || sim_mode == 4, 0);	/* 2/4 = reset (ATR), 1/3 = STATUS + SIM_APDU */
	if (argc == 7 && !strcmp(argv[2], "--replay")) {
		/* offline: deliver one DSP descriptor from the snapshot's DSP window, like mdi_pump */
		uint32_t d[4];
		for (int i = 0; i < 4; i++)
			d[i] = strtoul(argv[3 + i], NULL, 16);
		const unsigned char *b = (void *)(uintptr_t)(DSP_BUF + d[3] + 0x10000000u - 0x10140000u);
		printf("replay %08x %08x %08x %08x, buffer:", d[0], d[1], d[2], d[3]);
		for (int i = 0; i < 32; i++)
			printf(" %02x", b[i]);
		printf("\n");
		ramdrives_from_dump(argv[1]);
		sbif_attach();
		volatile uint32_t *ap = (void *)(uintptr_t)MDI_AP, *dsp = (void *)(uintptr_t)MDI_DSP;
		*ap = 0;
		*dsp = 0;
		unsigned producer = *dsp & 31;
		volatile uint32_t *slot = dsp + 1 + (producer & 15) * 4;
		slot[0] = d[0]; slot[1] = d[1]; slot[2] = d[2]; slot[3] = d[3];
		*dsp = (producer + 1) & 31;
		alarm(5);
		mdi_rx_irq();
		puts("rx irq returned");
		for (int r = 0; r < 20; r++) {
			schedule();
			sbif_service();
			while (*ap & 31) {	/* show what the firmware publishes */
				unsigned i = (*ap & 31) - 1;
				volatile uint32_t *t = ap + 1 + (i & 15) * 4;
				printf("fw publishes %08x %08x %08x %08x\n", t[0], t[1], t[2], t[3]);
				*ap = (*ap & ~31u) | i;
			}
			drain();
		}
		puts("replay done, no hang");
		return 0;
	}
	if (argc == 3)
		return !strcmp(argv[2], "--dsp-selftest") ? dsp_selftest() : dsp_tx_selftest();
	if (getenv("E5RT_PROBE")) {	/* one request, then schedule rounds, dump everything that arrives */
		unsigned char message[] = {0x15, 0, 0x6c, 0x15, 6, 0, 0, 0xa1, 1, 0xf0, 0x12, 0};
		void *p = allocate(sizeof(message));
		memcpy(p, message, sizeof(message));
		send(p);
		printf("after send: queue %u/%u/%u\n", q[16], q[17], q[28]);
		for (unsigned round = 0; round < 20; round++) {
			schedule();
			while (q[16] != q[17]) {
				unsigned char *r = receive();
				printf("round %u reply:", round);
				for (unsigned i = 0; i < 20; i++)
					printf(" %02x", r[i]);
				printf("\n");
				release(r);
			}
		}
		return 0;
	}
	printf("host queue: head %u tail %u count %u\n", q[16], q[17], q[28]);
	for (unsigned t = 1; t <= 100; t++) {
		/* media 0x15, rdev 0, sdev 0x6c (host), resource 0x15 (MTC), len 6,
		 * robj 0, sobj 0xa1, tid, COMMON_MESSAGE 0xf0, ISI_VERSION_GET_REQ 0x12 */
		unsigned char message[] = {0x15, 0, 0x6c, 0x15, 6, 0, 0, 0xa1, t, 0xf0, 0x12, 0};
		void *p = allocate(sizeof(message));
		if (!p) {
			fprintf(stderr, "allocator exhausted at %u\n", t);
			return 1;
		}
		memcpy(p, message, sizeof(message));
		send(p);
		if (q[16] == q[17] || q[28] != 1) {
			fprintf(stderr, "transaction %u: reply queue %u/%u/%u\n", t, q[16], q[17], q[28]);
			return 1;
		}
		unsigned char *reply = receive();
		if (t == 1) {
			printf("first reply at %p:", (void *)reply);
			for (unsigned i = 0; i < 16; i++)
				printf(" %02x", reply[i]);
			printf("\n");
		}
		if (reply[8] != (t & 255) || reply[9] != 0xf0 || reply[10] != 0x13) {
			fprintf(stderr, "transaction %u: not a version reply\n", t);
			return 1;
		}
		release(reply);
		if (q[28]) {
			fprintf(stderr, "transaction %u: queue not empty\n", t);
			return 1;
		}
	}
	puts("E5 native ARM firmware: 100 MTC version request/reply/free cycles passed");
	return 0;
}

/* e72-linux: every return of the runtime, an early one too (bad IMEI file, setup errors), ends a
 * recording with END "main returned <status>"; a replay compares its own return with it (e72rr.h).
 * Other modes: e72rr_end does nothing. */
int main(int argc, char **argv)
{
	int r = e5rt_main(argc, argv);
	e72rr_end(RR_END_RETURN, r);
	return r;
}
