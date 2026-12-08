#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "elf_app.h"
#include "app_args.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "ourfs_v7.h"
#include "persist.h"
#include "ramfs.h"
#include "user_abi.h"
#include "virtio_pci.h"
#include "x86_uefi.h"

#define USER_BASE APP_VA_BASE
#define ARENA_BASE X86_ARENA_BASE
#define ARENA_BYTES X86_ARENA_BYTES
#define NOEXEC (UINT64_C(1)<<63)
#define FRAME_ADDRESS UINT64_C(0x000ffffffffff000)
enum { PRESENT=1,WRITABLE=2,USER=4,COW=1<<9,PROCESS_SLOTS=6,DATA_HANDLES=8 };
enum { PAGE=4096,USER_SLOTS=512,STACK_SLOTS=32,STACK_FIRST=USER_SLOTS-STACK_SLOTS,
       COM=0x3f8,TIMER_VECTOR=0x40,UART_VECTOR=0x41,WORKER_VECTOR=0x42,UART_IRQ=4,AP_LIMIT=64 };

extern uint64_t x86_pdpt[],x86_gdt[];
extern unsigned char x86_syscall_top[];
extern unsigned char x86_ap_boot[],x86_ap_end[];
extern void x86_user(uint64_t pc,uint64_t stack) __attribute__((noreturn));
extern void x86_timer_entry(void),x86_fault_entry(void),x86_syscall_entry(void);
extern void x86_page_fault_entry(void);
extern void x86_uart_entry(void),x86_spurious_entry(void);
extern void x86_worker_ipi(void);
volatile uint32_t x86_ticks;
volatile uint32_t x86_aps;
volatile uint32_t x86_uart_irqs;
static volatile uint32_t *const local_apic=(void *)(uintptr_t)0xfee00000;
struct x86_frame {
    uint64_t r15,r14,r13,r12,rbp,rbx,r9,r8,r10,rdx,rsi,rdi,rax,rip,rflags,rsp;
};
_Static_assert(sizeof(struct x86_frame)==128,"syscall assembly frame");
struct process {
    _Alignas(PAGE) uint64_t pml4[512],pdpt[512],pd[512],pt[512];
    struct x86_frame suspended;
    struct app_args args;
    struct process *parent;
    struct data_handle { char path[RAMFS_PATH_MAX];uint32_t cursor; } files[DATA_HANDLES];
    uint64_t pid,done;
    unsigned status;
};
static struct process processes[PROCESS_SLOTS],*active;
static uint64_t next_pid=1;
static struct block_device boot_device;
static struct fat32_volume boot_volume;
static struct persist_volume data_volume;
static struct block_device v7_device;
static struct ourfs_v7_volume data_v7;
static bool v7_failed;
static bool shell_running;
static uint64_t free_pages;
static struct gate {
    uint16_t low,selector;
    uint8_t ist,flags;
    uint16_t mid;
    uint32_t high,reserved;
} idt[256];
static _Alignas(16) unsigned char tss[104];
static struct ap_worker {
    uint64_t gdt[7];
    unsigned char tss[104];
    uint32_t completed;
    uint64_t result;
} workers[AP_LIMIT];
static uint64_t ap_online;
static unsigned work_epoch;

struct descriptor_pointer { uint16_t limit;uintptr_t address; } __attribute__((packed));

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

static void install_tss(uint64_t *gdt,unsigned char *state,uintptr_t stack)
{
    uintptr_t base=(uintptr_t)state;
    for (unsigned i=0;i<8;++i) { state[4+i]=(unsigned char)(stack>>(8*i)); }
    state[102]=104;
    gdt[5]=103|((base&0xffffff)<<16)|UINT64_C(0x890000000000)|((base&0xff000000)<<32);
    gdt[6]=base>>32;
    __asm__ volatile("ltr %0"::"r"((uint16_t)0x28):"memory");
}

static void load_idt(void)
{
    const struct descriptor_pointer descriptor={sizeof(idt)-1,(uintptr_t)idt};
    __asm__ volatile("lidt %0"::"m"(descriptor):"memory");
}

