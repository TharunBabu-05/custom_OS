#include "ourhv_abi.h"
#include <stdbool.h>
#include <stddef.h>

enum { QUEUE=8, NEXT=1, WRITE=2 };
struct item { uint64_t address;uint32_t bytes;uint16_t flags,next; };
struct used_item { uint32_t id,bytes; };
struct queue {
    struct item desc[QUEUE];
    struct { uint16_t flags,index,items[QUEUE]; } avail;
    _Alignas(4) volatile struct { uint16_t flags,index;struct used_item items[QUEUE]; } used;
};

static _Alignas(16) struct queue block,rx,tx;
static _Alignas(16) struct queue net_rx,net_tx;
static unsigned char sector[512],input[64],output[256];
static volatile uint8_t status;
static struct { uint32_t op,reserved;uint64_t sector; } request;
static volatile unsigned timer_seen;
static volatile unsigned network_seen;
static volatile unsigned secondary_ready,sgi_seen;
extern void guest_secondary_start(void);
extern bool guest_fp_checkpoint(void);
static uint32_t read_reg(uint64_t base,unsigned offset)
{ return *(volatile uint32_t *)(uintptr_t)(base+offset); }
static void write_reg(uint64_t base,unsigned offset,uint32_t value)
{ *(volatile uint32_t *)(uintptr_t)(base+offset)=value; }
static void barrier(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static void wait(void) { __asm__ volatile("wfi" ::: "memory"); }
static void checkpoint(uint64_t value)
{
    register uint64_t x0 __asm__("x0")=value;
    __asm__ volatile("hvc #0x81" : "+r"(x0) :: "memory");
}

static void address(uint64_t base,unsigned offset,const volatile void *pointer)
{
    uint64_t value=(uintptr_t)pointer;
    write_reg(base,offset,(uint32_t)value);
    write_reg(base,offset+4,(uint32_t)(value>>32));
}
static bool queue(uint64_t base,unsigned id,struct queue *q)
{
    write_reg(base,0x30,id);
    if (read_reg(base,0x34)<QUEUE) { return false; }
    write_reg(base,0x38,QUEUE);
    address(base,0x80,q->desc);
    address(base,0x90,&q->avail);
    address(base,0xa0,&q->used);
    write_reg(base,0x44,1);
    return read_reg(base,0x44)==1;
}
static bool begin(uint64_t base,unsigned id)
{
    if (read_reg(base,0)!=0x74726976 || read_reg(base,4)!=2 || read_reg(base,8)!=id) { return false; }
    write_reg(base,0x70,0);
    write_reg(base,0x70,3);
    write_reg(base,0x14,1);
    if (!(read_reg(base,0x10)&1)) { return false; }
    write_reg(base,0x24,1);write_reg(base,0x20,1);
    write_reg(base,0x24,0);write_reg(base,0x20,id==2 ? 1u<<9 : 0);
    write_reg(base,0x70,11);
    return (read_reg(base,0x70)&8)!=0;
}
static void submit(uint64_t base,unsigned id,struct queue *q)
{
    unsigned at=q->avail.index;
    q->avail.items[at%QUEUE]=0;
    barrier();
    q->avail.index=(uint16_t)(at+1);
    barrier();
    write_reg(base,0x50,id);
}
static void complete(const struct queue *q)
{
    while (q->used.index!=q->avail.index) { wait(); }
    barrier();
}
static bool blk(unsigned op)
{
    request.op=op;status=0xff;
    block.desc[0]=(struct item){(uintptr_t)&request,16,NEXT,op==4 ? 2 : 1};
    block.desc[1]=(struct item){(uintptr_t)sector,512,NEXT|(op==0 ? WRITE : 0),2};
    block.desc[2]=(struct item){(uintptr_t)&status,1,WRITE,0};
    submit(HV_BLK,0,&block);complete(&block);
    return status==0;
}
static void text(const char *data)
{
    unsigned n=0;
    while (*data && n<sizeof(output)) { output[n++]=(unsigned char)*data++; }
    tx.desc[0]=(struct item){(uintptr_t)output,n,0,0};
    submit(HV_CONSOLE,1,&tx);complete(&tx);
}
static void counter(void)
{
    const char digits[]="0123456789abcdef";
    char line[]="sector=00\n";
    line[7]=digits[sector[0]>>4];
    line[8]=digits[sector[0]&15];
    text(line);
}
static bool same(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }

void guest_irq(void)
{
    uint32_t id=read_reg(HV_GICC,12);
    if (id==HV_IRQ_TIMER) {
        __asm__ volatile("msr cntv_ctl_el0,xzr" ::: "memory");
        ++timer_seen;
    }
    if (id==7) { ++sgi_seen; }
    if (id==HV_IRQ_NET) {
        write_reg(HV_NET,0x64,read_reg(HV_NET,0x60));
        ++network_seen;
    }
    if ((id&1023)<64) { write_reg(HV_GICC,16,id); }
}

static int64_t psci(uint64_t fn,uint64_t affinity,uint64_t entry,uint64_t context)
{
    register uint64_t x0 __asm__("x0")=fn;
    register uint64_t x1 __asm__("x1")=affinity;
    register uint64_t x2 __asm__("x2")=entry;
    register uint64_t x3 __asm__("x3")=context;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1),"r"(x2),"r"(x3) : "memory");
    return (int64_t)x0;
}

