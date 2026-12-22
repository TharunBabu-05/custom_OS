#include "platform_boot.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "app_args.h"
#include "byte_pipe.h"
#include "crypto.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "ourfs_v7.h"
#include "persist.h"
#include "ramfs.h"
#include "record_locks.h"
#include "sha256.h"
#include "tcp.h"
#include "udp.h"
#include "user_abi.h"
#include "virtio_pci.h"
#include "framebuffer.h"
#include "x86_platform.h"
#include "x86_uefi.h"
#include "pc_storage.h"
#include "partition.h"
#include "ps2_keyboard.h"

#define USER_BASE APP_VA_BASE
#define ARENA_BASE X86_ARENA_BASE
#define ARENA_BYTES X86_ARENA_BYTES
#define NOEXEC (UINT64_C(1)<<63)
#define FRAME_ADDRESS UINT64_C(0x000ffffffffff000)

enum {
    PRESENT=1,WRITABLE=2,USER=4,COW=1<<9,
    PAGE=X86_PAGE,USER_SLOTS=512,HEAP_FIRST=256,STACK_SLOTS=32,
    STACK_FIRST=USER_SLOTS-STACK_SLOTS,HEAP_END=STACK_FIRST-1,
    PROCESS_SLOTS=12,MM_SLOTS=12,VM_REGION_MAX=16,DATA_HANDLES=8,
    JIT_MAX_PAGES=16,PI_MUTEX_LIMIT=16,
    COM=0x3f8,UART_IRQ=4,QUANTUM_TICKS=2,
    EXIT_FAULT=125,EXIT_TIMEOUT=124,EXIT_CANCEL=143
};

enum proc_state { PROC_FREE=0,PROC_RUNNABLE,PROC_RUNNING,PROC_BLOCKED,PROC_ZOMBIE,PROC_RESERVED };
enum wait_kind { WAIT_NONE=0,WAIT_CHILD,WAIT_THREAD,WAIT_PI,WAIT_PIPELINE,WAIT_PIPE_READ,WAIT_PIPE_WRITE,WAIT_EVENT,WAIT_RECORD };

struct vm_region {
    uint64_t base;
    uint32_t pages;
    uint8_t rights;
    bool used,jit,shared,file;
};

struct addr_space {
    _Alignas(PAGE) uint64_t pml4[512],pdpt[512],pd[512],pt[512];
    uint32_t refcount;
    bool active;
    struct vm_region regions[VM_REGION_MAX];
    unsigned char image_sha256[32];
};

struct data_handle {
    char path[RAMFS_PATH_MAX];
    struct fat32_entry boot_entry;
    uint8_t *buf;
    uint32_t cursor,size,capacity,flags;
    unsigned numbered,record_inode;
    bool used,boot,writable,v7;
};

struct process {
    _Alignas(16) unsigned char fpu[512];
    struct x86_frame frame;
    struct addr_space *mm;
    struct app_args args;
    struct data_handle files[DATA_HANDLES];
    uint64_t tcp_fds[UOS_NUMBERED_FD_MAX-3];
    uint64_t pid,parent_pid,wait_pid,fs_base;
    uint64_t thread_stack_base;
    uint32_t thread_stack_pages;
    uint64_t deadline_tick,event_until;
    uint64_t record_until;
    struct uos_child_core core;
    enum proc_state state;
    enum wait_kind wait_kind;
    unsigned pipe_stage,stream_input,stream_output,closed_streams;
    int stream_error;
    size_t pipe_wait_bytes;
    uint32_t affinity,visited_mask,last_cpu,slice_left;
    unsigned exit_status;
    bool is_thread,cancel_pending,faulted,record_interrupted;
};

/* One foreground pipeline, serialized by sched_lock. Each ring has one reader and writer. */
static struct {
    struct process *parent,*stages[UOS_PIPE_STAGES];
    struct byte_pipe rings[UOS_PIPE_STAGES-1];
    int status[UOS_PIPE_STAGES];
    struct data_handle output;
    uint32_t initial_output_size;
    unsigned count,remaining;
} pipeline;

struct x86_pi_lock {
    struct addr_space *mm;
    uint64_t address;
    struct process *owner;
    bool died;
};

static struct addr_space mms[MM_SLOTS];
static struct process processes[PROCESS_SLOTS];
static struct x86_pi_lock pi_locks[PI_MUTEX_LIMIT];
static unsigned rr_cursor[X86_AP_LIMIT];
static uint64_t next_pid=1;
static struct block_device boot_device;
static struct fat32_volume boot_volume;
static struct persist_volume data_volume;
static struct block_device v7_device;
static struct ourfs_v7_volume data_v7;
static bool v7_failed;
static bool shell_running;
static uint64_t free_pages;
static bool skip_lf;
static uint64_t x86_tsc_base,x86_tsc_per_us=1000;
uint32_t x86_timer_reload=625000; /* Legacy QEMU APIC clock divided by 16. */
static uint64_t console_idle_waits;
static bool keyboard_present=true; /* The Multiboot reference is a legacy PC. */
static _Alignas(16) unsigned char fpu_default[512];

static struct x86_spinlock fs_lock,vm_lock,alloc_lock,net_lock,sched_lock;
static struct record_locks file_records;
static unsigned record_open_refs[OURFS_V7_INODES+1];

static uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1,%0":"=a"(value):"Nd"(port));
    return value;
}

static void out8(uint16_t port,uint8_t value)
{ __asm__ volatile("outb %0,%1"::"a"(value),"Nd"(port)); }

enum { POWER_BUTTON=1u<<8 };
static struct x86_spinlock power_event_lock;
static struct power_event_bank { uint16_t port;bool enabled_before; } power_events[2];
static uint16_t in16(uint16_t port)
{
    uint16_t value;
    __asm__ volatile("inw %1,%0":"=a"(value):"Nd"(port));
    return value;
}
static void out16(uint16_t port,uint16_t value)
{ __asm__ volatile("outw %0,%1"::"a"(value),"Nd"(port)); }

static uint32_t in32(uint16_t port)
{
    uint32_t value;
    __asm__ volatile("inl %1,%0":"=a"(value):"Nd"(port));
    return value;
}

static void configure_power_event(struct power_event_bank *bank,uint16_t port)
{
    if (!port) { return; }
    uint16_t enable=in16(port+2);
    bank->port=port;
    bank->enabled_before=(enable&POWER_BUTTON)!=0;
    out16(port,POWER_BUTTON); /* PM1_STS is write-one-to-clear. */
    out16(port+2,enable|POWER_BUTTON);
}

static void poll_power_button(void)
{
    if (!power_events[0].port && !power_events[1].port) { return; }
    /* Read and acknowledge one latched event across both banks. */
    struct x86_lock_guard guard=x86_lock(&power_event_lock);
    bool pressed=false;
    for (unsigned i=0;i<2;++i) {
        uint16_t port=power_events[i].port;
        if (port && (in16(port)&POWER_BUTTON)) {
            out16(port,POWER_BUTTON);
            pressed=true;
        }
    }
    x86_unlock(guard);
    if (pressed) { x86_console_print("\nACPI fixed power-button event observed.\n"); }
}

static void uart_init(void)
{
    out8(COM+1,0);out8(COM+3,0x80);out8(COM,1);out8(COM+1,0);
    out8(COM+3,3);out8(COM+2,0xc7);out8(COM+4,0x0b);
}

static uint64_t read_tsc(void)
{
    uint32_t lo,hi;
    __asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));
    return ((uint64_t)hi<<32)|lo;
}

static uint64_t now_us(void)
{
    uint64_t tsc=read_tsc();
    uint64_t delta=tsc>=x86_tsc_base ? tsc-x86_tsc_base : 0;
    uint64_t per=x86_tsc_per_us ? x86_tsc_per_us : 1000;
    return delta/per;
}

static uint64_t now_ticks(void)
{ return __atomic_load_n(&x86_ticks,__ATOMIC_RELAXED); }

static uint64_t now_ms(void)
{ return now_ticks()*10ULL; }

static bool pmm_alloc(uint64_t *physical)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    bool ok=page_alloc(physical);
    x86_unlock(g);
    return ok;
}

static bool pmm_free(uint64_t physical)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    bool ok=page_free(physical);
    x86_unlock(g);
    return ok;
}

static uint64_t pmm_free_pages(void)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    uint64_t free=pages_stats().free_pages;
    x86_unlock(g);
    return free;
}

static void *kheap_alloc(size_t bytes)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    void *ptr=kmalloc(bytes);
    x86_unlock(g);
    return ptr;
}

static bool kheap_free(void *ptr)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    bool ok=kfree(ptr);
    x86_unlock(g);
    return ok;
}

static bool kheap_check(void)
{
    struct x86_lock_guard g=x86_lock(&alloc_lock);
    bool ok=heap_check();
    x86_unlock(g);
    return ok;
}

static void poll_net(void)
{
    struct x86_lock_guard ng=x86_lock(&net_lock);
    x86_virtio_net_poll(now_ms());
    x86_unlock(ng);
}

static struct process *find_process_locked(uint64_t pid)
{
    if (!pid) { return NULL; }
    for (unsigned i=0;i<PROCESS_SLOTS;++i) {
        if (processes[i].state!=PROC_FREE && processes[i].pid==pid) { return &processes[i]; }
    }
    return NULL;
}

static void load_mm_cr3(const struct addr_space *mm)
{
    uintptr_t cr3=mm ? (uintptr_t)mm->pml4 : (uintptr_t)x86_pml4;
    __asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");
}

static bool shared_frame_locked(uint64_t address)
{
    for (unsigned m=0;m<MM_SLOTS;++m) {
        if (!mms[m].active) { continue; }
        for (unsigned i=0;i<USER_SLOTS;++i) {
            if ((mms[m].pt[i]&FRAME_ADDRESS)==address) { return true; }
        }
    }
    return false;
}

static void init_tables(struct addr_space *mm)
{
    memset(mm->pml4,0,sizeof(mm->pml4));
    memset(mm->pdpt,0,sizeof(mm->pdpt));
    memset(mm->pd,0,sizeof(mm->pd));
    memset(mm->pt,0,sizeof(mm->pt));
    memcpy(mm->pdpt,x86_pdpt,4*sizeof(uint64_t));
    mm->pdpt[4]=(uintptr_t)mm->pd|7;
    mm->pdpt[X86_STORAGE_PDPT_SLOT]=x86_pdpt[X86_STORAGE_PDPT_SLOT];
    mm->pml4[0]=(uintptr_t)mm->pdpt|7;
    mm->pd[0]=(uintptr_t)mm->pt|7;
}

static struct addr_space *mm_alloc_new(void)
{
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    for (unsigned i=0;i<MM_SLOTS;++i) {
        if (!mms[i].active) {
            mms[i].active=true;
            mms[i].refcount=1;
            memset(mms[i].regions,0,sizeof(mms[i].regions));
            init_tables(&mms[i]);
            x86_unlock(vg);
            return &mms[i];
        }
    }
    x86_unlock(vg);
    return NULL;
}

static void mm_release(struct addr_space *mm)
{
    if (!mm) { return; }
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    if (!mm->active || --mm->refcount>0) {
        x86_unlock(vg);
        return;
    }
    for (unsigned i=0;i<USER_SLOTS;++i) {
        if (!mm->pt[i]) { continue; }
        uint64_t physical=mm->pt[i]&FRAME_ADDRESS;
        mm->pt[i]=0;
        if (!shared_frame_locked(physical) && !pmm_free(physical)) { x86_fault(); }
    }
    memset(mm->regions,0,sizeof(mm->regions));
    mm->active=false;
    x86_unlock(vg);
}

static bool break_cow_locked(struct addr_space *mm,unsigned slot,bool *need_shootdown)
{
    if (!mm || slot>=USER_SLOTS) { return false; }
    uint64_t entry=mm->pt[slot],old=entry&FRAME_ADDRESS;
    if ((entry&(PRESENT|USER|WRITABLE))==(PRESENT|USER|WRITABLE)) {
        uint64_t va=USER_BASE+(uint64_t)slot*PAGE;
        __asm__ volatile("invlpg (%0)"::"r"(va):"memory");
        return true;
    }
    if (!(entry&COW)) { return false; }
    uint64_t physical=old;
    bool copied=false;
    mm->pt[slot]=0;
    if (shared_frame_locked(old)) {
        if (!pmm_alloc(&physical)) { mm->pt[slot]=entry;return false; }
        memcpy((void *)(uintptr_t)physical,(const void *)(uintptr_t)old,PAGE);
        copied=true;
    }
    mm->pt[slot]=(entry&~(FRAME_ADDRESS|(uint64_t)COW))|physical|WRITABLE;
    uint64_t va=USER_BASE+(uint64_t)slot*PAGE;
    if (copied || mm->refcount>1) {
        if (need_shootdown) { *need_shootdown=true; }
    } else {
        __asm__ volatile("invlpg (%0)"::"r"(va):"memory");
    }
    return true;
}

static bool copy_user_locked(struct addr_space *mm,uint64_t user_va,void *kernel_buf,size_t bytes,bool write,
                             bool *need_shootdown)
{
    if (!bytes) { return true; }
    if (!mm || user_va<USER_BASE || user_va-USER_BASE>=USER_SLOTS*PAGE ||
        bytes>USER_SLOTS*PAGE-(user_va-USER_BASE)) { return false; }
    uint64_t start=user_va-USER_BASE;
    uint64_t first_slot=start/PAGE,last_slot=(start+bytes-1)/PAGE;
    for (uint64_t slot=first_slot;slot<=last_slot;++slot) {
        uint64_t entry=mm->pt[slot];
        if ((entry&(PRESENT|USER))!=(PRESENT|USER)) { return false; }
        if (write && !(entry&(WRITABLE|COW))) { return false; }
    }
    unsigned char *kbytes=kernel_buf;
    size_t done=0;
    while (done<bytes) {
        uint64_t offset=start+done;
        unsigned slot=(unsigned)(offset/PAGE);
        unsigned page_off=(unsigned)(offset%PAGE);
        size_t chunk=PAGE-page_off;
        if (chunk>bytes-done) { chunk=bytes-done; }
        if (write && (mm->pt[slot]&COW) && !break_cow_locked(mm,slot,need_shootdown)) { return false; }
        uint64_t pa=(mm->pt[slot]&FRAME_ADDRESS)+page_off;
        if (write) {
            memcpy((void *)(uintptr_t)pa,kbytes+done,chunk);
        } else {
            memcpy(kbytes+done,(const void *)(uintptr_t)pa,chunk);
        }
        done+=chunk;
    }
    return true;
}

static bool copy_from_user(struct addr_space *mm,void *dst,uint64_t user_va,size_t bytes)
{
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    bool ok=copy_user_locked(mm,user_va,dst,bytes,false,NULL);
    x86_unlock(vg);
    return ok;
}

static bool copy_to_user(struct addr_space *mm,uint64_t user_va,const void *src,size_t bytes)
{
    bool shootdown=false;
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    uint64_t cr3=(uintptr_t)mm->pml4;
    bool ok=copy_user_locked(mm,user_va,(void *)(uintptr_t)src,bytes,true,&shootdown);
    x86_unlock(vg);
    if (ok && shootdown) { x86_tlb_shootdown(cr3,user_va&~(uint64_t)(PAGE-1),(bytes+PAGE-1)/PAGE+1); }
    return ok;
}

static bool check_user_code(struct addr_space *mm,uint64_t rip)
{
    if (!mm || rip<USER_BASE || rip-USER_BASE>=USER_SLOTS*PAGE) { return false; }
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    uint64_t entry=mm->pt[(rip-USER_BASE)/PAGE];
    bool ok=(entry&(PRESENT|USER))==(PRESENT|USER) && !(entry&NOEXEC);
    x86_unlock(vg);
    return ok;
}

static uint64_t map_user_page_locked(struct addr_space *mm,unsigned slot,uint64_t flags)
{
    uint64_t physical;
    if (slot>=USER_SLOTS || mm->pt[slot] || !pmm_alloc(&physical)) { return 0; }
    page_zero(physical);
    mm->pt[slot]=physical|flags|PRESENT|USER;
    return physical;
}

static int find_free_heap_slots_locked(const struct addr_space *mm,unsigned count,bool need_guard_below)
{
    unsigned start=HEAP_FIRST+(need_guard_below ? 1u : 0u);
    unsigned run=0;
    for (unsigned s=start;s<HEAP_END;++s) {
        if (mm->pt[s] || (need_guard_below && mm->pt[s-1] && !run)) {
            run=0;
            continue;
        }
        if (++run==count) { return (int)(s-count+1); }
    }
    return -1;
}

static void unmap_slots_locked(struct addr_space *mm,unsigned first,unsigned count,bool shootdown)
{
    for (unsigned i=0;i<count;++i) {
        unsigned slot=first+i;
        if (slot<USER_SLOTS) {
            uint64_t entry=mm->pt[slot];
            if (!entry) { continue; }
            uint64_t physical=entry&FRAME_ADDRESS;
            mm->pt[slot]=0;
            if (shootdown) { x86_tlb_shootdown((uintptr_t)mm->pml4,USER_BASE+(uint64_t)slot*PAGE,1); }
            if (!shared_frame_locked(physical) && !pmm_free(physical)) { x86_fault(); }
        }
    }
}

static struct vm_region *find_region_locked(struct addr_space *mm,uint64_t base,uint32_t pages)
{
    for (unsigned i=0;i<VM_REGION_MAX;++i) {
        if (mm->regions[i].used && mm->regions[i].base==base &&
            (!pages || mm->regions[i].pages==pages)) { return &mm->regions[i]; }
    }
    return NULL;
}

static struct vm_region *alloc_region_locked(struct addr_space *mm)
{
    for (unsigned i=0;i<VM_REGION_MAX;++i) {
        if (!mm->regions[i].used) { return &mm->regions[i]; }
    }
    return NULL;
}

