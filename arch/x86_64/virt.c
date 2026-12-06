#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "ramfs.h"
#include "user_abi.h"
#include "virtio_pci.h"

#define USER_BASE APP_VA_BASE
#define ARENA_BASE UINT64_C(0x1000000)
#define ARENA_BYTES UINT64_C(0x6000000)
#define NOEXEC (UINT64_C(1)<<63)
enum { PAGE=4096,USER_SLOTS=512,STACK_SLOTS=32,STACK_FIRST=USER_SLOTS-STACK_SLOTS,
       COM=0x3f8,TIMER_VECTOR=0x40,UART_VECTOR=0x41,UART_IRQ=4 };

extern uint64_t x86_pdpt[],x86_gdt[];
extern unsigned char x86_syscall_top[];
extern unsigned char x86_ap_boot[],x86_ap_end[];
extern void x86_user(uint64_t pc,uint64_t stack) __attribute__((noreturn));
extern void x86_timer_entry(void),x86_fault_entry(void),x86_syscall_entry(void);
extern void x86_uart_entry(void),x86_spurious_entry(void);
volatile uint32_t x86_ticks;
volatile uint32_t x86_aps;
volatile uint32_t x86_uart_irqs;
static volatile uint32_t *const local_apic=(void *)(uintptr_t)0xfee00000;
static _Alignas(PAGE) uint64_t user_pd[512],user_pt[512];
static struct block_device boot_device;
static struct fat32_volume boot_volume;
static bool shell_running;
static uint64_t free_pages;
static struct gate {
    uint16_t low,selector;
    uint8_t ist,flags;
    uint16_t mid;
    uint32_t high,reserved;
} idt[256];
static _Alignas(16) unsigned char tss[104];

static void out8(uint16_t port,uint8_t value)
{ __asm__ volatile("outb %0,%1"::"a"(value),"Nd"(port)); }
static uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1,%0":"=a"(value):"Nd"(port));
    return value;
}
static void uart_init(void)
{
    out8(COM+1,0);out8(COM+3,0x80);out8(COM,1);out8(COM+1,0);
    out8(COM+3,3);out8(COM+2,0xc7);out8(COM+4,0x0b);
}
static void put(char ch)
{
    while (!(in8(COM+5)&0x20)) {}
    out8(COM,(uint8_t)ch);
}
static void print(const char *s) { while (*s) { put(*s++); } }

static _Noreturn void stop(uint8_t status)
{
    out8(0xf4,status);
    for (;;) { __asm__ volatile("cli; hlt"); }
}
_Noreturn void x86_fault(void)
{
    print("FAIL: unexpected x86 exception\n");stop(0x11);
}
static void wrmsr(uint32_t index,uint64_t value)
{ __asm__ volatile("wrmsr"::"c"(index),"a"((uint32_t)value),"d"((uint32_t)(value>>32)):"memory"); }

