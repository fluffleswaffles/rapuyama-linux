// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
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
#include <dirent.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/input.h>
#include "address_space.h"
#include "sim_bridge.h"
#include "sim_runtime.h"
#include "thumb_mmio.h"
#include "thumb_redirect.h"

static int device=-1,i2c1_fd=-1,jack_fd=-1;
static uint32_t handlers[6],enabled,sim_owner,sim_transaction,completion_event,fsm_event;
static int reset_mode,cycle_mode,embedded_mode;
static struct isi_sim_reg last_access;
static uint32_t last_pc,access_count;
static void timer_report(void);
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
static _Noreturn void fatal(const char *what){fprintf(stderr,"SIM: %s, errno=%d\n",what,errno);_exit(122);}
int isi_sim_active(void){return device!=-1;}
static uint64_t now_us(void){
	struct timespec time;
	if(clock_gettime(CLOCK_MONOTONIC,&time)){fatal("clock");}
	return (uint64_t)time.tv_sec*1000000+time.tv_nsec/1000;
}

struct sim_timer{uint64_t deadline;uint32_t callback,period;};
static struct sim_timer timers[32];
static uint64_t clock_epoch;
/* the HAL waits forever for the PMIC SIM guard timer irq: its handler runs once that is 50 ms overdue */
static struct{uint64_t us;uint32_t what,value;}timing[128];
static unsigned int timing_next;
static void timing_note(uint32_t what,uint32_t value){
	struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
	timing[timing_next%128].us=(uint64_t)t.tv_sec*1000000+t.tv_nsec/1000;timing[timing_next%128].what=what;timing[timing_next%128].value=value;timing_next++;
}
static int private_ram(uint32_t address,uint32_t size){return address>=0xc6800000 && address<=0xc6c4d000-size;}
static uint32_t word(uint32_t address){return *(uint32_t *)address;}
/* tasks readied in irq context wait in the deferred queue (0xc681b300), flushed only when a task blocks into idle */
static void schedule_tasks(void){((void (*)(void))0xc62bc10b)();((void (*)(void))0xc62bc1c7)();}

static void run_irq(void (*fn)(void)){
	volatile uint8_t *in_irq=(volatile uint8_t *)0xc681a83c;
	(*in_irq)++;
	fn();
	(*in_irq)--;
	schedule_tasks();
}
static void timing_dump(const char *why){
	fprintf(stderr,"SIM timing before %s (1c/1d/1 pmic writes, 11c 1c read, 201 gazoo pending, 31x gazoo handler, 4xx hal timer set, 5xx fired, 6xx sim irq handler, 708 status ack, 710 error status):",why);
	for(unsigned int i=timing_next>128 ? timing_next-128 : 0;i<timing_next;i++){fprintf(stderr," %03x=%x@%llu",timing[i%128].what,timing[i%128].value,(unsigned long long)timing[i%128].us/1000);}
	fputc('\n',stderr);
	uint32_t context=word(0xc681a28c),rx=context ? word(context+8) : 0,count=rx>=0xc6800000 && rx<0xc6c4d000 ? word(rx) : 0;
	if(count && count<=0x120){
		const uint8_t *b=(const uint8_t *)(rx+0x20);
		fprintf(stderr,"SIM last answer %u of %u bytes:",count,word(context+0x44));
		for(uint32_t i=0;i<count;i++){fprintf(stderr," %02x",b[i]);}
		fputc('\n',stderr);
	}
}
static uint32_t sim_timer_ticks;
static uint64_t sim_timer_due;
static void sim_timer_written(uint32_t reg,uint32_t value){
	if(reg==0x1c || reg==0x1d || reg==1){timing_note(reg,value);}
	static unsigned int resets;
	if(reg==0x1c && value==0x400 && resets++<4){timing_dump("a card reset");}
	if(reg==0x1d){sim_timer_ticks=value;}
	if(reg==0x1c){
		struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
		sim_timer_due=(value&1) ? (uint64_t)t.tv_sec*1000000+t.tv_nsec/1000+(uint64_t)sim_timer_ticks*1000000/32768+50000 : 0;
		static int seen;
		if((value&1) && !seen){seen=1;fprintf(stderr,"SIM: guard timer started (1c=%04x, %u ticks)\n",value,sim_timer_ticks);}
	}
}
static uint32_t sim_supply;
static uint32_t clock_base;

static void counter(uint64_t time){
	if(!clock_epoch){clock_epoch=time;clock_base=*(uint32_t *)(uintptr_t)*(uint32_t *)0xc62bb954;}
	uint64_t elapsed=time-clock_epoch;
	*(volatile uint32_t *)0xc603334c=(uint32_t)(elapsed*384/10);
	*(volatile uint32_t *)0xc6033350=clock_base+(uint32_t)(elapsed*32768/1000000);
}
void isi_sim_clock_init(void){counter(now_us());}
static void irq_control(uint32_t number,int enable);
static uint32_t pmic_write(uint32_t dev,uint32_t reg,uint32_t bits,uint32_t value);
static unsigned int rx_count,clock_div;
static void rx_tick_start(int install);
static void rx_tick_arm(int on);
void isi_sim_resume(uint64_t frozen){
	clock_epoch+=frozen;
	for(unsigned int i=0;i<32;i++){if(timers[i].deadline){timers[i].deadline+=frozen;}}
	counter(now_us());
	for(unsigned int i=0;i<6;i++){irq_control(0xb1+i,!!(enabled&(1U<<i)));}
	if(sim_supply){pmic_write(1,0x1e,15,sim_supply&0xffff);}
	rx_count=0;rx_tick_start(0); /* itimers don't survive the fork */
	fprintf(stderr,"SIM: resumed with irqs %02x, supply %s%04x\n",enabled,sim_supply ? "" : "untouched ",sim_supply&0xffff);
}
static void delay(uint32_t microseconds){
	if(microseconds>1000000){fatal("invalid delay");}
	uint64_t end=now_us()+microseconds;
	uint64_t time;
	do{time=now_us();counter(time);}while(time<end);
}
static unsigned int timer_fires;
static void timer_report(void){
	fprintf(stderr,"SIM timers: fires=%u enabled=%02x now=%llu\n",timer_fires,enabled,(unsigned long long)now_us());
	for(unsigned int i=0;i<32;i++){
		if(timers[i].deadline){fprintf(stderr,"SIM timer %u: callback=%08x period=%u deadline=%llu\n",i,timers[i].callback,timers[i].period,(unsigned long long)timers[i].deadline);}
	}
}
static int firmware_code(uint32_t address){
	return (address>=0xc6200000 && address<0xc660c000) || (address>=0xc60f0000 && address<0xc60f0d48);
}
static uint64_t sim_timer_create(uint32_t callback,uint32_t repeat,uint32_t microseconds){
	if(!firmware_code(callback) || repeat>1 || !microseconds || microseconds>1000000){fatal("invalid HAL timer");}
	for(unsigned int i=0;i<32;i++){
		if(!timers[i].deadline){
			timers[i]=(struct sim_timer){now_us()+microseconds,callback,repeat ? microseconds : 0};
			timing_note(0x400|i,microseconds);
			return (uint64_t)callback<<32|i;
		}
	}
	fatal("HAL timer pool exhausted");
}
static uint32_t sim_timer_cancel(uint32_t handle){
	handle&=255;
	if(handle>=32 || !timers[handle].deadline){fatal("inactive HAL timer");}
	timers[handle].deadline=0;return 0;
}
static uint32_t sim_timer_remaining(uint32_t handle){
	handle&=255;if(handle>=32){fatal("invalid HAL timer handle");}
	uint64_t now=now_us(),end=timers[handle].deadline;
	return end>now ? end-now : 0;
}
static void timer_service(void){
	uint64_t now=now_us();counter(now);
	for(unsigned int i=0;i<32;i++){
		struct sim_timer *timer=&timers[i];
		if(timer->deadline && timer->deadline<=now){
			void (*callback)(void)=(void *)(uintptr_t)timer->callback;
			timer->deadline=timer->period ? now+timer->period : 0;timer_fires++;timing_note(0x500|i,timer->callback);run_irq(callback);now=now_us();counter(now);
		}
	}
}

