// SPDX-License-Identifier: GPL-2.0-only
#ifndef RYISI_OS_TIMER_RUNTIME_H
#define RYISI_OS_TIMER_RUNTIME_H
#include "fwsel.h"	/* E5 / E72 firmware addresses: FW(e5, e72) */
#include <stdint.h>

void isi_os_timer_patches(void);
int isi_os_timer_selftest(void);
void isi_os_timer_attach(void);
unsigned int isi_os_timer_service(void);
void isi_os_timer_dump(void);
void isi_os_timer_offline(void);
int isi_os_timer_live_selftest(void);
uint32_t isi_os_timer_checkpoint(uint32_t crc);	/* e72-linux: the replay's checkpoint CRC (e72rr.h) */

#endif