static void gate(unsigned vector,void (*handler)(void))
{
    uintptr_t p=(uintptr_t)handler;
    idt[vector]=(struct gate){(uint16_t)p,8,0,0x8e,(uint16_t)(p>>16),(uint32_t)(p>>32),0};
}
static void interrupt_init(void)
{
    const struct { uint16_t limit;uintptr_t address; } __attribute__((packed))
        descriptor={sizeof(idt)-1,(uintptr_t)idt};
    uintptr_t stack=(uintptr_t)x86_syscall_top,base=(uintptr_t)tss;
    for (unsigned i=0;i<8;++i) { tss[4+i]=(unsigned char)(stack>>(8*i)); }
    tss[102]=sizeof(tss);
    x86_gdt[5]=(sizeof(tss)-1)|((base&0xffffff)<<16)|UINT64_C(0x890000000000)|((base&0xff000000)<<32);
    x86_gdt[6]=base>>32;
    __asm__ volatile("ltr %0"::"r"((uint16_t)0x28):"memory");
    for (unsigned vector=0;vector<256;++vector) { gate(vector,x86_fault_entry); }
    gate(TIMER_VECTOR,x86_timer_entry);
    gate(UART_VECTOR,x86_uart_entry);
    gate(0xff,x86_spurious_entry);
    __asm__ volatile("lidt %0"::"m"(descriptor):"memory");
    out8(0x21,0xff);out8(0xa1,0xff);
    volatile uint32_t *io=(void *)(uintptr_t)0xfec00000;
    io[0]=1;
    unsigned pins=((io[4]>>16)&255)+1;
    if (pins<=UART_IRQ || pins>120) { x86_fault(); }
    for (unsigned pin=0;pin<pins;++pin) {
        io[0]=0x10+2*pin;io[4]=1u<<16;
    }
    local_apic[0xf0/4]=0x1ff;
    local_apic[0x3e0/4]=3;
    local_apic[0x320/4]=TIMER_VECTOR;
    local_apic[0x380/4]=100000;
    while (!x86_ticks) { __asm__ volatile("sti; hlt; cli":::"memory"); }
    local_apic[0x320/4]=1u<<16|TIMER_VECTOR;
    io[0]=0x11+2*UART_IRQ;io[4]=local_apic[0x20/4]&0xff000000;
    io[0]=0x10+2*UART_IRQ;io[4]=UART_VECTOR;
    out8(COM+1,2);
    local_apic[0x380/4]=1000000;
    __asm__ volatile("sti":::"memory");
    while (!x86_uart_irqs && local_apic[0x390/4]) { __asm__ volatile("pause"); }
    __asm__ volatile("cli":::"memory");
    io[0]=0x10+2*UART_IRQ;io[4]=1u<<16|UART_VECTOR;
    if (x86_uart_irqs!=1) { x86_fault(); }
    print("PASS: x86_64 IDT, IOAPIC UART IRQ and local APIC timer.\n");
}
static void ipi(uint32_t command)
{
    for (unsigned i=0;i<1000000;++i) {
        if (!(local_apic[0x300/4]&(1u<<12))) {
            local_apic[0x300/4]=command;
            return;
        }
        __asm__ volatile("pause");
    }
    x86_fault();
}
static void ap_delay(uint32_t ticks)
{
    local_apic[0x380/4]=ticks;
    while (local_apic[0x390/4]) { __asm__ volatile("pause"); }
}
static void start_secondary_cpus(void)
{
    uint32_t eax=1,ebx,ecx,edx;
    __asm__ volatile("cpuid":"+a"(eax),"=b"(ebx),"=c"(ecx),"=d"(edx));
    unsigned logical=(edx&(1u<<28)) ? (ebx>>16)&255 : 1;
    if (logical<=1) { return; }
    volatile unsigned char *trampoline=(void *)(uintptr_t)0x8000;
    size_t bytes=(uintptr_t)x86_ap_end-(uintptr_t)x86_ap_boot;
    if (!bytes || bytes>PAGE) { x86_fault(); }
    for (size_t i=0;i<bytes;++i) { trampoline[i]=x86_ap_boot[i]; }
    /* Destination shorthand 3 sends to every AP and excludes the BSP. */
    ipi(0xcc500);ap_delay(1000000);
    ipi(0xc4608);ap_delay(100000);
    ipi(0xc4608);
    for (unsigned i=0;i<8 && x86_aps<logical-1;++i) { ap_delay(1000000); }
    if (x86_aps!=logical-1) { x86_fault(); }
    print("PASS: x86_64 INIT-SIPI-SIPI secondary CPUs entered long mode.\n");
}
static bool user_range(uint64_t pointer,uint64_t bytes,bool write)
{
    if (!bytes) { return true; }
    if (pointer<USER_BASE || pointer-USER_BASE>=USER_SLOTS*PAGE || bytes>USER_SLOTS*PAGE-(pointer-USER_BASE)) {
        return false;
    }
    uint64_t offset=pointer-USER_BASE;
    unsigned required=write ? 7 : 5;
    for (unsigned i=offset/PAGE;i<=(offset+bytes-1)/PAGE;++i) {
        if ((user_pt[i]&required)!=required) { return false; }
    }
    return true;
}
static _Noreturn void run_user(const char *name);
static void user_clear(void);

static int64_t readline(uint64_t pointer,uint64_t capacity)
{
    if (!capacity || capacity>PAGE || !user_range(pointer,capacity,true)) { return UOS_EFAULT; }
    char *line=(void *)(uintptr_t)pointer;
    unsigned used=0;
    bool overflow=false;
    static bool skip_lf;
    for (;;) {
        while (!(in8(COM+5)&1)) { x86_virtio_net_poll();__asm__ volatile("pause"); }
        unsigned c=in8(COM);
        if (c=='\n' && skip_lf) { skip_lf=false;continue; }
        skip_lf=c=='\r';
        if (c=='\r' || c=='\n') { put('\r');put('\n');break; }
        if (c==4 && !used) { return UOS_EOF; }
        if (c==8 || c==127) {
            if (used && !overflow) { --used;print("\b \b"); }
        } else if (c>=32 && c<127) {
            if (used+1>=capacity) { overflow=true; }
            if (!overflow) { line[used++]=(char)c;put((char)c); }
        }
    }
    line[used]=0;
    return overflow ? UOS_ERROR : (int64_t)used;
}

int64_t x86_dispatch(uint64_t number,uint64_t argument,uint64_t bytes)
{
    if (number==UOS_SYS_EXIT) {
        if (argument) { print("FAIL: x86_64 EL0 program\n");stop(0x11); }
        if (!shell_running) {
            print("PASS: x86_64 Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection.\n");
            shell_running=true;
            run_user("/SHELL.ELF");
        }
        user_clear();
        if (pages_stats().free_pages!=free_pages || !heap_check()) { x86_fault(); }
        print("PASS: x86_64 interactive shell exited cleanly.\n");
        stop(0x10);
    }
    if (number==UOS_SYS_ARGC) { return 1; }
    if (number==UOS_SYS_GETCWD) {
        if (bytes<2 || !user_range(argument,2,true)) { return UOS_EFAULT; }
        memcpy((void *)(uintptr_t)argument,"/",2);
        return 1;
    }
    if (number==UOS_SYS_READLINE || number==UOS_SYS_READLINE_EDIT) { return readline(argument,bytes); }
    if (number!=UOS_SYS_WRITE) { return UOS_ERROR; }
    if (bytes>PAGE || !user_range(argument,bytes,false)) { return UOS_EFAULT; }
    const char *data=(const void *)(uintptr_t)argument;
    for (uint64_t i=0;i<bytes;++i) { put(data[i]); }
    return (int64_t)bytes;
}
static void user_clear(void)
{
    for (unsigned i=0;i<USER_SLOTS;++i) {
        if (!user_pt[i]) { continue; }
        uint64_t physical=user_pt[i]&UINT64_C(0x000ffffffffff000);
        user_pt[i]=0;
        __asm__ volatile("invlpg (%0)"::"r"(USER_BASE+(uint64_t)i*PAGE):"memory");
        if (!page_free(physical)) { x86_fault(); }
    }
}