/* Poll a 32-bit status counter across LAPIC timer slices so loaded TCG guests avoid spurious timeouts. */
static bool wait_u32(const volatile uint32_t *value,uint32_t target,bool at_least,unsigned slices)
{
    for (unsigned slice=0;slice<slices;++slice) {
        uint32_t current=__atomic_load_n(value,__ATOMIC_ACQUIRE);
        if (at_least ? current>=target : current==target) { return true; }
        local_apic[0x380/4]=1000000;
        while (local_apic[0x390/4]) {
            current=__atomic_load_n(value,__ATOMIC_ACQUIRE);
            if (at_least ? current>=target : current==target) {
                local_apic[0x380/4]=0;
                return true;
            }
            __asm__ volatile("pause");
        }
    }
    uint32_t current=__atomic_load_n(value,__ATOMIC_ACQUIRE);
    return at_least ? current>=target : current==target;
}

static void interrupt_init(void)
{
    install_tss(x86_gdt,tss,(uintptr_t)x86_syscall_top);
    for (unsigned vector=0;vector<256;++vector) { gate(vector,x86_fault_entry); }
    gate(14,x86_page_fault_entry);
    gate(TIMER_VECTOR,x86_timer_entry);
    gate(UART_VECTOR,x86_uart_entry);
    gate(WORKER_VECTOR,x86_worker_ipi);
    gate(0xff,x86_spurious_entry);
    load_idt();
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
    __asm__ volatile("sti":::"memory");
    (void)wait_u32(&x86_uart_irqs,1,true,300);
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

static uint64_t worker_result(unsigned cpu,unsigned epoch)
{ return (uint64_t)(cpu+1)*epoch*UINT64_C(0x10001); }

_Noreturn void x86_ap_main(unsigned cpu)
{
    struct ap_worker *worker=&workers[cpu];
    memcpy(worker->gdt,x86_gdt,5*sizeof(uint64_t));
    const struct descriptor_pointer gdtr={sizeof(worker->gdt)-1,(uintptr_t)worker->gdt};
    __asm__ volatile("lgdt %0"::"m"(gdtr):"memory");
    uintptr_t stack;
    __asm__ volatile("mov %%rsp,%0":"=r"(stack));
    install_tss(worker->gdt,worker->tss,stack&~(uintptr_t)15);
    wrmsr(0xc0000101,(uintptr_t)worker);
    load_idt();
    local_apic[0xf0/4]=0x1ff;
    __atomic_fetch_or(&ap_online,UINT64_C(1)<<cpu,__ATOMIC_RELEASE);
    __atomic_add_fetch(&x86_aps,1,__ATOMIC_RELEASE);
    for (;;) {
        unsigned epoch=__atomic_load_n(&work_epoch,__ATOMIC_ACQUIRE);
        if (epoch!=__atomic_load_n(&worker->completed,__ATOMIC_RELAXED)) {
            worker->result=worker_result(cpu,epoch);
            __atomic_store_n(&worker->completed,epoch,__ATOMIC_RELEASE);
        } else {
            __asm__ volatile("sti; hlt; cli":::"memory");
        }
    }
}

static void verify_workers(void)
{
    uint64_t online=__atomic_load_n(&ap_online,__ATOMIC_ACQUIRE);
    for (unsigned epoch=1;epoch<=3;++epoch) {
        __atomic_store_n(&work_epoch,epoch,__ATOMIC_RELEASE);
        ipi(0xc0000|WORKER_VECTOR);
        for (unsigned cpu=0;cpu<AP_LIMIT;++cpu) {
            if (!(online&(UINT64_C(1)<<cpu))) { continue; }
            struct ap_worker *worker=&workers[cpu];
            for (unsigned retry=0;retry<30 && !wait_u32(&worker->completed,epoch,false,10);++retry) {
                ipi(0xc0000|WORKER_VECTOR);
            }
            if (__atomic_load_n(&worker->completed,__ATOMIC_ACQUIRE)!=epoch ||
                worker->result!=worker_result(cpu,epoch)) { x86_fault(); }
        }
    }
    print("PASS: x86_64 AP workers handled IPI-dispatched jobs.\n");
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
    if (!wait_u32(&x86_aps,logical-1,false,300)) { x86_fault(); }
    print("PASS: x86_64 INIT-SIPI-SIPI secondary CPUs entered long mode.\n");
    verify_workers();
}
static bool shared_frame(uint64_t address)
{
    for (unsigned p=0;p<PROCESS_SLOTS;++p) {
        for (unsigned i=0;i<USER_SLOTS;++i) {
            if ((processes[p].pt[i]&FRAME_ADDRESS)==address) { return true; }
        }
    }
    return false;
}

static bool break_cow(unsigned slot)
{
    uint64_t entry=active->pt[slot],old=entry&FRAME_ADDRESS;
    if (!(entry&COW)) { return false; }
    active->pt[slot]=0;
    uint64_t physical=old;
    if (shared_frame(old)) {
        if (!page_alloc(&physical)) { active->pt[slot]=entry;return false; }
        memcpy((void *)(uintptr_t)physical,(const void *)(uintptr_t)old,PAGE);
    }
    active->pt[slot]=(entry&~(FRAME_ADDRESS|(uint64_t)COW))|physical|WRITABLE;
    __asm__ volatile("invlpg (%0)"::"r"(USER_BASE+(uint64_t)slot*PAGE):"memory");
    return true;
}

void x86_page_fault(uint64_t error)
{
    uint64_t address;
    __asm__ volatile("mov %%cr2,%0":"=r"(address));
    if (active && error==7 && address>=USER_BASE && address-USER_BASE<USER_SLOTS*PAGE &&
        break_cow((unsigned)((address-USER_BASE)/PAGE))) { return; }
    x86_fault();
}

static bool user_range(uint64_t pointer,uint64_t bytes,bool write)
{
    if (!bytes) { return true; }
    if (pointer<USER_BASE || pointer-USER_BASE>=USER_SLOTS*PAGE || bytes>USER_SLOTS*PAGE-(pointer-USER_BASE)) {
        return false;
    }
    uint64_t offset=pointer-USER_BASE;
    for (unsigned i=offset/PAGE;i<=(offset+bytes-1)/PAGE;++i) {
        uint64_t entry=active->pt[i];
        if ((entry&(PRESENT|USER))!=(PRESENT|USER) || (write && !(entry&(WRITABLE|COW)))) { return false; }
    }
    for (unsigned i=offset/PAGE;write && i<=(offset+bytes-1)/PAGE;++i) {
        if ((active->pt[i]&COW) && !break_cow(i)) { return false; }
    }
    return true;
}
static _Noreturn void run_user(const char *name);
static void user_clear(struct process *);
static bool load_user(struct process *,const struct app_args *,struct x86_frame *);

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

static void switch_process(struct process *p)
{
    active=p;
    __asm__ volatile("mov %0,%%cr3"::"r"((uintptr_t)p->pml4):"memory");
}

static struct process *free_process(void)
{
    for (unsigned i=0;i<PROCESS_SLOTS;++i) {
        if (!processes[i].pid) { return &processes[i]; }
    }
    return NULL;
}

static void init_tables(struct process *p)
{
    memcpy(p->pdpt,x86_pdpt,4*sizeof(uint64_t));
    p->pdpt[4]=(uintptr_t)p->pd|7;
    p->pml4[0]=(uintptr_t)p->pdpt|7;
    p->pd[0]=(uintptr_t)p->pt|7;
}

static int64_t start_child(struct x86_frame *frame,bool fork)
{
    if (active->done) { return UOS_EBUSY; }
    struct process *child=free_process();
    if (!child) { return UOS_ENOSPC; }
    struct x86_frame start=*frame;
    if (fork) {
        init_tables(child);
        child->args=active->args;
        memcpy(child->files,active->files,sizeof(child->files));
        for (unsigned i=0;i<USER_SLOTS;++i) {
            uint64_t entry=active->pt[i];
            if (entry&WRITABLE) { active->pt[i]=entry=(entry&~(uint64_t)WRITABLE)|COW; }
            child->pt[i]=entry;
        }
    } else {
        if (!frame->rsi || frame->rsi>UOS_SPAWN_TIMEOUT_MAX || frame->rdx ||
            (frame->rax==UOS_SYS_SPAWN_EX && frame->r10)) { return UOS_ERROR; }
        if (!user_range(frame->rdi,sizeof(struct app_args),false)) { return UOS_EFAULT; }
        struct app_args args;
        memcpy(&args,(const void *)(uintptr_t)frame->rdi,sizeof(args));
        if (!load_user(child,&args,&start)) { return UOS_ENOENT; }
    }
    child->parent=active;
    child->pid=next_pid++;
    active->suspended=*frame;
    *frame=start;
    switch_process(child);
    return 0;
}

static int64_t replace_process(struct x86_frame *frame)
{
    if (!user_range(frame->rdi,sizeof(struct app_args),false)) { return UOS_EFAULT; }
    struct process *next=free_process();
    if (!next) { return UOS_ENOSPC; }
    struct app_args args;
    memcpy(&args,(const void *)(uintptr_t)frame->rdi,sizeof(args));
    if (!load_user(next,&args,frame)) { return UOS_ENOENT; }
    struct process *old=active;
    next->parent=old->parent;next->pid=old->pid;next->done=old->done;next->status=old->status;
    switch_process(next);
    user_clear(old);
    return 0;
}

static bool data_path(uint64_t source,uint64_t bytes,char out[RAMFS_PATH_MAX])
{
    if (bytes<5 || bytes>=RAMFS_PATH_MAX || !user_range(source,bytes,false)) { return false; }
    const char *p=(const void *)(uintptr_t)source;
    if (p[0]!='/' || p[1]!='d' || p[2]!='a' || p[3]!='t' || p[4]!='a' || (bytes>5 && p[5]!='/')) { return false; }
    if (bytes==5) { memcpy(out,"/",2);return true; }
    for (unsigned i=5;i<bytes;++i) {
        if ((unsigned char)p[i]<32 || (unsigned char)p[i]>126) { return false; }
        out[i-5]=p[i];
    }
    out[bytes-5]=0;
    return true;
}

static int64_t data_result(enum fs_result result)
{
    switch (result) {
    case FS_OK:return 0;
    case FS_NOT_FOUND:return UOS_ENOENT;
    case FS_EXISTS:return UOS_EEXIST;
    case FS_NO_SPACE:return UOS_ENOSPC;
    case FS_READ_ONLY:return UOS_EROFS;
    default:return UOS_ERROR;
    }
}

static enum fs_result mount_data_v7(void)
{
    unsigned char mbr[OURFS_V7_SECTOR];
    uint32_t first,sectors;
    if (block_read(&boot_device,0,mbr)!=BLOCK_OK) { return FS_IO; }
    enum fs_result result=persist_data_partition(mbr,boot_device.sectors,&first,&sectors);
    if (result!=FS_OK) { return result; }
    if (block_read(&boot_device,first,mbr)!=BLOCK_OK) { return FS_IO; }
    const char signature[]="OUROSFV7";
    for (unsigned i=0;i<sizeof(signature)-1;++i) {
        if (mbr[i]!=signature[i]) { return FS_UNSUPPORTED; }
    }
    v7_device=boot_device;
    v7_device.cached=false;
    v7_device.sectors=(uint64_t)first+sectors;
    struct ourfs_v7_volume volume;
    result=ourfs_v7_volume_open(&volume,&v7_device,first);
    if (result!=FS_OK || !volume.journal.log_sectors) { return FS_CORRUPT; }
    bool pending;
    result=ourfs_v7_check(&volume.journal,&pending);
    if (result==FS_OK && pending) {
        result=ourfs_v7_replay(&volume.journal);
        if (result==FS_OK) { print("PASS: x86_64 replayed the OurFS v7 redo journal.\n"); }
    }
    if (result!=FS_OK) { return result; }
    size_t needed=ourfs_v7_workspace(&volume);
    void *workspace=needed ? kmalloc(needed) : NULL;
    if (!workspace) { return FS_NO_MEMORY; }
    result=ourfs_v7_validate(&volume,workspace,needed);
    (void)kfree(workspace);
    if (result==FS_OK) { data_v7=volume; }
    return result;
}

static bool v7_writable(void)
{ return (data_v7.features&OURFS_V7_CHECKED) && v7_device.write && v7_device.flush; }

static enum fs_result data_sync(void)
{
    if (v7_failed) { return FS_IO; }
    if (data_v7.inode_count) {
        return !v7_writable() || block_flush(&v7_device)==BLOCK_OK ? FS_OK : FS_IO;
    }
    return data_volume.ready ? persist_sync(&data_volume) : FS_OK;
}

static enum fs_result v7_mutation(uint64_t call,uint64_t op,const char *path,const char *target,
                                  uint64_t flags,const void *data,size_t bytes)
{
    const char *component=path;
    while (*component=='/') { ++component; }
    if (call==UOS_SYS_VFS_CONTROL && !*component && op==UOS_VFS_SNAPSHOT) {
        const char *const reserved[]={"/.passwd","/.audit","/.pkg"};
        for (unsigned i=0;i<sizeof(reserved)/sizeof(*reserved);++i) {
            bool dir;uint64_t size;
            enum fs_result present=ourfs_v7_stat(&data_v7,reserved[i],&dir,&size);
            if (present!=FS_NOT_FOUND) { return present==FS_OK ? FS_ACCESS : present; }
        }
    }
    struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result result;
    switch (call) {
    case UOS_SYS_MKDIR:result=ourfs_v7_mkdir(&data_v7,work,path);break;
    case UOS_SYS_REMOVE:result=ourfs_v7_unlink(&data_v7,work,path,flags!=0);break;
    case UOS_SYS_RENAME:result=ourfs_v7_rename(&data_v7,work,path,target,true);break;
    case UOS_SYS_REPLACE:result=ourfs_v7_replace(&data_v7,work,path,bytes,0,data,bytes,false);break;
    default:result=op==UOS_VFS_REFLINK ? ourfs_v7_reflink(&data_v7,work,path,target) :
                                        ourfs_v7_snapshot(&data_v7,work,path,target);break;
    }
    (void)kfree(work);
    if (result==FS_IO || result==FS_CORRUPT) { v7_failed=true; }
    return result;
}

static int64_t data_io(struct x86_frame *frame)
{
    uint64_t a=frame->rdi,b=frame->rsi,c=frame->rdx,d=frame->r10;
    bool v7=data_v7.inode_count!=0;
    if (frame->rax==UOS_SYS_READ || frame->rax==UOS_SYS_CLOSE) {
        if (!a || a>DATA_HANDLES || !active->files[a-1].path[0]) { return UOS_EBADF; }
        struct data_handle *file=&active->files[a-1];
        if (frame->rax==UOS_SYS_CLOSE) { file->path[0]=0;return 0; }
        if (c>PAGE || !user_range(b,c,true)) { return UOS_EFAULT; }
        if (!c) { return 0; }
        size_t got;
        if (v7_failed) { return UOS_ERROR; }
        enum fs_result result=v7 ? ourfs_v7_read(&data_v7,file->path,file->cursor,(void *)(uintptr_t)b,(size_t)c,&got) :
            persist_read(&data_volume,file->path,file->cursor,(void *)(uintptr_t)b,(size_t)c,&got);
        if (result!=FS_OK) { return data_result(result); }
        file->cursor+=(uint32_t)got;return (int64_t)got;
    }
    if (!v7 && !data_volume.ready) { return UOS_ENOENT; }
    if (v7_failed) { return UOS_ERROR; }
    if (frame->rax==UOS_SYS_SYNC) { return data_result(data_sync()); }
    char path[RAMFS_PATH_MAX]={0},target[RAMFS_PATH_MAX];
    if (frame->rax==UOS_SYS_VFS_CONTROL) {
        if (!v7 || (a!=UOS_VFS_REFLINK && a!=UOS_VFS_SNAPSHOT)) { return UOS_ERROR; }
        if (!v7_writable()) { return UOS_EROFS; }
        if (!data_path(b,c,path) || !data_path(d,frame->r8,target)) { return UOS_EXDEV; }
        return data_result(v7_mutation(frame->rax,a,path,target,0,NULL,0));
    }
    if (!data_path(a,b,path)) { return UOS_ENOENT; }
    if (frame->rax==UOS_SYS_OPEN) {
        if (c!=UOS_READ) { return UOS_EACCES; }
        bool directory;
        uint64_t size;
        enum fs_result result=v7 ? ourfs_v7_stat(&data_v7,path,&directory,&size) :
                                  persist_stat(&data_volume,path,&directory);
        if (result!=FS_OK) { return data_result(result); }
        if (directory || (v7 && size>UINT32_MAX)) { return UOS_ERROR; }
        for (unsigned i=0;i<DATA_HANDLES;++i) {
            if (!active->files[i].path[0]) {
                memcpy(active->files[i].path,path,sizeof(path));active->files[i].cursor=0;
                return i+1;
            }
        }
        return UOS_ENOSPC;
    }
    if (v7 ? !v7_writable() : !data_volume.device.write) { return UOS_EROFS; }
    if (v7) {
        if (frame->rax==UOS_SYS_RENAME && !data_path(c,d,target)) { return UOS_EXDEV; }
        bool replace=frame->rax==UOS_SYS_REPLACE;
        if (replace && (d>OURFS_V7_WRITE_MAX || !user_range(c,d,false))) { return UOS_EFAULT; }
        enum fs_result result=v7_mutation(frame->rax,0,path,target,c,(const void *)(uintptr_t)c,replace ? (size_t)d : 0);
        return result==FS_OK && replace ? (int64_t)d : data_result(result);
    }
    switch (frame->rax) {
    case UOS_SYS_MKDIR:return data_result(persist_mkdir(&data_volume,path));
    case UOS_SYS_REMOVE:return data_result(persist_remove(&data_volume,path,c!=0));
    case UOS_SYS_RENAME: {
        return data_path(c,d,target) ? data_result(persist_rename(&data_volume,path,target)) : UOS_EXDEV;
    }
    case UOS_SYS_REPLACE: {
        if (d>DATA_V5_FILE_BYTES || !user_range(c,d,false)) { return UOS_EFAULT; }
        enum fs_result result=persist_write(&data_volume,path,(const void *)(uintptr_t)c,(size_t)d,false);
        return result==FS_OK ? (int64_t)d : data_result(result);
    }
    default:return UOS_ERROR;
    }
}

static int64_t syscall(struct x86_frame *frame)
{
    uint64_t number=frame->rax,argument=frame->rdi,bytes=frame->rsi;
    if (number==UOS_SYS_EXIT) {
        if (active->parent) {
            struct process *child=active,*parent=active->parent;
            parent->done=child->pid;parent->status=(unsigned)(argument&255);
            *frame=parent->suspended;
            switch_process(parent);
            user_clear(child);
            return (int64_t)parent->done;
        }
        if (argument) { print("FAIL: x86_64 EL0 program\n");stop(0x11); }
        if (!shell_running) {
            print("PASS: x86_64 Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection.\n");
            shell_running=true;
            run_user("/SHELL.ELF");
        }
        user_clear(active);
        if (pages_stats().free_pages!=free_pages || !heap_check() ||
            data_sync()!=FS_OK) { x86_fault(); }
        print("PASS: x86_64 interactive shell exited cleanly.\n");
        stop(0x10);
    }
    if (number==UOS_SYS_FORK || number==UOS_SYS_SPAWN || number==UOS_SYS_SPAWN_EX) {
        return start_child(frame,number==UOS_SYS_FORK);
    }
    if (number==UOS_SYS_EXEC) { return replace_process(frame); }
    if (number==UOS_SYS_WAIT) {
        if (!argument || active->done!=argument) { return UOS_ECHILD; }
        active->done=0;return active->status;
    }
    if (number==UOS_SYS_ARGC) { return active->args.count; }
    if (number==UOS_SYS_ARG) {
        if (argument>=active->args.count) { return UOS_ENOENT; }
        const char *text=active->args.bytes+active->args.offset[argument];
        size_t count=0;
        while (text[count]) { ++count; }
        if (frame->rdx<=count || !user_range(bytes,count+1,true)) { return UOS_EFAULT; }
        memcpy((void *)(uintptr_t)bytes,text,count+1);return (int64_t)count;
    }
    if (number==UOS_SYS_GETCWD) {
        if (bytes<2 || !user_range(argument,2,true)) { return UOS_EFAULT; }
        memcpy((void *)(uintptr_t)argument,"/",2);
        return 1;
    }
    if (number==UOS_SYS_READLINE || number==UOS_SYS_READLINE_EDIT) { return readline(argument,bytes); }
    if (number==UOS_SYS_OPEN || number==UOS_SYS_READ || number==UOS_SYS_CLOSE || number==UOS_SYS_SYNC ||
        number==UOS_SYS_REPLACE || number==UOS_SYS_MKDIR || number==UOS_SYS_REMOVE || number==UOS_SYS_RENAME ||
        number==UOS_SYS_VFS_CONTROL) {
        return data_io(frame);
    }
    if (number!=UOS_SYS_WRITE) { return UOS_ERROR; }
    if (bytes>PAGE || !user_range(argument,bytes,false)) { return UOS_EFAULT; }
    const char *data=(const void *)(uintptr_t)argument;
    for (uint64_t i=0;i<bytes;++i) { put(data[i]); }
    return (int64_t)bytes;
}
void x86_dispatch(struct x86_frame *frame)
{
    frame->rax=(uint64_t)syscall(frame);
    if (frame->rip<USER_BASE || frame->rip-USER_BASE>=USER_SLOTS*PAGE ||
        !user_range(frame->rip,1,false)) { x86_fault(); }
}

static void user_clear(struct process *p)
{
    for (unsigned i=0;i<USER_SLOTS;++i) {
        if (!p->pt[i]) { continue; }
        uint64_t physical=p->pt[i]&FRAME_ADDRESS;
        p->pt[i]=0;
        if (!shared_frame(physical) && !page_free(physical)) { x86_fault(); }
    }
    p->pid=p->done=0;
    p->parent=NULL;
    memset(p->files,0,sizeof(p->files));
}

static uint64_t map_user_page(struct process *p,unsigned slot,uint64_t flags)
{
    uint64_t physical;
    if (slot>=USER_SLOTS || p->pt[slot] || !page_alloc(&physical)) { return 0; }
    page_zero(physical);
    p->pt[slot]=physical|flags|5;
    return physical;
}

static bool load_user(struct process *p,const struct app_args *args,struct x86_frame *frame)
{
    if (!app_args_valid(args)) { return false; }
    const char *name=args->bytes;
    if (name[0]=='/' && name[1]=='b' && name[2]=='o' && name[3]=='o' && name[4]=='t' && name[5]=='/') { name+=5; }
    struct fat32_file file;
    if (fat32_open(&boot_volume,name,&file)!=FS_OK || !file.entry.size || file.entry.size>65536) { return false; }
    unsigned char *elf=kmalloc(file.entry.size);
    if (!elf) { return false; }
    size_t size;
    struct app_image_plan plan;
    bool ok=fat32_file_read(&file,0,elf,file.entry.size,&size)==FS_OK && size==file.entry.size &&
        app_elf_plan(elf,size,&plan)==APP_ELF_OK && plan.end<=USER_BASE+(STACK_FIRST-1)*PAGE;
    for (unsigned i=0;ok && i<plan.count;++i) {
        const struct app_segment *s=&plan.segments[i];
        uint64_t flags=(s->flags&APP_PF_W ? 2 : 0)|(s->flags&APP_PF_X ? 0 : NOEXEC);
        unsigned slot=(s->vaddr-USER_BASE)/PAGE;
        for (uint64_t offset=0;offset<s->memsz;offset+=PAGE,++slot) {
            uint64_t physical=map_user_page(p,slot,flags);
            if (!physical) { ok=false;break; }
            if (offset>=s->filesz) { continue; }
            size_t remaining=s->filesz-offset;
            memcpy((void *)(uintptr_t)physical,elf+s->offset+offset,remaining<PAGE ? remaining : PAGE);
        }
    }
    if (!kfree(elf)) { x86_fault(); }
    for (unsigned i=STACK_FIRST;ok && i<USER_SLOTS;++i) { ok=map_user_page(p,i,WRITABLE|NOEXEC)!=0; }
    if (!ok) { user_clear(p);return false; }
    p->args=*args;
    init_tables(p);
    *frame=(struct x86_frame){.rip=plan.entry,.rsp=USER_BASE+USER_SLOTS*PAGE,.rflags=2};
    return true;
}

static _Noreturn void run_user(const char *name)
{
    struct process *p=active ? active : free_process();
    struct x86_frame frame;
    struct app_args args;
    user_clear(p);
    if (!app_args_parse(name,&args) || !load_user(p,&args,&frame)) { x86_fault(); }
    p->pid=next_pid++;
    switch_process(p);
    x86_user(frame.rip,frame.rsp);
}
static void shared_kernel_init(uint64_t arena)
{
    struct memory_map map={.ram={{arena,ARENA_BYTES}},.ram_count=1};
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
static bool efi_reserved(const struct x86_efi_handoff *boot,uint64_t address,uint64_t bytes)
{
    for (uint64_t at=0;at<boot->map_bytes;at+=boot->descriptor_bytes) {
        struct x86_efi_descriptor descriptor;
        memcpy(&descriptor,(const void *)(uintptr_t)(boot->map+at),sizeof(descriptor));
        if (descriptor.type!=2 || address<descriptor.physical || descriptor.pages>UINT64_MAX/PAGE) { continue; }
        uint64_t span=descriptor.pages*PAGE,offset=address-descriptor.physical;
        if (offset<=span && bytes<=span-offset) { return true; }
    }
    return false;
}

void x86_main(uint32_t boot_magic,const struct x86_efi_handoff *boot)
{
    uint64_t arena=ARENA_BASE;
    uart_init();
    if (boot_magic==0x36d76289) { print("x86_64 Multiboot2 handoff.\n"); }
    else if (boot_magic==0x2badb002) { print("x86_64 Multiboot1 handoff.\n"); }
    else if (boot_magic==X86_EFI_MAGIC) {
        if (!boot || boot->descriptor_bytes<sizeof(struct x86_efi_descriptor) || !boot->map_bytes ||
            boot->map_bytes%boot->descriptor_bytes || boot->map_bytes>65536 ||
            !boot->arena || boot->arena%PAGE || boot->arena>UINT64_C(0xc0000000)-ARENA_BYTES ||
            !efi_reserved(boot,boot->arena,ARENA_BYTES) || !efi_reserved(boot,0x8000,PAGE)) { x86_fault(); }
        arena=boot->arena;
        print("x86_64 UEFI handoff: ExitBootServices and memory map verified.\n");
        if (boot->framebuffer && boot->framebuffer_bytes && boot->width && boot->height && boot->stride>=boot->width) {
            print("x86_64 UEFI GOP framebuffer handed off.\n");
        }
    }
    else { x86_fault(); }
    print("OurOS: x86_64 kernel booted with four-level paging.\n");
    interrupt_init();
    start_secondary_cpus();
    shared_kernel_init(arena);
    if (!x86_virtio_blk_attach(&boot_device) || fat32_mount(&boot_volume,&boot_device)!=FS_OK) { x86_fault(); }
    print("PASS: x86_64 VirtIO block and shared FAT32 mounted.\n");
    enum fs_result v7=mount_data_v7();
    if (v7==FS_OK) { print(v7_writable() ? "x86_64 persistent /data: OurFS v7 writable\n" :
                                          "x86_64 persistent /data: OurFS v7 read-only\n"); }
    else if (v7==FS_UNSUPPORTED && persist_mount(&data_volume,&boot_device)==FS_OK) {
        print("x86_64 persistent /data: writable\n");
    }
    else { print("x86_64 persistent /data: unavailable\n"); }
    if (x86_virtio_net_start()) { print("x86_64 VirtIO-net ready at 192.0.2.2/24\n"); }
    free_pages=pages_stats().free_pages;
    wrmsr(0xc0000081,UINT64_C(0x0010000800000000));
    wrmsr(0xc0000082,(uintptr_t)x86_syscall_entry);
    wrmsr(0xc0000084,0x700);
    run_user("/HELLO.ELF");
}
