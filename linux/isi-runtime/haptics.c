// vibra pulses and immersion vibetonz effects through the firmware's resource 0x1c.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/phonet.h>

#define KHaptics 0x1c
#define KVibraReq 0x67
#define KVibeReq 0x9e
#define KHost 0x6c
#define KObject 0xfd
#define KVibeStopAll 0x08
#define KVibeOpen 0x12
#define KVibeClose 0x13
#define KVibePlay 0x1c
#define KMaxMagnitude 10000
#define KMaxMs 10000

typedef union{struct sockaddr a;struct sockaddr_pn pn;}TAddr;
struct TEffect{uint32_t iDuration, iMagnitude, iPeriod, iAttackTime, iAttackLevel, iFadeTime, iFadeLevel;uint8_t iStyle, iKind;};

static int fd=-1;
static uint8_t tid=0x40;
static volatile sig_atomic_t stopped;

static void Stop(int aSignal){(void)aSignal;stopped=1;}

static int64_t Ms(){
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
	}

static void Put32(uint8_t* p, uint32_t v){p[0]=v;p[1]=v>>8;p[2]=v>>16;p[3]=v>>24;}
static uint32_t Get32(const uint8_t* p){return p[0]|p[1]<<8|p[2]<<16|(uint32_t)p[3]<<24;}

static ssize_t Request(const uint8_t* aBody, size_t aLen, uint8_t aExpected, uint8_t* aReply, size_t aMax){
	uint8_t m[128];
	TAddr to={.pn={.spn_family=AF_PHONET, .spn_resource=KHaptics}};
	int64_t deadline=Ms()+2000;
	if(aLen+1>sizeof(m)){return -1;}
	m[0]=++tid;
	memcpy(m+1, aBody, aLen);
	if(sendto(fd, m, aLen+1, 0, &to.a, sizeof(to.pn))!=(ssize_t)aLen+1){return -1;}
	for(;;){
		TAddr from;
		socklen_t fromLen=sizeof(from);
		struct pollfd w={.fd=fd, .events=POLLIN};
		int64_t left=deadline-Ms();
		if(left<=0){errno=ETIMEDOUT;return -1;}
		if(poll(&w, 1, left)<0 && errno!=EINTR){return -1;}
		if(!(w.revents&POLLIN)){continue;}
		ssize_t n=recvfrom(fd, aReply, aMax, 0, &from.a, &fromLen);
		if(n<0){return -1;}
		if(from.pn.spn_resource==KHaptics && n>=2 && aReply[0]==tid && aReply[1]==aExpected){return n;}
		}
	}

static int Vibe(const uint8_t* aPkt, size_t aLen, uint8_t* aResult, size_t aMax){
	uint8_t body[96]={KVibeReq, 0, 1, 100}, r[128];
	unsigned total=((aLen+0x16+3)&~3u)-0x0c;
	if(aLen+13>sizeof(body)){return -1;}
	body[5]=total>>8;body[6]=total;body[11]=aLen>>8;body[12]=aLen;
	memcpy(body+13, aPkt, aLen);
	ssize_t n=Request(body, aLen+13, KVibeReq+1, r, sizeof(r));
	if(n<0){return -1;}
	if(n<14 || r[2] || r[3]!=1){fprintf(stderr, "haptics: engine refused (status %d)\n", n>=3 ? r[2] : -1);return -1;}
	size_t len=r[12]<<8|r[13];
	if(len<3 || 14+len>(size_t)n || r[14]!=aPkt[0]){fprintf(stderr, "haptics: unexpected answer\n");return -1;}
	if(r[16]){fprintf(stderr, "haptics: engine error %d for %#x\n", (int8_t)r[16], aPkt[0]);return -1;}
	len-=3;
	if(len>aMax){len=aMax;}
	memcpy(aResult, r+17, len);
	return len;
	}

static int VibeHandle(uint8_t aType, uint32_t aHandle){
	uint8_t p[6]={aType, 0}, r[8];
	Put32(p+2, aHandle);
	return Vibe(p, sizeof(p), r, sizeof(r))<0 ? -1 : 0;
	}

static int VibeOpen(uint32_t* aHandle){
	uint8_t p[6]={KVibeOpen}, r[8];
	if(Vibe(p, sizeof(p), r, sizeof(r))<4){return -1;}
	*aHandle=Get32(r);
	return 0;
	}

static int VibePlay(uint32_t aHandle, const struct TEffect* e){
	uint8_t p[35]={KVibePlay}, r[8];
	Put32(p+2, aHandle);Put32(p+6, e->iDuration);Put32(p+10, e->iMagnitude);
	p[14]=e->iStyle<<4|e->iKind;
	Put32(p+15, e->iPeriod);Put32(p+19, e->iAttackTime);Put32(p+23, e->iAttackLevel);
	Put32(p+27, e->iFadeTime);Put32(p+31, e->iFadeLevel);
	return Vibe(p, sizeof(p), r, sizeof(r))<0 ? -1 : 0;
	}

