/* E5 port of upstream linux/isi-runtime/sim_runtime.c (GPL-2.0-only): E6 addresses replaced with
 * E5 fw 101.003 ones (docs/devices/e5-00/cellular-map.md). E5 SIM buffers: data at +4 after the
 * count (E6 +0x20); irq enable/disable = c63d8442/c63d8460. Not yet checked line by line. */
// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <poll.h>
#include "sim_bridge.h"
#include "sim_runtime.h"
#include "thumb_mmio.h"
#include "thumb_redirect.h"
#include "fw_entry.h"
#include "e72rr.h"

static int device=-1;
static uint32_t handlers[6],enabled,sim_owner,sim_transaction,completion_event,fsm_event;
static int reset_mode,cycle_mode,embedded_mode;
static struct isi_sim_reg last_access;
static uint32_t last_pc,access_count;
static void timer_report(void);
static void sim_event(uint8_t kind,uint32_t value,uint32_t len);
static uint32_t word(uint32_t address);
/* e72-linux: serve iterations left in which the firmware counts as talking to the card: set by every
   access through the SIM MMIO trap, counted down by isi_sim_service. Context +0x30 (1 in 99.9 % of the
   iterations of rec/003) and IRQ b4 (82 %) do not tell a card exchange from idle */
#define SIM_IO_ITERATIONS	64
static unsigned int sim_io_recent;
void isi_sim_report(void){
	timer_report();
	fprintf(stderr,"SIM MMIO last: pc=%08x offset=%02x size=%u write=%u value=%08x count=%u\n",last_pc,last_access.offset,last_access.size,last_access.write,last_access.value,access_count);
}

static struct{
	uint32_t regs[12],pmic[2][32],pending,adc[19];
	unsigned char tx[64],rx[262];
	unsigned int tx_count,rx_count,rx_length,tx_length;
	int tx_event,rx_event;
	unsigned int voltage_count;uint32_t voltage_values[4];
} peer;
static _Noreturn void fatal(const char *what){fprintf(stderr,"SIM: %s, errno=%d\n",what,errno);e72rr_end(RR_END_EXIT,122);_exit(122);}
int isi_sim_active(void){return device!=-1;}
/* e72-linux: every read is recorded by call site (e72rr.h): the counters and the HAL timers the
   firmware sees come from here */
static uint64_t now_us(unsigned int site){
	uint64_t time;
	if(e72rr_clock(site,&time)){fatal("clock");}
	return time;
}

static uint64_t clock_epoch;
#ifdef E72_FW091004
/* e72-linux: the state of the c6033340 helper E72_C6033340_HELPER (literal c63bf694): +0 the last
   32 kHz count it read from c6033350, +0x10/+0x14 the 64-bit sum that c63bf5ee turns into 5 ms ticks
   (the ms clock c63c19c8, 143 callers, e.g. the GPRS MAC timer list of task 6) */
#define E72_CLK32_LAST	0xc6832d88u
#endif
static uint32_t clock_base;

static void counter(uint64_t time){
	if(!clock_epoch){
		clock_epoch=time;
#ifdef E72_FW091004
		/* e72-linux: the E72 twin of upstream's E6 c6826f78: the last 32 kHz count the firmware's helper
		   (c63bf592, live on the E72) saw under Symbian. Going on from it keeps the helper's delta small;
		   from 0 it would take the step as a 2^32 wrap and move the ms clock a day ahead */
		clock_base=*(volatile uint32_t *)E72_CLK32_LAST;
#else
		clock_base=0;	/* E5: upstream reads its saved 32 kHz count at E6 c6826f78; no E5 twin found */
#endif
	}
	uint64_t elapsed=time-clock_epoch;
	*(volatile uint32_t *)0xc603334c=(uint32_t)(elapsed*384/10);
	*(volatile uint32_t *)0xc6033350=clock_base+(uint32_t)(elapsed*32768/1000000);
}
static void delay(uint32_t microseconds){
	if(microseconds>1000000){fatal("invalid delay");}
	uint64_t end=now_us(RR_S_CLK_DELAY)+microseconds;
	/* e72-linux: the firmware is blocked in here and only sees the first counter value (it may set
	   clock_epoch) and the last one: those two reads are recorded, not the busy loop's */
	uint64_t time=now_us(RR_S_CLK_DELAY_FIRST);counter(time);
	if(time<end){if(e72rr_clock_until(RR_S_CLK_DELAY_END,end,&time)){fatal("clock");}counter(time);}
}
struct sim_timer{uint64_t deadline;uint32_t callback,period;};
static struct sim_timer timers[32];
static unsigned int timer_fires;
static void timer_report(void){
	fprintf(stderr,"SIM timers: fires=%u enabled=%02x now=%llu\n",timer_fires,enabled,(unsigned long long)now_us(RR_S_CLK_SIM_DIAG));
	for(unsigned int i=0;i<32;i++){
		if(timers[i].deadline){fprintf(stderr,"SIM timer %u: callback=%08x period=%u deadline=%llu\n",i,timers[i].callback,timers[i].period,(unsigned long long)timers[i].deadline);}
	}
}
static int firmware_code(uint32_t address){
	return (address>=0xc6300000 && address<FW(0xc66ae000, E72_CODE_END)) || (address>=0xc60f0000 && address<FW(0xc60f0db8, E72_SIM_PATCH_END));
}
static uint64_t sim_timer_create(uint32_t callback,uint32_t repeat,uint32_t microseconds){
	if(!firmware_code(callback) || repeat>1 || !microseconds || microseconds>1000000){fatal("invalid HAL timer");}
	for(unsigned int i=0;i<32;i++){
		if(!timers[i].deadline){
			timers[i]=(struct sim_timer){now_us(RR_S_CLK_HAL_CREATE)+microseconds,callback,repeat ? microseconds : 0};
			sim_event(3,callback,microseconds);
			return (uint64_t)callback<<32|i;
		}
	}
	fatal("HAL timer pool exhausted");
}
static uint32_t sim_timer_cancel(uint32_t handle){
	handle&=255;
	if(handle>=32 || !timers[handle].deadline){fatal("inactive HAL timer");}
	sim_event(6,timers[handle].callback,0);
	timers[handle].deadline=0;return 0;
}
static uint32_t sim_timer_remaining(uint32_t handle){
	handle&=255;if(handle>=32){fatal("invalid HAL timer handle");}
	uint64_t now=now_us(RR_S_CLK_HAL_REMAINING),end=timers[handle].deadline;
	return end>now ? end-now : 0;
}
static uint64_t sim_now;	/* e72-linux: the time of the last timer_service (no extra clock read) */
static void timer_service(void){
	uint64_t now=now_us(RR_S_CLK_HAL_SERVICE);counter(now);sim_now=now;
	for(unsigned int i=0;i<32;i++){
		struct sim_timer *timer=&timers[i];
		if(timer->deadline && timer->deadline<=now){
			uint32_t callback=timer->callback;
			sim_event(4,timer->callback,0);
			timer->deadline=timer->period ? now+timer->period : 0;timer_fires++;fw_enter0(callback);now=now_us(RR_S_CLK_HAL_FIRED);counter(now);
		}
	}
}