static unsigned int timer_wait(void){
	uint64_t now=now_us(),wait=100000;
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
static uint32_t embedded_context;
static unsigned int idle_ms=2;
static uint64_t active_until;
static uint64_t worst_gap,worst_gap_at,last_service;
static void hardware_snapshot(const char *stage);
static int open_jack_input(void){
	DIR *d=opendir("/dev/input");
	if(!d){return -1;}
	struct dirent *e;
	while((e=readdir(d))){
		if(strncmp(e->d_name,"event",5)){continue;}
		char p[64],name[64]="";
		snprintf(p,sizeof(p),"/dev/input/%s",e->d_name);
		int fd=open(p,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
		if(fd<0){continue;}
		if(ioctl(fd,EVIOCGNAME(sizeof(name)),name)>=0 && !strcmp(name,"rapuyama-jack")){
			closedir(d);return fd;
		}
		close(fd);
	}
	closedir(d);return -1;
}

int isi_sim_open(const char *path,int embedded){
	embedded_mode=embedded;
	if(!path){
		device=-2;peer.regs[1]=0x0020a102;peer.regs[3]=0xae59;peer.regs[4]=6;peer.regs[5]=0x0f0f;
		peer.pmic[1][3]=0x45fd;peer.pmic[0][0x1c]=0x488;peer.pmic[0][0x1d]=2;peer.pmic[0][0x1e]=2;
		peer.rx[0]=0x90;peer.rx[1]=0;peer.rx_length=2;peer.tx_length=5;return 0;
	}
	device=open(path,O_RDWR|O_NONBLOCK|O_CLOEXEC);
	if(device<0){return -1;}
	if(embedded){
		struct isi_sim_adc probe={19,0};
		if(ioctl(device,ISI_SIM_ADC,&probe)!=-1 || errno!=EINVAL){close(device);device=-1;errno=EPROTONOSUPPORT;return -1;}
		i2c1_fd=open("/dev/i2c-1",O_RDWR|O_CLOEXEC);
		jack_fd=open_jack_input();
	}
	return 0;
}

int isi_sim_map(void){
	isi_window_release(0xc6038000,4096);
	return mmap((void *)0xc6038000,4096,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==MAP_FAILED ? -1 : 0;
}

static int reg_io(struct isi_sim_reg *request){
	if(device>=0){return ioctl(device,ISI_SIM_REG,request);}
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


/* rx shadow: a 0.5 ms tick drains the 32-byte rx FIFO, which overflows during 5-10 ms f8 steps */
static unsigned char rx_shadow[256];
static unsigned int rx_head,rx_most,rx_aged;
static uint64_t rx_touched,tx_at,rx_at;
static unsigned int clock_stops_kept;
static volatile int rx_shadowed;
static volatile int rx_lock;
static uint32_t rx_fifo_view(uint32_t value){
	uint32_t producer=value&31,fill=((producer-((value>>8)&31))&31)+rx_count;
	if(fill>31){fill=31;}
	return (value&~0x1f00U)|(((producer-fill)&31)<<8);
}
static int shadow_io(struct isi_sim_reg *request){
	rx_lock=1;
	int error=0;
	rx_tick_arm(1);
	if(request->offset==0x20 && request->write){tx_at=now_us();}
	/* the card clock stays on between commands: stopping it made the card go silent under load */
	static uint32_t control=~0U;
	if(request->write && request->offset==0x04){
		if(control!=~0U && !(request->value&1) && !((request->value^control)&~1U)){request->value|=1;clock_stops_kept++;}
		control=request->value;
		/* bits 12..18 divide 38.4 MHz: a slower clock lets the FIFO outlast irqs-off secure watchdog calls */
		uint32_t div=(request->value>>12)&0x7f;
		if(clock_div && div && div<clock_div){
			request->value=(request->value&~0x7f000U)|clock_div<<12;
			static int told;
			if(!told++){fprintf(stderr,"SIM: card clock %u kHz instead of %u kHz\n",38400/clock_div,38400/div);}
		}
	}
	if(request->offset==0x24 && !request->write){rx_at=now_us();}
	if(!request->write && request->offset==0x24 && rx_count){
		request->value=rx_shadow[rx_head];rx_head=(rx_head+1)%sizeof(rx_shadow);rx_count--;rx_touched=now_us();
	}else if(!request->write && request->offset==0x29 && request->size==1 && rx_count){
		struct isi_sim_reg both={0x28,2,0,0};
		if(!(error=reg_io(&both))){request->value=(rx_fifo_view(both.value)>>8)&255;}
	}else if(!(error=reg_io(request))){
		/* not on 0x08 (irq ack) or control writes: both dropped good bytes */
		if(request->write && request->offset==0x28){
			static int flushes;
			if(rx_count && flushes++<20){fprintf(stderr,"SIM: rx shadow dropped %u bytes on a %02x write of %04x\n",rx_count,request->offset,request->value);}
			rx_count=0;
		}
		static struct{uint32_t value;uint64_t us;}controls[32];static unsigned int control_next,pps_logged;
		if(request->write && request->offset==0x04 && request->value!=controls[(control_next+31)%32].value){
			controls[control_next%32].value=request->value;controls[control_next%32].us=now_us();control_next++;
		}
		if(request->write && request->offset==0x20 && request->value==0xff && embedded_context && pps_logged<5){
			uint32_t tx=word(embedded_context+4);
			if(private_ram(tx+0x20,4) && *(uint8_t *)(tx+0x20)==0xff && (*(uint8_t *)(tx+0x21)&0xe0)==0 && (word(embedded_context+0x48)<=1 || word(embedded_context+0x48)==0xff)){
				pps_logged++;
				fprintf(stderr,"SIM: PPS %02x %02x %02x %02x at %llu us; control changes:",*(uint8_t *)(tx+0x20),*(uint8_t *)(tx+0x21),*(uint8_t *)(tx+0x22),*(uint8_t *)(tx+0x23),(unsigned long long)now_us());
				for(unsigned int i=control_next>32 ? control_next-32 : 0;i<control_next;i++){fprintf(stderr," %08x@%llu",controls[i%32].value,(unsigned long long)controls[i%32].us/1000);}
				fputc('\n',stderr);
			}
		}
		if(!request->write && request->offset==0x28 && rx_count){request->value=rx_fifo_view(request->value);}
		if(!request->write && request->offset==0x04 && clock_div && control!=~0U){request->value=(request->value&~0x7f000U)|(control&0x7f000U);}
		if(request->write && request->offset==0x08){timing_note(0x708,request->value);}
		if(request->write && request->offset==0x08 && request->value==0x3c && rx_shadowed && embedded_context){
			rx_shadowed=0;
			uint32_t rx=word(embedded_context+8),count=private_ram(rx,4) ? word(rx) : 0;
			static unsigned int checked;
			if(count>=2 && count<=0x120 && checked++<40){
				const uint8_t *b=(const uint8_t *)(rx+0x20);
				fprintf(stderr,"SIM: shadowed answer %u bytes: %02x %02x %02x %02x .. %02x %02x%s\n",count,b[0],b[1],b[2],b[3],b[count-2],b[count-1],(b[count-2]==0x90 || b[count-2]==0x91 || b[count-2]==0x61 || b[count-2]==0x6c || (b[count-2]&0xf0)==0x60) ? "" : " SUSPECT");
			}
		}
		if(!request->write && request->offset==0x10 && (request->value&0x38)){timing_note(0x710,request->value);}
	}
	rx_lock=0;
	return error;
}
static volatile uint64_t tick_last,tick_gap,tick_gap_at;
static void rx_tick(int number,siginfo_t *info,void *context){
	(void)number;(void)info;(void)context;
	{
		struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
		uint64_t now=(uint64_t)t.tv_sec*1000000+t.tv_nsec/1000;
		if(tick_last && now-tick_last<1000000 && now-tick_last>tick_gap){tick_gap=now-tick_last;tick_gap_at=now;}
		tick_last=now;
	}
	/* touching the rx FIFO mid-transmit raises error irq b3 and a card reset */
	if(device<0 || rx_lock || !embedded_context || *(volatile uint32_t *)(embedded_context+0x30)!=1 || !(enabled&(1U<<3))){return;}
	int saved=errno;
	struct isi_sim_reg fifo={0x28,2,0,0};
	if(!reg_io(&fifo)){
		unsigned int fill=((fifo.value&31)-((fifo.value>>8)&31))&31;
		if(fill>=4){
			/* unread for 100 ms: a reception the firmware gave up on, kept out of the next ATR */
			uint64_t now=now_us();
			if(rx_count && now-rx_touched>100000){rx_aged+=rx_count;rx_count=0;}
			rx_touched=now;
			if(fill>rx_most){rx_most=fill;}
			for(;fill && rx_count<sizeof(rx_shadow);fill--){
				struct isi_sim_reg pop={0x24,1,0,0};
				if(reg_io(&pop)){break;}
				rx_shadow[(rx_head+rx_count)%sizeof(rx_shadow)]=pop.value;rx_count++;rx_shadowed=1;
			}
		}
	}
	errno=saved;
}
/* CLOCK_MONOTONIC, not cpu time: the runtime sleeps in poll. No rt_sigaction under seccomp */
static timer_t rx_timer;
static int rx_timer_made,rx_timer_armed;
static void rx_tick_start(int install){
	if(device<0){return;}
	struct sigaction tick={.sa_sigaction=rx_tick,.sa_flags=SA_SIGINFO|SA_RESTART|SA_ONSTACK};sigemptyset(&tick.sa_mask);
	if(install && sigaction(SIGPROF,&tick,NULL)){fatal("SIM rx tick handler");}
	struct sigevent event={.sigev_notify=SIGEV_SIGNAL,.sigev_signo=SIGPROF};
	if(timer_create(CLOCK_MONOTONIC,&event,&rx_timer)){fatal("SIM rx tick");}
	rx_timer_made=1;rx_timer_armed=0;
}
static void rx_tick_arm(int on){
	if(!rx_timer_made || on==rx_timer_armed){return;}
	struct itimerspec every={{0,on ? 500000 : 0},{0,on ? 500000 : 0}};
	if(timer_settime(rx_timer,0,&every,NULL)){fatal("SIM rx tick arm");}
	rx_timer_armed=on;tick_last=0;
}

/* the pause is a poll: seccomp kills nanosleep. A write is not retried: its timeout can come after the PMIC took it */
static int bus_ioctl(unsigned long command,void *request,int retry){
	for(int i=0;;i++){
		if(!ioctl(device,command,request)){return 0;}
		if(errno!=ETIMEDOUT || !retry || i==3){return -1;}
		fprintf(stderr,"SIM: PMIC bus busy, retry %d\n",i+1);
		poll(NULL,0,1);
	}
}
static int pmic_io(struct isi_sim_pmic *request){
	if(device>=0){return bus_ioctl(ISI_SIM_PMIC,request,!request->write);}
	if(!((request->device==2 && (request->reg==3 || ((reset_mode || embedded_mode) && request->reg==1))) || (request->device==1 && (request->reg==0x1c || request->reg==0x1d || (cycle_mode && request->reg==0x1e))))){errno=EPERM;return -1;}
	if(request->write){
		if(request->device==1 && request->reg==0x1e){
			if(peer.voltage_count==4){errno=EMSGSIZE;return -1;}
			peer.voltage_values[peer.voltage_count++]=request->value;
		}
		peer.pmic[request->device-1][request->reg]=request->value;
	}
	else{request->value=peer.pmic[request->device-1][request->reg];}
	return 0;
}

static uint16_t refused[2][64];static uint64_t refused_seen[2];
static int refused_reg(uint32_t dev,uint32_t reg){return errno==EPERM && (dev==1 || dev==2) && reg<64;}
static uint32_t pmic_read(uint32_t dev,uint32_t reg,uint32_t bits){
	if(bits>15){fatal("invalid PMIC width");}
	struct isi_sim_pmic request={dev,reg,0,0};
	if(pmic_io(&request)){
		if(!refused_reg(dev,reg)){fprintf(stderr,"SIM PMIC read dev%u reg%02x caller=%p\n",dev,reg,__builtin_return_address(0));fatal("PMIC read");}
		request.value=refused[dev-1][reg];
	}
	if(dev==1 && reg==0x1c){timing_note(0x11c,request.value);}
	return request.value&((1U<<(bits+1))-1);
}
static uint32_t pmic_write(uint32_t dev,uint32_t reg,uint32_t bits,uint32_t value){
	if(bits>15){fatal("invalid PMIC width");}
	if(embedded_mode && dev==1 && reg==0x17 && bits==15 && value==0x20){
		static int reported;
		if(!reported){fprintf(stderr,"PMIC watchdog feed delegated to Linux\n");reported=1;}
		return 1;
	}
	uint32_t mask=(1U<<(bits+1))-1;
	struct isi_sim_pmic request={dev,reg,value&mask,1};
	if(!pmic_io(&request)){
		if(dev==1 && reg==0x1e){sim_supply=(value&mask)|0x10000;}
		sim_timer_written(reg,value&mask);
		return 1;
	}
	if(refused_reg(dev,reg) && !(dev==2 && (reg==1 || reg==3))){
		if(!(refused_seen[dev-1]&(1ULL<<reg))){refused_seen[dev-1]|=1ULL<<reg;fprintf(stderr,"SIM: PMIC dev%u reg%02x refused by the bridge, kept in the runtime from %04x\n",dev,reg,value&mask);}
		refused[dev-1][reg]=value&mask;return 1;
	}

	if(errno==EPERM && dev==2 && (reg==1 || reg==3)){
		struct isi_sim_pmic current={dev,reg,0,0};
		if(reg==3 && pmic_io(&current)){fatal("Gazoo mask read");}
		request=(struct isi_sim_pmic){dev,reg,reg==3 ? (current.value&~0x3800U)|(value&0x3800) : value&0x3800,1};
		static unsigned int kept;
		if(kept++<10){fprintf(stderr,"SIM: Gazoo reg%02x write %04x kept to the SIM bits: %04x\n",reg,value&mask,request.value);}
		if((reg==1 && !request.value) || (reg==3 && request.value==current.value) || !pmic_io(&request)){return 1;}
	}
	if(errno==ETIMEDOUT){
		struct isi_sim_pmic check={dev,reg,0,0};
		if(!pmic_io(&check) && (check.value&mask)==(value&mask)){
			fprintf(stderr,"SIM: PMIC write dev%u reg%02x timed out but took effect\n",dev,reg);
			return 1;
		}
	}
	fprintf(stderr,"SIM PMIC write dev%u reg%02x value%04x failed, not repeated caller=%p\n",dev,reg,value,__builtin_return_address(0));
	fatal("PMIC write");
}
static const unsigned char adc_channels[]={255,2,255,255,10,4,1,255,255,3,9,8,255,5,12,255,255,255,255,6,7,11,13,0,9,15,16,17,18};
static uint32_t adc_read(uint32_t channel){
	if(channel>=sizeof(adc_channels)){fatal("invalid firmware ADC channel");}
	unsigned hardware=adc_channels[channel];
	if(hardware==255){return 0;}
	struct isi_sim_adc request={hardware,0};
	if(device>=0){if(bus_ioctl(ISI_SIM_ADC,&request,1)){fatal("Linux ADC read");}}
	else{request.value=peer.adc[hardware];}
	if(request.value>1023){fatal("invalid Linux ADC sample");}
	return request.value;
}


static int mdi_irq(uint32_t number){return embedded_mode && (number==19 || number==21 || number==23);}
static unsigned int irq_index(uint32_t number){if(number<0xb1 || number>0xb6){fprintf(stderr,"SIM IRQ number %u\n",number);fatal("invalid IRQ");}return number-0xb1;}
static uint32_t irq_register(uint32_t number,uint32_t handler){
	if(mdi_irq(number)){
		uint32_t expected=number==19 ? 0xc62cb6db : number==21 ? 0xc62cb7cf : 0xc62cb561;
		if((handler&~1U)!=(expected&~1U)){fatal("unexpected MDI handler");}
		return 0;
	}
	unsigned int index=irq_index(number);
	if(!((handler>=0xc6200000 && handler<0xc660c000) || (handler>=0xc60f0000 && handler<0xc60f0d48))){fatal("invalid IRQ callback");}
	handlers[index]=handler;return 0;
}
static void irq_control(uint32_t number,int enable){

	if(mdi_irq(number)){return;}
	unsigned int index=irq_index(number);
	if(enable){enabled|=1U<<index;}else{enabled&=~(1U<<index);}
	if(device>=0){
		struct isi_sim_irq request={number,enable};
		if(ioctl(device,ISI_SIM_IRQ,&request)){fatal("IRQ control");}
	}else if(enable){
		if(number==0xb6 && peer.tx_count+1==peer.tx_length && !peer.tx_event){peer.pending|=1U<<index;peer.tx_event=1;}
		if(number==0xb4 && peer.tx_count==peer.tx_length && peer.rx_count<peer.rx_length){peer.pending|=1U<<index;peer.rx_event=1;}
	}
}
static void irq_enable(uint32_t number){irq_control(number,1);}
static void irq_disable(uint32_t number){irq_control(number,0);}

static uint32_t sim_irq_bind(uint32_t number,uint32_t handler,uint32_t priority){
	unsigned int index=irq_index(number);
	if(priority!=2){fatal("unsupported SIM IRQ priority");}
	if(!handler){irq_disable(number);handlers[index]=0;return 0;}
	return irq_register(number,handler);
}

static uint32_t hal_i2c_write(uint32_t port,uint32_t speed,uint32_t addr,uint32_t len,uint32_t buf_ptr,uint32_t cb){
	(void)speed;
	if(!cb){return 4;}
	uint32_t status=5;
	if(port==3 && i2c1_fd>=0 && len>0 && len<=256 && buf_ptr){
		uint8_t *buf=(uint8_t *)(uintptr_t)buf_ptr;
		struct i2c_msg msg={.addr=(uint16_t)addr,.flags=0,.len=(uint16_t)len,.buf=buf};
		struct i2c_rdwr_ioctl_data rdwr={.msgs=&msg,.nmsgs=1};
		int r=ioctl(i2c1_fd,I2C_RDWR,&rdwr);
		status=(r==1) ? 1 : 5;
		if(r!=1){fprintf(stderr,"i2c%u wr %02x [%u] failed: %d (err=%d)\n",port,addr,len,r,r<0 ? errno : 0);}
	}else{
		fprintf(stderr,"i2c%u wr %02x [%u]: unbridged (fd=%d)\n",port,addr,len,i2c1_fd);
	}
	((void (*)(uint32_t,uint32_t,uint32_t))cb)(status,addr,status==5 ? 3 : 0);
	return 1;
}

static uint32_t hal_i2c_read(uint32_t port,uint32_t speed,uint32_t addr,uint32_t rx_desc_ptr,uint32_t cb){
	(void)speed;
	if(!cb){return 4;}
	uint32_t status=5;
	if(port==3 && i2c1_fd>=0 && rx_desc_ptr){
		uint8_t reg=*(uint8_t *)(uintptr_t)rx_desc_ptr;
		uint16_t len=*(uint16_t *)(uintptr_t)(rx_desc_ptr+2);
		uint8_t *buf=*(uint8_t **)(uintptr_t)(rx_desc_ptr+4);
		if(len>0 && len<=256 && buf){
			struct i2c_msg msgs[2]={
				{.addr=(uint16_t)addr,.flags=0,.len=1,.buf=&reg},
				{.addr=(uint16_t)addr,.flags=I2C_M_RD,.len=len,.buf=buf},
			};
			struct i2c_rdwr_ioctl_data rdwr={.msgs=msgs,.nmsgs=2};
			int r=ioctl(i2c1_fd,I2C_RDWR,&rdwr);
			status=(r==2) ? 2 : 5;
			if(r!=2){fprintf(stderr,"i2c%u rd %02x reg=%02x [%u] failed: %d (err=%d)\n",port,addr,reg,len,r,r<0 ? errno : 0);}
		}
	}else{
		fprintf(stderr,"i2c%u rd %02x: unbridged (fd=%d)\n",port,addr,i2c1_fd);
	}
	((void (*)(uint32_t,uint32_t,uint32_t))cb)(status,addr,status==5 ? 3 : 0);
	return 1;
}

static void patch(uint32_t address,uintptr_t target){isi_thumb_redirect((void *)address,target);}
void isi_sim_patches(void){
	const unsigned char irq_entry[]={0xf8,0xb5,0x04,0x46,0x0d,0x46,0xfa,0x4f};
	if(memcmp((void *)0xc62ef96c,irq_entry,sizeof(irq_entry))){fatal("unsupported host IRQ wrapper");}
	if(memcmp((void *)(uintptr_t)*(uint32_t *)0xc62effc4,adc_channels,sizeof(adc_channels))){fatal("unsupported ADC channel map");}
	patch(0xc62eff18,(uintptr_t)adc_read);
	patch(0xc62f00a4,(uintptr_t)pmic_read);patch(0xc62f0038,(uintptr_t)pmic_write);
	patch(0xc62ef96c,(uintptr_t)sim_irq_bind);
	patch(0xc62daea0,(uintptr_t)irq_register);patch(0xc62daefa,(uintptr_t)irq_enable);patch(0xc62daf16,(uintptr_t)irq_disable);
	patch(0xc62da5a2,(uintptr_t)delay);
	patch(0xc62d9bd4,(uintptr_t)sim_timer_create);patch(0xc62d9cd8,(uintptr_t)sim_timer_cancel);patch(0xc62d9da2,(uintptr_t)sim_timer_remaining);
	patch(0xc62ed85c,(uintptr_t)hal_i2c_write);patch(0xc62ed9fc,(uintptr_t)hal_i2c_read);
	if(!embedded_mode){patch(0xc628922e,(uintptr_t)owner_complete);patch(0xc6289548,(uintptr_t)transaction_complete);}
}

int isi_sim_fault(siginfo_t *info,void *context){
	uint32_t address=(uint32_t)(uintptr_t)info->si_addr;
	if(!isi_sim_active() || address<0xc6038300 || address>=0xc6038330){return 0;}
	ucontext_t *uc=context;
	_Static_assert(offsetof(ucontext_t,uc_mcontext.arm_pc)-offsetof(ucontext_t,uc_mcontext.arm_r0)==15*4,"ARM signal register layout");
	uint32_t *regs=(uint32_t *)&uc->uc_mcontext.arm_r0,pc=regs[15];
	if(!(uc->uc_mcontext.arm_cpsr&32) || !((pc>=0xc6200000 && pc<0xc660bffe) || (pc>=0xc60f0000 && pc<0xc60f0d46))){return 0;}
	struct isi_mmio access;
	if(!isi_thumb_mmio(*(uint16_t *)pc,regs,&access) || access.address!=address){fatal("unsupported MMIO instruction");}
	struct isi_sim_reg request={access.address-0xc6038300,access.size,access.value,access.write};
	last_pc=pc;access_count++;last_access=request;
	if(shadow_io(&request)){
		fprintf(stderr,"SIM MMIO: pc=%08x offset=%02x size=%u write=%u value=%08x\n",pc,request.offset,request.size,request.write,request.value);
		fatal("register transfer");
	}
	last_access=request;
	static int status_logged;
	if(request.offset==0x10 && !request.write && (request.value&0x38) && !status_logged){
		status_logged=1;
		fprintf(stderr,"SIM: status %02x at %llu us, worst service gap %llu us at %llu us\n",request.value,(unsigned long long)now_us(),(unsigned long long)worst_gap,(unsigned long long)worst_gap_at);
		hardware_snapshot("on error");
	}
	isi_thumb_mmio_finish(&access,regs,request.value);return 1;
}

static void hardware_snapshot(const char *stage){
	if(device<0){return;}
	fprintf(stderr,"SIM hardware %s:",stage);
	const uint32_t offsets[]={4,8,0xc,0x10,0x14,0x28};
	for(unsigned int i=0;i<sizeof(offsets)/sizeof(offsets[0]);i++){
		struct isi_sim_reg request={offsets[i],offsets[i]==0x28 ? 2 : 4,0,0};
		if(reg_io(&request)){fatal("diagnostic register read");}
		fprintf(stderr," %02x=%08x",request.offset,request.value);
	}
	fprintf(stderr," pmic1.1c=%04x pmic1.1d=%04x pmic2.1=%04x pmic2.3=%04x enabled=%02x\n",pmic_read(1,0x1c,15),pmic_read(1,0x1d,15),pmic_read(2,1,15),pmic_read(2,3,15),enabled);
}
static int gazoo_poll;

static struct{uint32_t us,what,fifo;}trace[96];
static unsigned int traced;
static void trace_event(uint32_t what){
	if(traced==sizeof(trace)/sizeof(trace[0])){return;}
	struct isi_sim_reg request={0x28,2,0,0};
	if(device>=0 && reg_io(&request)){fatal("trace FIFO read");}
	trace[traced++]=(typeof(trace[0])){(uint32_t)now_us(),what,request.value};
}

static void gazoo_service(void){
	static uint64_t failed_since,polled;
	/* each pass costs two irqs-off CBUS transfers: every pass while the SIM timer runs, 10 ms while active, 100 ms idle */
	uint64_t now=now_us();
	uint64_t interval=now<active_until ? 10000 : 100000;
	if(!sim_timer_due && polled && now-polled<interval){return;}
	polled=now;
	struct isi_sim_pmic status={.device=2,.reg=1},mask={.device=2,.reg=3};
	if(pmic_io(&status) || pmic_io(&mask)){
		if(errno!=ETIMEDOUT){fatal("Gazoo pending read");}
		uint64_t now=now_us();
		if(!failed_since){failed_since=now;fprintf(stderr,"Gazoo pending read timed out; deferring SIM IRQ poll\n");}
		if(now-failed_since>=100000){fatal("Gazoo pending read timeout persisted");}
		return;
	}
	if(failed_since){fprintf(stderr,"Gazoo pending read recovered\n");failed_since=0;}
	uint32_t pending=status.value&~mask.value&0x3800;
	if(status.value&0x3800){timing_note(0x201,status.value);}
	if(pending&0x1000){sim_timer_due=0;}
	else if(sim_timer_due && !(mask.value&0x1000) && now_us()>sim_timer_due){
		static unsigned int forced;
		if(forced++<20){fprintf(stderr,"SIM: guard timer (%u ticks) overdue, no Gazoo irq (status %04x mask %04x); running its handler\n",sim_timer_ticks,status.value,mask.value);hardware_snapshot("timer overdue");}
		sim_timer_due=0;pending|=0x1000;
	}
	for(unsigned int index=16;index<=18;index++){
		if(!(pending&(0x2000>>(index-16)))){continue;}
		trace_event(0x100|index);timing_note(0x300|index,0);
		uint32_t handler=word(0xc6826f80+index*4);
		if(!firmware_code(handler)){fatal("Gazoo SIM handler");}
		run_irq((void (*)(void))(uintptr_t)handler);
	}
}

static int rx_batch_ready(uint32_t context){
	uint32_t batch=word(context+0x50),depth=word(context+0x74);
	if(!(enabled&(1U<<3)) || !batch || depth!=32 || batch>=depth){return 0;}
	struct isi_sim_reg request={0x28,2,0,0};
	if(shadow_io(&request)){fatal("RX FIFO read");}
	uint32_t producer=request.value&255,consumer=(request.value>>8)&255;
	if(producer>=depth || consumer>=depth){return 0;}
	return ((producer-consumer)&(depth-1))>=batch;
}
/* rx is polled: 2 ms for 500 ms after the firmware touched the card or an irq came, else ISI_IDLE_MS */
unsigned int isi_sim_timeout(void){
	static uint32_t seen;
	uint64_t now=now_us();
	if(access_count!=seen){seen=access_count;active_until=now+500000;}
	unsigned int wait=timer_wait(),cap=now<active_until ? 2 : idle_ms;
	return wait<cap ? wait : cap;
}
void isi_sim_attach(void){
	const char *idle=getenv("ISI_IDLE_MS");
	if(idle && atoi(idle)>=2 && atoi(idle)<=100){idle_ms=atoi(idle);}
	const char *div=getenv("ISI_SIM_CLOCK_DIV");
	clock_div=0x26;
	if(div && *div){unsigned long v=strtoul(div,NULL,0);clock_div=!v || (v>=0x0c && v<=0x26) ? (unsigned int)v : clock_div;}
	uint32_t pointer=word(0xc628a754);
	if(!private_ram(pointer,4) || !private_ram(embedded_context=word(pointer),0x114)){fatal("embedded SIM context");}
	const uint32_t initial_handlers[]={0xc628a548,0xc628a544,0xc628a534,0xc628a538,0xc628a540,0xc628a53c};
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}

	uint32_t parent=word(embedded_context),hsm=private_ram(parent,16) ? word(parent+12) : 0;
	uint32_t hsm_state=private_ram(hsm,0x20) ? word(hsm) : 0;
	uint8_t req_type=private_ram(hsm,0x20) ? *(uint8_t *)(hsm+0x1c) : 0;
	if(hsm_state && (hsm_state&~1U)!=0xc6289a3a && (hsm_state&~1U)!=0xc6289b8e && (hsm_state&~1U)!=0xc6289b30){
		if(req_type==0x10){
			irq_register(0xb6,word(0xc628a0b8));
			irq_register(0xb4,word(0xc628a0bc));
			irq_register(0xb5,word(0xc628a0c0));
		}else{
			irq_register(0xb4,word(0xc628a0d8));
		}
	}

	/* no ack here: only the pending timer irq's handler (c60f0b5c) moves the HAL on */
	rx_tick_start(1);
	fprintf(stderr,"SIM backend attached: context=%08x state=%u ready=%u hsm=%08x req=%02x b4=%08x idle=%u ms\n",embedded_context,word(embedded_context+0x30),word(embedded_context+0x78),hsm_state,req_type,handlers[3],idle_ms);
}

static void jack_service(void){
	static uint64_t start_us,polled;static int plugged;
	uint64_t now=now_us();
	static int enabled=-1;
	if(enabled<0){const char *jack=getenv("ISI_JACK");enabled=!jack || strcmp(jack,"0")!=0;}
	if(!enabled || device<0 || jack_fd<0){return;}
	if(!start_us){start_us=now;return;}
	if(now-start_us<10000000 || now<active_until || (polled && now-polled<250000)){return;}
	polled=now;
	struct input_event ev[8];
	while(read(jack_fd,ev,sizeof(ev))>0){}
	unsigned char sw[(SW_MAX+7)/8]={0};
	if(ioctl(jack_fd,EVIOCGSW(sizeof(sw)),sw)<0){return;}
	int in=(sw[SW_HEADPHONE_INSERT/8]>>(SW_HEADPHONE_INSERT%8))&1;
	if(in==plugged){return;}
	plugged=in;
	fprintf(stderr,"jack: %s\n",in ? "plugged" : "empty");
	volatile uint8_t *in_irq=(volatile uint8_t *)0xc681a83c;
	(*in_irq)++;
	((void (*)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t))0xc62da835)(0,1,0,0,0);
	(*in_irq)--;
	schedule_tasks();
}

void isi_sim_service(void){
	if(!embedded_mode){return;}
	jack_service();
	uint64_t now=now_us();
	static unsigned int most_logged;
	if(last_service && now<active_until && now-last_service>worst_gap){worst_gap=now-last_service;worst_gap_at=now;}
	static unsigned int aged_logged;
	if(rx_most!=most_logged){most_logged=rx_most;fprintf(stderr,"SIM: rx shadow took a FIFO at fill %u, worst service gap %llu us\n",rx_most,(unsigned long long)worst_gap);}
	static unsigned int stops_logged;
	if(clock_stops_kept>=stops_logged*2+1 && stops_logged<12){stops_logged++;fprintf(stderr,"SIM: kept the card clock on through %u idle stops\n",clock_stops_kept);}
	static uint64_t gap_logged;
	if(tick_gap>=2000 && tick_gap>gap_logged){gap_logged=tick_gap;fprintf(stderr,"SIM: rx tick gap %llu us at %llu ms\n",(unsigned long long)tick_gap,(unsigned long long)tick_gap_at/1000);}
	if(rx_aged!=aged_logged){aged_logged=rx_aged;fprintf(stderr,"SIM: rx shadow aged out %u bytes in all\n",rx_aged);}
	last_service=now;
	timer_service();
	gazoo_service();
	uint32_t pending=0;
	if(device>=0){
		ssize_t count=read(device,&pending,4);
		if(count<0 && errno!=EAGAIN && errno!=EINTR){fatal("embedded IRQ read");}
		if(count>=0 && count!=4){fatal("embedded IRQ size");}
		if(word(embedded_context+0x30)==1 && rx_batch_ready(embedded_context)){pending|=1U<<3;}
		now=now_us();
		/* the HAL has no timeout: rx is delivered 500 ms after a command (30 ms brought SIM deaths) */
		if(!(pending&(1U<<3)) && tx_at>rx_at && now>tx_at+500000){
			struct isi_sim_reg fifo={0x28,2,0,0};
			if(shadow_io(&fifo)){fatal("RX FIFO read");}
			unsigned int fill=((fifo.value&31)-((fifo.value>>8)&31))&31;
			if(fill){
				static unsigned int stalls;
				if(stalls++<20){fprintf(stderr,"SIM: answer of %u bytes unread %llu ms after the command, rx irq %s\n",fill,(unsigned long long)(now-tx_at)/1000,enabled&(1U<<3) ? "delivered" : "masked");hardware_snapshot("stalled");}
				pending|=1U<<3;rx_at=now;
			}else if(now>tx_at+2000000){
				static unsigned int silences;
				if(silences++<20){fprintf(stderr,"SIM: no answer 2 s after the command, FIFO empty, b1 %s\n",enabled&1 ? "delivered" : "masked");hardware_snapshot("silent");}
				pending|=1;rx_at=now;
			}
		}
		/* real hardware ends a silent card in the PPS exchange with timeout irq b1 */
		static uint64_t pps_since;
		uint32_t tx=word(embedded_context+4);
		if(word(embedded_context+0x48)==0xff && word(embedded_context+0x40)==4 && private_ram(tx+0x20,2) && *(uint8_t *)(tx+0x20)==0xff && (*(uint8_t *)(tx+0x21)&0xe0)==0){
			if(!pps_since){pps_since=now;}
			else if(now-pps_since>2000000){
				static unsigned int timeouts;
				if(timeouts++<10){fprintf(stderr,"SIM: PPS exchange stuck 2 s (count %u, b1 %s); delivering the timeout irq\n",word(embedded_context+0x4c),enabled&1 ? "enabled" : "masked");hardware_snapshot("PPS stuck");}
				if(timeouts==1){
					timer_report();
					fprintf(stderr,"SIM timing (1c/1d/1 pmic writes, 11c 1c read, 201 gazoo pending, 31x gazoo handler, 4xx hal timer set, 5xx fired):");
					for(unsigned int i=timing_next>128 ? timing_next-128 : 0;i<timing_next;i++){fprintf(stderr," %03x=%x@%llu",timing[i%128].what,timing[i%128].value,(unsigned long long)timing[i%128].us/1000);}
					fputc('\n',stderr);
				}
				pending|=1;pps_since=0;
			}
		}else{pps_since=0;}
		/* a mid-answer stall otherwise ends in a card reset 2 s later */
		uint32_t rx=word(embedded_context+8);
		if(!(pending&(1U<<3)) && word(embedded_context+0x30)==1 && rx_at>tx_at && now>rx_at+300000 && private_ram(rx,4) && word(rx)<word(embedded_context+0x44)){
			struct isi_sim_reg fifo={0x28,2,0,0};
			if(shadow_io(&fifo)){fatal("RX FIFO read");}
			unsigned int fill=((fifo.value&31)-((fifo.value>>8)&31))&31;
			static unsigned int partials;
			if(partials++<20){fprintf(stderr,"SIM: answer stalled at %u of %u bytes for 300 ms, %u waiting, rx irq %s\n",word(rx),word(embedded_context+0x44),fill,fill ? (enabled&(1U<<3) ? "delivered" : "masked") : "not needed");hardware_snapshot("answer stalled");}
			if(fill){pending|=1U<<3;}
			rx_at=now;
		}
	}else{pending=peer.pending;peer.pending=0;}
	static uint32_t accesses;
	if(pending || access_count!=accesses){accesses=access_count;active_until=now_us()+500000;rx_tick_arm(1);}
	else if(now_us()>active_until){rx_tick_arm(0);}
	/* in hardware order: by number, b4 ran before b5 and put the HAL's rx state out of step */
	uint32_t was_enabled=enabled;
	for(unsigned int n=0;n<6;n++){
		unsigned int i=5-n;
		/* the rx handler pops its whole batch blindly: b4 only once the batch is there */
		if(i==3 && (pending&enabled&was_enabled&(1U<<3)) && device>=0 && word(embedded_context+0x30)==1 && word(embedded_context+0x48)!=0xff && word(embedded_context+0x50) && word(embedded_context+0x50)<32){
			struct isi_sim_reg fifo={0x28,2,0,0};
			if(shadow_io(&fifo)){fatal("RX FIFO read");}
			unsigned int fill=((fifo.value&31)-((fifo.value>>8)&31))&31;
			if(fill<word(embedded_context+0x50)){
				static unsigned int dropped;
				if(dropped++<20){fprintf(stderr,"SIM: rx irq with %u of a %u-byte batch there, held back\n",fill,word(embedded_context+0x50));}
				timing_note(0x7b4,fill);
				/* level-triggered: masked until the batch is in */
				continue;
			}
		}
		if((pending&enabled&was_enabled&(1U<<i)) && handlers[i]){
			timing_note(0x6b1+i,pending);
			volatile uint8_t *in_irq=(volatile uint8_t *)0xc681a83c;
			(*in_irq)++;
			((void (*)(void))(uintptr_t)handlers[i])();
			(*in_irq)--;
			if(enabled&(1U<<i)){irq_control(0xb1+i,1);}
			schedule_tasks();
		}
	}
}

int isi_sim_backend_selftest(void){
	for(unsigned i=0;i<19;i++){peer.adc[i]=i*51;}
	for(unsigned i=0;i<sizeof(adc_channels);i++){
		uint32_t expected=adc_channels[i]==255 ? 0 : adc_channels[i]*51;
		if(((uint32_t (*)(uint32_t))0xc62eff19)(i)!=expected){fatal("Linux ADC channel mapping");}
	}
	peer.pmic[0][0x17]=0x30;
	if(pmic_write(1,0x17,15,0x20)!=1 || peer.pmic[0][0x17]!=0x30){fatal("Linux watchdog ownership");}
	uint32_t (*bind_irq)(uint32_t,uint32_t,uint32_t)=(void *)0xc62ef96d;
	const uint32_t numbers[]={0xb6,0xb4,0xb5},callbacks[]={0xc60f0419,0xc60f0127,0xc60f04a1};
	for(unsigned i=0;i<3;i++){
		unsigned index=numbers[i]-0xb1;uint32_t saved=handlers[index],was_enabled=enabled&(1U<<index);
		if(bind_irq(numbers[i],callbacks[i],2) || handlers[index]!=callbacks[i]){fatal("SIM host IRQ bind");}

		if(bind_irq(numbers[i],callbacks[i],2)){fatal("SIM host IRQ rebind");}
		irq_enable(numbers[i]);
		if(bind_irq(numbers[i],0,2) || handlers[index] || (enabled&(1U<<index))){fatal("SIM host IRQ unbind");}
		handlers[index]=saved;irq_control(numbers[i],!!was_enabled);
	}
	puts("SIM host IRQ selftest: original wrapper bind/rebind/unbind passed for three captured callbacks");

	const unsigned char packet[]={0,1,0xd3,0xa2,0x12,0,0x7c,0xed,0,0x0e,0x3b,0x14,0,6,0,1,0,0x7d,0,3,6,4,0x80,2};
	memcpy((void *)0x90c755f0,packet,sizeof(packet));
	volatile uint32_t *ap=(void *)0xc601bce0,*dsp=(void *)0xc601bdf0;
	*ap=0;*dsp=0;
	volatile uint32_t *slot=dsp+1;slot[0]=0x0001d3a2;slot[1]=0x00000e00;slot[2]=0x16000000;slot[3]=0x001b55f0;*dsp=1;
	void (*interrupt)(void)=(void *)0xc62cb6db,(*schedule)(void)=(void *)0xc62bc1c7;
	interrupt();schedule();isi_sim_service();schedule();

	uint32_t before=access_count;
	((void (*)(uint32_t))0xc628a1af)(embedded_context);
	if(access_count!=before+2 || last_pc!=0xc628a1cc || last_access.offset!=4 || !last_access.write){fatal("embedded SIM wake MMIO coverage");}
	if(!(peer.regs[1]&1) || peer.tx_count){fprintf(stderr,"SIM backend selftest: missing clock request\n");return 1;}
	puts("SIM backend selftest: captured ED/06 consumed; exact original SIM wake MMIO read/write passed with upper callbacks intact");return 0;
}
static void wait_transaction(uint32_t context,int reset){

	uint64_t end=now_us()+(device>=0 ? 3000000 : 10000000);
	while(word(context+0x30) && now_us()<end){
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
				void (*handler)(void)=(void *)(uintptr_t)handlers[i];handler();
				if(enabled&(1U<<i)){irq_control(0xb1+i,1);}
			}
		}
	}
}

