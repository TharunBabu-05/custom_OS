#include "ourhv_abi.h"
#include "native_dev.h"

enum { DATA=0x10000,STACK=0x17ff0,COW_WORD=0x16000 };
static unsigned controller;

static int64_t invoke(struct uos_hv_call *io)
{ return uos_call(UOS_SYS_NUMBERED_FD,UOS_NFD_IOCTL,controller,UOS_IOCTL_HV,(uintptr_t)io,sizeof(*io),0); }

static int64_t simple(unsigned op,uint64_t vm,uint64_t a,uint64_t b,uint64_t c)
{
    struct uos_hv_call io={.op=op,.handle=vm,.a=a,.b=b,.c=c};
    return invoke(&io);
}
static bool path_call(unsigned op,uint64_t vm,const char *path,uint64_t *result)
{
    struct uos_hv_call io={.op=op,.handle=vm};
    size_t n=strlen(path);
    if (n>=sizeof(io.data.raw)) { return false; }
    memcpy(io.data.raw,path,n+1);
    int64_t error=invoke(&io);
    if (error) {
        printf("ourvm: %s failed (%lld)\n",op==HV_LOAD ? "restore" : op==HV_SAVE ? "save" : "disk attach",
            (long long)error);
        return false;
    }
    if (result) { *result=io.handle; }
    return true;
}
static uint64_t new_guest(void)
{
    struct uos_hv_call io={.op=HV_CREATE};
    return invoke(&io) ? 0 : io.handle;
}
static bool transfer(unsigned op,uint64_t vm,uint64_t ipa,void *data,size_t bytes)
{
    if (bytes>UOS_HV_TRANSFER) { return false; }
    struct uos_hv_call io={.op=op,.handle=vm,.a=ipa,.b=bytes};
    if (op==HV_WRITE || op==HV_CONSOLE_IN) { memcpy(io.data.raw,data,bytes); }
    if (invoke(&io)) { return false; }
    if (op==HV_CONSOLE_IN && io.b!=bytes) { return false; }
    if (op==HV_READ) { memcpy(data,io.data.raw,bytes); }
    return true;
}

static bool launch(uint64_t vm,const char *image,unsigned mode)
{
    int64_t file=uos_open(image,UOS_READ);
    if (file<0) { return false; }
    struct uos_file_info info;
    bool ok=uos_fstat(file,&info)==0 && info.bytes && info.bytes<=DATA &&
        !simple(HV_MAP,vm,0,(info.bytes+4095)/4096,HV_RAM_READ|HV_RAM_EXEC) &&
        !simple(HV_MAP,vm,DATA,8,HV_RAM_READ|HV_RAM_WRITE);
    unsigned char buffer[UOS_HV_TRANSFER];
    for (size_t at=0;ok && at<info.bytes;) {
        size_t left=info.bytes-at;
        if (left>sizeof(buffer)) { left=sizeof(buffer); }
        ok=uos_read((uint64_t)file,buffer,left)==(int64_t)left && transfer(HV_WRITE,vm,at,buffer,left);
        at+=left;
    }
    if (uos_close((uint64_t)file)) { ok=false; }
    struct uos_hv_call io={.op=HV_SET_REGS,.handle=vm,
        .data.regs={.x={mode},.pc=0,.pstate=0x3c5,.sp1=STACK}};
    return ok && !invoke(&io);
}

static unsigned step(uint64_t vm)
{
    struct uos_hv_call io={.op=HV_RUN,.handle=vm,.a=2000};
    return invoke(&io) ? 0 : (unsigned)io.b;
}

static bool event(uint64_t vm,struct uos_hv_event *event)
{
    struct uos_hv_call io={.op=HV_EVENT,.handle=vm};
    if (invoke(&io)) { return false; }
    *event=io.data.event;return true;
}

static size_t receive(uint64_t vm,char *buf,size_t capacity)
{
    struct uos_hv_call io={.op=HV_CONSOLE_OUT,.handle=vm,.b=capacity};
    if (invoke(&io) || io.b>capacity) { return 0; }
    memcpy(buf,io.data.raw,(size_t)io.b);
    return (size_t)io.b;
}