static unsigned int timer_wait(void){
	uint64_t now=now_us(RR_S_CLK_HAL_WAIT),wait=100000;
	for(unsigned int i=0;i<32;i++){
		if(timers[i].deadline){
			uint64_t remaining=timers[i].deadline>now ? timers[i].deadline-now : 0;
			if(remaining<wait){wait=remaining;}
		}
	}
	return (wait+999)/1000;
}

static void owner_complete(uint32_t owner,uint32_t event,uint32_t unused){
	(void)unused;if(owner!=sim_owner){fatal("unexpected SIM owner");}completion_event=event;
}

static void transaction_complete(uint32_t transaction,uint32_t event,uint32_t unused){
	(void)unused;if(transaction!=sim_transaction){fatal("unexpected SIM transaction");}fsm_event=event;
}

int isi_sim_embedded(void){return embedded_mode;}
int isi_sim_fd(void){return device>=0 ? device : -1;}
unsigned int isi_sim_timeout(void){
	unsigned int wait=timer_wait(),limit=device>=0 && sim_io_recent ? 1 : 2;	/* e72-linux: 1 ms while the card talks */
	return wait<limit ? wait : limit;
}
int isi_sim_open(const char *path,int embedded){
	embedded_mode=embedded;
	if(!path){
		device=-2;peer.regs[1]=0x0020a102;peer.regs[3]=0xae59;peer.regs[4]=6;peer.regs[5]=0x0f0f;
		peer.pmic[1][3]=0x45fd;peer.pmic[0][0x1c]=0x488;peer.pmic[0][0x1d]=2;peer.pmic[0][0x1e]=2;
		peer.rx[0]=0x90;peer.rx[1]=0;peer.rx_length=2;peer.tx_length=5;
		const char *rx=getenv("E5RT_PEER_RX");	/* simulated card's first reply, hex (e.g. 6c2a) */
		if(rx){unsigned int b,n=0;while(n<sizeof(peer.rx) && sscanf(rx+2*n,"%2x",&b)==1){peer.rx[n++]=b;}peer.rx_length=n;}
		return 0;
	}
	device=e72rr_open(RR_S_OPEN_SIM,path,O_RDWR|O_NONBLOCK|O_CLOEXEC);	/* e72-linux: recorded (e72rr.h) */
	if(device<0){return -1;}
	if(embedded){
		struct isi_sim_adc probe={19,0};
		if(e72rr_ioctl(RR_S_SIM_PROBE,device,ISI_SIM_ADC,&probe)!=-1 || errno!=EINVAL){e72rr_close(device);device=-1;errno=EPROTONOSUPPORT;return -1;}
	}
	return 0;
}

