// SPDX-License-Identifier: GPL-2.0-only
#ifndef RYISI_SIM_RUNTIME_H
#define RYISI_SIM_RUNTIME_H
#include "fwsel.h"	/* E5 / E72 firmware addresses: FW(e5, e72) */

#include <signal.h>
#include <stdint.h>

int isi_sim_active(void);
int isi_sim_open(const char *device,int embedded);
int isi_sim_embedded(void);
int isi_sim_fd(void);
unsigned int isi_sim_timeout(void);
void isi_sim_attach(void);
void isi_sim_service(void);
void isi_sim_rx_service(void);	/* e72-linux: RX FIFO portions during a card transaction (after schedule) */
int isi_sim_backend_selftest(void);
int isi_sim_map(void);
int isi_sim_fault(siginfo_t *info,void *context);
void isi_sim_patches(void);
void isi_sim_report(void);
int isi_sim_run(int reset,int cycle);
uint32_t isi_sim_checkpoint(uint32_t crc);	/* e72-linux: the replay's checkpoint CRC (e72rr.h) */
#endif