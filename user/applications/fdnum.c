#include "user.h"

static const char program[]="FDNUM.ELF";
static const char scratch[]="/tmp/fd-numbered";

static bool ready(unsigned fd,unsigned interests,unsigned expected,unsigned ms)
{
    struct uos_event event={.object=fd,.source=UOS_EVENT_FD,.events=(uint16_t)interests};
    return uos_event_wait(&event,1,ms)==(expected!=0) && event.revents==expected;
}
static int files(void)
{
    if (uos_nfd_open(scratch,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL|UOS_CLOEXEC)!=3) { return 1; }
    if (uos_nfd_dup2(3,1,0)!=1 || uos_puts("abc")!=3 || uos_nfd_dup2(2,1,0)!=1 ||
        uos_nfd_dup2(3,6,0)!=6 || !ready(6,UOS_EVENT_READ|UOS_EVENT_WRITE,UOS_EVENT_READ|UOS_EVENT_WRITE,0) ||
        uos_nfd_seek(6,0,UOS_SEEK_SET)!=0) { return 2; }
    char ch;
    if (uos_nfd_read(3,&ch,1)!=1 || ch!='a' || uos_nfd_read(6,NULL,1)!=UOS_EFAULT ||
        uos_nfd_dup2(15,6,0)!=UOS_EBADF || uos_nfd_close(UOS_NUMBERED_FD_MAX)!=UOS_EBADF ||
        !ready(15,UOS_EVENT_READ,UOS_EVENT_ERROR,0)) { return 3; }
    for (unsigned i=4;i<UOS_NUMBERED_FD_MAX;++i) {
        if (i!=6 && uos_nfd_dup2(3,i,UOS_CLOEXEC)!=i) { return 4; }
    }
    if (uos_nfd_open("/README.txt",UOS_READ)!=UOS_ENOSPC) { return 5; }
    struct uos_fd_table table;
    if (uos_fd_list(&table) || table.count) { return 6; }
    static const char command[]="/boot/FDNUM.ELF post";
    struct app_args args;
    if (!app_args_parse(command,&args)) { return 7; }
    (void)uos_exec(&args);
    return 8;
}
static int after_exec(void)
{
    char sample[2];
    if (!ready(3,UOS_EVENT_READ,UOS_EVENT_ERROR,0) || !ready(15,UOS_EVENT_READ,UOS_EVENT_ERROR,0) ||
        uos_nfd_read(6,sample,sizeof(sample))!=2 || sample[0]!='b' || sample[1]!='c' ||
        !ready(6,UOS_EVENT_READ,UOS_EVENT_READ,0) || uos_nfd_read(6,sample,1)!=0) { return 9; }
    if (uos_nfd_dup2(6,0,0)!=0 || uos_nfd_close(6) || uos_nfd_seek(0,0,UOS_SEEK_SET)!=0 ||
        uos_stdin(sample,1)!=1 || sample[0]!='a' || uos_nfd_close(0) ||
        uos_stdin(sample,1)!=UOS_EBADF || uos_remove(scratch,0)) { return 10; }
    uos_puts("PASS: numbered files, shared offsets, dup2, permissions and exec cleanup.\n");
    return 0;
}
static int limited(void)
{
    char sample;
    if (uos_nfd_open(scratch,UOS_WRITE|UOS_CREATE)!=UOS_EACCES ||
        uos_nfd_open("/README.txt",UOS_READ)!=3 || uos_nfd_write(3,"x",1)!=UOS_EACCES ||
        uos_nfd_read(3,&sample,1)!=1 || uos_nfd_close(3)) { return 11; }
    uos_puts("PASS: numbered descriptor write policy.\n");
    return 0;
}
static int produce(void)
{
    if (!ready(1,UOS_EVENT_WRITE,UOS_EVENT_WRITE,0) || uos_nfd_dup2(1,4,0)!=4 || uos_nfd_close(1)) { return 12; }
    char bytes[512];
    for (unsigned i=0;i<sizeof(bytes);++i) { bytes[i]=(char)('A'+i%26); }
    for (unsigned i=0;i<3;++i) {
        if (uos_nfd_write(4,bytes,sizeof(bytes))!=sizeof(bytes)) { return 13; }
    }
    if (uos_nfd_close(4)) { return 14; }
    /* The reader should see EOF while the writer process is still live. */
    return uos_sleep_ms(250)<0 ? 15 : 0;
}
static int consume(void)
{
    if (uos_nfd_dup2(0,4,0)!=4 || uos_nfd_close(0)) { return 16; }
    unsigned total=0;
    char bytes[333];
    for (;;) {
        struct uos_event event={.object=4,.source=UOS_EVENT_FD,.events=UOS_EVENT_READ};
        if (uos_event_wait(&event,1,1000)!=1 || !(event.revents&UOS_EVENT_READ)) { return 17; }
        int64_t n=uos_nfd_read(4,bytes,sizeof(bytes));
        if (!n) {
            if (!(event.revents&UOS_EVENT_HANGUP)) { return 18; }
            break;
        }
        if (n<0 || n>1536-total) { return 19; }
        for (int64_t i=0;i<n;++i,++total) {
            if (bytes[i]!=(char)('A'+(total%512)%26)) { return 20; }
        }
    }
    if (total!=1536 || uos_nfd_close(4)) { return 21; }
    uos_puts("PASS: numbered pipe aliases, poll, binary reads and EOF.\n");
    return 0;
}
static int tty(void)
{
    static const char prompt[]="FDNUM ready: send K\n";
    if (uos_nfd_dup2(0,4,0)!=4 || uos_nfd_close(0) ||
        uos_nfd_write(2,prompt,sizeof(prompt)-1)!=sizeof(prompt)-1) { return 22; }
    for (unsigned i=0;i<4;++i) {
        char ch;
        if (!ready(4,UOS_EVENT_READ,UOS_EVENT_READ,2500) || uos_nfd_read(4,&ch,1)!=1) { return 23; }
        if (ch=='K') {
            uos_puts("PASS: numbered terminal input and output.\n");
            return uos_nfd_close(4)<0;
        }
    }
    return 24;
}
static bool match(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }
int app_main(void)
{
    if (uos_argc()==1) { return files(); }
    char mode[16];
    if (uos_arg(1,mode,sizeof(mode))<=0) { return 25; }
    if (match(mode,"post")) { return after_exec(); }
    if (match(mode,"limited")) { return limited(); }
    if (match(mode,"produce")) { return produce(); }
    if (match(mode,"consume")) { return consume(); }
    if (match(mode,"tty")) { return tty(); }
    uos_puts(program);
    return 26;
}