static bool wait_text(uint64_t vm,const char *expected)
{
    char output[768];
    size_t got=0;
    int64_t until=uos_time_ms()+3500;
    while (uos_time_ms()<until && got<sizeof(output)-1) {
        unsigned reason=step(vm);
        if (reason==HV_EXIT_FAULT || !reason) {
            struct uos_hv_event report;
            while (event(vm,&report)) {
                if (report.reason==HV_EXIT_FAULT) {
                    printf("ourvm: guest fault pc=%llx esr=%llx ipa=%llx\n",(unsigned long long)report.pc,
                        (unsigned long long)report.esr,(unsigned long long)report.ipa);
                }
            }
            return false;
        }
        size_t cap=sizeof(output)-1-got;
        if (cap>UOS_HV_TRANSFER) { cap=UOS_HV_TRANSFER; }
        got+=receive(vm,output+got,cap);
        output[got]=0;
        if (strstr(output,expected)) { uos_puts(output);return true; }
        if (reason==HV_EXIT_HALT) { return false; }
        (void)uos_sleep_ms(1);
    }
    output[got]=0;
    printf("ourvm: missing guest output %s, received %s\n",expected,output);
    return false;
}

static bool send_text(uint64_t vm,const char *text)
{ return transfer(HV_CONSOLE_IN,vm,0,(void *)text,strlen(text)); }

static bool halt(uint64_t vm)
{
    int64_t until=uos_time_ms()+2000;
    while (uos_time_ms()<until) {
        unsigned reason=step(vm);
        if (reason==HV_EXIT_HALT) {
            struct uos_hv_event row;
            while (event(vm,&row)) { if (row.reason==HV_EXIT_HALT) { return row.value==0; } }
            return false;
        }
        if (reason==HV_EXIT_FAULT || !reason) { return false; }
    }
    return false;
}

#define CHECK(ok) do { if (!(ok)) { printf("ourvm: check failed at line %d\n",__LINE__);return 1; } } while (0)

static unsigned char *anon(void)
{
    int64_t addr=uos_mmap(NULL,4096,UOS_READ|UOS_WRITE,UOS_MAP_PRIVATE|UOS_MAP_ANON,0,0);
    return addr<0 ? NULL : (void *)(uintptr_t)addr;
}

static bool read_byte(unsigned fd)
{
    char c;
    struct uos_poll_fd ready={.fd=fd,.events=UOS_EVENT_READ};
    return uos_poll(&ready,1,2500)>0 && uos_nfd_read(fd,&c,1)==1 && c=='x';
}

static int check_process_merge(void)
{
    int pipe[2],answer[2];
    CHECK(!uos_pipe(pipe,0) && !uos_pipe(answer,0));
    int64_t pid=uos_fork();
    if (!pid) {
        (void)uos_nfd_close(pipe[0]);(void)uos_nfd_close(answer[1]);
        unsigned char *page=anon();
        if (!page) { exit(1); }
        *page=42;
        bool ok=uos_nfd_write(pipe[1],"x",1)==1 && read_byte(answer[0]) && *page==42;
        *page=77;
        exit(ok && !uos_munmap(page,4096) ? 0 : 1);
    }
    CHECK(pid>0);
    (void)uos_nfd_close(pipe[1]);(void)uos_nfd_close(answer[0]);
    unsigned char *page=anon();
    CHECK(page && read_byte(pipe[0]));
    *page=42;
    struct uos_hv_call io={.op=HV_MERGE_PROCESSES,.a=(uint64_t)uos_getpid(),.b=(uint64_t)pid};
    CHECK(!invoke(&io) && io.c>=1);
    *page=17;
    CHECK(uos_nfd_write(answer[1],"x",1)==1 && !uos_wait((uint64_t)pid) && *page==17);
    CHECK(!uos_munmap(page,4096) && !uos_nfd_close(pipe[0]) && !uos_nfd_close(answer[1]));
    return 0;
}