int isi_sim_map(void){
	return mmap((void *)0xc6038000,4096,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==MAP_FAILED ? -1 : 0;
}

/* e72-linux: site = the recorder's call site; pc = the firmware instruction for RR_S_SIM_TRAP */
static int reg_io(unsigned int site,uint32_t pc,struct isi_sim_reg *request){
	if(site==RR_S_SIM_TRAP){sim_io_recent=SIM_IO_ITERATIONS;}
	if(device>=0){return site==RR_S_SIM_TRAP ? e72rr_sim_mmio(device,pc,request) : e72rr_ioctl(site,device,ISI_SIM_REG,request);}
	if(request->offset>=48 || request->size>4 || !request->size){errno=EINVAL;return -1;}
	if(request->write){
		if(request->offset==0x20){
			if(peer.tx_count==sizeof(peer.tx)){errno=EMSGSIZE;return -1;}
			peer.tx[peer.tx_count++]=request->value;
		}else if(request->offset==8){peer.regs[2]&=~request->value;}
		else{
			uint32_t mask=request->size==4 ? 0xffffffffU : (1U<<(request->size*8))-1;
			peer.regs[request->offset/4]=(peer.regs[request->offset/4]&~mask)|(request->value&mask);
		}
	}else if(request->offset==0x24){
		if(peer.rx_count==peer.rx_length){errno=EIO;return -1;}
		request->value=peer.rx[peer.rx_count++];
	}else{
		request->value=peer.regs[request->offset/4];
		if(request->offset==0x10){request->value=(request->value&~0x38)|2;}
	}
	return 0;
}

static int pmic_io(unsigned int site,struct isi_sim_pmic *request){
	if(device>=0){return e72rr_ioctl(site,device,ISI_SIM_PMIC,request);}
	/* embedded: reads are unrestricted, like the bridge (rapuyama_sim.c allowlists writes only) */
	if(!(embedded_mode && !request->write && request->device>=1 && request->device<=2 && request->reg<0x20) && !((request->device==2 && (request->reg==3 || ((reset_mode || embedded_mode) && request->reg==1))) || (request->device==1 && (request->reg==0x1c || request->reg==0x1d || ((cycle_mode || embedded_mode) && request->reg==0x1e))))){errno=EPERM;return -1;}
	if(request->write){
		if(request->device==1 && request->reg==0x1e){
			if(peer.voltage_count==4){if(embedded_mode){peer.voltage_count=0;}else{errno=EMSGSIZE;return -1;}}
			peer.voltage_values[peer.voltage_count++]=request->value;
		}
		peer.pmic[request->device-1][request->reg]=request->value;
	}
	else{request->value=peer.pmic[request->device-1][request->reg];}
	return 0;
}

static uint32_t pmic_raw(uint32_t dev,uint32_t reg){
	struct isi_sim_pmic request={dev,reg,0,0};
	if(pmic_io(reg==3 ? RR_S_PMIC_GAZOO_MASK : RR_S_PMIC_GAZOO_PENDING,&request)){fprintf(stderr,"SIM PMIC read dev%u reg%02x\n",dev,reg);fatal("PMIC read");}
	return request.value&0xffff;
}
/* SIM-relevant firmware PMIC accesses for E5RT_SIM_TRACE: Gazoo pending/mask, SIM supply */
static int pmic_sim_reg(uint32_t dev,uint32_t reg){return (dev==2 && (reg==1 || reg==3)) || (dev==1 && reg>=0x1c && reg<=0x1e);}
static uint32_t pmic_read(uint32_t dev,uint32_t reg,uint32_t bits){
	if(bits>15){fatal("invalid PMIC width");}
	struct isi_sim_pmic request={dev,reg,0,0};	/* e72-linux: caller = the firmware's (the veneer's return address is ours) */
	if(pmic_io(RR_S_PMIC_READ,&request)){fprintf(stderr,"SIM PMIC read dev%u reg%02x caller=%08x\n",dev,reg,FW_HOOK_CALLER());fatal("PMIC read");}
	if(pmic_sim_reg(dev,reg)){sim_event(8,dev<<8|reg,request.value);}
	return request.value&((1U<<(bits+1))-1);
}
static volatile int watchdog_reported;
static volatile unsigned owned_writes,owned_reported;
static uint32_t pmic_write(uint32_t dev,uint32_t reg,uint32_t bits,uint32_t value){
	if(bits>15){fatal("invalid PMIC width");}
	if(embedded_mode && dev==1 && reg==0x17 && bits==15 && value==0x20){
		if(!watchdog_reported){watchdog_reported=1;}	/* firmware task stack: printed by isi_sim_service */
		return 1;
	}
	/* e72-linux: Gazoo PWMs (dev 2 reg 5 = channel 0, the E72 screen light; reg 0xa = channel 1) and
	   the vibra bridge (dev 2 reg 0x10) belong to Linux (e72-lights, the vibra driver): the firmware's
	   light/vibra HALs are answered without touching the PMIC (phone 2026-12-04: 2.05 = c950) */
	if(embedded_mode && dev==2 && (reg==0x05 || reg==0x0a || reg==0x10)){
		owned_writes++;
		return 1;
	}
	struct isi_sim_pmic request={dev,reg,value&((1U<<(bits+1))-1),1};
	if(pmic_sim_reg(dev,reg)){sim_event(8,1U<<16|dev<<8|reg,request.value);}
	if(pmic_io(RR_S_PMIC_WRITE,&request)){fprintf(stderr,"SIM PMIC write dev%u reg%02x value%04x caller=%08x\n",dev,reg,value,FW_HOOK_CALLER());fatal("PMIC write");}
	return 1;
}
static const unsigned char adc_channels[]={255,2,255,255,10,4,1,255,255,3,9,8,255,5,12,255,255,255,255,6,7,11,13,0,9,15,16,17,18};
static uint32_t adc_read(uint32_t channel){
	if(channel>=sizeof(adc_channels)){fatal("invalid firmware ADC channel");}
	unsigned hardware=adc_channels[channel];
	if(hardware==255){return 0;}
	struct isi_sim_adc request={hardware,0};
	if(device>=0){if(e72rr_ioctl(RR_S_ADC,device,ISI_SIM_ADC,&request)){fatal("Linux ADC read");}}
	else{request.value=peer.adc[hardware];}
	if(request.value>1023){fatal("invalid Linux ADC sample");}
	return request.value;
}


static int mdi_irq(uint32_t number){return embedded_mode && (number==19 || number==21 || number==23);}
static unsigned int irq_index(uint32_t number){if(number<0xb1 || number>0xb6){fprintf(stderr,"SIM IRQ number %u\n",number);fatal("invalid IRQ");}return number-0xb1;}
static uint32_t irq_register(uint32_t number,uint32_t handler){
	if(mdi_irq(number)){
		uint32_t expected=number==19 ? FW(0xc63c8f6d, E72_FW_MDI_RX_IRQ) : number==21 ? FW(0xc63c9031, E72_FW_MDI_TX_IRQ) : FW(0xc63c8e0d, E72_FW_MDI_EVENT_IRQ);
		if((handler&~1U)!=(expected&~1U)){fatal("unexpected MDI handler");}
		return 0;
	}
	unsigned int index=irq_index(number);
	if(!((handler>=0xc6300000 && handler<FW(0xc66ae000, E72_CODE_END)) || (handler>=0xc60f0000 && handler<FW(0xc60f0db8, E72_SIM_PATCH_END)))){fatal("invalid IRQ callback");}
	handlers[index]=handler;return 0;
}
static void irq_site(unsigned int site,uint32_t number,int enable){

	if(mdi_irq(number)){return;}
	unsigned int index=irq_index(number);
	if(enable){enabled|=1U<<index;}else{enabled&=~(1U<<index);}
	sim_event(2,number,enable);
	if(device>=0){
		struct isi_sim_irq request={number,enable};
		if(e72rr_ioctl(site,device,ISI_SIM_IRQ,&request)){fatal("IRQ control");}
	}else if(enable){
		if(number==0xb6 && peer.tx_count+1==peer.tx_length && !peer.tx_event){peer.pending|=1U<<index;peer.tx_event=1;}
		if(number==0xb4 && peer.tx_count==peer.tx_length && peer.rx_count<peer.rx_length){peer.pending|=1U<<index;peer.rx_event=1;}
	}
}
static void irq_control(uint32_t number,int enable){irq_site(RR_S_IRQ,number,enable);}
static void irq_enable(uint32_t number){irq_control(number,1);}
static void irq_disable(uint32_t number){irq_control(number,0);}

static uint32_t sim_irq_bind(uint32_t number,uint32_t handler,uint32_t priority){
	unsigned int index=irq_index(number);
	if(priority!=2){fatal("unsupported SIM IRQ priority");}
	if(!handler){irq_disable(number);handlers[index]=0;return 0;}
	return irq_register(number,handler);
}
/* e72-linux: every SIM HAL hook reads the clock, talks to the bridge or prints on errors: through a
   veneer onto the private hook stack (no glibc frame under the firmware sp, r1-r3/r12 cleared) */
static void patch(uint32_t address,uintptr_t target,unsigned int flags){isi_hook_redirect((void *)address,target,flags);}
void isi_sim_patches(void){
	const unsigned char irq_entry[]={0xf8,0xb5,0x04,0x46,0x0d,0x46,FWB(0xd4,0xdc,IRQ_BIND_6),0x4f};	/* E5: same code, own literal offset */
	if(memcmp((void *)FW(0xc63ebf44, E72_HOST_IRQ_BIND),irq_entry,sizeof(irq_entry))){fatal("unsupported host IRQ wrapper");}
	if(memcmp((void *)(uintptr_t)*(uint32_t *)FW(0xc63ec5e0, E72_ADC_MAP_LITERAL),adc_channels,sizeof(adc_channels))){fatal("unsupported ADC channel map");}
	patch(FW(0xc63ec534, E72_ADC_READ),(uintptr_t)adc_read,0);
	patch(FW(0xc63ec6b0, E72_PMIC_READ),(uintptr_t)pmic_read,0);patch(FW(0xc63ec64a, E72_PMIC_WRITE),(uintptr_t)pmic_write,0);
	patch(FW(0xc63ebf44, E72_HOST_IRQ_BIND),(uintptr_t)sim_irq_bind,0);
	patch(FW(0xc63d83e8, E72_IRQ_REGISTER),(uintptr_t)irq_register,0);patch(FW(0xc63d8442, E72_IRQ_ENABLE),(uintptr_t)irq_enable,ISI_HOOK_VOID);patch(FW(0xc63d8460, E72_IRQ_DISABLE),(uintptr_t)irq_disable,ISI_HOOK_VOID);	/* E5: enable writes INTC +0xc, disable +0x10 */
	patch(FW(0xc63d7ace, E72_DELAY),(uintptr_t)delay,ISI_HOOK_VOID);
	patch(FW(0xc63d6ec0, E72_SIM_TIMER_CREATE),(uintptr_t)sim_timer_create,ISI_HOOK_R1);patch(FW(0xc63d6fba, E72_SIM_TIMER_CANCEL),(uintptr_t)sim_timer_cancel,0);patch(FW(0xc63d7084, E72_SIM_TIMER_REMAINING),(uintptr_t)sim_timer_remaining,0);	/* create: r0:r1 */
	if(!embedded_mode){patch(FW(0xc638bfa0, E72_SIM_OWNER_DONE),(uintptr_t)owner_complete,ISI_HOOK_VOID);patch(FW(0xc638c270, E72_SIM_TXN_DONE),(uintptr_t)transaction_complete,ISI_HOOK_VOID);}
}

/* E5RT_SIM_TRACE=1: card traffic summary, no data bytes (IMSI, RAND/AUTN stay out of logs):
   a TX run shows its 5-byte header only, an RX run its length, first byte and last two (status) */
static int apdu_trace;
enum{EV_RX,EV_TX,EV_IRQ,EV_TIMER,EV_FIRE,EV_HANDLER,EV_CANCEL,EV_REG,EV_PMIC};
static uint32_t last_reg_key,last_reg_value,reg_repeats;
static struct{uint8_t kind,head[5],tail[2];uint32_t len,value,ms;}runs[256];
static volatile unsigned int runs_head,runs_tail;
static unsigned int events_printed;
static struct{int open,tx;unsigned int len,seen;uint8_t head[5],tail[2];uint32_t ms;}run;
static void sim_event(uint8_t kind,uint32_t value,uint32_t len){
	if(!apdu_trace || runs_head-runs_tail>=256){return;}
	typeof(runs[0]) *r=&runs[runs_head%256];
	r->kind=kind;r->value=value;r->len=len;r->ms=(uint32_t)(now_us(RR_S_CLK_SIM_EVENT)/1000);
	runs_head++;
}
static void run_close(void){
	if(!run.open){return;}
	run.open=0;
	if(runs_head-runs_tail>=256){return;}
	typeof(runs[0]) *r=&runs[runs_head%256];
	r->kind=run.tx ? EV_TX : EV_RX;r->len=run.len;memcpy(r->head,run.head,5);memcpy(r->tail,run.tail,2);r->ms=run.ms;
	runs_head++;
}
static void run_byte(int tx,uint8_t byte){
	if(run.open && run.tx!=tx){run_close();}
	if(!run.open){run.open=1;run.tx=tx;run.len=0;run.ms=(uint32_t)(now_us(RR_S_CLK_SIM_EVENT)/1000);}
	if(run.len<5){run.head[run.len]=byte;}
	run.tail[0]=run.tail[1];run.tail[1]=byte;run.len++;
}
static uint32_t traced_state=0xffffffff;
static uint32_t embedded_context;
static void apdu_trace_flush(void){
	if(!apdu_trace){return;}
	if(run.open && run.seen==run.len){run_close();}
	run.seen=run.len;
	if(embedded_context && word(embedded_context+0x30)!=traced_state){
		traced_state=word(embedded_context+0x30);
		fprintf(stderr,"sim %u state %u (+40 %u +44 %u +4c %u +50 %u)\n",(uint32_t)(now_us(RR_S_CLK_SIM_EVENT)/1000),traced_state,
			word(embedded_context+0x40),word(embedded_context+0x44),word(embedded_context+0x4c),word(embedded_context+0x50));
	}
	while(runs_tail!=runs_head){
		typeof(runs[0]) *r=&runs[runs_tail%256];
		runs_tail++;
		if(events_printed++>=4000){continue;}
		switch(r->kind){
		case EV_TX:
			/* only a run of exactly 5 bytes is an APDU header; longer runs are data phases (RAND/AUTN,
			   keys): length only (before 2026-11-11 their first 5 bytes were printed) */
			if(r->len==5){fprintf(stderr,"sim %u > %02x %02x %02x %02x %02x\n",r->ms,r->head[0],r->head[1],r->head[2],r->head[3],r->head[4]);}
			else{fprintf(stderr,"sim %u > (%u bytes)\n",r->ms,r->len);}
			break;
		case EV_RX:
			if(r->len==1){fprintf(stderr,"sim %u < %02x\n",r->ms,r->tail[1]);}
			else{fprintf(stderr,"sim %u < %u bytes, first %02x, ends %02x %02x\n",r->ms,r->len,r->head[0],r->tail[0],r->tail[1]);}
			break;
		case EV_IRQ:fprintf(stderr,"sim %u irq %x %s\n",r->ms,r->value&255,r->len ? "on" : "off");break;
		case EV_TIMER:fprintf(stderr,"sim %u timer %08x in %u us\n",r->ms,r->value,r->len);break;
		case EV_FIRE:fprintf(stderr,"sim %u timer %08x fires\n",r->ms,r->value);break;
		case EV_CANCEL:fprintf(stderr,"sim %u timer %08x cancelled\n",r->ms,r->value);break;
		case EV_REG:fprintf(stderr,"sim %u reg %s %02x = %08x%s\n",r->ms,(r->value>>8)&1 ? "W" : "R",r->value&255,r->len,r->value>>16 ? " (repeated)" : "");break;
		case EV_PMIC:fprintf(stderr,"sim %u pmic %s %u.%02x = %04x\n",r->ms,r->value>>16 ? "W" : "R",(r->value>>8)&255,r->value&255,r->len);break;
		case EV_HANDLER:fprintf(stderr,"sim %u handler %x (pending %x)\n",r->ms,r->value,r->len);break;
		}
	}
}
/* e72-linux: the firmware reads RX portions blindly: after the 2-byte head of a reply it takes 16 bytes
   per RX handler call. A b4 interrupt latched while the line was off (threshold 1, two more bytes already
   in) ran that handler with 2 bytes in the FIFO (rec/012 76.299 s, AUTHENTICATE): 14 reads of an empty
   FIFO returned stale slots, the pointers crossed and the firmware's SIM link hung until reboot (no
   APDU again, every Authentication Request unanswered -> Location Updating Reject #111). The real
   controller presumably stalls such a read until the byte arrives; here a read of the data register
   with the FIFO empty polls the pointers (reg 0x28, low byte producer, high byte consumer) until a byte
   is there. Bounded by a poll count, not time (no clock record needed in a replay): one poll is a
   few us, the card sends about 10 bytes per ms. */
#define SIM_FIFO_WAIT_POLLS	4000u
static void rx_fifo_wait(void){
	static unsigned int waits,timeouts;
	for(unsigned int i=0;i<SIM_FIFO_WAIT_POLLS;i++){
		struct isi_sim_reg request={0x28,2,0,0};
		if(reg_io(RR_S_REG_RX_BATCH,0,&request)){fatal("RX FIFO read");}
		if((request.value&31)!=((request.value>>8)&31)){
			if(i && ++waits<=8){fprintf(stderr,"SIM: RX FIFO empty on a data read, byte arrived after %u polls (%u)\n",i,waits);}
			return;
		}
	}
	if(++timeouts<=8){fprintf(stderr,"SIM: RX FIFO empty on a data read, no byte after %u polls (%u)\n",SIM_FIFO_WAIT_POLLS,timeouts);}
}
int isi_sim_fault(siginfo_t *info,void *context){
	uint32_t address=(uint32_t)(uintptr_t)info->si_addr;
	if(!isi_sim_active() || address<0xc6038300 || address>=0xc6038330){return 0;}
	ucontext_t *uc=context;
	_Static_assert(offsetof(ucontext_t,uc_mcontext.arm_pc)-offsetof(ucontext_t,uc_mcontext.arm_r0)==15*4,"ARM signal register layout");
	uint32_t *regs=(uint32_t *)&uc->uc_mcontext.arm_r0,pc=regs[15];
	if(!(uc->uc_mcontext.arm_cpsr&32) || !((pc>=0xc6300000 && pc<FW(0xc66adffe, (E72_CODE_END-2u))) || (pc>=0xc60f0000 && pc<FW(0xc60f0db6, (E72_SIM_PATCH_END-2u))))){return 0;}
	struct isi_mmio access;
	if(!isi_thumb_mmio(*(uint16_t *)pc,regs,&access) || access.address!=address){fatal("unsupported MMIO instruction");}
	struct isi_sim_reg request={access.address-0xc6038300,access.size,access.value,access.write};
	if(device>=0 && !request.write && request.offset==0x24){rx_fifo_wait();}
	last_pc=pc;access_count++;last_access=request;
	if(reg_io(RR_S_SIM_TRAP,pc,&request)){
		fprintf(stderr,"SIM MMIO: pc=%08x offset=%02x size=%u write=%u value=%08x\n",pc,request.offset,request.size,request.write,request.value);
		fatal("register transfer");
	}
	if(apdu_trace && (request.offset==0x20 || request.offset==0x24)){run_byte(request.offset==0x20,(uint8_t)request.value);}
	else if(apdu_trace){	/* control registers; identical consecutive accesses (status polls) logged once, then once more as "repeated" */
		uint32_t key=request.offset|request.write<<8;
		if(key==last_reg_key && request.value==last_reg_value){if(++reg_repeats==1){sim_event(7,key|1U<<16,request.value);}}
		else{last_reg_key=key;last_reg_value=request.value;reg_repeats=0;sim_event(7,key,request.value);}
	}
	last_access=request;isi_thumb_mmio_finish(&access,regs,request.value);return 1;
}

static void hardware_snapshot(const char *stage){
	if(device<0){return;}
	fprintf(stderr,"SIM hardware %s:",stage);
	const uint32_t offsets[]={4,8,0xc,0x10,0x14,0x28};
	for(unsigned int i=0;i<sizeof(offsets)/sizeof(offsets[0]);i++){
		struct isi_sim_reg request={offsets[i],offsets[i]==0x28 ? 2 : 4,0,0};
		if(reg_io(RR_S_REG_DIAG,0,&request)){fatal("diagnostic register read");}
		fprintf(stderr," %02x=%08x",request.offset,request.value);
	}
	fprintf(stderr," pmic1.1c=%04x pmic1.1d=%04x pmic2.1=%04x pmic2.3=%04x enabled=%02x\n",pmic_read(1,0x1c,15),pmic_read(1,0x1d,15),pmic_read(2,1,15),pmic_read(2,3,15),enabled);
}
static int private_ram(uint32_t address,uint32_t size){return address>=0xc6800000 && address<=0xc6a80000-size;}
static uint32_t word(uint32_t address){return *(uint32_t *)address;}
static int gazoo_poll;

static struct{uint32_t us,what,fifo;}trace[96];
static unsigned int traced;
static void trace_event(uint32_t what){
	if(traced==sizeof(trace)/sizeof(trace[0])){return;}
	struct isi_sim_reg request={0x28,2,0,0};
	if(device>=0 && reg_io(RR_S_REG_TRACE,0,&request)){fatal("trace FIFO read");}
	trace[traced++]=(typeof(trace[0])){(uint32_t)now_us(RR_S_CLK_SIM_TRACE),what,request.value};
}

/* PMIC (Gazoo) SIM interrupts, as the firmware dispatcher c63ec9d2 does it: id 13..15 = mask bit
   0x2000>>(id-13) in device 2 regs 1 (pending) / 3 (mask), handler at c683d280 + 8 + id*4.
   (Before 2026-11-11 the handler slot was one too far: bit 0x1000 = id 14, the deferred-start
   resume the SIM start routine c638cd1f unmasks, ran id 15's handler instead.) */
static void gazoo_service(void){
	/* like the hardware: the pending register is only read when an unmasked SIM id can fire (it
	   may clear on read; xg10: a masked id 14 event read away here never resumed the data phase) */
	uint32_t mask=pmic_raw(2,3);
	if((mask&0x3800)==0x3800){return;}
	uint32_t pending=pmic_raw(2,1)&~mask&0x3800;
	for(unsigned int id=13;id<=15;id++){
		if(!(pending&(0x2000>>(id-13)))){continue;}
		trace_event(0x100|id);sim_event(5,0x100|id,pending);
		uint32_t handler=word(FW(0xc683d280, E72_PMIC_IRQ_TABLE)+8+id*4);
		if(!firmware_code(handler)){fatal("Gazoo SIM handler");}
		fw_enter0(handler);
	}
}

/* e72-linux: the firmware's SIM driver has no timeout for a reply that stops: when the RX FIFO overflowed
   before its first read (the runtime got no cpu for 12 ms at the start of a 74-byte STATUS reply, the FIFO
   wrapped twice, rec/007 398.84 s; rec/003 154.0 s), it sees a few bytes, waits for the rest that will never
   come, and the SIM link is dead until reboot (no APDU again; GMM attach and anything else needing the card
   hangs). Bytes left in the FIFO with the pointers unchanged for SIM_STALL_US while the firmware keeps
   polling (SIM_STALL_READS reads here: it is still in the transaction) = that state; idle, 2 stale bytes may
   sit there for the 25 s between STATUS commands with a read or two (rule checked on rec/001-007: fires at
   156.0 s in rec/003 and 400.9 s in rec/007, nowhere else). Reported once
   on stderr and, live only, by creating E5RT_SIM_STALL_FILE (e72-mobile-boot.sh: $RUN/sim-stalled;
   e72-gprsd and the desktop show it). Idle between commands the FIFO is empty. */
#define SIM_STALL_US	2000000u
#define SIM_STALL_READS	100u
static void sim_stall_check(uint32_t value,uint32_t pending){
	static uint32_t last=~0u,reads;static uint64_t since;static int reported;
	if(!pending || reported){last=~0u;return;}
	if(value!=last){last=value;since=sim_now;reads=0;return;}
	if(++reads<SIM_STALL_READS || sim_now-since<SIM_STALL_US){return;}
	reported=1;
	fprintf(stderr,"SIM: receive stalled: %u byte(s) in the RX FIFO, pointers %04x unchanged for %u s; the firmware's SIM link is lost until reboot (RX FIFO overflow at the start of a card reply?)\n",
		pending,value,SIM_STALL_US/1000000);
	const char *flag=getenv("E5RT_SIM_STALL_FILE");
	if(flag && *flag && !e72rr_replaying()){
		FILE *f=fopen(flag,"w");
		if(f){fprintf(f,"%u %04x\n",pending,value);fclose(f);}
	}
}
static int rx_batch_ready(uint32_t context){
	uint32_t batch=word(context+0x50),depth=word(context+0x74);
	if(!(enabled&(1U<<3)) || !batch || depth!=32 || batch>=depth){return 0;}
	struct isi_sim_reg request={0x28,2,0,0};
	if(reg_io(RR_S_REG_RX_BATCH,0,&request)){fatal("RX FIFO read");}
	uint32_t producer=request.value&255,consumer=(request.value>>8)&255;
	if(producer>=depth || consumer>=depth){return 0;}
	sim_stall_check(request.value,(producer-consumer)&(depth-1));
	return ((producer-consumer)&(depth-1))>=batch;
}
void isi_sim_attach(void){
	uint32_t pointer=word(FW(0xc638d46c, E72_SIM_CTX_LITERAL));
	if(!private_ram(pointer,4) || !private_ram(embedded_context=word(pointer),0x114)){fatal("embedded SIM context");}
	const uint32_t initial_handlers[]={FW(0xc638d254, (E72_SIM_POOL+20u)),FW(0xc638d250, (E72_SIM_POOL+16u)),FW(0xc638d240, E72_SIM_POOL),FW(0xc638d244, (E72_SIM_POOL+4u)),FW(0xc638d24c, (E72_SIM_POOL+12u)),FW(0xc638d248, (E72_SIM_POOL+8u))};
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}

	if(device>=0 && word(embedded_context+0x30)==0){pmic_write(2,1,15,0x1000);}
	apdu_trace=getenv("E5RT_SIM_TRACE")!=NULL;
	fprintf(stderr,"SIM backend attached: context=%08x state=%u ready=%u\n",embedded_context,word(embedded_context+0x30),word(embedded_context+0x78));
}

