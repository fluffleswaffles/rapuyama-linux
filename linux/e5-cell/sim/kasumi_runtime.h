// SPDX-License-Identifier: GPL-2.0-only
#ifndef RYISI_KASUMI_RUNTIME_H
#define RYISI_KASUMI_RUNTIME_H
#include "fwsel.h"	/* E5 / E72 firmware addresses: FW(e5, e72) */

void isi_kasumi_patches(void);
int isi_kasumi_selftest(void);
#ifdef E72_FW091004
int isi_gea_selftest(void);
#endif
#endif