static int check_large_guest(void)
{
    const uint64_t base=0x40000000,tail=base+1099*UOS_HV_PAGE;
    uint64_t vm=new_guest();
    CHECK(vm && !simple(HV_MAP,vm,base,1100,HV_RAM_READ|HV_RAM_WRITE));
    struct uos_hv_call fdt={.op=HV_FDT,.handle=vm,.a=tail,.b=base,.c=1100*UOS_HV_PAGE};
    unsigned char data[8],want[8]={0xd0,0x0d,0xfe,0xed,0,0,0,0};
    CHECK(!invoke(&fdt) && fdt.b>512 && transfer(HV_READ,vm,tail,data,sizeof(data)));
    CHECK(!memcmp(data,want,4));
    CHECK(!simple(HV_DESTROY,vm,0,0,0));
    uos_puts("PASS: OurHV mapped more than 1024 pages and generated its guest FDT.\n");
    return 0;
}

static int check(const char *image)
{
    CHECK(!check_large_guest());
    const char *disk="/data/hvtest.img",*snap="/data/hvtest.cp";
    unsigned char zero[512]={0};
    int64_t file=uos_open(disk,UOS_WRITE|UOS_CREATE|UOS_EXCL);
    CHECK(file>=0);
    CHECK(uos_write_file((uint64_t)file,zero,sizeof(zero))==sizeof(zero) && !uos_close((uint64_t)file));
    file=uos_open(snap,UOS_WRITE|UOS_CREATE|UOS_EXCL);
    CHECK(file>=0 && !uos_close((uint64_t)file));
    uint64_t a=new_guest(),b=new_guest();
    CHECK(a && b && a!=b && launch(a,image,0) && launch(b,image,1));
    CHECK(path_call(HV_DISK,a,disk,NULL));
    CHECK(simple(HV_MAP,a,HV_GICD,1,HV_RAM_READ|HV_RAM_WRITE)<0);
    CHECK(simple(HV_MAP,a,DATA,1,HV_RAM_READ|HV_RAM_WRITE)<0);
    CHECK(simple(HV_MAP,a,0x20000,1,HV_RAM_READ|HV_RAM_WRITE|HV_RAM_EXEC)<0);
    struct uos_hv_call round={.op=HV_ROUND,.a=2000};
    CHECK(!invoke(&round) && round.b==2);
    CHECK(step(b)==HV_EXIT_BUDGET);
    CHECK(wait_text(a,"OurOS guest shell"));
    CHECK(send_text(a,"read\n") && wait_text(a,"sector=00"));
    CHECK(send_text(a,"inc\n") && wait_text(a,"sector=01"));
    CHECK(send_text(a,"irq\n") && wait_text(a,"virtual timer IRQ delivered"));
    CHECK(send_text(a,"save\n") && wait_text(a,"guest checkpoint ready"));
    bool staged=false;
    for (unsigned i=0;!staged && i<100;++i) {
        struct uos_hv_event item;
        while (event(a,&item)) {
            if (item.reason==HV_EXIT_HVC && item.value==0x4350) { staged=true;break; }
        }
        if (!staged) { (void)step(a); }
    }
    CHECK(staged && path_call(HV_SAVE,a,snap,NULL));
    struct uos_hv_call regs={.op=HV_GET_REGS,.handle=a};
    CHECK(!invoke(&regs));
    uint64_t pc=regs.data.regs.pc;
    CHECK(!simple(HV_DESTROY,a,0,0,0) && !simple(HV_DESTROY,b,0,0,0));
    uint64_t loaded=0;
    CHECK(path_call(HV_LOAD,0,snap,&loaded));
    regs=(struct uos_hv_call){.op=HV_GET_REGS,.handle=loaded};
    CHECK(!invoke(&regs) && regs.data.regs.pc==pc);
    CHECK(wait_text(loaded,"guest resumed") && send_text(loaded,"read\n") && wait_text(loaded,"sector=01"));
    CHECK(send_text(loaded,"quit\n") && halt(loaded) && !simple(HV_DESTROY,loaded,0,0,0));

    a=new_guest();b=new_guest();
    CHECK(a && b && launch(a,image,2) && launch(b,image,2));
    struct uos_hv_call merge={.op=HV_MERGE,.handle=a,.a=b};
    CHECK(!invoke(&merge) && merge.b>=1);
    CHECK(step(a)==HV_EXIT_HVC || step(a)==HV_EXIT_HVC);
    uint64_t value=0;
    CHECK(transfer(HV_READ,a,COW_WORD,&value,sizeof(value)) && value==42);
    CHECK(transfer(HV_READ,b,COW_WORD,&value,sizeof(value)) && !value);
    CHECK(!simple(HV_DESTROY,a,0,0,0) && !simple(HV_DESTROY,b,0,0,0));

    CHECK(check_process_merge()==0);
    file=uos_open(disk,UOS_READ);
    CHECK(file>=0 && uos_read((uint64_t)file,zero,sizeof(zero))==sizeof(zero) && zero[0]==1 &&
        !uos_close((uint64_t)file));
    CHECK(!uos_remove(disk,0) && !uos_remove(snap,0) && !uos_sync());
    uos_puts("PASS: OurHV round robin, preemption, vGIC, virtio disk/PTY, checkpoint and both CoW domains.\n");
    return 0;
}