#define SIM_RX_PASSES	8	/* passes per call: 8 portions = 128 bytes, more than one card reply */
static int sim_dispatch(void);
void isi_sim_service(void){
	if(watchdog_reported==1){fprintf(stderr,"PMIC watchdog feed delegated to Linux\n");watchdog_reported=2;}
	if(owned_writes && !owned_reported){fprintf(stderr,"PMIC light/vibra writes left to Linux\n");owned_reported=1;}
	if(!embedded_mode){return;}
	apdu_trace_flush();
	timer_service();
	/* live: PMIC SIM events wait while a card transaction runs (state 1). xg11: id 14 dispatched by
	   this poll in the middle of a 45-byte reply made its handler power the card down after 20 bytes;
	   on the phone the UART interrupts would have completed the transfer first */
	if(device<0 || word(embedded_context+0x30)!=1){gazoo_service();}
	if(device>=0){
		if(sim_io_recent){sim_io_recent--;}
		/* e72-linux: as long as a portion follows a portion (the card keeps sending), take it now */
		for(unsigned int n=0;n<SIM_RX_PASSES && sim_dispatch();n++){}
		return;
	}
	uint32_t pending=peer.pending;peer.pending=0;
	for(unsigned int i=0;i<6;i++){
		if((pending&enabled&(1U<<i)) && handlers[i]){
			sim_event(5,i,pending);
			fw_enter0(handlers[i]);
			if(enabled&(1U<<i)){irq_site(RR_S_IRQ_REENABLE,0xb1+i,1);}
		}
	}
}
/* e72-linux: the RX FIFO of the SIM controller holds 32 bytes; the card (at the speed Symbian
   negotiated) sends about 10 per ms. The firmware takes a portion (context +0x50, 16) per RX handler
   call, and here that call came once per serve iteration: a 16-byte portion through the MMIO trap plus
   the rest of the iteration and the poll wake-up took ~3 ms, the FIFO overflowed and the AUTHENTICATE
   reply reached the network corrupted (RES -> Authentication and Ciphering Reject; CK/IK written to the
   card's EF_KeysPS). Flight recordings rec/001, rec/003. Now the portions are also taken after every
   firmware schedule() (isi_sim_rx_service, only while the firmware talks to the card: sim_io_recent)
   and back to back while the FIFO holds one; the serve poll waits at most 1 ms in that time.
   One pass: the latched IRQ lines first (read), then the RX level; the RX handler only runs for a
   latched b4 or a full portion, never for a FIFO that holds less (it reads the portion blindly).
   1 while a card transaction runs and another full portion may be waiting. */