static int64_t vm_map(struct addr_space *mm,uint64_t req_va,uint64_t bytes,uint64_t prot,uint64_t flags,
                      const unsigned char *file_data)
{
    if (!bytes || (bytes%PAGE) || bytes>(uint64_t)(HEAP_END-HEAP_FIRST)*PAGE) { return UOS_ERROR; }
    bool jit=(flags&UOS_MAP_JIT)!=0;
    if ((prot&UOS_WRITE) && (prot&UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot&UOS_PROT_EXEC) { return UOS_EACCES; }
    if ((prot&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_PROT_EXEC)) ||
        !(flags&UOS_MAP_ANON) || (flags&~(uint64_t)(UOS_MAP_PRIVATE|UOS_MAP_SHARED|UOS_MAP_ANON|UOS_MAP_JIT)) ||
        ((flags&UOS_MAP_PRIVATE) && (flags&UOS_MAP_SHARED)) ||
        (jit && ((flags&(UOS_MAP_PRIVATE|UOS_MAP_ANON|UOS_MAP_JIT))!=(UOS_MAP_PRIVATE|UOS_MAP_ANON|UOS_MAP_JIT) ||
                 (flags&UOS_MAP_SHARED) || prot!=(UOS_READ|UOS_WRITE) || bytes>(uint64_t)JIT_MAX_PAGES*PAGE))) {
        return UOS_ERROR;
    }
    unsigned pages=(unsigned)(bytes/PAGE);
    uint64_t pte_flags=(prot&UOS_WRITE ? WRITABLE : 0)|NOEXEC;
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    struct vm_region *reg=alloc_region_locked(mm);
    if (!reg) { x86_unlock(vg);return UOS_ENOSPC; }
    unsigned first;
    if (req_va) {
        if (req_va%PAGE || req_va<USER_BASE+(uint64_t)HEAP_FIRST*PAGE) {
            x86_unlock(vg);return UOS_ERROR;
        }
        uint64_t slot64=(req_va-USER_BASE)/PAGE;
        if (slot64>=HEAP_END || pages>HEAP_END-(unsigned)slot64) { x86_unlock(vg);return UOS_ERROR; }
        first=(unsigned)slot64;
        for (unsigned i=0;i<pages;++i) {
            if (mm->pt[first+i]) { x86_unlock(vg);return UOS_ENOMEM; }
        }
    } else {
        int found=find_free_heap_slots_locked(mm,pages,false);
        if (found<0) { x86_unlock(vg);return UOS_ENOMEM; }
        first=(unsigned)found;
    }
    for (unsigned i=0;i<pages;++i) {
        if (!map_user_page_locked(mm,first+i,pte_flags)) {
            unmap_slots_locked(mm,first,i,false);
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
        if (file_data) {
            memcpy((void *)(uintptr_t)(mm->pt[first+i]&FRAME_ADDRESS),file_data+(size_t)i*PAGE,PAGE);
        }
    }
    uint64_t va=USER_BASE+(uint64_t)first*PAGE;
    uint64_t cr3=(uintptr_t)mm->pml4;
    bool need_shootdown=mm->refcount>1;
    *reg=(struct vm_region){.base=va,.pages=pages,.rights=(uint8_t)prot,.used=true,.jit=jit,
        .shared=(flags&UOS_MAP_SHARED)!=0,.file=file_data!=NULL};
    x86_unlock(vg);
    if (need_shootdown) { x86_tlb_shootdown(cr3,va,pages); }
    return (int64_t)va;
}

static int64_t unmap_and_free_slots(struct addr_space *mm,uint64_t base,uint64_t bytes,bool exact_zero)
{
    uint64_t pas[HEAP_END-HEAP_FIRST];
    unsigned saved=0;
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    uint32_t expected_pages=exact_zero ? 0 : (uint32_t)(bytes/PAGE);
    struct vm_region *reg=find_region_locked(mm,base,expected_pages);
    if (!reg) { x86_unlock(vg);return UOS_ERROR; }
    unsigned first=(unsigned)((reg->base-USER_BASE)/PAGE);
    unsigned count=reg->pages;
    for (unsigned i=0;i<count;++i) {
        uint64_t entry=mm->pt[first+i];
        mm->pt[first+i]=0;
        if (entry && saved<sizeof(pas)/sizeof(pas[0])) { pas[saved++]=entry&FRAME_ADDRESS; }
    }
    *reg=(struct vm_region){0};
    uint64_t cr3=(uintptr_t)mm->pml4;
    x86_unlock(vg);

    x86_tlb_shootdown(cr3,base,count);

    if (saved) {
        struct x86_lock_guard vg2=x86_lock(&vm_lock);
        for (unsigned i=0;i<saved;++i) {
            if (!shared_frame_locked(pas[i]) && !pmm_free(pas[i])) { x86_fault(); }
        }
        x86_unlock(vg2);
    }
    return 0;
}

static int64_t vm_unmap_region(struct addr_space *mm,uint64_t base,uint64_t bytes,bool exact_zero)
{
    if (!base || (base%PAGE)) { return UOS_ERROR; }
    if (!exact_zero && (!bytes || (bytes%PAGE))) { return UOS_ERROR; }
    return unmap_and_free_slots(mm,base,bytes,exact_zero);
}

static int64_t vm_resize_region(struct addr_space *mm,uint64_t base,uint64_t new_pages)
{
    if (!base || (base%PAGE) || !new_pages || new_pages>16) { return UOS_ERROR; }
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    struct vm_region *reg=find_region_locked(mm,base,0);
    if (!reg || reg->jit || reg->file || (reg->rights&UOS_PROT_EXEC)) { x86_unlock(vg);return UOS_ERROR; }
    if (new_pages==reg->pages) { x86_unlock(vg);return 0; }
    unsigned first=(unsigned)((reg->base-USER_BASE)/PAGE);
    uint64_t cr3=(uintptr_t)mm->pml4;
    if (new_pages<reg->pages) {
        uint64_t removed_va=reg->base+new_pages*PAGE;
        unsigned count=reg->pages-(unsigned)new_pages;
        unmap_slots_locked(mm,first+(unsigned)new_pages,count,false);
        reg->pages=(uint32_t)new_pages;
        x86_unlock(vg);
        x86_tlb_shootdown(cr3,removed_va,count);
        return 0;
    }
    unsigned add=(unsigned)new_pages-reg->pages;
    if (first+(unsigned)new_pages>HEAP_END) { x86_unlock(vg);return UOS_ENOMEM; }
    for (unsigned i=reg->pages;i<new_pages;++i) {
        if (mm->pt[first+i]) { x86_unlock(vg);return UOS_ENOMEM; }
    }
    uint64_t pte_flags=(reg->rights&UOS_WRITE ? WRITABLE : 0)|NOEXEC;
    for (unsigned i=reg->pages;i<new_pages;++i) {
        if (!map_user_page_locked(mm,first+i,pte_flags)) {
            unmap_slots_locked(mm,first+reg->pages,i-reg->pages,false);
            x86_unlock(vg);return UOS_ENOMEM;
        }
    }
    uint64_t added_va=reg->base+(uint64_t)reg->pages*PAGE;
    bool need_shootdown=mm->refcount>1;
    reg->pages=(uint32_t)new_pages;
    x86_unlock(vg);
    if (need_shootdown) { x86_tlb_shootdown(cr3,added_va,add); }
    return 0;
}

static int64_t vm_protect_region(struct addr_space *mm,uint64_t base,uint64_t bytes,uint64_t prot)
{
    if (!base || (base%PAGE) || !bytes || (bytes%PAGE)) { return UOS_ERROR; }
    if ((prot&UOS_WRITE) && (prot&UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_PROT_EXEC)) { return UOS_ERROR; }
    unsigned pages=(unsigned)(bytes/PAGE);
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    struct vm_region *reg=find_region_locked(mm,base,pages);
    if (!reg) {
        /* Also allow sub-range if contained inside a non-JIT mapped region. */
        for (unsigned i=0;i<VM_REGION_MAX;++i) {
            struct vm_region *r=&mm->regions[i];
            if (!r->used || r->jit) { continue; }
            uint64_t end=r->base+(uint64_t)r->pages*PAGE;
            if (base>=r->base && base+bytes<=end) { reg=r;break; }
        }
    }
    if (!reg) { x86_unlock(vg);return (prot==(UOS_READ|UOS_PROT_EXEC)) ? UOS_EACCES : UOS_ERROR; }
    if (reg->file && (prot&UOS_WRITE)) { x86_unlock(vg);return UOS_EACCES; }
    if (prot==(UOS_READ|UOS_PROT_EXEC)) {
        if (!reg->jit || reg->base!=base || reg->pages!=pages || reg->rights!=(UOS_READ|UOS_WRITE)) {
            x86_unlock(vg);return UOS_EACCES;
        }
    } else if (reg->jit || (prot&UOS_PROT_EXEC)) {
        x86_unlock(vg);return UOS_EACCES;
    }
    unsigned first=(unsigned)((base-USER_BASE)/PAGE);
    for (unsigned i=0;i<pages;++i) {
        unsigned slot=first+i;
        uint64_t entry=mm->pt[slot];
        if ((entry&(PRESENT|USER))!=(PRESENT|USER)) {
            x86_unlock(vg);return reg->jit ? UOS_EFAULT : UOS_ERROR;
        }
        if (((prot&UOS_WRITE) || reg->jit) && (entry&COW)) {
            if (!break_cow_locked(mm,slot,NULL)) { x86_unlock(vg);return UOS_ENOMEM; }
            entry=mm->pt[slot];
        }
        entry&=~(uint64_t)(WRITABLE|COW|NOEXEC);
        if (prot&UOS_WRITE) { entry|=WRITABLE; }
        if (!(prot&UOS_PROT_EXEC)) { entry|=NOEXEC; }
        mm->pt[slot]=entry;
    }
    reg->rights=(uint8_t)prot;
    uint64_t cr3=(uintptr_t)mm->pml4;
    x86_unlock(vg);
    x86_tlb_shootdown(cr3,base,pages);
    return 0;
}

struct elf_module {
    unsigned char *image;
    size_t bytes;
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
};
enum { ELF_LIBRARY_LIMIT=8, LIB_FIRST=128 };
struct elf_link {
    struct addr_space *mm;
    struct elf_module application,libraries[ELF_LIBRARY_LIMIT];
    const char *names[ELF_LIBRARY_LIMIT];
    bool visiting[ELF_LIBRARY_LIMIT];
    unsigned count;
    uint64_t next;
};
static bool elf_same(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }

static bool read_elf(const char *name,struct elf_module *module)
{
    bool data=name[0]=='/' && name[1]=='d' && name[2]=='a' && name[3]=='t' && name[4]=='a' && name[5]=='/';
    if (data) { name+=5; }
    else if (name[0]=='/' && name[1]=='b' && name[2]=='o' && name[3]=='o' && name[4]=='t' && name[5]=='/') { name+=5; }
    struct x86_lock_guard fg=x86_lock(&fs_lock);
    struct fat32_file file;
    uint64_t bytes;
    if (data) {
        bool directory;
        if (!data_v7.inode_count || v7_failed || ourfs_v7_stat(&data_v7,name,&directory,&bytes)!=FS_OK || directory) {
            x86_unlock(fg);return false;
        }
    } else {
        if (fat32_open(&boot_volume,name,&file)!=FS_OK) { x86_unlock(fg);return false; }
        bytes=file.entry.size;
    }
    if (!bytes || bytes>262144) {
        x86_unlock(fg);return false;
    }
    unsigned char *elf=kheap_alloc((size_t)bytes);
    if (!elf) { x86_unlock(fg);return false; }
    size_t size=0;
    enum fs_result result=data ? ourfs_v7_read(&data_v7,name,0,elf,(size_t)bytes,&size) :
        fat32_file_read(&file,0,elf,(size_t)bytes,&size);
    x86_unlock(fg);
    module->image=elf;module->bytes=size;
    return result==FS_OK && size==bytes;
}

static bool load_dependencies(struct elf_link *link,const struct elf_module *parent)
{
    for (unsigned i=0;i<parent->dynamic.needed_count;++i) {
        const char *name=app_elf_string(parent->image,&parent->plan,&parent->dynamic,parent->dynamic.needed[i]);
        if (!name || !*name || elf_same(name,".") || elf_same(name,"..")) { return false; }
        const char *c=name;
        for (;*c;++c) {
            if (c-name==48) { return false; }
            if (!((*c>='a' && *c<='z') || (*c>='A' && *c<='Z') || (*c>='0' && *c<='9') ||
                  *c=='.' || *c=='_' || *c=='-')) { return false; }
        }
        unsigned index=0;
        while (index<link->count && !elf_same(link->names[index],name)) { ++index; }
        if (index<link->count) {
            if (link->visiting[index]) { return false; }
            continue;
        }
        if (index==ELF_LIBRARY_LIMIT || link->next>=(USER_BASE+(uint64_t)HEAP_FIRST*PAGE)) { return false; }
        ++link->count;
        link->names[index]=name;
        link->visiting[index]=true;
        char path[64]="/lib/";
        memcpy(path+5,name,(size_t)(c-name)+1);
        struct elf_module *lib=&link->libraries[index];
        if (!read_elf(path,lib) || app_elf_plan_at(lib->image,lib->bytes,link->next,true,&lib->plan)!=APP_ELF_OK ||
            lib->plan.end>(USER_BASE+(uint64_t)HEAP_FIRST*PAGE) || !lib->plan.dynamic_bytes ||
            !app_elf_dynamic(lib->image,&lib->plan,&lib->dynamic)) { return false; }
        link->next=(lib->plan.end+PAGE-1)&~(uint64_t)(PAGE-1);
        if (!load_dependencies(link,lib)) { return false; }
        link->visiting[index]=false;
    }
    return true;
}

static bool map_elf(struct addr_space *mm,const struct elf_module *module)
{
    for (unsigned i=0;i<module->plan.count;++i) {
        const struct app_segment *s=&module->plan.segments[i];
        uint64_t flags=(s->flags&APP_PF_W ? WRITABLE : 0)|(s->flags&APP_PF_X ? 0 : NOEXEC);
        unsigned slot=(unsigned)((s->vaddr-USER_BASE)/PAGE);
        for (uint64_t offset=0;offset<s->memsz;offset+=PAGE,++slot) {
            uint64_t physical=map_user_page_locked(mm,slot,flags);
            if (!physical) { return false; }
            if (offset<s->filesz) {
                size_t remaining=s->filesz-offset;
                memcpy((void *)(uintptr_t)physical,module->image+s->offset+offset,remaining<PAGE ? remaining : PAGE);
            }
        }
    }
    return true;
}
static bool resolve_elf(void *context,const char *name,uint64_t *value)
{
    const struct elf_link *link=context;
    for (unsigned i=0;i<link->count;++i) {
        const struct elf_module *lib=&link->libraries[i];
        if (app_elf_symbol(lib->image,&lib->plan,&lib->dynamic,name,value)) { return true; }
    }
    return false;
}
static bool store_elf(void *context,uint64_t address,uint64_t value)
{
    struct elf_link *link=context;
    if (value && (value<USER_BASE || value>=USER_BASE+(uint64_t)HEAP_FIRST*PAGE ||
        !(link->mm->pt[(value-USER_BASE)/PAGE]&PRESENT))) { return false; }
    return copy_user_locked(link->mm,address,&value,sizeof(value),true,NULL);
}
static bool load_user(struct addr_space *mm,const struct app_args *args,struct app_args *args_out,struct x86_frame *frame)
{
    if (!mm || !app_args_valid(args)) { return false; }
    struct elf_link *link=kheap_alloc(sizeof(*link));
    if (!link) { return false; }
    memset(link,0,sizeof(*link));link->mm=mm;link->next=USER_BASE+(uint64_t)LIB_FIRST*PAGE;
    struct elf_module *exe=&link->application;
    bool ok=read_elf(args->bytes,exe) && app_elf_plan(exe->image,exe->bytes,&exe->plan)==APP_ELF_OK &&
        !exe->plan.interpreter_bytes && app_elf_dynamic(exe->image,&exe->plan,&exe->dynamic);
    uint64_t limit=USER_BASE+(uint64_t)HEAP_FIRST*PAGE;
    if (ok && exe->dynamic.needed_count) {
        ok=load_dependencies(link,exe);limit=USER_BASE+(uint64_t)LIB_FIRST*PAGE;
    }
    ok=ok && exe->plan.end<=limit;
    struct x86_lock_guard vg=x86_lock(&vm_lock);
    if (ok) { ok=map_elf(mm,exe); }
    for (unsigned i=0;ok && i<link->count;++i) { ok=map_elf(mm,&link->libraries[i]); }
    for (unsigned i=0;ok && i<link->count;++i) {
        struct elf_module *lib=&link->libraries[i];
        ok=app_elf_relocate(lib->image,&lib->plan,&lib->dynamic,resolve_elf,store_elf,link);
    }
    ok=ok && app_elf_relocate(exe->image,&exe->plan,&exe->dynamic,resolve_elf,store_elf,link);
    for (unsigned i=STACK_FIRST;ok && i<USER_SLOTS;++i) { ok=map_user_page_locked(mm,i,WRITABLE|NOEXEC)!=0; }
    x86_unlock(vg);
    uint64_t entry=exe->plan.entry;
    if (ok) {
        struct sha256 hash;
        sha256_init(&hash);sha256_update(&hash,exe->image,exe->bytes);sha256_final(&hash,mm->image_sha256);
    }
    for (unsigned i=0;i<link->count;++i) { if (link->libraries[i].image && !kheap_free(link->libraries[i].image)) { x86_fault(); } }
    if (exe->image && !kheap_free(exe->image)) { x86_fault(); }
    if (!kheap_free(link)) { x86_fault(); }
    if (!ok) { return false; }
    *args_out=*args;
    *frame=(struct x86_frame){.rip=entry,.cs=0x23,.rflags=0x202,.rsp=USER_BASE+(uint64_t)USER_SLOTS*PAGE,.ss=0x1b};
    return true;
}

static void wakeup_idle_cpu_locked(unsigned mask)
{
    struct cpu_local *self=x86_this_cpu();
    unsigned count=x86_cpu_count();
    /* Prefer waking an idle AP first so children spread across cores immediately. */
    for (unsigned pass=0;pass<2;++pass) {
        for (unsigned slot=0;slot<count;++slot) {
            if (slot==self->slot) { continue; }
            if (pass==0 && slot==0) { continue; }
            if (!(mask&(1u<<slot))) { continue; }
            struct cpu_local *c=x86_cpu_by_slot(slot);
            if (c && c->online && !c->active) {
                x86_resched_cpu(slot);
                return;
            }
        }
    }
}

static struct process *pick_next_locked(unsigned cpu_slot)
{
    unsigned start=(rr_cursor[cpu_slot]+1)%PROCESS_SLOTS;
    for (unsigned i=0;i<PROCESS_SLOTS;++i) {
        unsigned idx=(start+i)%PROCESS_SLOTS;
        struct process *p=&processes[idx];
        if (p->state==PROC_RUNNABLE && (p->affinity&(1u<<cpu_slot))) {
            rr_cursor[cpu_slot]=idx;
            return p;
        }
    }
    return NULL;
}

static bool switch_to_next_in_trap(struct x86_frame *frame)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    struct process *next=pick_next_locked(cpu->slot);
    if (!next) {
        x86_unlock(sg);
        return false;
    }
    next->state=PROC_RUNNING;
    next->last_cpu=cpu->slot;
    next->visited_mask|=1u<<cpu->slot;
    next->slice_left=QUANTUM_TICKS;
    cpu->active=next;
    *frame=next->frame;
    __asm__ volatile("fxrstor64 %0"::"m"(next->fpu):"memory");
    load_mm_cr3(next->mm);
    x86_wrmsr(0xc0000100,next->fs_base);
    x86_unlock(sg);
    return true;
}

static void park_current_locked(struct process *p,struct x86_frame *frame,enum wait_kind wait,
                                struct x86_lock_guard guard,bool *switched)
{
    struct cpu_local *cpu=x86_this_cpu();
    p->state=PROC_BLOCKED;
    p->wait_kind=wait;
    p->frame=*frame;
    __asm__ volatile("fxsave64 %0":"=m"(p->fpu)::"memory");
    cpu->active=NULL;
    load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100,0);
    x86_unlock(guard);
    if (!switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    *switched=true;
}

static void close_process_net(struct process *p)
{
    struct x86_lock_guard ng=x86_lock(&net_lock);
    udp_close_owner((uintptr_t)p);
    tcp_close_owner((uintptr_t)p,now_ms());
    x86_unlock(ng);
}

static void close_process_files(struct process *p)
{
    struct x86_lock_guard guard=x86_lock(&fs_lock);
    record_release(&file_records,(uintptr_t)p,0);
    for (unsigned i=0;i<DATA_HANDLES;++i) {
        unsigned inode=p->files[i].used ? p->files[i].record_inode : 0;
        if (inode) { --record_open_refs[inode]; }
    }
    x86_unlock(guard);
    for (unsigned i=0;i<DATA_HANDLES;++i) {
        if (p->files[i].buf) {
            (void)kheap_free(p->files[i].buf);
            p->files[i].buf=NULL;
        }
        p->files[i].used=false;
        p->files[i].path[0]=0;
    }
}

static void finish_pipeline_stage(struct process *p,unsigned status);

static void pi_cleanup_locked(struct process *p)
{
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        if (pi_locks[i].owner!=p) { continue; }
        pi_locks[i].owner=NULL;
        pi_locks[i].died=true;
        struct process *waiter=NULL;
        for (unsigned j=0;j<PROCESS_SLOTS;++j) {
            if (processes[j].state==PROC_BLOCKED && processes[j].wait_kind==WAIT_PI &&
                processes[j].wait_pid==i) {
                waiter=&processes[j];break;
            }
        }
        if (waiter) {
            pi_locks[i].owner=waiter;
            pi_locks[i].died=false;
            waiter->wait_kind=WAIT_NONE;
            waiter->wait_pid=0;
            waiter->frame.rax=(uint64_t)UOS_EOWNERDEAD;
            waiter->state=PROC_RUNNABLE;
            wakeup_idle_cpu_locked(waiter->affinity);
        } else {
            pi_locks[i].mm=NULL;
            pi_locks[i].address=0;
            pi_locks[i].died=false;
        }
    }
}

static enum fs_result data_sync(void);
static const struct platform_ops x86_ops;
static void stop_all_timers(void)
{
    x86_lapic[0x320/4]=1u<<16|X86_TIMER_VECTOR;
}

static _Noreturn void shutdown_halt(void)
{
    platform_shutdown(x86_console_print,x86_ops.shutdown,NULL);
    for (;;) { __asm__ volatile("cli; hlt"); }
}