void guest_secondary(uint64_t context)
{
    uint64_t mpidr;
    __asm__ volatile("mrs %0,mpidr_el1" : "=r"(mpidr));
    write_reg(HV_GICC,4,0xff);
    write_reg(HV_GICC,0,1);
    secondary_ready=(mpidr&255)==1 && context==0x1234 ? 1 : 2;
    __asm__ volatile("msr daifclr,#2" ::: "memory");
    while (!sgi_seen) { wait(); }
    (void)psci(0x84000002,0,0,0);
    for (;;) { wait(); }
}

static bool start_secondary(void)
{
    secondary_ready=sgi_seen=0;
    write_reg(HV_GICD,0,1);
    uint64_t entry=(uintptr_t)guest_secondary_start;
    if (psci(0xc4000003,2,entry,0)!=-2 || psci(0xc4000003,1,entry,0x1234)!=0) {
        text("FAIL: guest PSCI CPU_ON\n");return false;
    }
    while (!secondary_ready) { wait(); }
    return psci(0xc4000003,1,entry,0)==-4 && secondary_ready==1;
}
static void release_secondary(void)
{
    write_reg(HV_GICD,0xf00,2u<<16|7);
    while (psci(0x84000004,1,0,0)==0) { wait(); }
    text(secondary_ready==1 && sgi_seen==1 ?
         "PASS: guest CPU_ON, distinct affinity, and targeted SGI.\n" : "FAIL: guest secondary state\n");
}
static void timer(void)
{
    uint64_t hz,now;
    __asm__ volatile("mrs %0,cntfrq_el0; mrs %1,cntvct_el0" : "=r"(hz),"=r"(now));
    write_reg(HV_GICD,0,1);
    write_reg(HV_GICD,0x100,1u<<HV_IRQ_TIMER);
    volatile uint8_t *priority=(void *)(uintptr_t)(HV_GICD+0x400+HV_IRQ_TIMER);
    *priority=0x80;
    if (*priority!=0x80) { text("FAIL: guest GIC byte priority\n");return; }
    write_reg(HV_GICC,4,0xf0);
    write_reg(HV_GICC,0,1);
    timer_seen=0;
    now+=hz/100;
    __asm__ volatile("msr cntv_cval_el0,%0; msr cntv_ctl_el0,%1; msr daifclr,#2" :: "r"(now),"r"(1ULL) : "memory");
    while (!timer_seen) { wait(); }
    text("virtual timer IRQ delivered\n");
}