static int interact(uint64_t vm,const char *checkpoint)
{
    int64_t mode=uos_terminal_mode();
    if (mode<0) { uos_puts("ourvm: console needs a foreground terminal\n");return 1; }
    for (unsigned attempt=0;uos_terminal_set_mode((unsigned)mode&~UOS_TTY_ICANON);++attempt) {
        if (attempt==20 || uos_sleep_ms(10)) {
            uos_puts("ourvm: could not acquire the foreground terminal\n");return 1;
        }
    }
    int status=0;
    uos_puts("Guest console attached. Enter quit to stop the guest.\n");
    for (;;) {
        unsigned reason=step(vm);
        char data[UOS_HV_TRANSFER];
        size_t n=receive(vm,data,sizeof(data));
        if ((n && uos_write(data,n)!=(int64_t)n) || !reason || reason==HV_EXIT_FAULT) { status=1;break; }
        if (reason==HV_EXIT_HALT) { break; }
        if (reason==HV_EXIT_HVC) {
            struct uos_hv_event item;
            while (event(vm,&item)) {
                if (item.reason!=HV_EXIT_HVC || item.value!=0x4350) { continue; }
                if (!checkpoint) { uos_puts("ourvm: supply a checkpoint path when booting to save the guest\n"); }
                else if (path_call(HV_SAVE,vm,checkpoint,NULL)) { uos_puts("ourvm: checkpoint committed\n"); }
                else { uos_puts("ourvm: checkpoint failed\n"); }
            }
        }
        int64_t key=uos_readkey(1);
        if (key>=0 && key<128) {
            char c=(char)key;
            (void)transfer(HV_CONSOLE_IN,vm,0,&c,1);
        }
    }
    if (uos_terminal_set_mode((unsigned)mode)) { status=1; }
    return status;
}

int app_main(void)
{
    char mode[16],path[128],disk[128],checkpoint[128];
    unsigned argc=uos_argc();
    if (argc<2 || argc>5 || uos_arg(1,mode,sizeof(mode))<=0) { goto usage; }
    int64_t fd=uos_nfd_open("/dev/ourhv",UOS_READ|UOS_WRITE|UOS_CLOEXEC);
    if (fd<0) { uos_puts("ourvm: EL2 device unavailable or access denied\n");return 1; }
    controller=(unsigned)fd;
    int status=1;
    uint64_t vm=0;
    if (argc==2 && !strcmp(mode,"check")) { status=check("/boot/HVGUEST.BIN"); }
    else if (argc>=3 && uos_arg(2,path,sizeof(path))>0) {
        if (!strcmp(mode,"load") && argc==3) {
            if (path_call(HV_LOAD,0,path,&vm)) { status=interact(vm,NULL); }
        } else if (!strcmp(mode,"boot")) {
            vm=new_guest();
            if (vm && launch(vm,path,0) && (argc==3 ||
                (uos_arg(3,disk,sizeof(disk))>0 && path_call(HV_DISK,vm,disk,NULL))) &&
                (argc<5 || uos_arg(4,checkpoint,sizeof(checkpoint))>0)) {
                status=interact(vm,argc==5 ? checkpoint : NULL);
            }
        }
    }
    if (vm) { (void)simple(HV_DESTROY,vm,0,0,0); }
    (void)uos_nfd_close(controller);
    return status;
usage:
    uos_puts("Usage: ourvm check | boot GUEST.BIN [/data/DISK.IMG [/data/CHECKPOINT]] | load /data/CHECKPOINT\n");
    return 2;
}