static void terminate_current(struct x86_frame *frame,unsigned status,bool faulted)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct process *p=cpu->active;
    if (!p) { x86_fault(); }
    struct addr_space *mm=p->mm;
    uint64_t stack_va=p->thread_stack_base;
    uint32_t stack_pages=p->thread_stack_pages;
    bool root_process=!p->parent_pid && !p->is_thread;

    /* Detach CPU and user address space before freeing or zombifying. */
    (void)x86_irq_save();
    p->mm=NULL;
    cpu->active=NULL;
    load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100,0);
    __asm__ volatile("sti":::"memory");

    close_process_net(p);
    if (p->stream_output) {
        /* Only the last stage supplies this handle. Completion owns it after all stages exit. */
        struct data_handle *file=&p->files[p->stream_output-1];
        pipeline.output=*file;
        *file=(struct data_handle){0};
    }
    close_process_files(p);
    if (p->is_thread && stack_va && mm) {
        (void)unmap_and_free_slots(mm,stack_va,(uint64_t)stack_pages*PAGE,false);
    }
    mm_release(mm);

    if (root_process) {
        if (status) { x86_fault_msg("FAIL: x86_64 EL0 program\n"); }
        if (!shell_running) {
            x86_console_print("PASS: x86_64 Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection.\n");
            shell_running=true;
            memset(p,0,sizeof(*p));
            memcpy(p->fpu,fpu_default,sizeof(fpu_default));
            struct addr_space *shell_mm=mm_alloc_new();
            struct app_args args;
            if (!shell_mm || !app_args_parse("/SHELL.ELF",&args) ||
                !load_user(shell_mm,&args,&p->args,&p->frame)) { x86_fault(); }
            p->mm=shell_mm;
            p->pid=__atomic_fetch_add(&next_pid,1,__ATOMIC_RELAXED);
            p->affinity=x86_cpu_online_mask();
            p->state=PROC_RUNNING;
            p->last_cpu=cpu->slot;
            p->visited_mask=1u<<cpu->slot;
            p->slice_left=QUANTUM_TICKS;
            cpu->active=p;
            *frame=p->frame;
            __asm__ volatile("fxrstor64 %0"::"m"(p->fpu):"memory");
            load_mm_cr3(p->mm);
            return;
        }
        memset(p,0,sizeof(*p));
        /* Wait briefly until secondary CPUs are completely idle before cleanup verification. */
        unsigned count=x86_cpu_count();
        for (unsigned wait=0;wait<1000000;++wait) {
            bool busy=false;
            for (unsigned s=0;s<count;++s) {
                struct cpu_local *c=x86_cpu_by_slot(s);
                if (c && __atomic_load_n(&c->active,__ATOMIC_ACQUIRE)) { busy=true;break; }
            }
            if (!busy) { break; }
            __asm__ volatile("pause");
        }
        stop_all_timers();
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_stop();
        x86_unlock(ng);
        struct x86_lock_guard fg=x86_lock(&fs_lock);
        enum fs_result synced=data_sync();
        x86_unlock(fg);
        if (pmm_free_pages()!=free_pages || !kheap_check() || synced!=FS_OK) { x86_fault(); }
        x86_console_print("PASS: x86_64 interactive shell exited cleanly.\n");
        shutdown_halt();
    }

    if (p->pipe_stage) {
        finish_pipeline_stage(p,status);
        if (!switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
        return;
    }

    struct x86_lock_guard sg=x86_lock(&sched_lock);
    pi_cleanup_locked(p);
    p->exit_status=status;
    p->faulted=faulted;
    p->state=PROC_ZOMBIE;
    struct process *parent=find_process_locked(p->parent_pid);
    if (parent && parent->state==PROC_BLOCKED && parent->wait_pid==p->pid &&
        parent->wait_kind==(p->is_thread ? WAIT_THREAD : WAIT_CHILD)) {
        parent->frame.rax=status;
        uint32_t mask=parent->affinity;
        parent->wait_kind=WAIT_NONE;
        parent->wait_pid=0;
        parent->state=PROC_RUNNABLE;
        memset(p,0,sizeof(*p));
        wakeup_idle_cpu_locked(mask);
    }
    x86_unlock(sg);
    if (!switch_to_next_in_trap(frame)) {
        x86_enter_idle(cpu->sched_rsp);
    }
}

_Noreturn void x86_cpu_idle(void)
{
    struct cpu_local *cpu=x86_this_cpu();
    for (;;) {
        (void)x86_irq_save();
        struct x86_lock_guard sg=x86_lock(&sched_lock);
        struct process *next=pick_next_locked(cpu->slot);
        if (next) {
            next->state=PROC_RUNNING;
            next->last_cpu=cpu->slot;
            next->visited_mask|=1u<<cpu->slot;
            next->slice_left=QUANTUM_TICKS;
            cpu->active=next;
            struct x86_frame *slot=(struct x86_frame *)(cpu->kernel_rsp-sizeof(struct x86_frame));
            *slot=next->frame;
            __asm__ volatile("fxrstor64 %0"::"m"(next->fpu):"memory");
            load_mm_cr3(next->mm);
            x86_wrmsr(0xc0000100,next->fs_base);
            x86_unlock(sg);
            x86_switch_to_frame(slot);
        }
        x86_unlock(sg);
        if (cpu->is_bsp) {
            __asm__ volatile("sti":::"memory");
            poll_net();
            __asm__ volatile("cli":::"memory");
        }
        __asm__ volatile("sti; hlt; cli":::"memory");
    }
}

static bool prefixed_path(const char *raw,size_t bytes,const char *prefix,char out[RAMFS_PATH_MAX])
{
    if (bytes<5 || bytes>=RAMFS_PATH_MAX) { return false; }
    for (unsigned i=0;i<5;++i) { if (raw[i]!=prefix[i]) { return false; } }
    if (bytes>5 && raw[5]!='/') { return false; }
    if (bytes==5) { memcpy(out,"/",2);return true; }
    for (unsigned i=5;i<bytes;++i) {
        if ((unsigned char)raw[i]<32 || (unsigned char)raw[i]>126) { return false; }
        out[i-5]=raw[i];
    }
    out[bytes-5]=0;
    return true;
}

static bool prefixed_path_copy(struct addr_space *mm,uint64_t source,uint64_t bytes,const char *prefix,
                               char out[RAMFS_PATH_MAX])
{
    char raw[RAMFS_PATH_MAX];
    return bytes<sizeof(raw) && copy_from_user(mm,raw,source,(size_t)bytes) &&
           prefixed_path(raw,(size_t)bytes,prefix,out);
}

static bool boot_path_copy(struct addr_space *mm,uint64_t source,uint64_t bytes,char out[RAMFS_PATH_MAX])
{ return prefixed_path_copy(mm,source,bytes,"/boot",out); }

static bool data_path(struct addr_space *mm,uint64_t source,uint64_t bytes,char out[RAMFS_PATH_MAX])
{ return prefixed_path_copy(mm,source,bytes,"/data",out); }

static int64_t data_result(enum fs_result result)
{
    switch (result) {
    case FS_OK:return 0;
    case FS_NOT_FOUND:return UOS_ENOENT;
    case FS_EXISTS:return UOS_EEXIST;
    case FS_NO_NODES:case FS_NO_SPACE:return UOS_ENOSPC;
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
        if (result==FS_OK) { x86_console_print("PASS: x86_64 replayed the OurFS v7 redo journal.\n"); }
    }
    if (result!=FS_OK) { return result; }
    if (volume.features&OURFS_V7_LARGE_INDEX) {
        struct ourfs_v7_mutation *work=kheap_alloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        result=ourfs_v7_resume(&volume,work);
        (void)kheap_free(work);
        if (result!=FS_OK) { return result; }
    }
    size_t needed=ourfs_v7_workspace(&volume);
    void *workspace=needed ? kheap_alloc(needed) : NULL;
    if (needed && !workspace) { return FS_NO_MEMORY; }
    result=ourfs_v7_validate(&volume,workspace,needed);
    if (workspace) { (void)kheap_free(workspace); }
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
    struct ourfs_v7_mutation *work=kheap_alloc(sizeof(*work));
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
    (void)kheap_free(work);
    if (result==FS_IO || result==FS_CORRUPT) { v7_failed=true; }
    return result;
}

/* Called under fs_lock so a concurrent writer cannot replace the destination
 * between validation and commit. Append checks the prefix captured at open. */
static enum fs_result check_pipeline_destination(const struct data_handle *file,uint32_t initial)
{
    bool directory=false;
    uint64_t size=0;
    enum fs_result result=file->v7 ? ourfs_v7_stat(&data_v7,file->path,&directory,&size) :
                                     persist_stat(&data_volume,file->path,&directory);
    if (result==FS_NOT_FOUND) { return initial ? FS_BUSY : FS_OK; }
    if (result!=FS_OK) { return result; }
    if (file->flags&UOS_EXCL) { return FS_EXISTS; }
    if (directory || (file->v7 && size!=initial)) { return FS_BUSY; }

    unsigned char bytes[512];
    uint32_t offset=0;
    while (offset<initial) {
        size_t got=0,want=initial-offset;
        if (want>sizeof(bytes)) { want=sizeof(bytes); }
        result=file->v7 ? ourfs_v7_read(&data_v7,file->path,offset,bytes,want,&got) :
                          persist_read(&data_volume,file->path,offset,bytes,want,&got);
        if (result!=FS_OK) { return result; }
        if (got!=want || !crypto_equal(bytes,file->buf+offset,got)) { return FS_BUSY; }
        offset+=(uint32_t)got;
    }
    if (file->v7) { return FS_OK; }
    size_t got=0;
    result=persist_read(&data_volume,file->path,initial,bytes,1,&got);
    return result==FS_OK && got ? FS_BUSY : result;
}

static int64_t commit_process_file(const struct data_handle *file,const uint32_t *initial)
{
    struct x86_lock_guard fg=x86_lock(&fs_lock);
    const void *bytes=file->buf ? file->buf : (const void *)"";
    enum fs_result result=v7_failed ? FS_IO : initial ? check_pipeline_destination(file,*initial) : FS_OK;
    if (result==FS_OK) {
        result=file->v7 ? v7_mutation(UOS_SYS_REPLACE,0,file->path,NULL,0,bytes,file->size) :
                         persist_write(&data_volume,file->path,bytes,file->size,false);
    }
    x86_unlock(fg);
    return result==FS_BUSY && initial ? UOS_EBUSY : data_result(result);
}

/* Release one open data handle, committing buffered writes and clearing record locks. */
static int64_t close_file_handle(struct process *p,struct data_handle *file,bool commit)
{
    int64_t close_result=(commit && file->writable) ? commit_process_file(file,NULL) : 0;
    if (data_v7.inode_count && !file->boot) {
        struct x86_lock_guard guard=x86_lock(&fs_lock);
        unsigned inode=file->record_inode;
        if (inode) { --record_open_refs[inode]; }
        else if (ourfs_v7_file_id(&data_v7,file->path,&inode)!=FS_OK) { inode=0; }
        if (inode) { record_release(&file_records,(uintptr_t)p,inode); }
        x86_unlock(guard);
    }
    if (file->buf) { (void)kheap_free(file->buf); }
    *file=(struct data_handle){0};
    return close_result;
}

