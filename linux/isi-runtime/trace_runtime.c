// SPDX-License-Identifier: GPL-2.0-only
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include "trace_runtime.h"

#define TRACE_FILE_MAX (8*1024*1024)
static int output[2]={-1,-1},current;
static unsigned total,rotations;
int isi_trace_open(const char *path){
	char second[4096];
	if(!path || !*path){return 0;}
	if(snprintf(second,sizeof(second),"%s.1",path)>=(int)sizeof(second)){errno=ENAMETOOLONG;return -1;}
	output[0]=open(path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
	if(output[0]<0){return -1;}
	output[1]=open(second,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
	if(output[1]<0){close(output[0]);output[0]=-1;return -1;}
	return 0;
}
int isi_trace_active(void){return output[current]>=0;}
static int emit(const void *data,unsigned size){
	while(size){
		ssize_t n=write(output[current],data,size);
		if(n<0 && errno==EINTR){continue;}
		if(n<=0){return -1;}
		data=(const unsigned char *)data+n;size-=n;
	}
	return 0;
}
static int rotate(void){
	current^=1;total=0;rotations++;
	if(lseek(output[current],0,SEEK_SET)<0 || ftruncate(output[current],0)){return -1;}
	fprintf(stderr,"ISI trace: file %u full, now writing the %s one (rotation %u)\n",current^1,current ? ".1" : "first",rotations);
	return 0;
}
void isi_trace_record(unsigned kind,const uint32_t descriptor[4],const void *payload,unsigned size){
	if(output[current]<0){return;}
	struct timespec time;
	if(size>65545 || clock_gettime(CLOCK_MONOTONIC,&time)){goto stop;}
	if(total>TRACE_FILE_MAX-size-36 && rotate()){goto stop;}
	uint64_t us=(uint64_t)time.tv_sec*1000000+time.tv_nsec/1000;
	uint32_t header[9]={0x54495349,kind,size,0,0,0,0,us,us>>32};
	if(descriptor){for(unsigned i=0;i<4;i++){header[3+i]=descriptor[i];}}
	if(emit(header,sizeof(header)) || (size && emit(payload,size))){goto stop;}
	total+=sizeof(header)+size;return;
stop:
	fprintf(stderr,"ISI trace stopped at %u bytes after %u rotations: %s\n",total,rotations,strerror(errno));
	close(output[0]);close(output[1]);output[0]=output[1]=-1;
}
