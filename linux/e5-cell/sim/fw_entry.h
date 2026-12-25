/* e72-linux: a deterministic firmware <-> C boundary. The flight recorder records on the phone and
 * replays the same binary under qemu-arm -cpu arm1176; the firmware only takes the same instruction
 * path there if nothing that depends on the process (stack placement, glibc's path, stale C
 * temporaries) reaches firmware registers or memory. Implemented in e5rt-sim.c, which every
 * runtime build links, so the compile lines stay as they are.
 *
 * C -> firmware: fw_enter(fn, a0, a1, a2, a3), fw_enter0..3, fw_entry for stack arguments. The
 * firmware scheduler stores the sp it was entered with in the idle TCB (task 0x2f, +8 = c68366a4)
 * and firmware frames land on whatever the caller's stack held; the Linux main stack is near
 * cf000000 on the phone (VMSPLIT_3G25) and near 407ff000 under qemu. So the outermost call parks
 * the C registers and sp in a static area and runs fn on FW_ENTRY_STACK (fixed, zero-filled); a
 * nested call (a C hook that calls firmware) stays on the current stack, with its own save slot.
 * fn starts with r0-r3 = the arguments (0 when unused), r4-r11 = r12 = 0, NZCV clear and
 * lr = a fixed return point in e5rt's text. Returns r0.
 *
 * Firmware -> C: isi_hook_redirect (thumb_redirect.h) for hooks that read the clock, do I/O, call
 * glibc or print. A plain redirect runs them on the firmware task stack: glibc's clock_gettime
 * alone leaves the SSP canary (AT_RANDOM, new every exec) and a path-dependent frame (svc on the
 * phone, whose kernel has no vDSO; qemu's vDSO) under the firmware sp, and the hook returns with
 * glibc temporaries in r1-r3/r12. The veneer runs the hook on HOOK_STACK and returns with
 * r1-r3 = r12 = 0 (r1 kept for a 64-bit result), NZCV clear; r0 (0 for a void hook) and r4-r11
 * as the hook left them.
 *
 * Fixed VAs, free between the code (ends c66bb000) and the data (c6800000), mapped by
 * fw_entry_init (MAP_FIXED_NOREPLACE, so a clash stops the start instead of overlapping):
 *   c66c0000  probe page, 64 KB (E5RT_PROBES, e5rt-sim.c)
 *   c66d0000  FW_ENTRY_GUARD, one PROT_NONE page: an entry stack overflow faults here
 *   c66d1000  FW_ENTRY_STACK, 60 KB, grows down from c66e0000
 *   c66e0000  HOOK_PAGE: the veneers, 32 slots of 128 bytes, read-only + exec once installed
 *   c66e1000  HOOK_STACK, 60 KB, grows down from c66f0000 (an overflow faults on the veneer page)
 *   c66f0000  MSG_TRACE_PAGE: the E5RT_MSG_TRACE trampoline (the firmware gets its address in r3)
 * No u suffix: the values are also pasted into assembler text. */
#ifndef FW_ENTRY_H
#define FW_ENTRY_H
#include <stdint.h>

#define FW_ENTRY_GUARD	0xc66d0000
#define FW_ENTRY_STACK	0xc66d1000
#define FW_ENTRY_TOP	0xc66e0000
#define HOOK_PAGE	0xc66e0000
#define HOOK_SLOT	128
#define HOOK_STACK	0xc66e1000
#define HOOK_TOP	0xc66f0000
#define MSG_TRACE_PAGE	0xc66f0000

/* fn (Thumb: bit 0 set) with r0-r3 = a0-a3 and n more arguments from more[] on the stack */
uint32_t fw_entry(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t fn, const uint32_t *more, unsigned int n);
static inline uint32_t fw_enter(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
	return fw_entry(a0, a1, a2, a3, fn, 0, 0);
}
static inline uint32_t fw_enter0(uint32_t fn) { return fw_entry(0, 0, 0, 0, fn, 0, 0); }
static inline uint32_t fw_enter1(uint32_t fn, uint32_t a0) { return fw_entry(a0, 0, 0, 0, fn, 0, 0); }
static inline uint32_t fw_enter2(uint32_t fn, uint32_t a0, uint32_t a1) { return fw_entry(a0, a1, 0, 0, fn, 0, 0); }
static inline uint32_t fw_enter3(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) { return fw_entry(a0, a1, a2, 0, fn, 0, 0); }

/* fw_entry calls it, when set, after every C -> firmware call returns (nested ones too), with fn, on
 * the C caller's stack, the result kept: the replay's observers (e72rr.c). NULL otherwise. */
extern void (*fw_entry_observer)(uint32_t fn);

/* maps the entry stack, the veneer page and the hook stack: before any patch or firmware call */
void fw_entry_init(void);
/* the veneers' state: [0] hooks active, [1] firmware sp of the outermost, [2] the firmware lr
 * (return address of the hooked call) of the latest hook */
extern uint32_t hook_ctl[4];
/* for diagnostics in a hook: the firmware code that called it (a C caller: its return address) */
#define FW_HOOK_CALLER() (hook_ctl[0] ? hook_ctl[2] : (uint32_t)(uintptr_t)__builtin_return_address(0))
/* veneer page read-only + exec: after the last isi_hook_redirect */
void fw_entry_seal(void);

/* glibc's SSP canary (__stack_chk_guard, from AT_RANDOM, new every exec), stored by its
 * instrumented functions (clock_gettime among them) in their frames: a replay sets the recorded
 * value first thing in main (main has no canary and __libc_start_main never returns to check its
 * own). The word is in static glibc's RELRO page: made writable for the store and read-only again. */
void e72_pin_stack_guard(uint32_t value);
#endif