/* Kernel paths are used only to open standard streams before publishing a pipeline. */
static int64_t data_io_path(struct process *p,const struct x86_frame *frame,const char *open_path)
{
    uint64_t a=frame->rdi,b=frame->rsi,c=frame->rdx,d=frame->r10;
    bool v7=data_v7.inode_count!=0;
    if (frame->rax==UOS_SYS_FSTAT || frame->rax==UOS_SYS_SEEK) {
        if (!a || a>DATA_HANDLES || !p->files[a-1].used) { return UOS_EBADF; }
        struct data_handle *file=&p->files[a-1];
        if (frame->rax==UOS_SYS_SEEK) {
            if (c>UOS_SEEK_END) { return UOS_ERROR; }
            uint64_t base=c==UOS_SEEK_SET ? 0 : c==UOS_SEEK_CUR ? file->cursor : file->size;
            uint64_t limit=file->writable && file->v7 ? ourfs_v7_write_limit(&data_v7) : file->size;
            uint64_t offset=base+b;
            if (offset>limit || ((int64_t)b>=0 ? offset<base : offset>base)) { return UOS_ERROR; }
            file->cursor=(uint32_t)offset;
            return (int64_t)offset;
        }
        struct uos_file_info info={.bytes=file->size,.offset=file->cursor,.flags=file->flags&(UOS_READ|UOS_WRITE)};
        return copy_to_user(p->mm,b,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    if (frame->rax==UOS_SYS_READ || frame->rax==UOS_SYS_PREAD ||
        frame->rax==UOS_SYS_WRITE_FILE || frame->rax==UOS_SYS_PWRITE || frame->rax==UOS_SYS_CLOSE) {
        if (!a || a>DATA_HANDLES || !p->files[a-1].used) { return UOS_EBADF; }
        struct data_handle *file=&p->files[a-1];
        if (frame->rax==UOS_SYS_CLOSE) {
            return close_file_handle(p,file,true);
        }
        if (frame->rax==UOS_SYS_WRITE_FILE || frame->rax==UOS_SYS_PWRITE) {
            bool positioned=frame->rax==UOS_SYS_PWRITE;
            if (!file->writable || !(file->flags&UOS_WRITE)) { return UOS_EACCES; }
            if (c>PAGE) { return UOS_EFAULT; }
            if (!c) { return 0; }
            uint32_t max_bytes=file->v7 ? (uint32_t)ourfs_v7_write_limit(&data_v7) : DATA_V5_FILE_BYTES;
            uint64_t at=positioned ? d : (file->flags&UOS_APPEND) ? file->size : file->cursor;
            if (at>max_bytes || c>max_bytes-at) { return UOS_ENOSPC; }
            uint32_t needed=at+(uint32_t)c;
            if (needed>file->capacity) {
                uint32_t next_cap=file->capacity ? file->capacity : 4096;
                while (next_cap<needed) { next_cap=next_cap<=max_bytes/2 ? next_cap*2 : max_bytes; }
                if (next_cap>max_bytes) { next_cap=max_bytes; }
                uint8_t *grown=kheap_alloc(next_cap);
                if (!grown) { return UOS_ENOMEM; }
                if (file->buf && file->size) { memcpy(grown,file->buf,file->size); }
                if (file->buf) { (void)kheap_free(file->buf); }
                file->buf=grown;file->capacity=next_cap;
            }
            if (!copy_from_user(p->mm,file->buf+at,b,(size_t)c)) { return UOS_EFAULT; }
            if (at>file->size) { memset(file->buf+file->size,0,(size_t)(at-file->size)); }
            if (!positioned) { file->cursor=needed; }
            if (needed>file->size) { file->size=needed; }
            return (int64_t)c;
        }
        if (c>PAGE) { return UOS_ERROR; }
        if (!c || !(file->flags&UOS_READ)) { return !(file->flags&UOS_READ) ? UOS_EACCES : 0; }
        bool positioned=frame->rax==UOS_SYS_PREAD;
        uint64_t offset=positioned ? d : file->cursor;
        if (offset>=file->size) { return 0; }
        if (file->writable) {
            uint32_t avail=(uint32_t)(file->size-offset);
            size_t got=avail<c ? avail : (size_t)c;
            if (got && !copy_to_user(p->mm,b,file->buf+offset,got)) { return UOS_EFAULT; }
            if (!positioned) { file->cursor+=(uint32_t)got; }
            return (int64_t)got;
        }
        void *tmp=kheap_alloc((size_t)c);
        if (!tmp) { return UOS_ENOMEM; }
        size_t got=0;
        struct x86_lock_guard fg=x86_lock(&fs_lock);
        enum fs_result result=file->boot ? fat32_read(&boot_volume,&file->boot_entry,(uint32_t)offset,tmp,(size_t)c,&got) :
            v7_failed ? FS_IO :
            v7 ? ourfs_v7_read(&data_v7,file->path,offset,tmp,(size_t)c,&got) :
            persist_read(&data_volume,file->path,offset,tmp,(size_t)c,&got);
        x86_unlock(fg);
        if (result==FS_OK && !copy_to_user(p->mm,b,tmp,got)) {
            (void)kheap_free(tmp);return UOS_EFAULT;
        }
        (void)kheap_free(tmp);
        if (result!=FS_OK) { return data_result(result); }
        if (!positioned) { file->cursor+=(uint32_t)got; }
        return (int64_t)got;
    }
    struct x86_lock_guard fg=x86_lock(&fs_lock);
    char path[RAMFS_PATH_MAX]={0},target[RAMFS_PATH_MAX];
    if (frame->rax==UOS_SYS_OPEN && (open_path ? prefixed_path(open_path,b,"/boot",path) :
                                               boot_path_copy(p->mm,a,b,path))) {
        if (c&~(uint64_t)(UOS_READ|UOS_CLOEXEC)) { x86_unlock(fg);return UOS_EACCES; }
        if (!(c&UOS_READ)) { x86_unlock(fg);return UOS_EACCES; }
        struct fat32_entry entry;
        enum fs_result r=fat32_lookup(&boot_volume,path,&entry);
        x86_unlock(fg);
        if (r!=FS_OK) { return data_result(r); }
        if (entry.directory) { return UOS_ERROR; }
        for (unsigned i=0;i<DATA_HANDLES;++i) {
            if (!p->files[i].used) {
                p->files[i]=(struct data_handle){.boot_entry=entry,.size=entry.size,.flags=(uint32_t)c,.used=true,.boot=true};
                return (int64_t)(i+1);
            }
        }
        return UOS_ENOSPC;
    }
    if (!v7 && !data_volume.ready) { x86_unlock(fg);return UOS_ENOENT; }
    if (v7_failed) { x86_unlock(fg);return UOS_ERROR; }
    if (frame->rax==UOS_SYS_SYNC) {
        enum fs_result r=data_sync();
        x86_unlock(fg);
        return data_result(r);
    }
    if (frame->rax==UOS_SYS_VFS_CONTROL) {
        if (!v7 || (a!=UOS_VFS_REFLINK && a!=UOS_VFS_SNAPSHOT)) { x86_unlock(fg);return UOS_ERROR; }
        if (!v7_writable()) { x86_unlock(fg);return UOS_EROFS; }
        if (!data_path(p->mm,b,c,path) || !data_path(p->mm,d,frame->r8,target)) { x86_unlock(fg);return UOS_EXDEV; }
        enum fs_result r=v7_mutation(frame->rax,a,path,target,0,NULL,0);
        x86_unlock(fg);
        return data_result(r);
    }
    if (!(open_path ? prefixed_path(open_path,b,"/data",path) : data_path(p->mm,a,b,path))) {
        x86_unlock(fg);return UOS_ENOENT;
    }
    if (frame->rax==UOS_SYS_OPEN) {
        if (c&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC|UOS_EXCL|UOS_APPEND|UOS_CLOEXEC)) {
            x86_unlock(fg);return UOS_ERROR;
        }
        bool directory=false;
        uint64_t size=0;
        enum fs_result result=v7 ? ourfs_v7_stat(&data_v7,path,&directory,&size) :
                                  persist_stat(&data_volume,path,&directory);
        if (c&UOS_WRITE) {
            if (v7 ? !v7_writable() : !data_volume.device.write) { x86_unlock(fg);return UOS_EROFS; }
            if (result==FS_OK && directory) { x86_unlock(fg);return UOS_ERROR; }
            if (result==FS_OK && (c&UOS_EXCL)) { x86_unlock(fg);return UOS_EEXIST; }
            if (result==FS_NOT_FOUND && !(c&UOS_CREATE)) { x86_unlock(fg);return UOS_ENOENT; }
            if (result!=FS_OK && result!=FS_NOT_FOUND) { x86_unlock(fg);return data_result(result); }
            uint32_t max_bytes=v7 ? (uint32_t)ourfs_v7_write_limit(&data_v7) : DATA_V5_FILE_BYTES;
            if (result==FS_OK && !(c&UOS_TRUNC)) {
                size_t got=0;
                if (!v7) {
                    uint8_t probe[1];
                    (void)persist_read(&data_volume,path,0,probe,0,&got);
                } else if (size>max_bytes) { x86_unlock(fg);return UOS_ENOSPC; }
            }
            uint32_t initial=0,cap=4096;
            uint8_t *buf=kheap_alloc(cap);
            if (!buf) { x86_unlock(fg);return UOS_ENOMEM; }
            if (result==FS_OK && !(c&UOS_TRUNC)) {
                size_t got=0;
                if (v7 && size>cap) {
                    (void)kheap_free(buf);cap=(uint32_t)size;buf=kheap_alloc(cap);
                    if (!buf) { x86_unlock(fg);return UOS_ENOMEM; }
                }
                if (!v7 && cap<max_bytes) {
                    (void)kheap_free(buf);cap=max_bytes;buf=kheap_alloc(cap);
                    if (!buf) { x86_unlock(fg);return UOS_ENOMEM; }
                }
                enum fs_result rd=v7 ? ourfs_v7_read(&data_v7,path,0,buf,cap,&got) :
                                       persist_read(&data_volume,path,0,buf,cap,&got);
                if (rd!=FS_OK) { (void)kheap_free(buf);x86_unlock(fg);return data_result(rd); }
                initial=(uint32_t)got;
            }
            x86_unlock(fg);
            for (unsigned i=0;i<DATA_HANDLES;++i) {
                if (!p->files[i].used) {
                    p->files[i]=(struct data_handle){
                        .buf=buf,.size=initial,.capacity=cap,.flags=(uint32_t)c,.used=true,.writable=true,.v7=v7
                    };
                    memcpy(p->files[i].path,path,sizeof(path));
                    return (int64_t)(i+1);
                }
            }
            (void)kheap_free(buf);
            return UOS_ENOSPC;
        }
        if (c!=UOS_READ) { x86_unlock(fg);return UOS_EACCES; }
        x86_unlock(fg);
        if (result!=FS_OK) { return data_result(result); }
        if (directory || (v7 && size>UINT32_MAX)) { return UOS_ERROR; }
        if (!v7) {
            uint8_t tmp[4096];size_t got=0;
            struct x86_lock_guard fg2=x86_lock(&fs_lock);
            enum fs_result rd=persist_read(&data_volume,path,0,tmp,sizeof(tmp),&got);
            size=got;
            if (rd==FS_OK && got==sizeof(tmp)) {
                void *big=kheap_alloc(DATA_V5_FILE_BYTES);
                if (big) {
                    rd=persist_read(&data_volume,path,0,big,DATA_V5_FILE_BYTES,&got);
                    size=got;(void)kheap_free(big);
                }
            }
            x86_unlock(fg2);
            if (rd!=FS_OK) { return data_result(rd); }
        }
        for (unsigned i=0;i<DATA_HANDLES;++i) {
            if (!p->files[i].used) {
                memcpy(p->files[i].path,path,sizeof(path));
                p->files[i].cursor=0;p->files[i].size=(uint32_t)size;
                p->files[i].flags=(uint32_t)c;p->files[i].used=true;
                p->files[i].boot=false;p->files[i].writable=false;p->files[i].buf=NULL;
                return (int64_t)(i+1);
            }
        }
        return UOS_ENOSPC;
    }
    if (v7 ? !v7_writable() : !data_volume.device.write) { x86_unlock(fg);return UOS_EROFS; }
    if (v7) {
        if (frame->rax==UOS_SYS_RENAME && !data_path(p->mm,c,d,target)) { x86_unlock(fg);return UOS_EXDEV; }
        if (frame->rax==UOS_SYS_REMOVE || frame->rax==UOS_SYS_RENAME) {
            unsigned inode;
            const char *removed=frame->rax==UOS_SYS_RENAME ? target : path;
            if (ourfs_v7_file_id(&data_v7,removed,&inode)==FS_OK && record_open_refs[inode]) {
                x86_unlock(fg);return UOS_EBUSY;
            }
            if (frame->rax==UOS_SYS_RENAME && ourfs_v7_file_id(&data_v7,path,&inode)==FS_OK &&
                record_open_refs[inode]) { x86_unlock(fg);return UOS_EBUSY; }
        }
        bool replace=frame->rax==UOS_SYS_REPLACE;
        void *payload=NULL;
        if (replace) {
            if (d>ourfs_v7_write_limit(&data_v7)) { x86_unlock(fg);return UOS_EFAULT; }
            payload=kheap_alloc(d ? (size_t)d : 1);
            if (!payload) { x86_unlock(fg);return UOS_ENOMEM; }
            if (d && !copy_from_user(p->mm,payload,c,(size_t)d)) {
                (void)kheap_free(payload);x86_unlock(fg);return UOS_EFAULT;
            }
        }
        enum fs_result result=v7_mutation(frame->rax,0,path,target,c,payload,replace ? (size_t)d : 0);
        if (payload) { (void)kheap_free(payload); }
        x86_unlock(fg);
        return result==FS_OK && replace ? (int64_t)d : data_result(result);
    }
    enum fs_result result;
    switch (frame->rax) {
    case UOS_SYS_MKDIR:result=persist_mkdir(&data_volume,path);break;
    case UOS_SYS_REMOVE:result=persist_remove(&data_volume,path,c!=0);break;
    case UOS_SYS_RENAME:
        if (!data_path(p->mm,c,d,target)) { x86_unlock(fg);return UOS_EXDEV; }
        result=persist_rename(&data_volume,path,target);
        break;
    case UOS_SYS_REPLACE: {
        if (d>DATA_V5_FILE_BYTES) { x86_unlock(fg);return UOS_EFAULT; }
        void *payload=kheap_alloc(d ? (size_t)d : 1);
        if (!payload) { x86_unlock(fg);return UOS_ENOMEM; }
        if (d && !copy_from_user(p->mm,payload,c,(size_t)d)) {
            (void)kheap_free(payload);x86_unlock(fg);return UOS_EFAULT;
        }
        result=persist_write(&data_volume,path,payload,(size_t)d,false);
        (void)kheap_free(payload);
        x86_unlock(fg);
        return result==FS_OK ? (int64_t)d : data_result(result);
    }
    default:result=FS_BAD_ARGUMENT;break;
    }
    x86_unlock(fg);
    return data_result(result);
}

static int64_t data_io(struct process *p,const struct x86_frame *frame)
{ return data_io_path(p,frame,NULL); }

static int keyboard_char(void)
{
    static struct ps2_keyboard keyboard;
    static struct x86_spinlock keyboard_lock;
    if (!keyboard_present) { return -1; }
    struct x86_lock_guard guard=x86_lock(&keyboard_lock);
    int input=-1;
    for (unsigned i=0;i<16;++i) {
        uint8_t status=in8(0x64);
        if (!(status&1) || status==0xff) { break; }
        input=ps2_keyboard_byte(&keyboard,status,in8(0x60));
        if (input>=0) { break; }
    }
    x86_unlock(guard);
    return input;
}

static int64_t readline(struct process *p,uint64_t pointer,uint64_t capacity)
{
    if (!capacity || capacity>PAGE) { return UOS_EFAULT; }
    char *line=kheap_alloc((size_t)capacity);
    if (!line) { return UOS_ENOMEM; }
    unsigned used=0;
    bool overflow=false;
    for (;;) {
        int input;
        while ((input=(in8(COM+5)&1) ? in8(COM) : keyboard_char())<0) {
            poll_power_button();
            poll_net();
            __atomic_add_fetch(&console_idle_waits,1,__ATOMIC_RELAXED);
            /* Periodic LAPIC ticks bound the wait for polled input and network. */
            __asm__ volatile("sti; hlt; cli":::"memory");
        }
        unsigned c=(unsigned)input;
        if (c=='\n' && skip_lf) { skip_lf=false;continue; }
        skip_lf=c=='\r';
        if (c=='\r' || c=='\n') { x86_console_print("\r\n");break; }
        if (c==4 && !used) { (void)kheap_free(line);return UOS_EOF; }
        if (c==8 || c==127) {
            if (used && !overflow) { --used;x86_console_print("\b \b"); }
        } else if (c>=32 && c<127) {
            if (used+1>=capacity) { overflow=true; }
            if (!overflow) {
                line[used++]=(char)c;
                char s[2]={(char)c,0};
                x86_console_print(s);
            }
        }
    }
    line[used]=0;
    bool ok=copy_to_user(p->mm,pointer,line,used+1);
    (void)kheap_free(line);
    if (!ok) { return UOS_EFAULT; }
    return overflow ? UOS_ERROR : (int64_t)used;
}

static struct process *alloc_process_slot_locked(void)
{
    for (unsigned i=0;i<PROCESS_SLOTS;++i) {
        if (processes[i].state==PROC_FREE) { return &processes[i]; }
    }
    return NULL;
}

static int64_t start_child(struct process *active,const struct x86_frame *frame,bool fork)
{
    if (active->pipe_stage) { return UOS_EBUSY; }
    struct addr_space *child_mm=mm_alloc_new();
    if (!child_mm) { return UOS_ENOSPC; }
    struct x86_frame child_frame=*frame;
    struct app_args child_args=active->args;
    uint64_t deadline=0;

    if (fork) {
        struct x86_lock_guard vg=x86_lock(&vm_lock);
        child_mm->regions[0].used=false;
        memcpy(child_mm->regions,active->mm->regions,sizeof(child_mm->regions));
        memcpy(child_mm->image_sha256,active->mm->image_sha256,sizeof(child_mm->image_sha256));
        bool downgraded=false;
        for (unsigned i=0;i<USER_SLOTS;++i) {
            uint64_t entry=active->mm->pt[i];
            bool shared=false;
            uint64_t va=USER_BASE+(uint64_t)i*PAGE;
            for (unsigned j=0;(entry&WRITABLE) && j<VM_REGION_MAX;++j) {
                const struct vm_region *region=&active->mm->regions[j];
                if (region->used && region->shared && va>=region->base && va-region->base<(uint64_t)region->pages*PAGE) {
                    shared=true;break;
                }
            }
            if ((entry&WRITABLE) && !shared) {
                active->mm->pt[i]=entry=(entry&~(uint64_t)WRITABLE)|COW;
                downgraded=true;
            }
            child_mm->pt[i]=entry;
        }
        uint64_t active_cr3=(uintptr_t)active->mm->pml4;
        x86_unlock(vg);
        if (downgraded) { x86_tlb_shootdown(active_cr3,USER_BASE,USER_SLOTS); }
        child_frame.rax=0;
    } else {
        if (!frame->rsi || frame->rsi>UOS_SPAWN_TIMEOUT_MAX || frame->rdx ||
            (frame->rax==UOS_SYS_SPAWN_EX && (frame->r10&~UOS_SPAWN_TERMINAL_IDLE))) {
            mm_release(child_mm);
            return UOS_ERROR;
        }
        struct app_args args;
        if (!copy_from_user(active->mm,&args,frame->rdi,sizeof(args))) {
            mm_release(child_mm);
            return UOS_EFAULT;
        }
        if (!load_user(child_mm,&args,&child_args,&child_frame)) {
            mm_release(child_mm);
            return UOS_ENOENT;
        }
        deadline=now_ticks()+frame->rsi*100ULL;
    }

    struct x86_lock_guard sg=x86_lock(&sched_lock);
    struct process *child=alloc_process_slot_locked();
    if (!child) {
        x86_unlock(sg);
        mm_release(child_mm);
        return UOS_ENOSPC;
    }
    memset(child,0,sizeof(*child));
    if (fork) {
        __asm__ volatile("fxsave64 %0":"=m"(active->fpu)::"memory");
        memcpy(child->fpu,active->fpu,sizeof(child->fpu));
    } else {
        memcpy(child->fpu,fpu_default,sizeof(fpu_default));
    }
    child->frame=child_frame;
    child->mm=child_mm;
    child->args=child_args;
    if (fork) {
        for (unsigned i=0;i<DATA_HANDLES;++i) {
            if (!active->files[i].used) { continue; }
            child->files[i]=active->files[i];
            if (active->files[i].buf) {
                child->files[i].buf=kheap_alloc(active->files[i].capacity);
                if (child->files[i].buf) { memcpy(child->files[i].buf,active->files[i].buf,active->files[i].size); }
                else { child->files[i].used=false; }
            }
            if (child->files[i].used && child->files[i].record_inode) {
                struct x86_lock_guard files=x86_lock(&fs_lock);
                ++record_open_refs[child->files[i].record_inode];
                x86_unlock(files);
            }
        }
    }
    child->pid=__atomic_fetch_add(&next_pid,1,__ATOMIC_RELAXED);
    child->parent_pid=active->pid;
    child->fs_base=fork ? active->fs_base : 0;
    child->deadline_tick=deadline;
    child->affinity=active->affinity;
    child->state=PROC_RUNNABLE;
    uint64_t child_pid=child->pid;
    wakeup_idle_cpu_locked(child->affinity);
    x86_unlock(sg);
    return (int64_t)child_pid;
}

static int64_t create_thread(struct process *active,const struct x86_frame *frame)
{
    if (active->pipe_stage) { return UOS_EBUSY; }
    uint64_t entry=frame->rdi,arg=frame->rsi,tls=frame->rdx,ret_stub=frame->r10;
    if (!entry || !ret_stub || !check_user_code(active->mm,entry) ||
        !check_user_code(active->mm,ret_stub)) { return UOS_EFAULT; }

    struct x86_lock_guard vg=x86_lock(&vm_lock);
    struct vm_region *reg=alloc_region_locked(active->mm);
    if (!reg) { x86_unlock(vg);return UOS_ENOSPC; }
    int first=find_free_heap_slots_locked(active->mm,UOS_THREAD_STACK_PAGES,true);
    if (first<0) { x86_unlock(vg);return UOS_ENOMEM; }
    for (unsigned i=0;i<UOS_THREAD_STACK_PAGES;++i) {
        if (!map_user_page_locked(active->mm,(unsigned)first+i,WRITABLE|NOEXEC)) {
            unmap_slots_locked(active->mm,(unsigned)first,i,false);
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
    }
    uint64_t stack_base=USER_BASE+(uint64_t)first*PAGE;
    uint64_t stack_top=stack_base+(uint64_t)UOS_THREAD_STACK_PAGES*PAGE;
    uint64_t initial_rsp=stack_top-8;
    *reg=(struct vm_region){.base=stack_base,.pages=UOS_THREAD_STACK_PAGES,
        .rights=UOS_READ|UOS_WRITE,.used=true};
    if (!copy_user_locked(active->mm,initial_rsp,&ret_stub,sizeof(ret_stub),true,NULL)) {
        unmap_slots_locked(active->mm,(unsigned)first,UOS_THREAD_STACK_PAGES,false);
        reg->used=false;
        x86_unlock(vg);
        return UOS_EFAULT;
    }
    ++active->mm->refcount;
    uint64_t active_cr3=(uintptr_t)active->mm->pml4;
    x86_unlock(vg);
    x86_tlb_shootdown(active_cr3,stack_base,UOS_THREAD_STACK_PAGES);

    struct x86_lock_guard sg=x86_lock(&sched_lock);
    struct process *t=alloc_process_slot_locked();
    if (!t) {
        x86_unlock(sg);
        (void)unmap_and_free_slots(active->mm,stack_base,(uint64_t)UOS_THREAD_STACK_PAGES*PAGE,false);
        mm_release(active->mm);
        return UOS_ENOSPC;
    }
    memset(t,0,sizeof(*t));
    memcpy(t->fpu,fpu_default,sizeof(fpu_default));
    t->mm=active->mm;
    t->args=active->args;
    t->pid=__atomic_fetch_add(&next_pid,1,__ATOMIC_RELAXED);
    t->parent_pid=active->pid;
    t->fs_base=tls;
    t->thread_stack_base=stack_base;
    t->thread_stack_pages=UOS_THREAD_STACK_PAGES;
    t->is_thread=true;
    t->affinity=active->affinity;
    t->state=PROC_RUNNABLE;
    t->frame=(struct x86_frame){
        .rdi=arg,.rip=entry,.cs=0x23,.rflags=0x202,.rsp=initial_rsp,.ss=0x1b};
    uint64_t tid=t->pid;
    wakeup_idle_cpu_locked(t->affinity);
    x86_unlock(sg);
    return (int64_t)tid;
}

static int64_t replace_process(struct process *active,struct x86_frame *frame)
{
    struct app_args args;
    if (!copy_from_user(active->mm,&args,frame->rdi,sizeof(args))) { return UOS_EFAULT; }
    struct addr_space *next_mm=mm_alloc_new();
    if (!next_mm) { return UOS_ENOSPC; }
    struct x86_frame next_frame=*frame;
    struct app_args next_args;
    if (!load_user(next_mm,&args,&next_args,&next_frame)) {
        mm_release(next_mm);
        return UOS_ENOENT;
    }
    for (unsigned i=0;i<DATA_HANDLES;++i) {
        if (active->files[i].used && (active->files[i].flags&UOS_CLOEXEC)) {
            (void)close_file_handle(active,&active->files[i],true);
        }
    }
    struct addr_space *old_mm=active->mm;
    uint64_t flags=x86_irq_save();
    memcpy(active->fpu,fpu_default,sizeof(fpu_default));
    active->mm=next_mm;
    active->args=next_args;
    active->fs_base=0;
    *frame=next_frame;
    __asm__ volatile("fxrstor64 %0"::"m"(active->fpu):"memory");
    load_mm_cr3(next_mm);
    x86_wrmsr(0xc0000100,0);
    x86_irq_restore(flags);
    mm_release(old_mm);
    return 0;
}

static int64_t block_wait_locked(struct process *active,struct x86_frame *frame,
                                 uint64_t target_pid,bool thread,bool *switched)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    struct process *child=NULL;
    for (unsigned i=0;i<PROCESS_SLOTS;++i) {
        struct process *c=&processes[i];
        if (c->state!=PROC_FREE && c->pid==target_pid && c->parent_pid==active->pid &&
            c->is_thread==thread) {
            child=c;break;
        }
    }
    if (!child) { x86_unlock(sg);return UOS_ECHILD; }
    if (child->state==PROC_ZOMBIE) {
        int64_t status=(int64_t)child->exit_status;
        memset(child,0,sizeof(*child));
        x86_unlock(sg);
        return status;
    }
    active->wait_pid=target_pid;
    active->wait_kind=thread ? WAIT_THREAD : WAIT_CHILD;
    active->state=PROC_BLOCKED;
    active->frame=*frame;
    __asm__ volatile("fxsave64 %0":"=m"(active->fpu)::"memory");
    cpu->active=NULL;
    load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100,0);
    x86_unlock(sg);
    if (!switch_to_next_in_trap(frame)) {
        x86_enter_idle(cpu->sched_rsp);
    }
    *switched=true;
    return 0;
}

static void yield_to_scheduler(struct process *active,struct x86_frame *frame,bool *switched)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    active->frame=*frame;
    active->state=PROC_RUNNABLE;
    __asm__ volatile("fxsave64 %0":"=m"(active->fpu)::"memory");
    cpu->active=NULL;
    load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100,0);
    x86_unlock(sg);
    if (!switch_to_next_in_trap(frame)) {
        x86_enter_idle(cpu->sched_rsp);
    }
    *switched=true;
}

static struct byte_pipe *stage_pipe(const struct process *p,bool reading)
{
    if (!p->pipe_stage) { return NULL; }
    unsigned stage=p->pipe_stage-1;
    if (reading) { return stage ? &pipeline.rings[stage-1] : NULL; }
    return stage+1<pipeline.count ? &pipeline.rings[stage] : NULL;
}

static void wake_pipe_waiters_locked(uint64_t now)
{
    for (unsigned i=0;i<pipeline.count;++i) {
        struct process *p=pipeline.stages[i];
        if (!p || p->state!=PROC_BLOCKED) { continue; }
        bool reading=p->wait_kind==WAIT_PIPE_READ;
        if (!reading && p->wait_kind!=WAIT_PIPE_WRITE) { continue; }
        struct byte_pipe *ring=stage_pipe(p,reading);
        bool ready=reading ? ring->count || !ring->writer :
            !ring->reader || p->pipe_wait_bytes<=BYTE_PIPE_CAPACITY-ring->count;
        if (ready || now>=p->deadline_tick || p->cancel_pending) {
            p->wait_kind=WAIT_NONE;
            p->state=PROC_RUNNABLE;
            wakeup_idle_cpu_locked(p->affinity);
        }
    }
}

static void close_stage_endpoint_locked(struct process *p,bool reading)
{
    struct byte_pipe *ring=stage_pipe(p,reading);
    if (!ring) { return; }
    if (reading) { byte_pipe_close_reader(ring); }
    else { byte_pipe_close_writer(ring); }
}

static void finish_pipeline_stage(struct process *p,unsigned status)
{
    struct x86_lock_guard guard=x86_lock(&sched_lock);
    unsigned index=p->pipe_stage-1;
    pipeline.status[index]=status ? (int)status : p->stream_error;
    close_stage_endpoint_locked(p,true);
    close_stage_endpoint_locked(p,false);
    memset(p,0,sizeof(*p));
    pipeline.stages[index]=NULL;
    if (--pipeline.remaining) {
        wake_pipe_waiters_locked(now_ticks());
        x86_unlock(guard);
        return;
    }
    int64_t result=0;
    for (unsigned i=0;i<pipeline.count;++i) {
        if (pipeline.status[i]) { result=pipeline.status[i]; }
    }
    /* File publication may block. The parent stays parked and the pipeline stays reserved. */
    x86_unlock(guard);
    if (pipeline.output.used) {
        if (!result) { result=commit_process_file(&pipeline.output,&pipeline.initial_output_size); }
        if (pipeline.output.buf) { (void)kheap_free(pipeline.output.buf); }
    }
    guard=x86_lock(&sched_lock);
    struct process *parent=pipeline.parent;
    memset(&pipeline,0,sizeof(pipeline));
    parent->frame.rax=(uint64_t)result;
    parent->wait_kind=WAIT_NONE;
    parent->state=PROC_RUNNABLE;
    wakeup_idle_cpu_locked(parent->affinity);
    x86_unlock(guard);
}

