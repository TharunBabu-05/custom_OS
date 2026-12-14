#include "libc.h"
#include "user.h"

enum { BLOCK_BYTES=512, WRITE_COUNT=24, READ_COUNT=64, DISPATCH_COUNT=8 };
static unsigned char source[BLOCK_BYTES],target[BLOCK_BYTES];

static void report(const char *name,unsigned count,unsigned bytes,int64_t start)
{
    printf("ACCEPTBENCH %s %u %u %llu\n",name,count,bytes,
           (unsigned long long)(uos_time_us()-start));
}

int app_main(void)
{
    const char *path="/data/bench-temp";
    for (unsigned i=0;i<BLOCK_BYTES;++i) { source[i]=(unsigned char)(i*11u+7u); }
    if (uos_replace(path,source,BLOCK_BYTES)!=BLOCK_BYTES) { return 1; }
#if defined(__aarch64__)
    int64_t writer=uos_open(path,UOS_READ|UOS_WRITE);
    if (writer<0) { return 2; }
    int64_t start=uos_time_us();
    for (unsigned i=0;i<WRITE_COUNT;++i) {
        if (uos_pwrite((uint64_t)writer,source,16,i*16)!=16) { return 3; }
    }
    if (uos_sync()) { return 4; }
    report("v7-positioned-write",WRITE_COUNT,WRITE_COUNT*16,start);
    if (uos_close((uint64_t)writer) || uos_replace(path,source,BLOCK_BYTES)!=BLOCK_BYTES) { return 5; }
#else
    int64_t start=uos_time_us();
    for (unsigned i=0;i<WRITE_COUNT;++i) {
        if (uos_replace(path,source,BLOCK_BYTES)!=BLOCK_BYTES) { return 6; }
    }
    if (uos_sync()) { return 7; }
    report("v7-whole-file-write",WRITE_COUNT,WRITE_COUNT*BLOCK_BYTES,start);
#endif
    start=uos_time_us();
    for (unsigned i=0;i<READ_COUNT;++i) {
        int64_t reader=uos_open(path,UOS_READ);
        if (reader<0 || uos_read((uint64_t)reader,target,BLOCK_BYTES)!=BLOCK_BYTES ||
            memcmp(source,target,BLOCK_BYTES) || uos_close((uint64_t)reader)) { return 8; }
    }
    report("v7-read",READ_COUNT,READ_COUNT*BLOCK_BYTES,start);
    start=uos_time_us();
    for (unsigned i=0;i<DISPATCH_COUNT;++i) {
        int64_t child=uos_fork();
        if (!child) { return 42; }
        if (child<0 || uos_wait((uint64_t)child)!=42) { return 9; }
    }
    report("scheduler-child-roundtrip",DISPATCH_COUNT,0,start);
    return 0;
}
