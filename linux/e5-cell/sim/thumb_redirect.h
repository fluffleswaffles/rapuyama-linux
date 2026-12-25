// SPDX-License-Identifier: GPL-2.0-only
#ifndef RYISI_THUMB_REDIRECT_H
#define RYISI_THUMB_REDIRECT_H
#include <stdint.h>
#include <string.h>
static inline unsigned int isi_thumb_redirect(void *code,uint32_t target){
	uintptr_t entry=(uintptr_t)code,branch=(entry+3)&~(uintptr_t)3;
	uint32_t load=0xe51ff004;

	if(branch!=entry){*(uint16_t *)entry=0x46c0;}
	*(uint16_t *)branch=0x4778;*(uint16_t *)(branch+2)=0x46c0;
	memcpy((void *)(branch+4),&load,4);memcpy((void *)(branch+8),&target,4);
	return branch+12-entry;
}
/* e72-linux: the same redirect through a generated veneer (e5rt-sim.c, see fw_entry.h) that runs
 * target on the private hook stack and returns with r1-r3/r12 cleared: for hooks that read the
 * clock, do I/O, call glibc or print. At most 4 arguments (they stay in r0-r3; a stack argument
 * would be left behind on the firmware stack). ISI_HOOK_R1: target returns 64 bits in r0:r1.
 * ISI_HOOK_VOID: target returns nothing, the firmware gets r0 = 0 (not the hook's leftover). */
#define ISI_HOOK_R1 1u
#define ISI_HOOK_VOID 2u
unsigned int isi_hook_redirect(void *code,uintptr_t target,unsigned int flags);
#endif