static int sim_dispatch(void){
	uint32_t pending=0;
	ssize_t count=e72rr_read(RR_S_SIM_READ,device,&pending,4);
	if(count<0 && errno!=EAGAIN && errno!=EINTR){fatal("embedded IRQ read");}
	if(count>=0 && count!=4){fatal("embedded IRQ size");}
	int rx=word(embedded_context+0x30)==1 && rx_batch_ready(embedded_context);
	if(rx){pending|=1U<<3;}
	for(unsigned int i=0;i<6;i++){
		if((pending&enabled&(1U<<i)) && handlers[i]){
			sim_event(5,i,pending);
			fw_enter0(handlers[i]);
			if(enabled&(1U<<i)){irq_site(RR_S_IRQ_REENABLE,0xb1+i,1);}
		}
	}
	return rx && word(embedded_context+0x30)==1;
}
void isi_sim_rx_service(void){
	if(!sim_io_recent || !embedded_mode || device<0 || word(embedded_context+0x30)!=1){return;}
	for(unsigned int n=0;n<SIM_RX_PASSES && sim_dispatch();n++){}
}
/* e72-linux: the replay's checkpoint CRC (e72rr.h): HAL timers, IRQ handlers and mask */
uint32_t isi_sim_checkpoint(uint32_t crc){
	for(unsigned int i=0;i<32;i++){
		const uint32_t t[4]={(uint32_t)timers[i].deadline,(uint32_t)(timers[i].deadline>>32),timers[i].callback,timers[i].period};
		crc=e72rr_crc32(crc,t,sizeof(t));
	}
	crc=e72rr_crc32(crc,handlers,sizeof(handlers));
	return e72rr_crc32(crc,&enabled,sizeof(enabled));
}

