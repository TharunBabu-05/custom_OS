#include "user.h"

enum { PAGE=4096, MIB=1024*1024 };

static volatile unsigned char *populate(unsigned bytes)
{
    int64_t address=uos_mmap(0,bytes,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,0,0);
    if (address<=0) { return 0; }
    volatile unsigned char *data=(void *)(uintptr_t)address;
    for (unsigned offset=0;offset<bytes;offset+=PAGE) { data[offset]=(unsigned char)(offset/PAGE+17); }
    return data;
}

static bool intact(volatile unsigned char *data,unsigned bytes)
{
    for (unsigned offset=0;offset<bytes;offset+=PAGE) {
        if (data[offset]!=(unsigned char)(offset/PAGE+17)) { return false; }
    }
    return true;
}

static int fail(const char *reason)
{
    uos_puts("FAIL: OOMCHK ");uos_puts(reason);uos_puts("\n");return 1;
}

static int hold(uint64_t parent,unsigned bytes)
{
    if (uos_open("/boot/HELLO.ELF",UOS_READ)<=0 || uos_timer_open()<=0 || !populate(bytes)) {
        return fail("holder setup");
    }
    struct uos_message message={.peer=parent,.bytes=1,.data={'R'}};
    if (uos_ipc_send(&message,5000)<0 || uos_ipc_recv(parent,&message,UOS_WAIT_MAX_MS)<0) {
        return fail("holder IPC");
    }
    return message.bytes==1 && message.data[0]=='Q' ? 0 : fail("holder reply");
}

int app_main(void)
{
    if (uos_argc()==2) {
        (void)populate(54*MIB);
        return fail("expected physical exhaustion");
    }
    uint64_t self=(uint64_t)uos_getpid();
    int64_t large=uos_fork();
    if (large<0) { return fail("large fork"); }
    if (!large) { return hold(self,14*MIB); }
    struct uos_message message;
    if (uos_ipc_recv((uint64_t)large,&message,10000)<0 || message.data[0]!='R') { return fail("large ready"); }
    int64_t small=uos_fork();
    if (small<0) { return fail("small fork"); }
    if (!small) { return hold(self,128*1024); }
    if (uos_ipc_recv((uint64_t)small,&message,10000)<0 || message.data[0]!='R') { return fail("small ready"); }

    const unsigned bytes=36*MIB;
    volatile unsigned char *data=populate(bytes);
    if (!data || !intact(data,bytes)) { return fail("requester data"); }
    struct uos_fault_info stop;
    struct uos_child_info child;
    if (uos_child_fault((uint64_t)large,&stop) || stop.reason!=UOS_STOP_OOM ||
        stop.code!=137 || stop.esr || uos_wait((uint64_t)large)!=137) { return fail("victim status"); }
    if (uos_child_poll((uint64_t)small,&child) || child.finished) { return fail("small child survived"); }
    message=(struct uos_message){.peer=(uint64_t)small,.bytes=1,.data={'Q'}};
    if (uos_ipc_send(&message,5000)<0 || uos_wait((uint64_t)small) ||
        uos_munmap((void *)data,bytes)) { return fail("recovery cleanup"); }
    uos_puts("PASS: physical pressure reaped the largest child, retried the fault and preserved the smaller child.\n");
    return 0;
}