static int exchange(uint32_t context,uint32_t tx,uint32_t rx,const unsigned char *command,unsigned int length,unsigned int expected){
	const uint32_t initial_handlers[]={0xc628a548,0xc628a544,0xc628a534,0xc628a538,0xc628a540,0xc628a53c};
	if(device==-2){peer.tx_count=0;peer.rx_count=0;peer.pending=0;peer.tx_event=0;peer.tx_length=length;}
	memcpy((void *)(tx+0x20),command,length);*(uint32_t *)tx=length;*(uint32_t *)rx=0;
	*(unsigned char *)(sim_transaction+0x1c)=8;*(uint32_t *)(context+0x30)=1;
	completion_event=0;fsm_event=0;
	*(uint32_t *)(context+0x40)=length;*(uint32_t *)(context+0x44)=expected;*(uint32_t *)(context+0x4c)=expected==1 ? 1 : 2;
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}
	void (*wake)(uint32_t)=(void *)0xc628a1af,(*start)(uint32_t)=(void *)0xc6289fe7;

	if(device>=0){pmic_write(2,1,15,0x1000);gazoo_poll=1;}traced=0;trace_event(0x200);
	alarm(5);wake(context);delay(15000);start(context);wait_transaction(context,0);alarm(0);gazoo_poll=0;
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
		if(count!=(int)counts[i] || peer.tx_count!=lengths[i] || memcmp(peer.tx,commands[i],lengths[i]) || memcmp((void *)(rx+0x20),expected,counts[i]) || peer.rx_count!=counts[i]){return 1;}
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
				if(*(unsigned char *)(rx+0x20)!=command[1]){fatal("unsupported T=0 procedure byte");}
				count=exchange(context,tx,rx,command+5,length-5,2);
			}
			if(count<2){fprintf(stderr,"SIM APDU incomplete: state=%u\n",word(context+0x30));return 1;}
			const unsigned char *reply=(const unsigned char *)(rx+0x20);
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
	uint32_t pointer=word(0xc628a754);
	if(!private_ram(pointer,4)){fatal("SIM context pointer");}
	uint32_t context=word(pointer);
	if(!private_ram(context,0x114) || word(context+0x78)!=1){fatal("SIM is not ready in the snapshot");}
	uint32_t tx=word(context+4),rx=word(context+8);
	if(!private_ram(tx,0x126) || !private_ram(rx,0x126)){fatal("SIM buffers");}
	uint32_t owner=word(context),transaction;
	if(!private_ram(owner,0x10) || !private_ram(transaction=word(owner+0xc),0x20)){fatal("SIM transaction metadata");}
	sim_owner=owner;sim_transaction=transaction;

	*(unsigned char *)(transaction+0x1c)=8;*(uint32_t *)(context+0x30)=1;
	const unsigned char command[]={0x80,0xf2,0,0,0};
	memcpy((void *)(tx+0x20),command,sizeof(command));*(uint32_t *)tx=sizeof(command);
	*(uint32_t *)(context+0x40)=sizeof(command);*(uint32_t *)(context+0x44)=259;*(uint32_t *)(context+0x4c)=2;
	const uint32_t initial_handlers[]={0xc628a548,0xc628a544,0xc628a534,0xc628a538,0xc628a540,0xc628a53c};
	for(unsigned int i=0;i<6;i++){irq_register(0xb1+i,word(initial_handlers[i]));}
	void (*wake)(uint32_t)=(void *)0xc628a1af,(*start)(uint32_t)=(void *)0xc6289fe7;
	alarm(device>=0 ? 5 : 15);
	if(cycle){
		uint32_t baseline=pmic_read(1,0x1e,15),selection=(baseline&6)>>1;
		if(selection!=1 && selection!=2){fatal("unexpected SIM voltage baseline");}
		uint32_t setter_address=word(context+0xb8);
		if(!firmware_code(setter_address)){fatal("invalid SIM voltage setter");}
		void (*voltage)(uint32_t,uint32_t)=(void *)(uintptr_t)setter_address;
		voltage(context,2);
		if(pmic_read(1,0x1e,15)&6){fatal("SIM voltage off verification");}
		delay(20000);voltage(context,selection==1 ? 1 : 0);
		if((pmic_read(1,0x1e,15)&6)!=(baseline&6)){fatal("SIM voltage restore verification");}
		delay(20000);fprintf(stderr,"SIM voltage selection restored: %04x\n",baseline&6);
	}
	
	if(reset){
		const unsigned char atr[]={0x3b,0x05,'H','E','L','L','O'};
		if(device==-2){memcpy(peer.rx,atr,sizeof(atr));peer.rx_length=sizeof(atr);}
		void (*cold_reset)(uint32_t)=(void *)0xc628a303;cold_reset(context);
	}else{wake(context);delay(15000);start(context);}
	hardware_snapshot("started");
	wait_transaction(context,reset);
	alarm(0);
	uint32_t count=word(rx);
	if(word(context+0x30) || count<2 || count>262){hardware_snapshot("incomplete");isi_sim_report();fprintf(stderr,"SIM transaction incomplete: state=%u bytes=%u\n",word(context+0x30),count);return 1;}
	printf("SIM %s %s:",device>=0 ? "live" : "selftest",reset ? "ATR" : "STATUS");
	for(unsigned int i=0;i<count;i++){printf(" %02x",*(unsigned char *)(rx+0x20+i));}puts("");
	if(reset && device==-2){
		if(peer.tx_count || count!=peer.rx_length || memcmp((void *)(rx+0x20),peer.rx,count) || completion_event!=1 || fsm_event!=11 || timer_fires!=2){return 1;}
		for(unsigned int i=0;i<32;i++){if(timers[i].deadline){return 1;}}
		puts("SIM reset selftest: two periodic callbacks, ATR completion and timer cancellation passed");
		if(cycle){
			if(peer.voltage_count!=2 || peer.voltage_values[0]!=0 || peer.voltage_values[1]!=2 || peer.pmic[0][0x1e]!=2){return 1;}
			puts("SIM cycle selftest: original voltage setter off/restore sequence passed");
		}
	}else if(!reset && device==-2 && (peer.tx_count!=5 || memcmp(peer.tx,command,5) || count!=2 || memcmp((void *)(rx+0x20),peer.rx,2))){return 1;}
	if(reset && device>=0 && (count>33 || (*(unsigned char *)(rx+0x20)!=0x3b && *(unsigned char *)(rx+0x20)!=0x3f) || completion_event!=1)){return 1;}
	if(device==-2 && !reset && apdu_selftest(context,tx,rx)){return 1;}
	const char *list=getenv("SIM_APDU");
	if(!reset && device>=0 && list && apdus(context,tx,rx,list)){return 1;}
	if(device>=0){close(device);}
	device=-1;return 0;
}