static size_t stream_path_length(const char *path,size_t capacity)
{
    size_t len=0;
    while (len<capacity && path[len]) { ++len; }
    return len;
}

static int64_t start_pipeline(struct process *p,struct x86_frame *frame,bool *switched)
{
    bool chain=frame->rax==UOS_SYS_PIPE_CHAIN;
    uint64_t count=chain ? frame->rsi : 2;
    uint64_t seconds=frame->rdx;
    uint64_t flags=chain ? frame->r8 : frame->rax==UOS_SYS_PIPE_APPEND ? UOS_PIPE_APPEND : 0;
    bool append=(flags&UOS_PIPE_APPEND)!=0;
    if (count<2 || count>UOS_PIPE_STAGES || !seconds || seconds>30 ||
        (flags&~(uint64_t)(UOS_PIPE_APPEND|UOS_PIPE_INHERIT_STREAMS))) { return UOS_ERROR; }
    if (p->pipe_stage || p->is_thread) { return UOS_EBUSY; }

    struct uos_stdio io={0};
    if (frame->r10 && !copy_from_user(p->mm,&io,frame->r10,sizeof(io))) { return UOS_EFAULT; }
    size_t input_bytes=stream_path_length(io.input,sizeof(io.input));
    size_t output_bytes=stream_path_length(io.output,sizeof(io.output));
    if (input_bytes==sizeof(io.input) || output_bytes==sizeof(io.output) ||
        (append && !output_bytes)) { return UOS_ERROR; }
    struct app_args args[UOS_PIPE_STAGES];
    if (chain) {
        if (!copy_from_user(p->mm,args,frame->rdi,(size_t)count*sizeof(args[0]))) { return UOS_EFAULT; }
    } else if (!copy_from_user(p->mm,&args[0],frame->rdi,sizeof(args[0])) ||
               !copy_from_user(p->mm,&args[1],frame->rsi,sizeof(args[1]))) { return UOS_EFAULT; }
    for (unsigned i=0;i<count;++i) {
        if (!app_args_valid(&args[i])) { return UOS_ERROR; }
    }

    struct x86_lock_guard guard=x86_lock(&sched_lock);
    if (pipeline.count) { x86_unlock(guard);return UOS_EBUSY; }
    for (unsigned i=0;i<count;++i) {
        struct process *stage=alloc_process_slot_locked();
        if (!stage) {
            while (i) { pipeline.stages[--i]->state=PROC_FREE;pipeline.stages[i]=NULL; }
            x86_unlock(guard);
            return UOS_ENOSPC;
        }
        stage->state=PROC_RESERVED;
        pipeline.stages[i]=stage;
    }
    pipeline.parent=p;
    pipeline.remaining=pipeline.count=(unsigned)count;
    x86_unlock(guard);

    int64_t error=UOS_ENOSPC;
    for (unsigned i=0;i<count;++i) {
        struct process *stage=pipeline.stages[i];
        stage->mm=mm_alloc_new();
        if (!stage->mm) { goto failed; }
        if (!load_user(stage->mm,&args[i],&stage->args,&stage->frame)) {
            error=UOS_ENOENT;goto failed;
        }
        memcpy(stage->fpu,fpu_default,sizeof(fpu_default));
    }
    struct process *first=pipeline.stages[0],*last=pipeline.stages[count-1];
    if (input_bytes) {
        struct x86_frame open={.rax=UOS_SYS_OPEN,.rsi=input_bytes,.rdx=UOS_READ};
        error=data_io_path(first,&open,io.input);
        if (error<0) { goto failed; }
        first->stream_input=(unsigned)error;
    }
    if (output_bytes) {
        struct x86_frame open={.rax=UOS_SYS_OPEN,.rsi=output_bytes,
            .rdx=UOS_WRITE|UOS_CREATE|(append ? UOS_APPEND : UOS_EXCL)};
        error=data_io_path(last,&open,io.output);
        if (error<0) { goto failed; }
        last->stream_output=(unsigned)error;
        pipeline.initial_output_size=last->files[last->stream_output-1].size;
    }

    guard=x86_lock(&sched_lock);
    uint64_t deadline=now_ticks()+seconds*100;
    if (p->deadline_tick && p->deadline_tick<deadline) { deadline=p->deadline_tick; }
    for (unsigned i=0;i<count;++i) {
        struct process *stage=pipeline.stages[i];
        stage->pid=__atomic_fetch_add(&next_pid,1,__ATOMIC_RELAXED);
        stage->parent_pid=p->pid;
        stage->pipe_stage=i+1;
        stage->deadline_tick=deadline;
        stage->affinity=p->affinity;
        stage->state=PROC_RUNNABLE;
        if (i+1<count) { byte_pipe_init(&pipeline.rings[i]); }
    }
    wakeup_idle_cpu_locked(p->affinity);
    park_current_locked(p,frame,WAIT_PIPELINE,guard,switched);
    return 0;

failed:
    for (unsigned i=0;i<count;++i) {
        struct process *stage=pipeline.stages[i];
        mm_release(stage->mm);
        close_process_files(stage);
    }
    guard=x86_lock(&sched_lock);
    for (unsigned i=0;i<count;++i) { memset(pipeline.stages[i],0,sizeof(*p)); }
    memset(&pipeline,0,sizeof(pipeline));
    x86_unlock(guard);
    return error;
}

static int64_t pipe_transfer(struct process *p,struct x86_frame *frame,struct byte_pipe *ring,
                              uint64_t address,size_t bytes,bool reading,bool *switched)
{
    unsigned char buffer[BYTE_PIPE_CAPACITY];
    if (bytes>sizeof(buffer)) { bytes=sizeof(buffer); }
    if (!reading && !copy_from_user(p->mm,buffer,address,bytes)) { return UOS_EFAULT; }
    struct x86_lock_guard guard=x86_lock(&sched_lock);
    size_t count=bytes;
    enum byte_pipe_result result=reading ? byte_pipe_peek(ring,buffer,bytes,&count) :
                                           byte_pipe_write(ring,buffer,bytes);
    if (result==BYTE_PIPE_AGAIN) {
        /* Resume at the two-byte SYSCALL instruction to retry after the peer makes progress. */
        frame->rip-=2;
        p->pipe_wait_bytes=bytes;
        park_current_locked(p,frame,reading ? WAIT_PIPE_READ : WAIT_PIPE_WRITE,guard,switched);
        return 0;
    }
    if (result!=BYTE_PIPE_OK || !count) {
        x86_unlock(guard);
        return result==BYTE_PIPE_OK ? 0 : UOS_EPIPE;
    }
    if (reading) {
        /* There is one reader. Writers can append, but cannot change the bytes being copied. */
        x86_unlock(guard);
        if (!copy_to_user(p->mm,address,buffer,count)) { return UOS_EFAULT; }
        guard=x86_lock(&sched_lock);
        if (byte_pipe_read(ring,buffer,count,&count)!=BYTE_PIPE_OK) { x86_fault(); }
    }
    wake_pipe_waiters_locked(now_ticks());
    x86_unlock(guard);
    return (int64_t)count;
}

static int64_t standard_io(struct process *p,struct x86_frame *frame,unsigned fd,
                            uint64_t address,uint64_t bytes,bool *switched)
{
    if (p->closed_streams&(1u<<fd)) { return UOS_EBADF; }
    if (bytes>PAGE) { return UOS_EFAULT; }
    if (!bytes) { return 0; }
    if (fd<2) {
        bool reading=fd==0;
        struct byte_pipe *ring=stage_pipe(p,reading);
        if (ring) { return pipe_transfer(p,frame,ring,address,(size_t)bytes,reading,switched); }
        unsigned handle=reading ? p->stream_input : p->stream_output;
        if (handle) {
            struct x86_frame file={.rax=reading ? UOS_SYS_READ : UOS_SYS_WRITE_FILE,
                                   .rdi=handle,.rsi=address,.rdx=bytes};
            int64_t result=data_io(p,&file);
            if (!reading && result<0) { p->stream_error=(int)result; }
            return result;
        }
        if (reading) { return 0; }
    }
    char *buf=kheap_alloc((size_t)bytes+1);
    if (!buf) { return UOS_ENOMEM; }
    if (!copy_from_user(p->mm,buf,address,(size_t)bytes)) { (void)kheap_free(buf);return UOS_EFAULT; }
    buf[bytes]=0;
    x86_console_print(buf);
    (void)kheap_free(buf);
    return (int64_t)bytes;
}