int isi_sim_backend_selftest(void){
	for(unsigned i=0;i<19;i++){peer.adc[i]=i*51;}
	for(unsigned i=0;i<sizeof(adc_channels);i++){
		uint32_t expected=adc_channels[i]==255 ? 0 : adc_channels[i]*51;
		if(fw_enter1(FW(0xc63ec535, (E72_ADC_READ|1u)),i)!=expected){fatal("Linux ADC channel mapping");}
	}
	peer.pmic[0][0x17]=0x30;
	if(pmic_write(1,0x17,15,0x20)!=1 || peer.pmic[0][0x17]!=0x30){fatal("Linux watchdog ownership");}
	const uint32_t bind_irq=FW(0xc63ebf45, (E72_HOST_IRQ_BIND|1u));
	const uint32_t numbers[]={0xb6,0xb4,0xb5},callbacks[]={0xc60f03d9,0xc60f0127,0xc60f048d};
	for(unsigned i=0;i<3;i++){
		unsigned index=numbers[i]-0xb1;uint32_t saved=handlers[index],was_enabled=enabled&(1U<<index);
		if(fw_enter3(bind_irq,numbers[i],callbacks[i],2) || handlers[index]!=callbacks[i]){fatal("SIM host IRQ bind");}

		if(fw_enter3(bind_irq,numbers[i],callbacks[i],2)){fatal("SIM host IRQ rebind");}
		irq_enable(numbers[i]);
		if(fw_enter3(bind_irq,numbers[i],0,2) || handlers[index] || (enabled&(1U<<index))){fatal("SIM host IRQ unbind");}
		handlers[index]=saved;irq_control(numbers[i],!!was_enabled);
	}
	puts("SIM host IRQ selftest: original wrapper bind/rebind/unbind passed for three captured callbacks");

	/* E5: upstream replays an E6-captured DSP SIM packet here (E6 buffer 0x90c755f0, descriptor 0x001b55f0);
	 * no E5 capture yet, so only the wake MMIO check below */
	uint32_t before=access_count;
	fw_enter1(FW(0xc638cf17, E72_SIM_WAKE),embedded_context);
	if(access_count!=before+2 || last_pc!=FW(0xc638cf36, E72_SIM_WAKE_SITE) || last_access.offset!=4 || !last_access.write){fatal("embedded SIM wake MMIO coverage");}
	if(!(peer.regs[1]&1) || peer.tx_count){fprintf(stderr,"SIM backend selftest: missing clock request\n");return 1;}
	puts("SIM backend selftest: exact original SIM wake MMIO read/write passed with upper callbacks intact (no DSP packet replay on the E5)");return 0;
}
static void wait_transaction(uint32_t context,int reset){

	uint64_t end=now_us(RR_S_CLK_SIM_DIAG)+(device>=0 ? 3000000 : 10000000);
	while(word(context+0x30) && now_us(RR_S_CLK_SIM_DIAG)<end){
		timer_service();
		if(gazoo_poll){gazoo_service();}
		uint32_t pending=0;
		if(device>=0){
			struct pollfd descriptor={.fd=device,.events=POLLIN};
			unsigned int wait=timer_wait();
			int n=poll(&descriptor,1,gazoo_poll && wait>2 ? 2 : wait);
			if(n<0){if(errno==EINTR){continue;}fatal("poll");}
			if(!n){
				if(!reset && gazoo_poll && rx_batch_ready(context)){pending=1U<<3;trace_event(0x400|pending);}
				else{continue;}
			}else if(read(device,&pending,4)!=4){if(errno==EAGAIN || errno==EINTR){continue;}fatal("event read");}
		}else{
			if(reset && timer_fires>=2 && peer.rx_count<peer.rx_length && (enabled&(1U<<3))){peer.pending|=1U<<3;}
			pending=peer.pending;peer.pending=0;
			if(!pending){
				if(!reset){fatal("selftest made no progress");}
				delay(1000);continue;
			}
		}
		if(gazoo_poll){trace_event(pending);}
		for(unsigned int i=0;i<6;i++){
			if((pending&enabled&(1U<<i)) && handlers[i]){
				fw_enter0(handlers[i]);
				if(enabled&(1U<<i)){irq_control(0xb1+i,1);}
			}
		}
	}
}

