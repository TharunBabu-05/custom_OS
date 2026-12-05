#include "virt.h"

extern void rv_vector(void);
extern char __text_end[],__bss_end[];
static _Alignas(RV_PAGE) uint64_t root[512],ram[512],devices[512],kernel_pages[512],uart_pages[512];
static unsigned ticks,uart_lock;
static volatile uint8_t *const uart=(void *)RV_UART;
uint64_t rv_kernel_satp;

void rv_write(const char *text,size_t bytes)
{
    unsigned long status;
    __asm__ volatile("csrrci %0,sstatus,2" : "=r"(status) :: "memory");
    while (__atomic_exchange_n(&uart_lock,1,__ATOMIC_ACQUIRE)) { }
    while (bytes--) {
        while (!(uart[5]&32)) { }
        uart[0]=(unsigned char)*text++;
    }
    __atomic_store_n(&uart_lock,0,__ATOMIC_RELEASE);
    if (status&2) { __asm__ volatile("csrsi sstatus,2" ::: "memory"); }
}

void rv_print(const char *text)
{
    size_t bytes=0;
    while (text[bytes]) { ++bytes; }
    rv_write(text,bytes);
}

_Noreturn void rv_fail(const char *reason)
{
    rv_print("FAIL: ");
    rv_print(reason);
    rv_print("\n");
    (void)rv_sbi(0x53525354,0,0,1,0);
    for (;;) { __asm__ volatile("wfi"); }
}

void rv_init_hart(unsigned long interrupts)
{
    __asm__ volatile("csrw sscratch,zero; csrw stvec,%0" :: "r"(rv_vector) : "memory");
    rv_satp(rv_kernel_satp);
    __asm__ volatile("csrw sie,%0; csrsi sstatus,2" :: "r"(interrupts) : "memory");
}

static void arm_timer(uint64_t deadline)
{
    if (rv_sbi(0x54494d45,0,deadline,0,0)) { rv_fail("SBI TIME"); }
}

unsigned rv_trap(uint64_t *regs,uint64_t cause)
{
    if (cause>>63) {
        switch ((unsigned)cause) {
        case 1:rv_ipi(rv_hart());return 0;
        case 5:
            arm_timer(__atomic_add_fetch(&ticks,1,__ATOMIC_RELAXED)<3 ?
                      rv_time()+100000 : UINT64_MAX);
            return 0;
        case 9:rv_plic_irq(rv_hart());return 0;
        default:rv_fail("unexpected supervisor interrupt");
        }
    }
    unsigned long status;
    __asm__ volatile("csrr %0,sstatus" : "=r"(status));
    if (status&0x100) { rv_fail("supervisor exception"); }
    return rv_user_trap(regs,cause);
}

static uint64_t table(const uint64_t *address)
{ return ((uintptr_t)address>>12)<<10|1; }

static uint64_t leaf(uint64_t address,unsigned permissions)
{ return (address>>12)<<10|permissions|0xc1; }

void rv_boot(unsigned long hart,const void *dtb)
{
    (void)dtb;
    if (hart>=RV_HARTS) { rv_fail("unexpected boot hart"); }
    rv_print("OurOS: RV64 supervisor entered via SBI\n");
    root[0]=table(devices);
    root[2]=table(ram);
    devices[RV_PLIC>>21]=leaf(RV_PLIC,6);
    devices[(RV_PLIC>>21)+1]=leaf(RV_PLIC+(1UL<<21),6);
    devices[RV_UART>>21]=table(uart_pages);
    uart_pages[0]=leaf(RV_UART,6);
    ram[1]=table(kernel_pages);
    for (uintptr_t address=RV_KERNEL;address<(uintptr_t)__bss_end;address+=RV_PAGE) {
        kernel_pages[(address-RV_KERNEL)/RV_PAGE]=leaf(address,address<(uintptr_t)__text_end ? 10 : 6);
    }
    rv_kernel_satp=UINT64_C(8)<<60|((uintptr_t)root>>12);
    rv_init_hart(RV_SIP_SOFT|RV_SIP_TIMER|RV_SIP_EXTERNAL);
    rv_print("PASS: Sv39 enabled, UART accessible\n");
    rv_plic_uart_init((unsigned)hart);
    arm_timer(rv_time()+100000);
    rv_print("RV64 UART ready\n");
    static const unsigned char expected[]="rx64";
    uint64_t deadline=rv_time()+100000000;
    for (unsigned i=0;i<sizeof(expected)-1;++i) {
        unsigned char key;
        while (!rv_uart_input(&key)) {
            if (rv_time()>=deadline) { rv_fail("UART IRQ input timeout"); }
        }
        if (key!=expected[i]) { rv_fail("UART IRQ input mismatch"); }
    }
    while (__atomic_load_n(&ticks,__ATOMIC_RELAXED)<3) {
        if (rv_time()>=deadline) { rv_fail("timer IRQ timeout"); }
    }
    rv_print("PASS: PLIC claimed and completed UART receive interrupts\n");
    rv_print("PASS: three SBI supervisor timer interrupts\n");
    rv_user_init(root);
    rv_smp_run((unsigned)hart);
    (void)rv_sbi(0x53525354,0,0,0,0);
    for (;;) { __asm__ volatile("wfi"); }
}