static int64_t net_syscall(struct process *p,const struct x86_frame *frame)
{
    uint64_t number=frame->rax,a=frame->rdi,b=frame->rsi,c=frame->rdx,d=frame->r10;
    switch (number) {
    case UOS_SYS_UDP_OPEN: {
        struct uos_udp_peer peer;
        if (!copy_from_user(p->mm,&peer,a,sizeof(peer))) { return UOS_EFAULT; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=udp_open((uintptr_t)p,&peer);
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_UDP_SEND: {
        if (c>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
        unsigned char buf[UOS_UDP_MAX_BYTES];
        if (c && !copy_from_user(p->mm,buf,b,(size_t)c)) { return UOS_EFAULT; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=udp_send((uintptr_t)p,a,c ? buf : NULL,(size_t)c,now_ms());
        if (r>=0) { x86_virtio_net_poll(now_ms()); }
        x86_unlock(ng);
        crypto_wipe(buf,(size_t)c);
        return r;
    }
    case UOS_SYS_UDP_RECV: {
        if (c>UOS_UDP_MAX_BYTES || d>UOS_UDP_MAX_WAIT_MS) { return UOS_ERROR; }
        unsigned char buf[UOS_UDP_MAX_BYTES];
        uint64_t end=now_ms()+d;
        for (;;) {
            struct x86_lock_guard ng=x86_lock(&net_lock);
            x86_virtio_net_poll(now_ms());
            int64_t r=udp_recv((uintptr_t)p,a,c ? buf : NULL,(size_t)c);
            x86_unlock(ng);
            if (r>=0) {
                if (r>0 && !copy_to_user(p->mm,b,buf,(size_t)r)) {
                    crypto_wipe(buf,(size_t)r);return UOS_EFAULT;
                }
                crypto_wipe(buf,(size_t)r);
                return r;
            }
            if (r!=UOS_EAGAIN || !d) { return r; }
            if (p->cancel_pending || (p->deadline_tick && now_ticks()>=p->deadline_tick)) { return UOS_EINTR; }
            if (now_ms()>=end) { return UOS_ETIMEDOUT; }
            __asm__ volatile("sti; pause; cli":::"memory");
        }
    }
    case UOS_SYS_UDP_CLOSE: {
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=udp_close((uintptr_t)p,a);
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_OPEN: {
        struct uos_tcp_peer peer;
        if (!copy_from_user(p->mm,&peer,a,sizeof(peer))) { return UOS_EFAULT; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=tcp_open((uintptr_t)p,&peer,now_ms());
        if (r>0) { x86_virtio_net_poll(now_ms()); }
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_LISTEN: {
        if (!a || a>65535) { return UOS_ERROR; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=tcp_listen((uintptr_t)p,(uint16_t)a);
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_ACCEPT: {
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_poll(now_ms());
        int64_t r=tcp_accept((uintptr_t)p,a);
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_STATUS: {
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_poll(now_ms());
        int64_t r=tcp_status((uintptr_t)p,a);
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_SHUTDOWN: {
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=tcp_shutdown_write((uintptr_t)p,a);
        if (!r) { x86_virtio_net_poll(now_ms()); }
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_CLOSE: {
        struct x86_lock_guard ng=x86_lock(&net_lock);
        int64_t r=tcp_close((uintptr_t)p,a,now_ms());
        if (!r) { x86_virtio_net_poll(now_ms()); }
        x86_unlock(ng);
        return r;
    }
    case UOS_SYS_TCP_WRITE: {
        if (c>UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
        unsigned char buf[UOS_TCP_MAX_BYTES];
        if (c && !copy_from_user(p->mm,buf,b,(size_t)c)) { return UOS_EFAULT; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_poll(now_ms());
        int64_t r=tcp_write((uintptr_t)p,a,c ? buf : NULL,(size_t)c);
        x86_virtio_net_poll(now_ms());
        x86_unlock(ng);
        crypto_wipe(buf,(size_t)c);
        return r;
    }
    case UOS_SYS_TCP_READ: {
        if (c>UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
        unsigned char buf[UOS_TCP_MAX_BYTES];
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_poll(now_ms());
        int64_t r=tcp_read((uintptr_t)p,a,c ? buf : NULL,(size_t)c);
        if (r>0) { x86_virtio_net_poll(now_ms()); }
        x86_unlock(ng);
        if (r>0 && !copy_to_user(p->mm,b,buf,(size_t)r)) {
            crypto_wipe(buf,(size_t)r);return UOS_EFAULT;
        }
        crypto_wipe(buf,r>0 ? (size_t)r : 0);
        return r;
    }
    case UOS_SYS_NET_STATS: {
        struct uos_net_stats stats={.version=UOS_NET_STATS_VERSION};
        if (b!=sizeof(stats)) { return UOS_ERROR; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        tcp_stats(&stats.tcp);
        udp_stats(&stats.udp);
        x86_unlock(ng);
        return copy_to_user(p->mm,a,&stats,sizeof(stats)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_SOCKET_INFO: {
        struct uos_socket_info info;
        if ((a!=UOS_EVENT_TCP && a!=UOS_EVENT_UDP) || d!=sizeof(info)) { return UOS_ERROR; }
        struct x86_lock_guard ng=x86_lock(&net_lock);
        x86_virtio_net_poll(now_ms());
        int64_t r=a==UOS_EVENT_TCP ? tcp_socket_info((uintptr_t)p,b,&info) :
                                     udp_socket_info((uintptr_t)p,b,&info);
        x86_unlock(ng);
        if (r) { return r; }
        return copy_to_user(p->mm,c,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    default:return UOS_ERROR;
    }
}

static unsigned numbered_file_slot(const struct process *p,uint64_t fd)
{
    if (fd<3 || fd>=UOS_NUMBERED_FD_MAX) { return 0; }
    for (unsigned i=0;i<DATA_HANDLES;++i) {
        if (p->files[i].used && p->files[i].numbered==fd) { return i+1; }
    }
    return 0;
}

static int64_t vm_map_file(struct process *p,const struct x86_frame *frame)
{
    const uint64_t bytes=frame->rsi,offset=frame->r9,flags=frame->r10;
    if (!bytes || bytes>16*PAGE || offset%PAGE || offset>UINT32_MAX ||
        frame->rdx!=UOS_READ || (flags&~(uint64_t)UOS_MAP_NUMBERED)!=UOS_MAP_PRIVATE) { return UOS_ERROR; }
    uint64_t handle=flags&UOS_MAP_NUMBERED ? numbered_file_slot(p,frame->r8) : frame->r8;
    if (!handle || handle>DATA_HANDLES || !p->files[handle-1].used) { return UOS_EBADF; }
    const struct data_handle *file=&p->files[handle-1];
    if (!(file->flags&UOS_READ)) { return UOS_EACCES; }
    if (offset>=file->size || bytes>file->size-offset) { return UOS_ERROR; }
    size_t length=(size_t)((bytes+PAGE-1)&~(uint64_t)(PAGE-1));
    unsigned char *data=kheap_alloc(length);
    if (!data) { return UOS_ENOMEM; }
    memset(data,0,length);
    size_t done=0,wanted=(size_t)bytes;
    enum fs_result result=FS_OK;
    struct x86_lock_guard guard=x86_lock(&fs_lock);
    if (file->writable) { memcpy(data,file->buf+offset,wanted);done=wanted; }
    else if (file->boot) { result=fat32_read(&boot_volume,&file->boot_entry,(uint32_t)offset,data,wanted,&done); }
    else if (data_v7.inode_count) { result=v7_failed ? FS_IO : ourfs_v7_read(&data_v7,file->path,offset,data,wanted,&done); }
    else { result=persist_read(&data_volume,file->path,offset,data,wanted,&done); }
    x86_unlock(guard);
    if (result==FS_OK && done!=wanted) { result=FS_IO; }
    int64_t address=result==FS_OK ? vm_map(p->mm,frame->rdi,length,UOS_READ,UOS_MAP_PRIVATE|UOS_MAP_ANON,data) : data_result(result);
    (void)kheap_free(data);
    return address;
}

static unsigned next_numbered_slot(const struct process *p)
{
    for (unsigned fd=3;fd<UOS_NUMBERED_FD_MAX;++fd) {
        if (!p->tcp_fds[fd-3] && !numbered_file_slot(p,fd)) { return fd; }
    }
    return 0;
}

static int64_t record_call(struct process *p,struct x86_frame *frame,unsigned handle,bool *switched)
{
    struct uos_file_lock request;
    if (!copy_from_user(p->mm,&request,frame->rdx,sizeof(request))) { return UOS_EFAULT; }
    struct x86_lock_guard scheduler=x86_lock(&sched_lock);
    int64_t result=UOS_EBADF;
    if (p->record_interrupted) { result=UOS_EINTR; }
    else if (p->record_until && now_ms()>=p->record_until) { result=UOS_ETIMEDOUT; }
    else if (p->files[handle-1].record_inode) {
        struct x86_lock_guard files=x86_lock(&fs_lock);
        result=record_apply(&file_records,(uintptr_t)p,p->files[handle-1].record_inode,&request);
        x86_unlock(files);
    }
    if (result==UOS_EAGAIN && request.timeout_ms) {
        if (!p->record_until) { p->record_until=now_ms()+request.timeout_ms; }
        frame->rip-=2;
        park_current_locked(p,frame,WAIT_RECORD,scheduler,switched);
        return 0;
    }
    p->record_until=0;p->record_interrupted=false;
    x86_unlock(scheduler);
    return result;
}

static int64_t numbered_tcp_call(struct process *p,const struct x86_frame *frame)
{
    uint64_t op=frame->rdi,fd=frame->rsi;
    struct x86_frame call={.rdi=fd,.rsi=frame->rdx,.rdx=frame->r10};
    if (op==UOS_NFD_TCP_OPEN || op==UOS_NFD_TCP_LISTEN || op==UOS_NFD_TCP_ACCEPT) {
        unsigned number=next_numbered_slot(p);
        if (!number) { return UOS_ENOSPC; }
        call.rax=op==UOS_NFD_TCP_OPEN ? UOS_SYS_TCP_OPEN : UOS_SYS_TCP_LISTEN;
        if (op==UOS_NFD_TCP_ACCEPT) {
            if (fd<3 || fd>=UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd-3]) { return UOS_EBADF; }
            call.rax=UOS_SYS_TCP_ACCEPT;call.rdi=p->tcp_fds[fd-3];
        }
        int64_t result=net_syscall(p,&call);
        if (result<0) { return result; }
        p->tcp_fds[number-3]=(uint64_t)result;
        return number;
    }
    if (fd<3 || fd>=UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd-3]) { return UOS_EBADF; }
    call.rdi=p->tcp_fds[fd-3];
    switch (op) {
    case UOS_NFD_READ:call.rax=UOS_SYS_TCP_READ;break;
    case UOS_NFD_WRITE:call.rax=UOS_SYS_TCP_WRITE;break;
    case UOS_NFD_TCP_SHUTDOWN:call.rax=UOS_SYS_TCP_SHUTDOWN;break;
    case UOS_NFD_CLOSE:call.rax=UOS_SYS_TCP_CLOSE;break;
    default:return UOS_ERROR;
    }
    int64_t result=net_syscall(p,&call);
    if (op==UOS_NFD_CLOSE && !result) { p->tcp_fds[fd-3]=0; }
    return result;
}

static unsigned numbered_events(struct process *p,uint64_t fd)
{
    unsigned handle=numbered_file_slot(p,fd);
    if (handle) {
        unsigned flags=p->files[handle-1].flags;
        return (flags&UOS_READ ? UOS_EVENT_READ : 0)|(flags&UOS_WRITE ? UOS_EVENT_WRITE : 0);
    }
    if (fd>=3) {
        if (fd>=UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd-3]) { return UOS_EVENT_ERROR; }
        struct x86_lock_guard guard=x86_lock(&net_lock);
        unsigned ready=tcp_ready((uintptr_t)p,p->tcp_fds[fd-3]);
        x86_unlock(guard);
        return ready;
    }
    if (p->closed_streams&(1u<<(unsigned)fd)) { return UOS_EVENT_ERROR; }
    struct x86_lock_guard guard=x86_lock(&sched_lock);
    struct byte_pipe *ring=stage_pipe(p,fd==0);
    unsigned ready=0;
    if (ring) {
        if (!fd) {
            if (ring->count || !ring->writer) { ready|=UOS_EVENT_READ; }
            if (!ring->writer) { ready|=UOS_EVENT_HANGUP; }
        } else if (!ring->reader) { ready=UOS_EVENT_HANGUP|UOS_EVENT_ERROR; }
        else if (ring->count<BYTE_PIPE_CAPACITY) { ready=UOS_EVENT_WRITE; }
    } else if (fd) { ready=UOS_EVENT_WRITE; }
    else if (p->stream_input) { ready=UOS_EVENT_READ; }
    x86_unlock(guard);
    return ready;
}

static int64_t event_wait_call(struct process *p,struct x86_frame *frame,bool *switched)
{
    uint64_t ptr=frame->rdi,count=frame->rsi,wait_ms=frame->rdx,flags=frame->r10;
    bool poll=flags==UOS_EVENT_POLL;
    if ((!poll && flags) || !count || count>(poll ? UOS_NUMBERED_FD_MAX : UOS_EVENT_MAX) ||
        wait_ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    union {
        struct uos_event events[UOS_EVENT_MAX];
        struct uos_poll_fd fds[UOS_NUMBERED_FD_MAX];
    } rows;
    size_t bytes=(size_t)count*(poll ? sizeof(rows.fds[0]) : sizeof(rows.events[0]));
    if (!copy_from_user(p->mm,&rows,ptr,bytes)) { return UOS_EFAULT; }
    for (unsigned i=0;i<count;++i) {
        unsigned interest=poll ? rows.fds[i].events : rows.events[i].events;
        if (interest&~(UOS_EVENT_READ|UOS_EVENT_WRITE|UOS_EVENT_FIN_ACK)) { return UOS_ERROR; }
        if (poll) {
            if (rows.fds[i].flags || rows.fds[i].reserved || rows.fds[i].cursor) { return UOS_ERROR; }
        } else if (!interest || (rows.events[i].source!=UOS_EVENT_UDP &&
                   rows.events[i].source!=UOS_EVENT_TCP && rows.events[i].source!=UOS_EVENT_FD)) { return UOS_ERROR; }
    }
    uint64_t end=p->event_until ? p->event_until : now_ms()+wait_ms;
    unsigned ready_count=0;
    struct x86_lock_guard ng=x86_lock(&net_lock);
    x86_virtio_net_poll(now_ms());
    x86_unlock(ng);
    for (unsigned i=0;i<count;++i) {
        unsigned mask,interest=poll ? rows.fds[i].events : rows.events[i].events;
        if (poll) {
            int fd=rows.fds[i].fd;
            mask=fd<0 ? 0 : numbered_events(p,(unsigned)fd);
        } else if (rows.events[i].source==UOS_EVENT_FD) {
            mask=numbered_events(p,rows.events[i].object);
        } else {
            ng=x86_lock(&net_lock);
            mask=rows.events[i].source==UOS_EVENT_UDP ? udp_ready((uintptr_t)p,rows.events[i].object) :
                tcp_ready((uintptr_t)p,rows.events[i].object);
            x86_unlock(ng);
        }
        uint16_t revents=(uint16_t)(mask&(interest|UOS_EVENT_HANGUP|UOS_EVENT_ERROR|
            ((interest&UOS_EVENT_WRITE) ? UOS_EVENT_WRITE_CLOSED : 0)));
        if (poll) { rows.fds[i].revents=revents; }
        else { rows.events[i].revents=revents; }
        ready_count+=revents!=0;
    }
    if (ready_count || !wait_ms || now_ms()>=end) {
        p->event_until=0;
        if (!copy_to_user(p->mm,ptr,&rows,bytes)) { return UOS_EFAULT; }
        return (int64_t)ready_count;
    }
    if (p->cancel_pending || (p->deadline_tick && now_ticks()>=p->deadline_tick)) {
        p->event_until=0;return UOS_EINTR;
    }
    struct x86_lock_guard guard=x86_lock(&sched_lock);
    p->event_until=end;
    frame->rip-=2;
    park_current_locked(p,frame,WAIT_EVENT,guard,switched);
    return 0;
}

static int64_t sched_control_call(struct process *p,struct x86_frame *frame,bool *need_resched)
{
    uint64_t action=frame->rdi,pid=frame->rsi,arg=frame->rdx;
    unsigned online=x86_cpu_online_mask();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    struct process *target=!pid ? p : find_process_locked(pid);
    if (!target || (target!=p && target->parent_pid!=p->pid)) {
        x86_unlock(sg);return UOS_ECHILD;
    }
    if (action==UOS_SCHED_CPU_GET) {
        struct uos_cpu_schedule info={
            .affinity=target->affinity,.cpuset=online,.online=online,.cpu=target->last_cpu,
            .base_priority=UOS_SCHED_NORMAL,.effective_priority=UOS_SCHED_NORMAL,
            .deadline_cpu=x86_cpu_count(),.visited=target->visited_mask
        };
        x86_unlock(sg);
        return copy_to_user(p->mm,arg,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    if (action==UOS_SCHED_AFFINITY) {
        if (!arg || (arg&~online)) { x86_unlock(sg);return UOS_ERROR; }
        target->affinity=(uint32_t)arg;
        if (target==p && !(target->affinity&(1u<<x86_this_cpu()->slot))) {
            *need_resched=true;
            wakeup_idle_cpu_locked(target->affinity);
        } else if (target->state==PROC_RUNNING && !(target->affinity&(1u<<target->last_cpu))) {
            x86_resched_cpu(target->last_cpu);
        } else if (target->state==PROC_RUNNABLE) {
            wakeup_idle_cpu_locked(target->affinity);
        }
        x86_unlock(sg);
        return 0;
    }
    x86_unlock(sg);
    return UOS_ERROR;
}

static int64_t pi_futex_call(struct process *p,struct x86_frame *frame,bool wake,bool *switched)
{
    uint64_t address=frame->rdi,value=frame->rsi,timeout=frame->rdx;
    if (value!=UOS_FUTEX_PI) { return UOS_ERROR; }
    if (address%sizeof(uint32_t)) { return UOS_EFAULT; }
    {
        struct x86_lock_guard vg=x86_lock(&vm_lock);
        uint32_t tmp=0;
        bool ok=copy_user_locked(p->mm,address,&tmp,sizeof(tmp),true,NULL);
        x86_unlock(vg);
        if (!ok) { return UOS_EFAULT; }
    }
    struct cpu_local *cpu=x86_this_cpu();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    int found=-1,free_slot=-1;
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        if (pi_locks[i].mm==p->mm && pi_locks[i].address==address) { found=(int)i;break; }
        if (!pi_locks[i].owner && !pi_locks[i].mm && free_slot<0) { free_slot=(int)i; }
    }
    if (wake) {
        if (found<0 || pi_locks[found].owner!=p) { x86_unlock(sg);return UOS_EACCES; }
        struct process *waiter=NULL;
        for (unsigned i=0;i<PROCESS_SLOTS;++i) {
            if (processes[i].state==PROC_BLOCKED && processes[i].wait_kind==WAIT_PI &&
                processes[i].wait_pid==(uint64_t)found) {
                waiter=&processes[i];break;
            }
        }
        if (waiter) {
            pi_locks[found].owner=waiter;pi_locks[found].died=false;
            waiter->wait_kind=WAIT_NONE;waiter->wait_pid=0;
            waiter->frame.rax=0;waiter->state=PROC_RUNNABLE;
            wakeup_idle_cpu_locked(waiter->affinity);
        } else {
            pi_locks[found]=(struct x86_pi_lock){0};
        }
        x86_unlock(sg);
        return 0;
    }
    if (timeout>UOS_WAIT_MAX_MS) { x86_unlock(sg);return UOS_ERROR; }
    if (found<0) {
        if (free_slot<0) { x86_unlock(sg);return UOS_ENOSPC; }
        pi_locks[free_slot]=(struct x86_pi_lock){.mm=p->mm,.address=address,.owner=p,.died=false};
        x86_unlock(sg);
        return 0;
    }
    if (!pi_locks[found].owner) {
        int64_t r=pi_locks[found].died ? UOS_EOWNERDEAD : 0;
        pi_locks[found].owner=p;pi_locks[found].died=false;
        x86_unlock(sg);
        return r;
    }
    if (pi_locks[found].owner==p) { x86_unlock(sg);return UOS_EDEADLK; }
    if (!timeout) { x86_unlock(sg);return UOS_ETIMEDOUT; }
    p->wait_kind=WAIT_PI;p->wait_pid=(uint64_t)found;
    p->state=PROC_BLOCKED;p->frame=*frame;
    __asm__ volatile("fxsave64 %0":"=m"(p->fpu)::"memory");
    cpu->active=NULL;
    load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100,0);
    x86_unlock(sg);
    if (!switch_to_next_in_trap(frame)) {
        x86_enter_idle(cpu->sched_rsp);
    }
    *switched=true;
    return 0;
}

static int64_t syscall_dispatch(struct process *p,struct x86_frame *frame,bool *switched)
{
    uint64_t number=frame->rax,a=frame->rdi,b=frame->rsi,c=frame->rdx;
    switch (number) {
    case UOS_SYS_PIPE_RUN:case UOS_SYS_PIPE_APPEND:case UOS_SYS_PIPE_CHAIN:
        return start_pipeline(p,frame,switched);
    case UOS_SYS_FORK:case UOS_SYS_SPAWN:case UOS_SYS_SPAWN_EX:
        return start_child(p,frame,number==UOS_SYS_FORK);
    case UOS_SYS_EXEC:
        return replace_process(p,frame);
    case UOS_SYS_WAIT:
        if (!a) { return UOS_ECHILD; }
        return block_wait_locked(p,frame,a,false,switched);
    case UOS_SYS_THREAD_CREATE:
        return create_thread(p,frame);
    case UOS_SYS_THREAD_JOIN:
        if (!a) { return UOS_ECHILD; }
        return block_wait_locked(p,frame,a,true,switched);
    case UOS_SYS_GETPID:
    case UOS_SYS_GETTID:
        return (int64_t)p->pid;
    case UOS_SYS_YIELD:
        frame->rax=0;
        yield_to_scheduler(p,frame,switched);
        return 0;
    case UOS_SYS_TIME_MS:
        return (int64_t)now_ms();
    case UOS_SYS_TIME_US:
        return (int64_t)now_us();
    case UOS_SYS_SLEEP_MS: {
        if (a>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        uint64_t end=now_ms()+a;
        while (now_ms()<end) {
            poll_net();
            if (p->cancel_pending || (p->deadline_tick && now_ticks()>=p->deadline_tick)) { return UOS_EINTR; }
            __asm__ volatile("sti; pause; cli":::"memory");
        }
        return 0;
    }
    case UOS_SYS_CHILD_POLL: {
        struct uos_child_info info={0};
        struct x86_lock_guard sg=x86_lock(&sched_lock);
        struct process *child=find_process_locked(a);
        if (!child || child->parent_pid!=p->pid || child->is_thread) { x86_unlock(sg);return UOS_ECHILD; }
        info.pid=child->pid;
        info.state=child->state==PROC_ZOMBIE ? UOS_PROCESS_EXITED :
                    child->record_until ? UOS_PROCESS_FILE_LOCK_WAIT :
                    child->state==PROC_RUNNING ? UOS_PROCESS_RUNNING : UOS_PROCESS_READY;
        info.finished=child->state==PROC_ZOMBIE ? 1 : 0;
        info.exit_code=(int32_t)child->exit_status;
        x86_unlock(sg);
        return copy_to_user(p->mm,b,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_SIGNAL_SEND: {
        if (b!=UOS_SIGUSR1) { return UOS_ERROR; }
        struct x86_lock_guard guard=x86_lock(&sched_lock);
        struct process *child=find_process_locked(a);
        int64_t result=UOS_ECHILD;
        if (child && child->parent_pid==p->pid && child->state!=PROC_ZOMBIE) {
            result=UOS_ERROR;
            if (child->record_until) { child->record_interrupted=true;result=0; }
        }
        x86_unlock(guard);
        return result;
    }
    case UOS_SYS_CHILD_CANCEL: {
        struct x86_lock_guard sg=x86_lock(&sched_lock);
        struct process *child=find_process_locked(a);
        if (!child || child->parent_pid!=p->pid) { x86_unlock(sg);return UOS_ECHILD; }
        if (child->state!=PROC_ZOMBIE) {
            child->cancel_pending=true;
            if (child->state==PROC_RUNNING) { x86_resched_cpu(child->last_cpu); }
        }
        x86_unlock(sg);
        return 0;
    }
    case UOS_SYS_CHILD_FAULT:case UOS_SYS_CHILD_CORE: {
        struct uos_fault_info info={0};
        struct uos_child_core core;
        struct x86_lock_guard sg=x86_lock(&sched_lock);
        struct process *child=find_process_locked(a);
        if (!child || child->parent_pid!=p->pid || child->is_thread) { x86_unlock(sg);return UOS_ECHILD; }
        if (child->state!=PROC_ZOMBIE) { x86_unlock(sg);return number==UOS_SYS_CHILD_CORE ? UOS_EAGAIN : UOS_ECHILD; }
        if (number==UOS_SYS_CHILD_CORE) {
            if (c!=sizeof(core) || frame->r10) { x86_unlock(sg);return UOS_ERROR; }
            if (!child->core.version) { x86_unlock(sg);return UOS_ENOENT; }
            core=child->core;
            x86_unlock(sg);
            return copy_to_user(p->mm,b,&core,sizeof(core)) ? 0 : UOS_EFAULT;
        }
        info.pid=child->pid;
        info.reason=child->faulted ? UOS_STOP_FAULT : UOS_STOP_EXIT;
        info.code=(uint32_t)child->exit_status;
        if (child->faulted) {
            info.esr=child->core.fault.esr;
            info.far=child->core.fault.flags&UOS_FAULT_FAR_VALID ? child->core.fault.far : child->core.fault.pc;
            info.flags=UOS_FAULT_FAR_VALID;
        }
        x86_unlock(sg);
        return copy_to_user(p->mm,b,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_ALLOC_PAGES:
        if (!a || a>16) { return UOS_ERROR; }
        return vm_map(p->mm,0,a*PAGE,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,NULL);
    case UOS_SYS_FREE_PAGES:
        return vm_unmap_region(p->mm,a,0,true);
    case UOS_SYS_RESIZE_PAGES:
        return vm_resize_region(p->mm,a,b);
    case UOS_SYS_MMAP:
        return frame->r10&UOS_MAP_ANON ? vm_map(p->mm,a,b,c,frame->r10,NULL) : vm_map_file(p,frame);
    case UOS_SYS_MSYNC: {
        if (!b || a%PAGE || b%PAGE || b>UINT64_MAX-a) { return UOS_ERROR; }
        struct x86_lock_guard guard=x86_lock(&vm_lock);
        bool covered=false;
        for (unsigned i=0;i<VM_REGION_MAX;++i) {
            const struct vm_region *r=&p->mm->regions[i];
            if (r->used && a>=r->base && a+b<=r->base+(uint64_t)r->pages*PAGE) { covered=true;break; }
        }
        x86_unlock(guard);
        return covered ? 0 : UOS_ENOENT;
    }
    case UOS_SYS_MUNMAP:
        return vm_unmap_region(p->mm,a,b,false);
    case UOS_SYS_MPROTECT:
        return vm_protect_region(p->mm,a,b,c);
    case UOS_SYS_FUTEX_WAIT:case UOS_SYS_FUTEX_WAKE:
        return pi_futex_call(p,frame,number==UOS_SYS_FUTEX_WAKE,switched);
    case UOS_SYS_SCHED_CONTROL: {
        bool resched=false;
        int64_t r=sched_control_call(p,frame,&resched);
        if (!r && resched) {
            frame->rax=0;
            yield_to_scheduler(p,frame,switched);
            return 0;
        }
        return r;
    }
    case UOS_SYS_TERMINAL:
        if (a==UOS_TERMINAL_CPU_TIME) {
            struct uos_cpu_time sample={.elapsed=now_ticks(),.online=x86_cpu_online_mask()};
            unsigned count=x86_cpu_count();
            for (unsigned i=0;i<X86_CPU_STATS_MAX && i<count;++i) {
                const struct cpu_local *cpu=x86_cpu_by_slot(i);
                sample.user[i]=cpu ? __atomic_load_n(&cpu->user_ticks,__ATOMIC_RELAXED) : 0;
            }
            return copy_to_user(p->mm,b,&sample,sizeof(sample)) ? 0 : UOS_EFAULT;
        }
        if (a==UOS_TERMINAL_GET_MODE) { return UOS_TTY_DEFAULT; }
        if (a==UOS_TERMINAL_SET_MODE) { return 0; }
        return UOS_ENOTTY;
    case UOS_SYS_ARGC:
        return p->args.count;
    case UOS_SYS_ARG: {
        if (a>=p->args.count) { return UOS_ENOENT; }
        const char *text=p->args.bytes+p->args.offset[a];
        size_t count=0;
        while (text[count]) { ++count; }
        if (c<=count) { return UOS_EFAULT; }
        return copy_to_user(p->mm,b,text,count+1) ? (int64_t)count : UOS_EFAULT;
    }
    case UOS_SYS_GETCWD:
        if (b<2) { return UOS_EFAULT; }
        return copy_to_user(p->mm,a,"/",2) ? 1 : UOS_EFAULT;
    case UOS_SYS_ENV_GET: {
        if (a<USER_BASE || !b || b>64) { return UOS_ENOENT; }
        char name[65];
        if (!copy_from_user(p->mm,name,a,(size_t)b)) { return UOS_EFAULT; }
        name[b]=0;
        if (b!=4 || name[0]!='P' || name[1]!='A' || name[2]!='T' || name[3]!='H') { return UOS_ENOENT; }
        static const char path[]="/boot";
        if (frame->r10<sizeof(path)) { return UOS_ENOSPC; }
        return copy_to_user(p->mm,c,path,sizeof(path)) ? (int64_t)(sizeof(path)-1) : UOS_EFAULT;
    }
    case UOS_SYS_NUMBERED_FD: {
        if (a==UOS_NFD_OPEN) {
            unsigned fd=next_numbered_slot(p);
            if (!fd) { return UOS_ENOSPC; }
            struct x86_frame open={.rax=UOS_SYS_OPEN,.rdi=b,.rsi=c,.rdx=frame->r10};
            int64_t handle=data_io(p,&open);
            if (handle<0) { return handle; }
            struct data_handle *file=&p->files[handle-1];
            file->numbered=fd;
            if (!file->boot && data_v7.inode_count) {
                struct x86_lock_guard guard=x86_lock(&fs_lock);
                enum fs_result result=ourfs_v7_file_id(&data_v7,file->path,&file->record_inode);
                if (result==FS_NOT_FOUND && (file->flags&UOS_CREATE)) {
                    result=v7_mutation(UOS_SYS_REPLACE,0,file->path,NULL,0,NULL,0);
                    if (result==FS_OK) { result=ourfs_v7_file_id(&data_v7,file->path,&file->record_inode); }
                }
                if (result==FS_OK) { ++record_open_refs[file->record_inode]; }
                x86_unlock(guard);
                if (result!=FS_OK) {
                    if (file->buf) { (void)kheap_free(file->buf); }
                    *file=(struct data_handle){0};
                    return data_result(result);
                }
            }
            return fd;
        }
        unsigned handle=numbered_file_slot(p,b);
        if (handle && a==UOS_NFD_LOCK) { return record_call(p,frame,handle,switched); }
        if (handle) {
            struct x86_frame call={.rdi=handle,.rsi=c,.rdx=frame->r10};
            switch (a) {
            case UOS_NFD_READ:call.rax=UOS_SYS_READ;break;
            case UOS_NFD_WRITE:call.rax=UOS_SYS_WRITE_FILE;break;
            case UOS_NFD_SEEK:call.rax=UOS_SYS_SEEK;break;
            case UOS_NFD_CLOSE:call.rax=UOS_SYS_CLOSE;break;
            case UOS_NFD_FSTAT:if (frame->r10) { return UOS_ERROR; }call.rax=UOS_SYS_FSTAT;break;
            case UOS_NFD_SYNC: {
                struct data_handle *file=&p->files[handle-1];
                int64_t result=file->writable ? commit_process_file(file,NULL) : 0;
                if (result) { return result; }
                call.rax=UOS_SYS_SYNC;break;
            }
            default:return UOS_ERROR;
            }
            return data_io(p,&call);
        }
        if (a==UOS_NFD_FSTAT) { return UOS_EBADF; }
        if ((a==UOS_NFD_READ && b==0) || (a==UOS_NFD_WRITE && (b==1 || b==2))) {
            return standard_io(p,frame,(unsigned)b,c,frame->r10,switched);
        }
        if (a==UOS_NFD_CLOSE && b<3 && p->pipe_stage) {
            unsigned bit=1u<<(unsigned)b;
            if (p->closed_streams&bit) { return UOS_EBADF; }
            p->closed_streams|=bit;
            if (b<2) {
                struct x86_lock_guard guard=x86_lock(&sched_lock);
                close_stage_endpoint_locked(p,b==0);
                wake_pipe_waiters_locked(now_ticks());
                x86_unlock(guard);
            }
            return 0;
        }
        return numbered_tcp_call(p,frame);
    }
    case UOS_SYS_READLINE:case UOS_SYS_READLINE_EDIT:
        return readline(p,a,b);
    case UOS_SYS_STDIN:return standard_io(p,frame,0,a,b,switched);
    case UOS_SYS_WRITE:return standard_io(p,frame,1,a,b,switched);
    case UOS_SYS_STAT: {
        if (c<USER_BASE || !b || b>=RAMFS_PATH_MAX) { return UOS_EFAULT; }
        char path[RAMFS_PATH_MAX];
        struct uos_entry info={0};
        if (boot_path_copy(p->mm,a,b,path)) {
            if (path[0]=='/' && !path[1]) { info.type=UOS_DIRECTORY; }
            else {
                struct fat32_entry entry;
                struct x86_lock_guard fg=x86_lock(&fs_lock);
                enum fs_result r=fat32_lookup(&boot_volume,path,&entry);
                x86_unlock(fg);
                if (r!=FS_OK) { return data_result(r); }
                info.type=entry.directory ? UOS_DIRECTORY : UOS_FILE;
                info.bytes=entry.size;
                memcpy(info.name,entry.alias,sizeof(entry.alias));
            }
            return copy_to_user(p->mm,c,&info,sizeof(info)) ? 0 : UOS_EFAULT;
        }
        if (data_path(p->mm,a,b,path)) {
            struct x86_lock_guard fg=x86_lock(&fs_lock);
            bool dir=false;uint64_t bytes=0;
            enum fs_result r=data_v7.inode_count ? ourfs_v7_stat(&data_v7,path,&dir,&bytes) :
                data_volume.ready ? persist_stat(&data_volume,path,&dir) : FS_NOT_FOUND;
            x86_unlock(fg);
            if (r!=FS_OK) { return data_result(r); }
            info.type=dir ? UOS_DIRECTORY : UOS_FILE;
            info.bytes=bytes;
            return copy_to_user(p->mm,c,&info,sizeof(info)) ? 0 : UOS_EFAULT;
        }
        if (!copy_from_user(p->mm,path,a,(size_t)b)) { return UOS_EFAULT; }
        path[b]=0;
        struct fs_metadata meta;
        struct x86_lock_guard fg=x86_lock(&fs_lock);
        enum fs_result r=ramfs_metadata(path,&meta);
        x86_unlock(fg);
        if (r!=FS_OK) { return data_result(r); }
        info.type=(meta.mode&FS_MODE_TYPE)==FS_MODE_DIR ? UOS_DIRECTORY : UOS_FILE;
        info.bytes=meta.bytes;
        return copy_to_user(p->mm,c,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_OPEN:case UOS_SYS_READ:case UOS_SYS_PREAD:case UOS_SYS_WRITE_FILE:case UOS_SYS_PWRITE:case UOS_SYS_FSTAT:
    case UOS_SYS_CLOSE:case UOS_SYS_SEEK:case UOS_SYS_SYNC:case UOS_SYS_REPLACE:case UOS_SYS_MKDIR:
    case UOS_SYS_REMOVE:case UOS_SYS_RENAME:case UOS_SYS_VFS_CONTROL:
        return data_io(p,frame);
    case UOS_SYS_UDP_OPEN:case UOS_SYS_UDP_SEND:case UOS_SYS_UDP_RECV:case UOS_SYS_UDP_CLOSE:
    case UOS_SYS_TCP_OPEN:case UOS_SYS_TCP_LISTEN:case UOS_SYS_TCP_ACCEPT:case UOS_SYS_TCP_STATUS:
    case UOS_SYS_TCP_WRITE:case UOS_SYS_TCP_READ:case UOS_SYS_TCP_SHUTDOWN:case UOS_SYS_TCP_CLOSE:
    case UOS_SYS_NET_STATS:case UOS_SYS_SOCKET_INFO:
        return net_syscall(p,frame);
    case UOS_SYS_EVENT_WAIT:
        return event_wait_call(p,frame,switched);
    default:return UOS_ERROR;
    }
}

static void print_hex64(uint64_t value)
{
    static const char digits[]="0123456789abcdef";
    char buf[17];
    for (unsigned i=0;i<16;++i) { buf[15-i]=digits[(value>>(i*4))&15]; }
    buf[16]=0;
    x86_console_print(buf);
}

static _Noreturn void fault_detail(const char *tag,const struct x86_frame *frame,uint64_t cr2)
{
    x86_console_print(tag);
    if (frame) {
        x86_console_print(" v=");print_hex64(frame->vector);
        x86_console_print(" e=");print_hex64(frame->error);
        x86_console_print(" rip=");print_hex64(frame->rip);
        x86_console_print(" cs=");print_hex64(frame->cs);
        x86_console_print(" rsp=");print_hex64(frame->rsp);
        x86_console_print(" cr2=");print_hex64(cr2);
    }
    x86_console_print("\n");
    x86_fault();
}

void x86_dispatch(struct x86_frame *frame)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct process *p=cpu->active;
    if (!p) { fault_detail("dispatch-no-active",frame,0); }
    if (frame->rflags&0x200u) { __asm__ volatile("sti":::"memory"); }
    if (p->pipe_stage && now_ticks()>=p->deadline_tick) {
        terminate_current(frame,EXIT_TIMEOUT,false);
        return;
    }
    if (frame->rax==UOS_SYS_EXIT) {
        terminate_current(frame,(unsigned)(frame->rdi&255),false);
        return;
    }
    bool switched=false;
    int64_t ret=syscall_dispatch(p,frame,&switched);
    if (!switched) { frame->rax=(uint64_t)ret; }
    (void)x86_irq_save();
    p=cpu->active;
    if (!p || !check_user_code(p->mm,frame->rip)) { fault_detail("dispatch-bad-rip",frame,0); }
}

static void handle_user_fault(struct x86_frame *frame,uint64_t vector,uint64_t cr2)
{
    struct cpu_local *cpu=x86_this_cpu();
    struct process *p=cpu->active;
    if (frame->rflags&0x200u) { __asm__ volatile("sti":::"memory"); }
    if (vector==14 && p && (frame->error&7)==7 && cr2>=USER_BASE && cr2-USER_BASE<USER_SLOTS*PAGE) {
        unsigned slot=(unsigned)((cr2-USER_BASE)/PAGE);
        bool shootdown=false;
        struct x86_lock_guard vg=x86_lock(&vm_lock);
        uint64_t cr3=(uintptr_t)p->mm->pml4;
        bool ok=break_cow_locked(p->mm,slot,&shootdown);
        x86_unlock(vg);
        if (ok) {
            if (shootdown) { x86_tlb_shootdown(cr3,USER_BASE+(uint64_t)slot*PAGE,1); }
            (void)x86_irq_save();
            return;
        }
    }
    if (!p || (!p->parent_pid && !p->is_thread)) { fault_detail("user-fault-root",frame,cr2); }
    p->core=(struct uos_child_core){.version=UOS_CORE_VERSION,.architecture=UOS_CORE_X86_64,.register_count=15,
        .fault={.pid=p->pid,.pc=frame->rip,.esr=frame->error,.far=vector==14 ? cr2 : 0,.reason=UOS_STOP_FAULT,
            .code=EXIT_FAULT,.flags=vector==14 ? UOS_FAULT_FAR_VALID : 0},.stack_pointer=frame->rsp,.status=frame->rflags};
    memcpy(p->core.registers,frame,15*sizeof(uint64_t));
    memcpy(p->core.image_sha256,p->mm->image_sha256,sizeof(p->core.image_sha256));
    terminate_current(frame,EXIT_FAULT,true);
}

static void handle_timer_irq(struct x86_frame *frame)
{
    x86_lapic[0xb0/4]=0;
    struct cpu_local *cpu=x86_this_cpu();
    if (cpu->is_bsp) {
        uint64_t tick=__atomic_add_fetch(&x86_ticks,1,__ATOMIC_RELAXED);
        struct x86_lock_guard guard=x86_lock(&sched_lock);
        wake_pipe_waiters_locked(tick);
        for (unsigned i=0;i<sizeof(processes)/sizeof(*processes);++i) {
            struct process *p=&processes[i];
            if (p->state!=PROC_BLOCKED || (p->wait_kind!=WAIT_EVENT && p->wait_kind!=WAIT_RECORD)) { continue; }
            p->state=PROC_RUNNABLE;p->wait_kind=WAIT_NONE;
            wakeup_idle_cpu_locked(p->affinity);
        }
        x86_unlock(guard);
    }
    ++cpu->ticks;
    if ((frame->cs&3)!=3 || !cpu->active) { return; }

    __atomic_add_fetch(&cpu->user_ticks,1,__ATOMIC_RELAXED);
    struct process *p=cpu->active;
    uint64_t t=now_ticks();
    if (p->cancel_pending) { terminate_current(frame,EXIT_CANCEL,false);return; }
    if (p->deadline_tick && t>=p->deadline_tick) { terminate_current(frame,EXIT_TIMEOUT,false);return; }

    struct x86_lock_guard sg=x86_lock(&sched_lock);
    bool disallowed=!(p->affinity&(1u<<cpu->slot));
    bool need_preempt=disallowed || !p->slice_left || --p->slice_left==0;
    if (need_preempt) {
        struct process *next=pick_next_locked(cpu->slot);
        if (next) {
            p->frame=*frame;
            __asm__ volatile("fxsave64 %0":"=m"(p->fpu)::"memory");
            p->state=PROC_RUNNABLE;
            next->state=PROC_RUNNING;
            next->last_cpu=cpu->slot;
            next->visited_mask|=1u<<cpu->slot;
            next->slice_left=QUANTUM_TICKS;
            cpu->active=next;
            *frame=next->frame;
            __asm__ volatile("fxrstor64 %0"::"m"(next->fpu):"memory");
            load_mm_cr3(next->mm);
            x86_wrmsr(0xc0000100,next->fs_base);
            if (disallowed) { wakeup_idle_cpu_locked(p->affinity); }
            x86_unlock(sg);
            return;
        }
        if (disallowed) {
            p->frame=*frame;
            __asm__ volatile("fxsave64 %0":"=m"(p->fpu)::"memory");
            p->state=PROC_RUNNABLE;
            cpu->active=NULL;
            load_mm_cr3(NULL);
            x86_wrmsr(0xc0000100,0);
            wakeup_idle_cpu_locked(p->affinity);
            x86_unlock(sg);
            x86_enter_idle(cpu->sched_rsp);
        }
        p->slice_left=QUANTUM_TICKS;
    }
    x86_unlock(sg);
}

static void handle_resched_irq(struct x86_frame *frame)
{
    x86_lapic[0xb0/4]=0;
    struct cpu_local *cpu=x86_this_cpu();
    if ((frame->cs&3)!=3 || !cpu->active) { return; }
    struct process *p=cpu->active;
    if (p->cancel_pending) { terminate_current(frame,EXIT_CANCEL,false);return; }
    if (!(p->affinity&(1u<<cpu->slot))) {
        struct x86_lock_guard sg=x86_lock(&sched_lock);
        p->frame=*frame;
        __asm__ volatile("fxsave64 %0":"=m"(p->fpu)::"memory");
        p->state=PROC_RUNNABLE;
        cpu->active=NULL;
        load_mm_cr3(NULL);
        x86_wrmsr(0xc0000100,0);
        wakeup_idle_cpu_locked(p->affinity);
        x86_unlock(sg);
        if (!switch_to_next_in_trap(frame)) {
            x86_enter_idle(cpu->sched_rsp);
        }
    }
}

void x86_interrupt(struct x86_frame *frame)
{
    uint64_t vector=frame->vector;
    if (vector==X86_TIMER_VECTOR) { handle_timer_irq(frame);return; }
    if (vector==X86_UART_VECTOR) {
        out8(COM+1,0);
        __atomic_add_fetch(&x86_uart_irqs,1,__ATOMIC_RELEASE);
        x86_lapic[0xb0/4]=0;
        return;
    }
    if (vector==X86_WORKER_VECTOR) {
        x86_worker_handle_ipi();
        x86_lapic[0xb0/4]=0;
        return;
    }
    if (vector==X86_TLB_VECTOR) {
        x86_tlb_handle_ipi();
        x86_lapic[0xb0/4]=0;
        return;
    }
    if (vector==X86_RESCHED_VECTOR) {
        handle_resched_irq(frame);
        return;
    }
    uint64_t cr2=0;
    if (vector==14) { __asm__ volatile("mov %%cr2,%0":"=r"(cr2)); }
    if ((frame->cs&3)==3) {
        handle_user_fault(frame,vector,cr2);
        return;
    }
    fault_detail("kernel-exc",frame,cr2);
}

static bool calibrate_pm_clock(const struct acpi_pc *platform)
{
    if (!platform) { return false; }
    uint16_t port=acpi_pc_io_port(&platform->pm_timer,4,3);
    unsigned bits=platform->pm_timer_bits;
    if (!port || (bits!=24 && bits!=32)) { return false; }
    const unsigned interval=ACPI_PM_TIMER_HZ/100;
    x86_lapic[0x320/4]=(1u<<16)|X86_TIMER_VECTOR;
    x86_lapic[0x380/4]=UINT32_MAX;
    uint32_t first=in32(port),apic_first=x86_lapic[0x390/4];
    uint64_t tsc_first=read_tsc();
    for (unsigned i=0;i<250000;++i) {
        uint32_t elapsed=acpi_pc_timer_delta(first,in32(port),bits);
        if (elapsed<interval) { continue; }
        uint32_t ticks=apic_first-x86_lapic[0x390/4];
        uint64_t cycles=read_tsc()-tsc_first;
        if (elapsed>2*interval || ticks>20000000 || cycles>200000000) { break; }
        uint32_t reload=(uint64_t)ticks*interval/elapsed;
        uint64_t per_us=cycles*ACPI_PM_TIMER_HZ/(UINT64_C(1000000)*elapsed);
        if (reload<100 || !per_us) { break; }
        x86_timer_reload=reload;
        x86_tsc_per_us=per_us;
        return true;
    }
    return false;
}

static void interrupt_init(unsigned bsp_lapic,const struct acpi_pc *platform)
{
    for (unsigned vector=0;vector<32;++vector) { x86_gate(vector,x86_exc_stubs[vector]); }
    for (unsigned vector=32;vector<256;++vector) { x86_gate(vector,x86_exc_stubs[0]); }
    x86_gate(X86_TIMER_VECTOR,x86_timer_entry);
    x86_gate(X86_UART_VECTOR,x86_uart_entry);
    x86_gate(X86_WORKER_VECTOR,x86_worker_ipi);
    x86_gate(X86_TLB_VECTOR,x86_tlb_ipi);
    x86_gate(X86_RESCHED_VECTOR,x86_resched_ipi);
    x86_gate(0xff,x86_spurious_entry);
    x86_load_idt();

    if (!platform || platform->legacy_pic) { out8(0x21,0xff);out8(0xa1,0xff); }
    struct acpi_pc_ioapic legacy={.address=0xfec00000};
    const struct acpi_pc_ioapic *controllers=platform ? platform->ioapic : &legacy;
    unsigned count=platform ? platform->ioapic_count : 1;
    unsigned gsi=platform ? platform->com1_gsi : UART_IRQ;
    unsigned flags=platform ? platform->com1_flags : 0;
    volatile uint32_t *io=NULL;
    unsigned pins=0,uart_pin=0;
    for (unsigned index=0;index<count;++index) {
        const struct acpi_pc_ioapic *entry=&controllers[index];
        if (entry->address<0xfec00000 || entry->address>=0xfee00000 || gsi<entry->gsi) { continue; }
        volatile uint32_t *candidate=(void *)(uintptr_t)entry->address;
        candidate[0]=1;
        unsigned n=((candidate[4]>>16)&255)+1;
        if (n<=120 && gsi-entry->gsi<n) {
            if (io) { x86_fault_msg("FAIL: overlapping I/O APIC UART routes.\n"); }
            io=candidate;pins=n;uart_pin=gsi-entry->gsi;
        }
    }
    if (!io) { x86_fault_msg("FAIL: COM1 has no supported I/O APIC route.\n"); }
    for (unsigned pin=0;pin<pins;++pin) {
        io[0]=0x10+2*pin;io[4]=1u<<16;
    }
    x86_lapic[0xf0/4]=0x1ff;
    x86_lapic[0x3e0/4]=3;
    bool calibrated=calibrate_pm_clock(platform);
    x86_lapic[0x320/4]=X86_TIMER_VECTOR;
    x86_tsc_base=read_tsc();
    x86_lapic[0x380/4]=x86_timer_reload;
    while (!__atomic_load_n(&x86_ticks,__ATOMIC_RELAXED)) {
        __asm__ volatile("sti; hlt; cli":::"memory");
    }
    if (!calibrated) {
        uint64_t elapsed_tsc=read_tsc()-x86_tsc_base;
        x86_tsc_per_us=elapsed_tsc>=10000 ? elapsed_tsc/10000ULL : 1;
    }
    x86_console_print(calibrated ? "X86_CLOCK_V1 source=acpi-pm-timer\n" : "X86_CLOCK_V1 source=legacy-apic\n");
    x86_lapic[0x320/4]=1u<<16|X86_TIMER_VECTOR;
    unsigned route=X86_UART_VECTOR|((flags&3)==3 ? 1u<<13 : 0)|((flags&12)==12 ? 1u<<15 : 0);
    io[0]=0x11+2*uart_pin;io[4]=(uint32_t)bsp_lapic<<24;
    io[0]=0x10+2*uart_pin;io[4]=route;
    out8(COM+1,2);
    __asm__ volatile("sti":::"memory");
    (void)x86_wait_u32(&x86_uart_irqs,1,true,300);
    __asm__ volatile("cli":::"memory");
    io[0]=0x10+2*uart_pin;io[4]=1u<<16|route;
    if (x86_uart_irqs!=1) { x86_fault(); }
    x86_console_print("PASS: x86_64 IDT, IOAPIC UART IRQ and local APIC timer.\n");
}

static void shared_kernel_init(struct memory_range arena)
{
    struct memory_map map={.ram={arena},.ram_count=1};
    uint64_t workspace;
    if (!memory_claim_pmm(&map,&workspace) ||
        !pages_init(&map,(void *)(uintptr_t)workspace,memory_pmm_workspace_bytes(&map)) ||
        !heap_init() || ramfs_init("qemu-x86_64")!=FS_OK) { x86_fault(); }
    static const char expected[]="shared kernel storage";
    const char *data;size_t length;
    if (ramfs_write(0,"/tmp/probe",expected,sizeof(expected))!=FS_OK ||
        ramfs_read(0,"/tmp/probe",&data,&length)!=FS_OK || length!=sizeof(expected)) { x86_fault(); }
    for (size_t i=0;i<length;++i) { if (data[i]!=expected[i]) { x86_fault(); } }
    if (ramfs_remove(0,"/tmp/probe",false)!=FS_OK || !kheap_check()) { x86_fault(); }
    x86_console_print("PASS: x86_64 shared buddy PMM, slab heap, and RAMFS.\n");
}

static bool boot_window(uint64_t address,uint64_t bytes)
{ return address && address<UINT64_C(0x100000000) && bytes<=UINT64_C(0x100000000)-address; }

static uint32_t boot_u32(const void *address)
{ uint32_t value;memcpy(&value,address,sizeof(value));return value; }

static uint64_t boot_u64(const void *address)
{ uint64_t value;memcpy(&value,address,sizeof(value));return value; }

static bool boot_add_ram(struct memory_map *map,uint64_t start,uint64_t size)
{
    if (map->ram_count==MEMORY_MAX_RAM || !size || size>UINT64_MAX-start) { return false; }
    map->ram[map->ram_count++]=(struct memory_range){start,size};
    return true;
}

static bool boot_e820(struct memory_map *map,struct memory_range table,unsigned stride)
{
    if (!boot_window(table.base,table.size) || table.size>65536) { return false; }
    const unsigned char *bytes=(const void *)(uintptr_t)table.base;
    for (uint64_t at=0;at<table.size;) {
        unsigned skip=stride ? 0 : 4;
        if (table.size-at<20u+skip) { return false; }
        uint64_t length=stride ? stride : (uint64_t)boot_u32(bytes+at)+4;
        if (length<20+skip || length>table.size-at) { return false; }
        const unsigned char *entry=bytes+at+skip;
        uint64_t start=boot_u64(entry),size=boot_u64(entry+8);
        if (size && (boot_u32(entry+16)==1 ? !boot_add_ram(map,start,size) :
            !memory_reserve(map,start,size,"multiboot reserved"))) { return false; }
        at+=length;
    }
    return map->ram_count!=0;
}

static bool multiboot_map(uint32_t magic,const unsigned char *info,struct platform_boot *boot,struct memory_map *map)
{
    uint64_t base=(uintptr_t)info;
    if (!boot_window(base,magic==0x2badb002 ? 52 : 8)) { return false; }
    if (magic==0x2badb002) {
        unsigned flags=boot_u32(info);
        if (flags&64) {
            boot->table=(struct memory_range){boot_u32(info+48),boot_u32(info+44)};
            return boot_e820(map,boot->table,0);
        }
        boot->table=(struct memory_range){base,12};
        return (flags&1) && boot_add_ram(map,0x100000,(uint64_t)boot_u32(info+8)*1024);
    }
    uint32_t size=boot_u32(info);
    if (size<16 || size>65536 || !boot_window(base,size) || (base&7) || (size&7)) { return false; }
    boot->table=(struct memory_range){base,size};
    uint64_t upper=0;
    bool has_map=false;
    for (uint32_t at=8;at+8<=size;) {
        unsigned type=boot_u32(info+at), length=boot_u32(info+at+4);
        if (length<8 || length>size-at) { return false; }
        if (!type) { return length==8 && at+8==size && (has_map || boot_add_ram(map,0x100000,upper)); }
        if (type==4 && length==16) { upper=(uint64_t)boot_u32(info+at+12)*1024; }
        if (type==6) {
            if (has_map || length<16) { return false; }
            unsigned stride=boot_u32(info+at+8);
            if (stride<24 || (length-16)%stride || boot_u32(info+at+12) ||
                !boot_e820(map,(struct memory_range){base+at+16,length-16},stride)) { return false; }
            has_map=true;
        }
        at+=(length+7)&~7u;
    }
    return false;
}

static bool timer_probe(void)
{
    uint64_t start=now_us(),initial=now_ticks();
    x86_lapic[0x320/4]=X86_TIMER_VECTOR;
    x86_lapic[0x380/4]=x86_timer_reload;
    while (now_ticks()==initial && now_us()-start<500000) {
        __asm__ volatile("sti; pause; cli":::"memory");
    }
    stop_all_timers();
    return now_ticks()!=initial;
}

static bool permissions_probe(void)
{
    struct addr_space *mm=mm_alloc_new();
    if (!mm) { return false; }
    struct x86_lock_guard guard=x86_lock(&vm_lock);
    bool ok=map_user_page_locked(mm,0,0) && map_user_page_locked(mm,1,WRITABLE|NOEXEC) &&
        !(mm->pt[0]&(WRITABLE|NOEXEC)) && (mm->pt[1]&(WRITABLE|NOEXEC))==(WRITABLE|NOEXEC) && !mm->pt[2];
    x86_unlock(guard);
    mm_release(mm);
    return ok;
}

static enum platform_result ipi_probe(void)
{
    if (!(x86_cpu_online_mask()&(x86_cpu_online_mask()-1))) { return PLATFORM_SKIP; }
    x86_verify_tlb_shootdown();
    return PLATFORM_PASS;
}

static void shutdown_request(void *context)
{
    (void)context;
    struct x86_lock_guard guard=x86_lock(&power_event_lock);
    for (unsigned i=0;i<2;++i) {
        const struct power_event_bank *bank=&power_events[i];
        if (bank->port && !bank->enabled_before) {
            uint16_t enable=bank->port+2;
            out16(enable,in16(enable)&~POWER_BUTTON);
        }
    }
    x86_unlock(guard);
    x86_console_print("X86_CONSOLE_IDLE_V1 waits=");
    print_hex64(__atomic_load_n(&console_idle_waits,__ATOMIC_RELAXED));x86_console_print("\n");
    out8(0xf4,0x10);
}
static const struct platform_ops x86_ops={now_us,timer_probe,permissions_probe,ipi_probe,shutdown_request};

static bool efi_memory_valid(const struct x86_efi_handoff *boot)
{
    uint64_t stride=boot->descriptor_bytes;
    bool arena=false,trampoline=false;
    for (uint64_t at=0;at<boot->map_bytes;at+=stride) {
        struct efi_descriptor row;
        memcpy(&row,(const void *)(uintptr_t)(boot->map+at),sizeof(row));
        if ((row.physical&(PAGE-1)) || !row.pages || row.pages>(UINT64_MAX-row.physical)/PAGE) { return false; }
        uint64_t end=row.physical+row.pages*PAGE;
        for (uint64_t prior=0;prior<at;prior+=stride) {
            struct efi_descriptor other;
            memcpy(&other,(const void *)(uintptr_t)(boot->map+prior),sizeof(other));
            if (other.physical<end && row.physical<other.physical+other.pages*PAGE) { return false; }
        }
        if (row.type!=2) { continue; }
        arena|=row.physical<=boot->arena && boot->arena+ARENA_BYTES<=end;
        trampoline|=row.physical<=0x8000 && end>=0x8000+PAGE;
    }
    return arena && trampoline;
}

static bool efi_gop_render(const struct x86_efi_handoff *boot)
{
    if (boot->format>1 || boot->stride>UINT32_MAX/4 || boot->framebuffer<0x10000000 ||
        boot->framebuffer>=UINT64_C(0x100000000) || boot->framebuffer_bytes>UINT64_C(0x100000000)-boot->framebuffer) { return false; }
    struct fb_mode mode={boot->framebuffer,boot->framebuffer_bytes,boot->width,boot->height,boot->stride*4,
        boot->format ? FB_XRGB8888 : FB_XBGR8888};
    if (!fb_mode_valid(&mode)) { return false; }
    const uint64_t span=UINT64_C(0x200000);
    uint64_t begin=mode.base&~(span-1),limit=(mode.base+mode.size+span-1)&~(span-1);
    for (uint64_t at=0;at<boot->map_bytes;at+=boot->descriptor_bytes) {
        struct efi_descriptor row;
        memcpy(&row,(const void *)(uintptr_t)(boot->map+at),sizeof(row));
        if (row.physical<limit && begin<row.physical+row.pages*PAGE &&
            row.type!=0 && row.type!=11 && row.type!=12) { return false; }
    }
    extern uint64_t x86_pd[];
    for (uint64_t page=begin;page<limit;page+=span) { x86_pd[page/span]|=1u<<4; }
    uint64_t root;
    __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3":"=&r"(root)::"memory");
    size_t count=fb_terminal_cells(&mode);
    if (!count || count>512*270) { return false; }
    fb_cell *cells=kheap_alloc(count*sizeof(*cells));
    struct fb_terminal terminal;
    if (!cells) { return false; }
    if (!fb_terminal_attach(&terminal,&mode,(void *)(uintptr_t)mode.base,cells,count)) {
        (void)kheap_free(cells);return false;
    }
    fb_terminal_pattern(&terminal);
    volatile const uint32_t *pixels=(void *)(uintptr_t)mode.base;
    bool ok=pixels[0]==fb_pixel_color(mode.format,0xff0000) && pixels[mode.width-1]==fb_pixel_color(mode.format,0xffffff);
    fb_terminal_clear(&terminal);
    const char *message="OurOS UEFI framebuffer\nSerial console available.";
    for (;*message;++message) { fb_terminal_putc(&terminal,*message); }
    fb_terminal_repaint(&terminal);
    ok=ok && fb_terminal_codepoint(&terminal,0,0)=='O';
    return kheap_free(cells) && ok;
}

static void acpi_power_inventory(const struct acpi_pc *platform)
{
    uint16_t event_a=acpi_pc_io_port(&platform->pm1_event,4,2);
    uint16_t event_b=acpi_pc_io_port(&platform->pm1b_event,4,2);
    if (event_a && event_b && event_a<event_b+4u && event_b<event_a+4u) { event_b=0; }
    if (platform->fixed_power_button && !platform->hardware_reduced) {
        configure_power_event(&power_events[0],event_a);
        configure_power_event(&power_events[1],event_b);
    }
    x86_console_print("ACPI_PC_POWER_V1 fixed_button=");
    x86_console_print(power_events[0].port || power_events[1].port ? "available" : "unavailable");
    x86_console_print(" battery=unavailable ac=unavailable lid=unavailable suspend=unavailable\n");

    uint16_t control=acpi_pc_io_port(&platform->pm1a,2,2);
    x86_console_print("ACPI_PC_POWER_CAPS_V1 sci=");print_hex64(platform->sci_irq);
    x86_console_print(" hardware_reduced=");x86_console_print(platform->hardware_reduced ? "yes" : "no");
    x86_console_print(" low_power_s0=");x86_console_print(platform->low_power_s0 ? "advertised" : "unadvertised");
    x86_console_print(" acpi_mode=");
    x86_console_print(control ? (in16(control)&1 ? "enabled" : "disabled") : "unavailable");
    x86_console_print("\n");

    uint16_t timer=acpi_pc_io_port(&platform->pm_timer,4,3);
    unsigned bits=platform->pm_timer_bits;
    uint32_t delta=0;
    if (timer && (bits==24 || bits==32)) {
        uint32_t first=in32(timer);
        for (unsigned i=0;i<1024 && !delta;++i) {
            delta=acpi_pc_timer_delta(first,in32(timer),bits);
        }
    }
    x86_console_print("ACPI_PC_PM_TIMER_V1 state=");
    x86_console_print(!timer ? "unavailable" : delta ? "ticking" : "unverified");
    x86_console_print(" port=");print_hex64(timer);
    x86_console_print(" bits=");print_hex64(bits);
    x86_console_print(" delta=");print_hex64(delta);x86_console_print("\n");
}

static void efi_inventory(const struct x86_efi_handoff *boot)
{
    static const char hex[]="0123456789abcdef";
    const struct acpi_pc *p=&boot->platform;
    x86_console_print("UEFI_HANDOFF_V1 map_bytes=");print_hex64(boot->map_bytes);
    x86_console_print(" descriptor_bytes=");print_hex64(boot->descriptor_bytes);
    x86_console_print(" device_path=");
    if (!boot->device_path_bytes) { x86_console_print("unavailable"); }
    for (unsigned i=0;i<boot->device_path_bytes;++i) {
        unsigned b=boot->device_path[i];
        const char digits[]={hex[b>>4],hex[b&15],0};
        x86_console_print(digits);
    }
    x86_console_print("\nUEFI_SECURE_BOOT_V1 state=");
    x86_console_print(boot->secure_boot==EFI_SECURE_ENABLED ? "enabled\n" :
                      boot->secure_boot==EFI_SECURE_DISABLED ? "disabled\n" : "unknown\n");
    x86_console_print("ACPI_PC_V1 cpus=");print_hex64(p->cpu_count);
    x86_console_print(" lapic=");print_hex64(p->lapic);
    x86_console_print(" ioapics=");print_hex64(p->ioapic_count);
    x86_console_print(" com1_gsi=");print_hex64(p->com1_gsi);
    x86_console_print(" pci_roots=");print_hex64(p->pci_count);
    x86_console_print(" spcr=");print_hex64(p->serial.address);
    x86_console_print(" pm1a=");print_hex64(p->pm1a.address);
    x86_console_print(" reset=");print_hex64(p->reset.address);
    x86_console_print("\n");
    acpi_power_inventory(p);
    for (unsigned i=0;i<p->cpu_count;++i) {
        x86_console_print("ACPI_PC_CPU_V1 apic_id=");print_hex64(p->cpu[i]);x86_console_print("\n");
    }
    for (unsigned i=0;i<p->ioapic_count;++i) {
        x86_console_print("ACPI_PC_IOAPIC_V1 address=");print_hex64(p->ioapic[i].address);
        x86_console_print(" gsi_base=");print_hex64(p->ioapic[i].gsi);x86_console_print("\n");
    }
    for (unsigned i=0;i<p->pci_count;++i) {
        const struct acpi_pc_pci *r=&p->pci[i];
        x86_console_print("ACPI_PC_ROOT_V1 segment=");print_hex64(r->segment);
        x86_console_print(" ecam=");print_hex64(r->base);
        x86_console_print(" first_bus=");print_hex64(r->first);
        x86_console_print(" last_bus=");print_hex64(r->last);
        x86_console_print("\n");
    }
}

static _Noreturn void start_first_user(const char *name)
{
    x86_smp_enter_user_mode();
    struct addr_space *mm=mm_alloc_new();
    struct app_args args;
    struct process *p=&processes[0];
    memset(p,0,sizeof(*p));
    memcpy(p->fpu,fpu_default,sizeof(fpu_default));
    if (!mm || !app_args_parse(name,&args) ||
        !load_user(mm,&args,&p->args,&p->frame)) { x86_fault(); }
    p->mm=mm;
    p->pid=__atomic_fetch_add(&next_pid,1,__ATOMIC_RELAXED);
    p->affinity=x86_cpu_online_mask();
    struct x86_lock_guard sg=x86_lock(&sched_lock);
    p->state=PROC_RUNNABLE;
    wakeup_idle_cpu_locked(p->affinity);
    x86_unlock(sg);
    x86_cpu_idle();
}

void x86_main(uint32_t boot_magic,const struct x86_efi_handoff *boot)
{
    struct memory_range arena={ARENA_BASE,ARENA_BYTES};
    struct memory_map map={0};
    struct platform_boot context={.profile="x86-64-qemu-pc",.console_bus="ioport",.console_address=COM,
        .media="virtio-pci",.memory=&map};
    const struct acpi_pc *platform=NULL;
    uart_init();
    if (boot_magic==0x36d76289 || boot_magic==0x2badb002) {
        context.firmware=boot_magic==0x36d76289 ? "multiboot2" : "multiboot1";
        context.table_kind="multiboot";
        if (!multiboot_map(boot_magic,(const void *)boot,&context,&map)) { x86_fault(); }
        x86_console_print(boot_magic==0x36d76289 ? "x86_64 Multiboot2 handoff.\n" : "x86_64 Multiboot1 handoff.\n");
    }
    else if (boot_magic==X86_EFI_MAGIC) {
        if (!boot_window((uintptr_t)boot,sizeof(*boot)) || boot->descriptor_bytes<sizeof(struct efi_descriptor) || !boot->map_bytes ||
            boot->map_bytes%boot->descriptor_bytes || boot->map_bytes>65536 || !boot_window(boot->map,boot->map_bytes) ||
            !boot->arena || boot->arena%PAGE || boot->arena>UINT64_C(0xc0000000)-ARENA_BYTES ||
            boot->device_path_bytes>sizeof(boot->device_path) || !efi_memory_valid(boot)) { x86_fault(); }
        platform=&boot->platform;
        keyboard_present=platform->i8042_known ? platform->i8042_present :
                                                platform->legacy_pic && !platform->hardware_reduced;
        if (!platform->cpu_count || platform->cpu_count>ACPI_CPU_LIMIT ||
            !platform->ioapic_count || platform->ioapic_count>ACPI_PC_IOAPIC_LIMIT ||
            platform->pci_count>ACPI_PC_PCI_LIMIT || platform->lapic!=(uintptr_t)x86_lapic) {
            x86_fault_msg("FAIL: unsupported ACPI CPU or interrupt controller layout.\n");
        }
        arena.base=boot->arena;
        context.firmware="uefi";context.table_kind="efi-memory-map";
        context.table=(struct memory_range){boot->map,boot->map_bytes};
        /* Only the loader-owned arena is mapped for allocator use. */
        if (!boot_add_ram(&map,arena.base,arena.size) ||
            !memory_reserve(&map,(uintptr_t)boot,sizeof(*boot),"UEFI handoff")) { x86_fault(); }
        x86_console_print("x86_64 UEFI handoff: ExitBootServices and memory map verified.\n");
        efi_inventory(boot);
        x86_console_print(!keyboard_present ? "X86_INPUT_V1 i8042=unavailable serial=available\n" :
                          platform->i8042_known ? "X86_INPUT_V1 i8042=present serial=available\n" :
                                                  "X86_INPUT_V1 i8042=legacy-probe serial=available\n");
        if (boot->framebuffer && boot->framebuffer_bytes && boot->width && boot->height && boot->stride>=boot->width) {
            x86_console_print("x86_64 UEFI GOP framebuffer handed off.\n");
        }
    } else { x86_fault(); }

    extern unsigned char x86_memory_end[];
    if (!memory_reserve(&map,X86_LOAD_BASE,(uintptr_t)x86_memory_end-X86_LOAD_BASE,"kernel/BSS/stack") ||
        !memory_reserve(&map,0x8000,PAGE,"AP trampoline") || !platform_boot_arena(&context,arena)) { x86_fault(); }
    platform_boot_report(x86_console_print,&context);
    platform_device_report(x86_console_print,"ioport",COM,0,0x16550,"ns16550");
    x86_console_print("OurOS: x86_64 kernel booted with four-level paging.\n");
    x86_console_print("Build commit=" OUROS_BUILD_COMMIT "\n");
    unsigned bsp_lapic=x86_lapic[0x20/4]>>24;
    uint64_t cpu_mask=0;
    if (platform) {
        for (unsigned i=0;i<platform->cpu_count;++i) {
            if (platform->cpu[i]>=X86_AP_LIMIT) { x86_fault_msg("FAIL: unsupported ACPI APIC ID.\n"); }
            cpu_mask|=UINT64_C(1)<<platform->cpu[i];
        }
        if (bsp_lapic>=X86_AP_LIMIT || !(cpu_mask&(UINT64_C(1)<<bsp_lapic))) {
            x86_fault_msg("FAIL: BSP missing from ACPI MADT.\n");
        }
    }
    x86_cpu_bsp_init(bsp_lapic);
    __asm__ volatile("fxsave64 %0":"=m"(fpu_default)::"memory");
    interrupt_init(bsp_lapic,platform);
    bool storage_required=false;
    bool native=platform && x86_pc_storage_attach(boot,now_us,&boot_device,&storage_required);
    x86_smp_boot_init(bsp_lapic,cpu_mask);
    shared_kernel_init(arena);
    if (platform && boot->framebuffer) {
        x86_console_print(efi_gop_render(boot) ? "PASS: UEFI GOP shared framebuffer renderer and pixel readback.\n" :
            "UEFI GOP renderer unavailable; serial console retained.\n");
    }
    if (!platform_bringup(x86_console_print,&x86_ops)) { x86_fault(); }
    if (!native && (storage_required || !x86_virtio_blk_attach(&boot_device))) {
        x86_pci_inventory(x86_console_print);
        x86_fault_msg("FAIL: no supported EFI SATA/NVMe or legacy VirtIO PCI boot disk.\n");
    }
    struct partition_id boot_id={0};
    if (platform) {
        for (unsigned at=0;at+4<=boot->device_path_bytes;) {
            const unsigned char *node=boot->device_path+at;
            unsigned size=node[2]|(unsigned)node[3]<<8;
            if (size<4 || size>boot->device_path_bytes-at) { break; }
            if (node[0]==4 && node[1]==1 && size==42 && node[41]==2) {
                boot_id.scheme=PARTITION_GPT;
                memcpy(boot_id.bytes,node+24,16);
                break;
            }
            at+=size;
        }
    }
    enum fs_result mounted=boot_id.scheme ? fat32_mount_id(&boot_volume,&boot_device,&boot_id) :
                                          fat32_mount(&boot_volume,&boot_device);
    if (mounted!=FS_OK) { x86_fault_msg("FAIL: could not mount the FAT32 boot volume.\n"); }
    if (native) {
        x86_console_print("PASS: x86_64 EFI ");x86_console_print(boot_device.name);
        x86_console_print(" and shared FAT32 mounted.\n");
    } else { x86_console_print("PASS: x86_64 VirtIO block and shared FAT32 mounted.\n"); }
    enum fs_result v7=mount_data_v7();
    if (v7==FS_OK) {
        x86_console_print(v7_writable() ? "x86_64 persistent /data: OurFS v7 writable\n" :
                                          "x86_64 persistent /data: OurFS v7 read-only\n");
    } else if (v7==FS_UNSUPPORTED && persist_mount(&data_volume,&boot_device)==FS_OK) {
        x86_console_print("x86_64 persistent /data: writable\n");
    } else {
        x86_console_print("x86_64 persistent /data: unavailable\n");
    }
    const char *nic=x86_network_start();
    if (nic) {
        x86_console_print("x86_64 ");x86_console_print(nic);x86_console_print(" ready at 192.0.2.2/24\n");
    }
    x86_pci_inventory(x86_console_print);
    free_pages=pmm_free_pages();
    platform_memory_report(x86_console_print);
    start_first_user("/HELLO.ELF");
}