static int Pulse(unsigned aMs, int aIntensity){
	uint8_t body[7]={KVibraReq, 0x80, (uint8_t)aIntensity, 0x0b, 0, (uint8_t)(aMs>>8), (uint8_t)aMs}, r[16];
	ssize_t n=Request(body, sizeof(body), KVibraReq+1, r, sizeof(r));
	if(n<3){return -1;}
	if(r[2]){fprintf(stderr, "haptics: vibra refused the pulse (status %d)\n", r[2]);return -1;}
	return 0;
	}

static int Number(const char* s, long aLow, long aHigh, long* v){
	char* end;
	errno=0;
	*v=strtol(s, &end, 0);
	return errno || end==s || *end || *v<aLow || *v>aHigh ? -1 : 0;
	}

static int Usage(){
	fprintf(stderr, "usage: rapuyama-haptics pulse MS [INTENSITY -100..100]\n"
		"       rapuyama-haptics sweep MS [MAGNITUDE 0..10000] [STYLE 0..2] [ATTACK_MS ATTACK_LEVEL FADE_MS FADE_LEVEL]\n"
		"       rapuyama-haptics periodic MS PERIOD_MS [MAGNITUDE] [STYLE] [KIND 1..15]\n"
		"MS up to %d. sweep and periodic block until the effect ends, ^C stops it\n", KMaxMs);
	return 2;
	}

static int ParseEffect(int argc, char** argv, int aPeriodic, struct TEffect* e){
	long v;
	int first=aPeriodic ? 4 : 3;
	memset(e, 0, sizeof(*e));
	e->iMagnitude=KMaxMagnitude;e->iKind=aPeriodic;
	if(Number(argv[2], 1, KMaxMs, &v)){return -1;}
	e->iDuration=v;
	if(aPeriodic){
		if(argc<4 || Number(argv[3], 1, 10000, &v)){return -1;}
		e->iPeriod=v;
		}
	if(!aPeriodic && argc>first+2 && argc!=first+6){return -1;}
	if(aPeriodic && argc>first+3){return -1;}
	for(int i=first;i<argc;i++){
		int k=i-first;
		long high=k==1 ? 2 : aPeriodic && k==2 ? 15 : !aPeriodic && (k==2 || k==4) ? KMaxMs : KMaxMagnitude;
		if(Number(argv[i], aPeriodic && k==2 ? 1 : 0, high, &v)){return -1;}
		if(k==0){e->iMagnitude=v;}
		else if(k==1){e->iStyle=v;}
		else if(aPeriodic){e->iKind=v;}
		else if(k==2){e->iAttackTime=v;}
		else if(k==3){e->iAttackLevel=v;}
		else if(k==4){e->iFadeTime=v;}
		else{e->iFadeLevel=v;}
		}
	return 0;
	}

int main(int argc, char** argv){
	TAddr local={.pn={.spn_family=AF_PHONET, .spn_dev=KHost, .spn_obj=KObject}};
	struct sigaction act={.sa_handler=Stop};
	struct TEffect e;
	uint32_t handle;
	long ms, intensity=100;
	int result=1;
	if(argc<3){return Usage();}
	fd=socket(AF_PHONET, SOCK_DGRAM, 0);
	if(fd<0 || bind(fd, &local.a, sizeof(local.pn))){perror("haptics: phonet (is the modem runtime running?)");return 1;}
	if(!strcmp(argv[1], "pulse")){
		if(argc>4 || Number(argv[2], 1, KMaxMs, &ms) || (argc==4 && Number(argv[3], -100, 100, &intensity))){return Usage();}
		return Pulse(ms, intensity) ? 1 : 0;
		}
	int periodic=!strcmp(argv[1], "periodic");
	if((!periodic && strcmp(argv[1], "sweep")) || ParseEffect(argc, argv, periodic, &e)){return Usage();}
	sigaction(SIGINT, &act, NULL);
	sigaction(SIGTERM, &act, NULL);
	if(VibeOpen(&handle)){fprintf(stderr, "haptics: cannot open the immersion device\n");return 1;}
	if(!VibePlay(handle, &e)){
		result=0;
		int64_t end=Ms()+e.iDuration;
		while(!stopped && Ms()<end){usleep(10000);}
		if(stopped){VibeHandle(KVibeStopAll, handle);}
		}
	if(VibeHandle(KVibeClose, handle)){result=1;}
	return result;
	}
