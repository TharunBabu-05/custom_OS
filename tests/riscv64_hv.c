#include "user.h"
#include "ourhv_abi.h"
#include <string.h>

enum { GUEST_BASE=0x80000000ULL, GUEST_PAGES=64 };

static unsigned controller;

static bool has_text(const char *hay,const char *needle)
{
    for (size_t i=0;hay[i];++i) {
        size_t j=0;
        while (needle[j] && hay[i+j]==needle[j]) { ++j; }
        if (!needle[j]) { return true; }
    }
    return false;
}

static int64_t invoke(struct uos_hv_call *io)
{
    return uos_ioctl(controller,UOS_IOCTL_HV,io,sizeof(*io));
}

static int64_t simple(uint64_t op,uint64_t handle,uint64_t a,uint64_t b,uint64_t c)
{
    struct uos_hv_call io={.op=op,.handle=handle,.a=a,.b=b,.c=c};
    return invoke(&io);
}

static uint64_t create_vm(void)
{
    struct uos_hv_call io={.op=HV_CREATE};
    return !invoke(&io) ? io.handle : 0;
}

static bool write_guest(uint64_t vm,uint64_t gpa,const void *data,size_t bytes)
{
    const unsigned char *raw=data;
    for (size_t off=0;off<bytes;) {
        size_t n=bytes-off>UOS_HV_TRANSFER ? UOS_HV_TRANSFER : bytes-off;
        struct uos_hv_call io={.op=HV_WRITE,.handle=vm,.a=gpa+off,.b=n};
        memcpy(io.data.raw,raw+off,n);
        if (invoke(&io)) { return false; }
        off+=n;
    }
    return true;
}

static bool launch_binary(uint64_t vm,const char *path)
{
    if (simple(HV_MAP,vm,GUEST_BASE,GUEST_PAGES,HV_RAM_READ|HV_RAM_WRITE|HV_RAM_EXEC)) { return false; }
    int64_t file=uos_open(path,UOS_READ);
    if (file<0) { return false; }
    unsigned char buf[UOS_HV_TRANSFER];
    uint64_t at=GUEST_BASE;
    bool ok=true;
    for (;;) {
        int64_t got=uos_read((uint64_t)file,buf,sizeof(buf));
        if (got<0) { ok=false;break; }
        if (!got) { break; }
        if (!write_guest(vm,at,buf,(size_t)got)) { ok=false;break; }
        at+=(uint64_t)got;
    }
    if (uos_close((uint64_t)file) || !ok || at==GUEST_BASE) { return false; }
    struct uos_hv_call regs={.op=HV_SET_REGS,.handle=vm,.data.regs={.pc=GUEST_BASE,.pstate=0x120}};
    return !invoke(&regs);
}

static unsigned step_vm(uint64_t vm)
{
    struct uos_hv_call io={.op=HV_RUN,.handle=vm,.a=2000};
    return invoke(&io) ? 0 : (unsigned)io.b;
}

static size_t recv_console(uint64_t vm,char *out,size_t cap)
{
    struct uos_hv_call io={.op=HV_CONSOLE_OUT,.handle=vm,.b=cap>UOS_HV_TRANSFER ? UOS_HV_TRANSFER : cap};
    if (invoke(&io) || io.b>cap) { return 0; }
    memcpy(out,io.data.raw,(size_t)io.b);
    return (size_t)io.b;
}

static bool send_console(uint64_t vm,const char *text)
{
    size_t len=uos_length(text);
    for (size_t off=0;off<len;) {
        size_t n=len-off>UOS_HV_TRANSFER ? UOS_HV_TRANSFER : len-off;
        struct uos_hv_call io={.op=HV_CONSOLE_IN,.handle=vm,.b=n};
        memcpy(io.data.raw,text+off,n);
        if (invoke(&io)) { return false; }
        off+=io.b;
    }
    return true;
}

static bool wait_for(uint64_t vm,const char *expected,unsigned timeout_ms)
{
    char buf[1024];
    size_t got=0;
    int64_t until=uos_time_ms()+(int64_t)timeout_ms;
    while (uos_time_ms()<until && got+1<sizeof(buf)) {
        unsigned reason=step_vm(vm);
        if (!reason || reason==HV_EXIT_FAULT) { return false; }
        got+=recv_console(vm,buf+got,sizeof(buf)-1-got);
        buf[got]=0;
        if (has_text(buf,expected)) { uos_puts(buf);return true; }
        if (has_text(buf,"FAIL:") || reason==HV_EXIT_HALT) { break; }
    }
    buf[got]=0;
    uos_puts("rvhv: missing output: ");uos_puts(expected);uos_puts(" got: ");uos_puts(buf);uos_puts("\n");
    for (unsigned cpu=0;cpu<2;++cpu) {
        struct uos_hv_call st={.op=HV_GET_REGS,.handle=vm,.a=cpu};
        if (!invoke(&st)) {
            char line[]="rvhv: vcpu0 pc=0000000000000000\n";
            line[10]=(char)('0'+cpu);
            uint64_t pc=st.data.regs.pc;
            for (int d=15;d>=0;--d,pc>>=4) {
                unsigned n=(unsigned)(pc&15u);
                line[15+d]=(char)(n<10 ? '0'+n : 'a'+n-10);
            }
            uos_puts(line);
        }
    }
    return false;
}

static bool halt_vm(uint64_t vm)
{
    for (unsigned i=0;i<1000;++i) {
        if (step_vm(vm)==HV_EXIT_HALT) {
            struct uos_hv_call ev={.op=HV_EVENT,.handle=vm};
            return !invoke(&ev) && ev.data.event.reason==HV_EXIT_HALT && !ev.data.event.value;
        }
    }
    return false;
}