static uint64_t map_user_page(unsigned slot,uint64_t flags)
{
    uint64_t physical;
    if (slot>=USER_SLOTS || user_pt[slot] || !page_alloc(&physical)) { x86_fault(); }
    page_zero(physical);
    user_pt[slot]=physical|flags|5;
    return physical;
}

static _Noreturn void run_user(const char *name)
{
    user_clear();
    struct fat32_file file;
    if (fat32_open(&boot_volume,name,&file)!=FS_OK || file.entry.size>65536) { x86_fault(); }
    unsigned char *elf=kmalloc(file.entry.size);
    if (!elf) { x86_fault(); }
    size_t size;
    struct app_image_plan plan;
    if (fat32_file_read(&file,0,elf,file.entry.size,&size)!=FS_OK || size!=file.entry.size ||
        app_elf_plan(elf,size,&plan)!=APP_ELF_OK || plan.end>USER_BASE+(STACK_FIRST-1)*PAGE) { x86_fault(); }
    for (unsigned i=0;i<plan.count;++i) {
        const struct app_segment *s=&plan.segments[i];
        uint64_t flags=(s->flags&APP_PF_W ? 2 : 0)|(s->flags&APP_PF_X ? 0 : NOEXEC);
        unsigned slot=(s->vaddr-USER_BASE)/PAGE;
        for (uint64_t offset=0;offset<s->memsz;offset+=PAGE,++slot) {
            uint64_t physical=map_user_page(slot,flags);
            if (offset>=s->filesz) { continue; }
            size_t remaining=s->filesz-offset;
            memcpy((void *)(uintptr_t)physical,elf+s->offset+offset,remaining<PAGE ? remaining : PAGE);
        }
    }
    kfree(elf);
    for (unsigned i=STACK_FIRST;i<USER_SLOTS;++i) { (void)map_user_page(i,2|NOEXEC); }
    x86_user(plan.entry,USER_BASE+USER_SLOTS*PAGE);
}
static void shared_kernel_init(void)
{
    struct memory_map map={.ram={{ARENA_BASE,ARENA_BYTES}},.ram_count=1};
    uint64_t workspace;
    if (!memory_claim_pmm(&map,&workspace) ||
        !pages_init(&map,(void *)(uintptr_t)workspace,memory_pmm_workspace_bytes(&map)) ||
        !heap_init() || ramfs_init("qemu-x86_64")!=FS_OK) { x86_fault(); }
    static const char expected[]="shared kernel storage";
    const char *data;size_t length;
    if (ramfs_write(0,"/tmp/probe",expected,sizeof(expected))!=FS_OK ||
        ramfs_read(0,"/tmp/probe",&data,&length)!=FS_OK || length!=sizeof(expected)) { x86_fault(); }
    for (size_t i=0;i<length;++i) { if (data[i]!=expected[i]) { x86_fault(); } }
    if (ramfs_remove(0,"/tmp/probe",false)!=FS_OK || !heap_check()) { x86_fault(); }
    print("PASS: x86_64 shared buddy PMM, slab heap, and RAMFS.\n");
}
void x86_main(uint32_t boot_magic)
{
    uart_init();
    if (boot_magic==0x36d76289) { print("x86_64 Multiboot2 handoff.\n"); }
    else if (boot_magic==0x2badb002) { print("x86_64 Multiboot1 handoff.\n"); }
    else { x86_fault(); }
    print("OurOS: x86_64 kernel booted with four-level paging.\n");
    interrupt_init();
    start_secondary_cpus();
    shared_kernel_init();
    if (!x86_virtio_blk_attach(&boot_device) || fat32_mount(&boot_volume,&boot_device)!=FS_OK) { x86_fault(); }
    print("PASS: x86_64 VirtIO block and shared FAT32 mounted.\n");
    if (x86_virtio_net_start()) { print("x86_64 VirtIO-net ready at 192.0.2.2/24\n"); }
    free_pages=pages_stats().free_pages;
    x86_pdpt[4]=(uintptr_t)user_pd|7;
    user_pd[0]=(uintptr_t)user_pt|7;
    wrmsr(0xc0000081,UINT64_C(0x0010000800000000));
    wrmsr(0xc0000082,(uintptr_t)x86_syscall_entry);
    wrmsr(0xc0000084,0x700);
    run_user("/HELLO.ELF");
}
