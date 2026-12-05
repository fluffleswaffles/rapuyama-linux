// SPDX-License-Identifier: GPL-2.0-only
/* ISASW's PA_SWD pet (c6262b38) answered as the kernel would: Linux owns the secure watchdog, and the real wrapper reads Symbian's kernel objects */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "swd_runtime.h"
#include "thumb_redirect.h"

#define SWD_TIMEOUT 240

static unsigned pets;
static uint32_t pet(void *request,uint32_t *response){
	uintptr_t output=(uintptr_t)response;
	(void)request;
	if(!((output>=0xc6700000 && output<=0xc6708000-8) || (output>=0xc6800000 && output<=0xc6c4d000-8))){return 0;}
	response[0]=1;
	response[1]=SWD_TIMEOUT|SWD_TIMEOUT<<16;
	if(!pets++){fputs("PA_SWD pet from ISASW answered locally; Linux pets the secure watchdog\n",stderr);}
	return 1;
}
int isi_swd_attach(void){
	void *entry=(void *)0xc6262b38;
	static const unsigned char expected[]={0xfe,0xb5,0x05,0x46,0x0e,0x46,0xf9,0x4c,0xf7,0x48,0xa0,0x60};
	if(memcmp(entry,expected,sizeof(expected))){return -1;}
	isi_thumb_redirect(entry,(uintptr_t)pet);
	puts("ISASW PA_SWD pet delegated to Linux");return 0;
}