static int exchange(uint32_t context,uint32_t tx,uint32_t rx,const unsigned char *command,unsigned int length,unsigned int expected){
	const uint32_t initial_handlers[]={FW(0xc638d254, (E72_SIM_POOL+20u)),FW(0xc638d250, (E72_SIM_POOL+16u)),FW(0xc638d240, E72_SIM_POOL),FW(0xc638d244, (E72_SIM_POOL+4u)),FW(0xc638d24c, (E72_SIM_POOL+12u)),FW(0xc638d248, (E72_SIM_POOL+8u))};
	if(device==-2){peer.tx_count=0;peer.rx_count=0;peer.pending=0;peer.tx_event=0;peer.tx_length=length;}
	memcpy((void *)(tx+4),command,length);*(uint32_t *)tx=length;*(uint32_t *)rx=0;
	*(unsigned char *)(sim_transaction+0x1c)=8;*(uint32_t *)(context+0x30)=1;
	completion_event=0;fsm_event=0;
	*(uint32_t *)(context+0x40)=length;*(uint32_t *)(context+0x44)=expected;*(uint32_t *)(context+0x4c)=expected==1 ? 1 : 2;
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}
	const uint32_t wake=FW(0xc638cf17, E72_SIM_WAKE),start=FW(0xc638cd1f, E72_SIM_START);

	if(device>=0){pmic_write(2,1,15,0x1000);gazoo_poll=1;}traced=0;trace_event(0x200);
	alarm(5);fw_enter1(wake,context);delay(15000);fw_enter1(start,context);wait_transaction(context,0);alarm(0);gazoo_poll=0;
	uint32_t count=word(rx);
	if(word(context+0x30) || count<1 || count>259){
		hardware_snapshot("incomplete");isi_sim_report();
		for(unsigned int i=0;i<traced;i++){fprintf(stderr,"SIM trace +%u us %03x fifo %04x\n",trace[i].us-trace[0].us,trace[i].what,trace[i].fifo);}
		fprintf(stderr,"SIM rx bytes %u completion %x fsm %x\n",count,completion_event,fsm_event);
		return -1;
	}
	return count;
}