static bool network_test(bool initiate)
{
    static uint8_t buffer[12+600];
    if (!begin(HV_NET,1) || !queue(HV_NET,0,&net_rx) || !queue(HV_NET,1,&net_tx)) { return false; }
    write_reg(HV_NET,0x70,15);
    text("guest net ready\n");
    write_reg(HV_GICD,0,1);write_reg(HV_GICD,0x104,1u<<(HV_IRQ_NET-32));
    write_reg(HV_GICC,4,0xf0);write_reg(HV_GICC,0,1);
    __asm__ volatile("msr daifclr,#2" ::: "memory");
    net_tx.desc[0]=(struct item){(uintptr_t)buffer,12,NEXT,1};
    net_tx.desc[1]=(struct item){(uintptr_t)(buffer+12),600,0,0};
    if (initiate) {
        for (unsigned i=0;i<600;++i) { buffer[12+i]=(uint8_t)(i*31u+7); }
        submit(HV_NET,1,&net_tx);complete(&net_tx);
    }
    net_rx.desc[0]=(struct item){(uintptr_t)buffer,sizeof(buffer),WRITE|NEXT,1};
    net_rx.desc[0].bytes=28;
    net_rx.desc[1]=(struct item){(uintptr_t)(buffer+28),sizeof(buffer)-28,WRITE,0};
    submit(HV_NET,0,&net_rx);complete(&net_rx);
    if (net_rx.used.items[0].bytes!=sizeof(buffer)) { return false; }
    for (unsigned i=0;i<600;++i) {
        uint8_t expected=(uint8_t)(i*31u+7);
        if (initiate && !i) { expected^=0x42; }
        if (buffer[12+i]!=expected) { return false; }
    }
    if (!initiate) {
        buffer[12]^=0x42;
        submit(HV_NET,1,&net_tx);complete(&net_tx);
    }
    while (!network_seen) { wait(); }
    return true;
}
static bool instruction(const char *line,bool disk)
{
    if (same(line,"quit")) { (void)psci(0x84000008,0,0,0);return false; }
    if (same(line,"irq")) { timer();return true; }
    bool peer=same(line,"netpeer");
    if (peer || same(line,"net")) {
        text(network_test(peer) ? "PASS: guest VirtIO-net chains and IRQ.\n" : "FAIL: guest VirtIO-net.\n");
        return true;
    }
    if (same(line,"smp")) { if (start_secondary()) { release_secondary(); }return true; }
    if (same(line,"hold")) {
        if (start_secondary()) { text("guest secondary online\n"); }
        return true;
    }
    if (same(line,"release")) { release_secondary();return true; }
    if (same(line,"save")) {
        text("guest checkpoint ready\n");
        if (!guest_fp_checkpoint()) {
            text("FAIL: guest FP/SIMD checkpoint state.\n");
            return true;
        }
        text("PASS: guest FP/SIMD checkpoint state.\n");
        text("guest resumed\n");
        return true;
    }
    bool change=same(line,"inc");
    if (change || same(line,"read")) {
        if (!disk || !blk(0)) { text("disk read failed\n");return true; }
        if (change) {
            ++sector[0];
            if (!blk(1) || !blk(4)) { text("disk write failed\n");return true; }
        }
        counter();
    } else { text("read | inc | irq | smp | hold | release | save | quit\n"); }
    return true;
}
uint64_t guest_main(uint64_t mode)
{
    if (mode==1) { for (;;) { __asm__ volatile("nop"); } }
    if (mode==2) {
        volatile uint64_t *word=(volatile uint64_t *)(uintptr_t)0x16000;
        *word=42;
        checkpoint(*word);
        return *word;
    }
    if (!begin(HV_CONSOLE,3) || !queue(HV_CONSOLE,0,&rx) || !queue(HV_CONSOLE,1,&tx)) { return 1; }
    write_reg(HV_CONSOLE,0x70,15);
    bool disk=begin(HV_BLK,2) && queue(HV_BLK,0,&block);
    if (disk) { write_reg(HV_BLK,0x70,15); }
    text("OurOS guest shell\n");
    char line[64];unsigned used=0;
    for (;;) {
        rx.desc[0]=(struct item){(uintptr_t)input,sizeof(input),WRITE,0};
        submit(HV_CONSOLE,0,&rx);complete(&rx);
        unsigned bytes=rx.used.items[(uint16_t)(rx.used.index-1)%QUEUE].bytes;
        for (unsigned i=0;i<bytes && i<sizeof(input);++i) {
            if (input[i]=='\r' || input[i]=='\n') {
                if (!used) { continue; }
                line[used]=0;used=0;
                if (!instruction(line,disk)) { return 0; }
            } else if ((input[i]==8 || input[i]==127) && used) { --used; }
            else if (input[i]>=32 && input[i]<127 && used+1<sizeof(line)) { line[used++]=(char)input[i]; }
        }
    }
}