static int run_checks(const char *image)
{
    uint64_t vm[2]={create_vm(),create_vm()};
    bool ok=vm[0] && vm[1] && launch_binary(vm[0],image) && launch_binary(vm[1],image) &&
        wait_for(vm[0],"OurOS RV64 H guest shell",4000) &&
        wait_for(vm[1],"OurOS RV64 H guest shell",4000);
    if (ok) {
        ok=send_console(vm[0],"el0\n") &&
            wait_for(vm[0],"PASS: RV64 VU-mode EL0 write, Sv39 isolation, and exit.",4000) &&
            send_console(vm[0],"timer\n") &&
            wait_for(vm[0],"PASS: RV64 guest virtual timer IRQ.",4000) &&
            send_console(vm[0],"cpusmp\n") &&
            wait_for(vm[0],"PASS: RV64 guest true SMP ping-pong and IPI.",8000);
    }
    struct uos_hv_call stats={.op=HV_GET_REGS,.handle=vm[0],.a=2};
    if (ok) {
        ok=!invoke(&stats) && stats.a>0 && stats.b>0;
        if (!ok) { uos_puts("rvhv: missing concurrent multi-hart slices\n"); }
    }
    if (ok) {
        ok=send_console(vm[0],"vu hello rv64\n") && send_console(vm[1],"el0\n");
        char out[2][512]={{0}};
        size_t len[2]={0};
        unsigned done=0;
        for (unsigned round=0;ok && done!=3 && round<500;++round) {
            ok=!simple(HV_ROUND,0,2000,0,0);
            for (unsigned i=0;ok && i<2;++i) {
                if (done&(1u<<i)) { continue; }
                len[i]+=recv_console(vm[i],out[i]+len[i],sizeof(out[i])-1-len[i]);
                out[i][len[i]]=0;
                if (has_text(out[i],"FAIL:")) { ok=false; }
                const char *want=i ? "PASS: RV64 VU-mode EL0 write, Sv39 isolation, and exit." : "VU ECHO: HELLO RV64";
                if (has_text(out[i],want)) { uos_puts(out[i]);done|=1u<<i; }
            }
        }
        ok=ok && done==3;
    }
    if (ok) {
        ok=send_console(vm[1],"fault\n");
        bool saw_fault=false;
        for (unsigned i=0;ok && i<200 && !saw_fault;++i) {
            if (step_vm(vm[1])==HV_EXIT_FAULT) {
                struct uos_hv_call ev={.op=HV_EVENT,.handle=vm[1]};
                saw_fault=!invoke(&ev) && ev.data.event.reason==HV_EXIT_FAULT && ev.data.event.ipa==0x80100000ULL;
            }
        }
        ok=ok && saw_fault;
    }
    if (ok) { ok=send_console(vm[0],"quit\n") && halt_vm(vm[0]); }
    for (unsigned i=0;i<2;++i) {
        if (vm[i] && simple(HV_DESTROY,vm[i],0,0,0)) { ok=false; }
    }
    if (ok) { uos_puts("PASS: RV64 H multi-hart SMP, VU-mode EL0 isolation, timer/IPI, and stage-2 fault containment.\n"); }
    return ok ? 0 : 1;
}

static int interact_vm(const char *image)
{
    uint64_t vm=create_vm();
    if (!vm || !launch_binary(vm,image)) {
        if (vm) { (void)simple(HV_DESTROY,vm,0,0,0); }
        return 1;
    }
    int64_t mode=uos_terminal_mode();
    if (mode<0 || uos_terminal_set_mode(0)) {
        (void)simple(HV_DESTROY,vm,0,0,0);
        return 1;
    }
    int status=0;
    for (;;) {
        unsigned reason=step_vm(vm);
        char out[UOS_HV_TRANSFER];
        size_t n=recv_console(vm,out,sizeof(out));
        if (n) { (void)uos_write(out,n); }
        if (!reason || reason==HV_EXIT_FAULT) { status=1;break; }
        if (reason==HV_EXIT_HALT) { break; }
        int64_t key=uos_readkey(1);
        if (key==24) { break; }
        if (key>=0 && key<128) {
            char c[2]={(char)key,0};
            (void)send_console(vm,c);
        }
    }
    (void)uos_terminal_set_mode((unsigned)mode);
    if (simple(HV_DESTROY,vm,0,0,0)) { status=1; }
    return status;
}

static bool same(const char *a,const char *b)
{
    while (*a && *a==*b) { ++a;++b; }
    return *a==*b;
}

int app_main(void)
{
    char mode[16],path[64];
    unsigned argc=uos_argc();
    if (argc<2 || uos_arg(1,mode,sizeof(mode))<=0) {
        uos_puts("Usage: rvhv check [GUEST.BIN] | boot GUEST.BIN\n");
        return 1;
    }
    int64_t fd=uos_nfd_open("/dev/ourhv",UOS_READ|UOS_WRITE|UOS_CLOEXEC);
    if (fd<0) {
        uos_puts("rvhv: RV64 H-extension device unavailable\n");
        return 1;
    }
    controller=(unsigned)fd;
    int status=1;
    if (same(mode,"check") && argc<=3) {
        if (argc==3) {
            if (uos_arg(2,path,sizeof(path))>0) { status=run_checks(path); }
        } else { status=run_checks("/boot/RVGUEST.BIN"); }
    } else if (same(mode,"boot") && argc==3 && uos_arg(2,path,sizeof(path))>0) {
        status=interact_vm(path);
    } else {
        uos_puts("Usage: rvhv check [GUEST.BIN] | boot GUEST.BIN\n");
    }
    (void)uos_nfd_close(controller);
    return status;
}