static int apdu_selftest(uint32_t context,uint32_t tx,uint32_t rx){
	const unsigned char commands[][5]={{0x80,0xf2,0,0,0},{0x80,0xf2,0,0,0x27},{0,0xa4,0,4,2},{0x3f,0},{0,0xa4,0,4,2},{0x2f,0xe2},{0,0xb0,0,0,10}};
	const unsigned int lengths[]={5,5,5,2,5,2,5},counts[]={2,42,1,2,1,2,13};
	for(unsigned int i=0;i<7;i++){
		memset(peer.rx,0,sizeof(peer.rx));peer.rx_length=counts[i];
		if(i==0){peer.rx[0]=0x6c;peer.rx[1]=0x27;}
		else if(i==2 || i==4){peer.rx[0]=0xa4;}
		else{if(i==1 || i==6){peer.rx[0]=commands[i][1];}peer.rx[counts[i]-2]=0x90;}
		unsigned char expected[262];memcpy(expected,peer.rx,counts[i]);
		int count=exchange(context,tx,rx,commands[i],lengths[i],counts[i]);
		if(count!=(int)counts[i] || peer.tx_count!=lengths[i] || memcmp(peer.tx,commands[i],lengths[i]) || memcmp((void *)(rx+4),expected,counts[i]) || peer.rx_count!=counts[i]){return 1;}
	}
	puts("SIM APDU selftest: seven consecutive T=0 phases, INS acknowledgement and short body passed");return 0;
}
static int apdus(uint32_t context,uint32_t tx,uint32_t rx,const char *list){
	unsigned char command[261];
	while(*list){
		unsigned int length=0;
		while(*list==' ' || *list==','){list++;}
		while(*list && *list!=' ' && *list!=','){
			unsigned int byte;
			if(length==sizeof(command) || sscanf(list,"%2x",&byte)!=1){fatal("bad SIM_APDU");}
			command[length++]=byte;list+=2;
		}
		if(!length){break;}
		if(length<5){fatal("short APDU");}
		for(unsigned int tries=0;tries<3;tries++){
			int outgoing=length>5;
			if(outgoing && length!=5U+command[4]){fatal("unsupported APDU length");}
			unsigned int expected=outgoing ? 1 : (command[4] ? command[4] : 256U)+3;
			int count=exchange(context,tx,rx,command,outgoing ? 5 : length,expected);
			if(outgoing && count==1){
				if(*(unsigned char *)(rx+4)!=command[1]){fatal("unsupported T=0 procedure byte");}
				count=exchange(context,tx,rx,command+5,length-5,2);
			}
			if(count<2){fprintf(stderr,"SIM APDU incomplete: state=%u\n",word(context+0x30));return 1;}
			const unsigned char *reply=(const unsigned char *)(rx+4);
			printf("SIM live APDU");
			for(unsigned int i=0;i<length;i++){printf(" %02x",command[i]);}
			printf(" ->");
			for(int i=0;i<count;i++){printf(" %02x",reply[i]);}
			puts("");
			unsigned char sw1=reply[count-2],sw2=reply[count-1];

			if(count==2 && sw1==0x6c && length==5){command[4]=sw2;continue;}
			if(count==2 && sw1==0x61){unsigned char cla=command[0];length=5;memcpy(command,(unsigned char[]){cla,0xc0,0,0,sw2},5);continue;}
			break;
		}
	}
	return 0;
}
int isi_sim_run(int reset,int cycle){
	reset_mode=reset;cycle_mode=cycle;
	if(cycle && !reset){fatal("power cycle requires reset");}
	uint32_t pointer=word(FW(0xc638d46c, E72_SIM_CTX_LITERAL));
	if(!private_ram(pointer,4)){fatal("SIM context pointer");}
	uint32_t context=word(pointer);
	if(!private_ram(context,0x114) || word(context+0x78)!=1){fatal("SIM is not ready in the snapshot");}
	uint32_t tx=word(context+4),rx=word(context+8);
#if FW_E72	/* fw 091.004 allocates the tx buffer per transaction and frees it afterwards (c6390d22: free,
	   ctx+4 = 0), so an idle snapshot has none: allocate it like the SIM server does (zalloc c63d911a) */
	if(!tx){tx=fw_enter1(E72_SIM_TX_ZALLOC|1u,0x126);*(uint32_t *)(context+4)=tx;}
#endif
	if(!private_ram(tx,0x126) || !private_ram(rx,0x126)){fatal("SIM buffers");}
	uint32_t owner=word(context),transaction;
	if(!private_ram(owner,0x10) || !private_ram(transaction=word(owner+0xc),0x20)){fatal("SIM transaction metadata");}
	sim_owner=owner;sim_transaction=transaction;

	*(unsigned char *)(transaction+0x1c)=8;*(uint32_t *)(context+0x30)=1;
	const unsigned char command[]={0x80,0xf2,0,0,0};
	memcpy((void *)(tx+4),command,sizeof(command));*(uint32_t *)tx=sizeof(command);
	*(uint32_t *)(context+0x40)=sizeof(command);*(uint32_t *)(context+0x44)=259;*(uint32_t *)(context+0x4c)=2;
	const uint32_t initial_handlers[]={FW(0xc638d254, (E72_SIM_POOL+20u)),FW(0xc638d250, (E72_SIM_POOL+16u)),FW(0xc638d240, E72_SIM_POOL),FW(0xc638d244, (E72_SIM_POOL+4u)),FW(0xc638d24c, (E72_SIM_POOL+12u)),FW(0xc638d248, (E72_SIM_POOL+8u))};
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}
	const uint32_t wake=FW(0xc638cf17, E72_SIM_WAKE),start=FW(0xc638cd1f, E72_SIM_START);
	alarm(device>=0 ? 5 : 15);
	if(cycle){
		uint32_t baseline=pmic_read(1,0x1e,15),selection=(baseline&6)>>1;
		if(selection!=1 && selection!=2){fatal("unexpected SIM voltage baseline");}
		uint32_t setter_address=word(context+0xb8);
		if(!firmware_code(setter_address)){fatal("invalid SIM voltage setter");}
		fw_enter2(setter_address,context,2);
		if(pmic_read(1,0x1e,15)&6){fatal("SIM voltage off verification");}
		delay(20000);fw_enter2(setter_address,context,selection==1 ? 1 : 0);
		if((pmic_read(1,0x1e,15)&6)!=(baseline&6)){fatal("SIM voltage restore verification");}
		delay(20000);fprintf(stderr,"SIM voltage selection restored: %04x\n",baseline&6);
	}
	
	if(reset){
		const unsigned char atr[]={0x3b,0x05,'H','E','L','L','O'};
		if(device==-2){memcpy(peer.rx,atr,sizeof(atr));peer.rx_length=sizeof(atr);}
		fw_enter1(FW(0xc638d06b, E72_SIM_COLD_RESET),context);
	}else{fw_enter1(wake,context);delay(15000);fw_enter1(start,context);}
	hardware_snapshot("started");
	wait_transaction(context,reset);
	alarm(0);
	uint32_t count=word(rx);
	if(word(context+0x30) || count<2 || count>262){hardware_snapshot("incomplete");isi_sim_report();fprintf(stderr,"SIM transaction incomplete: state=%u bytes=%u\n",word(context+0x30),count);return 1;}
	printf("SIM %s %s:",device>=0 ? "live" : "selftest",reset ? "ATR" : "STATUS");
	for(unsigned int i=0;i<count;i++){printf(" %02x",*(unsigned char *)(rx+4+i));}puts("");
	if(reset && device==-2){
		if(peer.tx_count || count!=peer.rx_length || memcmp((void *)(rx+4),peer.rx,count) || completion_event!=1 || fsm_event!=11 || timer_fires!=2){return 1;}
		for(unsigned int i=0;i<32;i++){if(timers[i].deadline){return 1;}}
		puts("SIM reset selftest: two periodic callbacks, ATR completion and timer cancellation passed");
		if(cycle){
			if(peer.voltage_count!=2 || peer.voltage_values[0]!=0 || peer.voltage_values[1]!=2 || peer.pmic[0][0x1e]!=2){return 1;}
			puts("SIM cycle selftest: original voltage setter off/restore sequence passed");
		}
	}else if(!reset && device==-2 && (peer.tx_count!=5 || memcmp(peer.tx,command,5) || count!=2 || memcmp((void *)(rx+4),peer.rx,2))){return 1;}
	if(reset && device>=0 && (count>33 || (*(unsigned char *)(rx+4)!=0x3b && *(unsigned char *)(rx+4)!=0x3f) || completion_event!=1)){return 1;}
	if(device==-2 && !reset && apdu_selftest(context,tx,rx)){return 1;}
	const char *list=getenv("SIM_APDU");
	if(!reset && device>=0 && list && apdus(context,tx,rx,list)){return 1;}
	if(device>=0){close(device);}
	device=-1;return 0;
}