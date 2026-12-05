#include "run_queue.h"
#include <stdint.h>

extern void rv_vector(void);
extern char __text_end[],__bss_end[];
static _Alignas(4096) uint64_t root[512],ram[512],devices[512],kernel_pages[512],uart_pages[512];
static volatile unsigned ticks;
static volatile unsigned char *const uart=(void *)0x10000000UL;

static void print(const char *text)
{
    while (*text) {
        while (!(uart[5]&32)) { }
        *uart=(unsigned char)*text++;
    }
}

static long sbi(unsigned long extension,unsigned long function,unsigned long arg)
{
    register unsigned long a0 __asm__("a0")=arg;
    register unsigned long a1 __asm__("a1")=0;
    register unsigned long a6 __asm__("a6")=function;
    register unsigned long a7 __asm__("a7")=extension;
    __asm__ volatile("ecall" : "+r"(a0),"+r"(a1) : "r"(a6),"r"(a7) : "memory");
    return (long)a0;
}

static void arm_timer(void)
{
    uint64_t now;
    __asm__ volatile("rdtime %0" : "=r"(now));
    if (sbi(0x54494d45,0,now+100000)) { print("FAIL: SBI TIME\n");for (;;) { } }
}

void rv_trap(uint64_t cause)
{
    if (cause!=(UINT64_C(1)<<63|5)) { print("FAIL: supervisor exception\n");for (;;) { } }
    ++ticks;
    arm_timer();
}

static uint64_t table(const uint64_t *address)
{ return ((uintptr_t)address>>12)<<10|1; }

static uint64_t leaf(uint64_t address,unsigned permissions)
{ return (address>>12)<<10|permissions|0xc1; }

void rv_boot(unsigned long hart,const void *dtb)
{
    (void)hart;(void)dtb;
    print("OurOS: RV64 supervisor entered via SBI\n");
    root[0]=table(devices);
    root[2]=table(ram);
    devices[0x10000000UL>>21]=table(uart_pages);
    uart_pages[0]=leaf(0x10000000,6);
    ram[1]=table(kernel_pages);
    for (uintptr_t address=0x80200000;address<(uintptr_t)__bss_end;address+=4096) {
        kernel_pages[(address-0x80200000)/4096]=leaf(address,address<(uintptr_t)__text_end ? 10 : 6);
    }
    uint64_t satp=(UINT64_C(8)<<60)|((uintptr_t)root>>12);
    __asm__ volatile("csrw stvec,%0; sfence.vma; csrw satp,%1; sfence.vma" ::
                     "r"(rv_vector),"r"(satp) : "memory");
    print("PASS: Sv39 enabled, UART accessible\n");
    static struct run_queue queue={.online=1};
    static struct run_link later,earlier;
    unsigned slots[RUN_QUEUE_CPUS],stolen;
    run_queue_push_policy(&queue,&later,2,0,1,0,false,200);
    run_queue_push_policy(&queue,&earlier,1,0,1,0,false,100);
    if (run_queue_select(&queue,slots,&stolen)!=1 || slots[0]!=1) {
        print("FAIL: shared scheduler\n");for (;;) { }
    }
    print("PASS: shared C run queue chose earliest deadline\n");
    arm_timer();
    __asm__ volatile("csrsi sstatus,2; csrs sie,%0" :: "r"(32UL) : "memory");
    while (ticks<3) { __asm__ volatile("wfi"); }
    __asm__ volatile("csrci sstatus,2");
    print("PASS: three SBI supervisor timer interrupts\n");
    (void)sbi(0x53525354,0,0);
    for (;;) { __asm__ volatile("wfi"); }
}
