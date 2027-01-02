#include "x86_platform.h"
#include "memory.h"
#include "mmu.h"
#include <string.h>

enum { WORKER_OP_HASH = 0, WORKER_OP_READ_VA = 1 };

volatile uint32_t x86_ticks;
volatile uint32_t x86_aps;
volatile uint32_t x86_uart_irqs;
volatile uint32_t *const x86_lapic = (void *)(uintptr_t)0xfee00000;

static struct cpu_local cpus[X86_AP_LIMIT];
static struct cpu_local *slot_cpus[X86_AP_LIMIT];
static unsigned total_cpus = 1;
static unsigned online_mask = 1;
static unsigned bsp_lapic_id;

static struct gate {
    uint16_t low, selector;
    uint8_t ist, flags;
    uint16_t mid;
    uint32_t high, reserved;
} idt[256];

static uint64_t ap_online_lapic;
static unsigned work_epoch;
static volatile unsigned worker_op;
static volatile uint64_t worker_va;
static volatile uint32_t ap_user_mode;
static volatile uint32_t ap_user_ready;

static struct x86_spinlock tlb_lock;
static volatile uint32_t tlb_seq;
static struct {
    uint64_t cr3, va, pages;
    volatile uint32_t seq;
} tlb_req;
static volatile uint32_t tlb_ack[X86_AP_LIMIT];
static _Alignas(X86_PAGE) uint64_t tlb_test_pd[512], tlb_test_pt[512];

struct descriptor_pointer {
    uint16_t limit;
    uintptr_t address;
} __attribute__((packed));

static void out8(uint16_t port, uint8_t value) { __asm__ volatile("outb %0,%1" ::"a"(value), "Nd"(port)); }
static _Noreturn void stop(uint8_t status)
{
    out8(0xf4, status);
    for (;;) { __asm__ volatile("cli; hlt"); }
}

_Noreturn void x86_fault_msg(const char *msg)
{
    x86_console_print(msg);
    stop(0x11);
}

_Noreturn void x86_fault(void) { x86_fault_msg("FAIL: unexpected x86 exception\n"); }

void x86_wrmsr(uint32_t index, uint64_t value)
{ __asm__ volatile("wrmsr" ::"c"(index), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory"); }

void x86_gate(unsigned vector, void (*handler)(void))
{
    uintptr_t p = (uintptr_t)handler;
    idt[vector] = (struct gate){(uint16_t)p, 8, 0, 0x8e, (uint16_t)(p >> 16), (uint32_t)(p >> 32), 0};
}

void x86_install_tss(uint64_t *gdt, unsigned char *state, uintptr_t stack)
{
    uintptr_t base = (uintptr_t)state;
    memset(state, 0, 104);
    for (unsigned i = 0; i < 8; ++i) { state[4 + i] = (unsigned char)(stack >> (8 * i)); }
    state[102] = 104;
    gdt[5] = 103 | ((base & 0xffffff) << 16) | UINT64_C(0x890000000000) | ((base & 0xff000000) << 32);
    gdt[6] = base >> 32;
    __asm__ volatile("ltr %0" ::"r"((uint16_t)0x28) : "memory");
}

void x86_load_idt(void)
{
    const struct descriptor_pointer descriptor = {sizeof(idt) - 1, (uintptr_t)idt};
    __asm__ volatile("lidt %0" ::"m"(descriptor) : "memory");
}

void x86_init_syscall_msrs(void)
{
    x86_wrmsr(0xc0000081, UINT64_C(0x0010000800000000));
    x86_wrmsr(0xc0000082, (uintptr_t)x86_syscall_entry);
    x86_wrmsr(0xc0000084, 0x700);
    x86_wrmsr(0xc0000100, 0);
}

void x86_arm_periodic_timer(void)
{
    x86_lapic[0x3e0 / 4] = 3;
    x86_lapic[0x320 / 4] = (1u << 17) | X86_TIMER_VECTOR;
    x86_lapic[0x380 / 4] = x86_timer_reload;
}

bool x86_wait_u32(const volatile uint32_t *value, uint32_t target, bool at_least, unsigned slices)
{
    for (unsigned slice = 0; slice < slices; ++slice) {
        uint32_t current = __atomic_load_n(value, __ATOMIC_ACQUIRE);
        if (at_least ? current >= target : current == target) { return true; }
        x86_lapic[0x380 / 4] = 1000000;
        while (x86_lapic[0x390 / 4]) {
            current = __atomic_load_n(value, __ATOMIC_ACQUIRE);
            if (at_least ? current >= target : current == target) {
                x86_lapic[0x380 / 4] = 0;
                return true;
            }
            __asm__ volatile("pause");
        }
    }
    uint32_t current = __atomic_load_n(value, __ATOMIC_ACQUIRE);
    return at_least ? current >= target : current == target;
}

void x86_ipi(uint32_t command)
{
    uint64_t flags = x86_irq_save();
    for (unsigned i = 0; i < 1000000; ++i) {
        if (!(x86_lapic[0x300 / 4] & (1u << 12))) {
            x86_lapic[0x310 / 4] = command & 0xff000000;
            x86_lapic[0x300 / 4] = command & 0x00ffffff;
            x86_irq_restore(flags);
            return;
        }
        __asm__ volatile("pause");
    }
    x86_fault();
}

static void ap_delay(uint32_t ticks)
{
    x86_lapic[0x380 / 4] = ticks;
    while (x86_lapic[0x390 / 4]) { __asm__ volatile("pause"); }
}

static uint64_t worker_result(unsigned cpu, unsigned epoch) { return (uint64_t)(cpu + 1) * epoch * UINT64_C(0x10001); }

struct cpu_local *x86_cpu_by_slot(unsigned slot) { return slot < X86_AP_LIMIT ? slot_cpus[slot] : NULL; }

unsigned x86_cpu_online_mask(void) { return __atomic_load_n(&online_mask, __ATOMIC_ACQUIRE); }

unsigned x86_cpu_count(void) { return __atomic_load_n(&total_cpus, __ATOMIC_ACQUIRE); }

void x86_resched_cpu(unsigned slot)
{
    struct cpu_local *c = x86_cpu_by_slot(slot);
    if (!c || !c->online) { return; }
    uint32_t target = ((uint32_t)c->lapic_id << 24) | X86_RESCHED_VECTOR;
    x86_ipi(target);
}

void x86_tlb_handle_ipi(void)
{
    struct cpu_local *cpu = x86_this_cpu();
    uint32_t seq = __atomic_load_n(&tlb_req.seq, __ATOMIC_ACQUIRE);
    uint64_t target_cr3 = tlb_req.cr3;
    uint64_t cur_cr3;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cur_cr3));
    if (!target_cr3 || cur_cr3 == target_cr3) {
        if (!tlb_req.va || tlb_req.pages > 16) {
            __asm__ volatile("mov %0,%%cr3" ::"r"(cur_cr3) : "memory");
        } else {
            for (uint64_t i = 0; i < tlb_req.pages; ++i) {
                uint64_t addr = tlb_req.va + i * X86_PAGE;
                __asm__ volatile("invlpg (%0)" ::"r"(addr) : "memory");
            }
        }
    }
    __atomic_fetch_add(&cpu->tlb_shootdowns, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&tlb_ack[cpu->lapic_id], seq, __ATOMIC_RELEASE);
}

void x86_tlb_shootdown(uint64_t cr3, uint64_t va, uint64_t pages)
{
    /* Local invalidation always happens first. */
    uint64_t cur_cr3;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cur_cr3));
    if (!cr3 || cur_cr3 == cr3) {
        if (!va || pages > 16) {
            __asm__ volatile("mov %0,%%cr3" ::"r"(cur_cr3) : "memory");
        } else {
            for (uint64_t i = 0; i < pages; ++i) {
                uint64_t addr = va + i * X86_PAGE;
                __asm__ volatile("invlpg (%0)" ::"r"(addr) : "memory");
            }
        }
    }
    uint64_t peers = __atomic_load_n(&ap_online_lapic, __ATOMIC_ACQUIRE);
    struct cpu_local *self = x86_this_cpu();
    peers &= ~(UINT64_C(1) << self->lapic_id);
    if (!peers) { return; }

    struct x86_lock_guard g = x86_lock(&tlb_lock);
    uint32_t next_seq = ++tlb_seq;
    if (!next_seq) { next_seq = ++tlb_seq; }
    tlb_req.cr3 = cr3;
    tlb_req.va = va;
    tlb_req.pages = pages;
    __atomic_store_n(&tlb_req.seq, next_seq, __ATOMIC_RELEASE);
    /* Shorthand 3 broadcasts X86_TLB_VECTOR to all CPUs excluding self. */
    x86_ipi(0xc0000 | X86_TLB_VECTOR);
    for (unsigned lapic = 0; lapic < X86_AP_LIMIT; ++lapic) {
        if (!(peers & (UINT64_C(1) << lapic))) { continue; }
        for (unsigned spin = 0; spin < 50000000; ++spin) {
            if (__atomic_load_n(&tlb_ack[lapic], __ATOMIC_ACQUIRE) == next_seq) { break; }
            if (g.rflags & 0x200u) {
                __asm__ volatile("sti; pause; cli" ::: "memory");
            } else {
                __asm__ volatile("pause");
            }
        }
        if (__atomic_load_n(&tlb_ack[lapic], __ATOMIC_ACQUIRE) != next_seq) {
            x86_fault_msg("FAIL: x86_64 TLB shootdown IPI timed out\n");
        }
    }
    x86_unlock(g);
}

void x86_worker_handle_ipi(void) { /* No-op beyond waking HLT cleanly inside common IRQ handler. */ }

void x86_init_fpu(void)
{
    uint64_t cr0, cr4;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 = (cr0 & ~(UINT64_C(1) << 2)) | (UINT64_C(1) << 1) | (UINT64_C(1) << 5);
    __asm__ volatile("mov %0,%%cr0" ::"r"(cr0) : "memory");
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= (UINT64_C(1) << 9) | (UINT64_C(1) << 10);
    __asm__ volatile("mov %0,%%cr4" ::"r"(cr4) : "memory");
    uint32_t mxcsr = 0x1f80u;
    __asm__ volatile("fninit; ldmxcsr %0" ::"m"(mxcsr) : "memory");
}

_Noreturn void x86_ap_main(unsigned lapic)
{
    x86_init_fpu();
    struct cpu_local *cpu = &cpus[lapic];
    unsigned slot = __atomic_fetch_add(&total_cpus, 1, __ATOMIC_ACQ_REL);
    cpu->lapic_id = lapic;
    cpu->slot = slot;
    cpu->self = cpu;
    cpu->is_bsp = false;
    cpu->kernel_rsp = (uintptr_t)(x86_trap_stacks + (size_t)(lapic + 1) * 16384);
    cpu->sched_rsp = (uintptr_t)(x86_ap_stacks + (size_t)(lapic + 1) * 8192);
    memcpy(cpu->gdt, x86_gdt, 5 * sizeof(uint64_t));
    const struct descriptor_pointer gdtr = {sizeof(cpu->gdt) - 1, (uintptr_t)cpu->gdt};
    __asm__ volatile("lgdt %0" ::"m"(gdtr) : "memory");
    x86_install_tss(cpu->gdt, cpu->tss, cpu->kernel_rsp);
    x86_wrmsr(0xc0000101, (uintptr_t)cpu);
    x86_wrmsr(0xc0000102, 0);
    x86_init_syscall_msrs();
    x86_load_idt();
    x86_lapic[0xf0 / 4] = 0x1ff;
    if (slot < X86_AP_LIMIT) {
        slot_cpus[slot] = cpu;
        if (slot < 32) { __atomic_fetch_or(&online_mask, 1u << slot, __ATOMIC_RELEASE); }
    }
    __atomic_fetch_or(&ap_online_lapic, UINT64_C(1) << lapic, __ATOMIC_RELEASE);
    __atomic_add_fetch(&x86_aps, 1, __ATOMIC_RELEASE);
    for (;;) {
        if (__atomic_load_n(&ap_user_mode, __ATOMIC_ACQUIRE)) {
            cpu->online = true;
            x86_arm_periodic_timer();
            __atomic_add_fetch(&ap_user_ready, 1, __ATOMIC_RELEASE);
            break;
        }
        unsigned epoch = __atomic_load_n(&work_epoch, __ATOMIC_ACQUIRE);
        if (epoch != cpu->ap_completed) {
            if (__atomic_load_n(&worker_op, __ATOMIC_ACQUIRE) == WORKER_OP_READ_VA) {
                cpu->ap_result = *(const volatile uint64_t *)(uintptr_t)worker_va;
            } else {
                cpu->ap_result = worker_result(lapic, epoch);
            }
            __atomic_store_n(&cpu->ap_completed, epoch, __ATOMIC_RELEASE);
        } else {
            __asm__ volatile("sti; hlt; cli" ::: "memory");
        }
    }
    x86_cpu_idle();
}

static void run_worker_epoch(unsigned epoch, unsigned op, uint64_t va)
{
    uint64_t peers = __atomic_load_n(&ap_online_lapic, __ATOMIC_ACQUIRE);
    __atomic_store_n(&worker_op, op, __ATOMIC_RELEASE);
    __atomic_store_n(&worker_va, va, __ATOMIC_RELEASE);
    __atomic_store_n(&work_epoch, epoch, __ATOMIC_RELEASE);
    x86_ipi(0xc0000 | X86_WORKER_VECTOR);
    for (unsigned lapic = 0; lapic < X86_AP_LIMIT; ++lapic) {
        if (!(peers & (UINT64_C(1) << lapic)) || lapic == bsp_lapic_id) { continue; }
        struct cpu_local *worker = &cpus[lapic];
        for (unsigned retry = 0; retry < 30 && !x86_wait_u32(&worker->ap_completed, epoch, false, 10); ++retry) {
            x86_ipi(0xc0000 | X86_WORKER_VECTOR);
        }
        if (__atomic_load_n(&worker->ap_completed, __ATOMIC_ACQUIRE) != epoch) { x86_fault(); }
    }
}

void x86_cpu_bsp_init(unsigned bsp_lapic)
{
    x86_init_fpu();
    bsp_lapic_id = bsp_lapic;
    struct cpu_local *bsp = &cpus[bsp_lapic];
    bsp->lapic_id = bsp_lapic;
    bsp->slot = 0;
    bsp->self = bsp;
    bsp->is_bsp = true;
    bsp->online = true;
    bsp->kernel_rsp = (uintptr_t)(x86_trap_stacks + (size_t)(bsp_lapic + 1) * 16384);
    bsp->sched_rsp = (uintptr_t)x86_stack_top;
    slot_cpus[0] = bsp;
    memcpy(bsp->gdt, x86_gdt, 5 * sizeof(uint64_t));
    const struct descriptor_pointer gdtr = {sizeof(bsp->gdt) - 1, (uintptr_t)bsp->gdt};
    __asm__ volatile("lgdt %0" ::"m"(gdtr) : "memory");
    x86_install_tss(bsp->gdt, bsp->tss, bsp->kernel_rsp);
    x86_wrmsr(0xc0000101, (uintptr_t)bsp);
    x86_wrmsr(0xc0000102, 0);
    x86_init_syscall_msrs();
    __atomic_fetch_or(&ap_online_lapic, UINT64_C(1) << bsp_lapic, __ATOMIC_RELEASE);
}

static void start_ipi(uint32_t command, uint64_t destinations)
{
    if (!destinations) {
        x86_ipi(command | (3u << 18));
        return;
    }
    for (unsigned i = 0; i < X86_AP_LIMIT; ++i) {
        if (destinations & (UINT64_C(1) << i)) { x86_ipi((i << 24) | command); }
    }
}

void x86_smp_boot_init(unsigned bsp_lapic, uint64_t firmware_cpus)
{
    unsigned logical = 0;
    if (firmware_cpus) {
        for (unsigned i = 0; i < X86_AP_LIMIT; ++i) { logical += (firmware_cpus >> i) & 1; }
    } else {
        uint32_t eax = 1, ebx, ecx, edx;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
        logical = (edx & (1u << 28)) ? (ebx >> 16) & 255 : 1;
    }
    if (logical <= 1) { return; }
    uint64_t targets = firmware_cpus & ~(UINT64_C(1) << bsp_lapic);
    volatile unsigned char *trampoline = (void *)(uintptr_t)0x8000;
    size_t bytes = (uintptr_t)x86_ap_end - (uintptr_t)x86_ap_boot;
    if (!bytes || bytes > X86_PAGE) { x86_fault(); }
    for (size_t i = 0; i < bytes; ++i) { trampoline[i] = x86_ap_boot[i]; }
    start_ipi(0xc500, targets);
    ap_delay(1000000);
    start_ipi(0x4608, targets);
    ap_delay(100000);
    start_ipi(0x4608, targets);
    if (!x86_wait_u32(&x86_aps, logical - 1, false, 300)) { x86_fault(); }
    x86_console_print("PASS: x86_64 INIT-SIPI-SIPI secondary CPUs entered long mode.\n");

    uint64_t peers = __atomic_load_n(&ap_online_lapic, __ATOMIC_ACQUIRE);
    if (firmware_cpus && peers != firmware_cpus) { x86_fault_msg("FAIL: online CPUs differ from ACPI MADT.\n"); }
    for (unsigned epoch = 1; epoch <= 3; ++epoch) {
        run_worker_epoch(epoch, WORKER_OP_HASH, 0);
        for (unsigned lapic = 0; lapic < X86_AP_LIMIT; ++lapic) {
            if (!(peers & (UINT64_C(1) << lapic)) || lapic == bsp_lapic_id) { continue; }
            if (cpus[lapic].ap_result != worker_result(lapic, epoch)) { x86_fault(); }
        }
    }
    x86_console_print("PASS: x86_64 AP workers handled IPI-dispatched jobs.\n");
}

void x86_verify_tlb_shootdown(void)
{
    uint64_t peers = __atomic_load_n(&ap_online_lapic, __ATOMIC_ACQUIRE);
    if ((peers & ~(UINT64_C(1) << bsp_lapic_id)) == 0) { return; }
    uint64_t p1 = 0, p2 = 0;
    if (!page_alloc(&p1) || !page_alloc(&p2)) { x86_fault(); }
    static const uint64_t tag1 = UINT64_C(0x1122334455667788);
    static const uint64_t tag2 = UINT64_C(0x99aabbccddeeff00);
    const uint64_t test_va = UINT64_C(0x100200000);
    *(volatile uint64_t *)(uintptr_t)p1 = tag1;
    *(volatile uint64_t *)(uintptr_t)p2 = tag2;

    memset(tlb_test_pd, 0, sizeof(tlb_test_pd));
    memset(tlb_test_pt, 0, sizeof(tlb_test_pt));
    x86_pdpt[4] = (uintptr_t)tlb_test_pd | 3;
    tlb_test_pd[1] = (uintptr_t)tlb_test_pt | 3;
    tlb_test_pt[0] = p1 | 3;
    x86_tlb_shootdown(0, test_va, 1);

    run_worker_epoch(4, WORKER_OP_READ_VA, test_va);
    uint64_t before_acks[X86_AP_LIMIT] = {0};
    for (unsigned lapic = 0; lapic < X86_AP_LIMIT; ++lapic) {
        if (!(peers & (UINT64_C(1) << lapic)) || lapic == bsp_lapic_id) { continue; }
        if (cpus[lapic].ap_result != tag1) { x86_fault_msg("FAIL: AP failed initial TLB read\n"); }
        before_acks[lapic] = cpus[lapic].tlb_shootdowns;
    }

    tlb_test_pt[0] = p2 | 3;
    mmu_invalidate_asid(0);
    run_worker_epoch(5, WORKER_OP_READ_VA, test_va);
    for (unsigned lapic = 0; lapic < X86_AP_LIMIT; ++lapic) {
        if (!(peers & (UINT64_C(1) << lapic)) || lapic == bsp_lapic_id) { continue; }
        if (cpus[lapic].tlb_shootdowns <= before_acks[lapic] || cpus[lapic].ap_result != tag2) {
            x86_fault_msg("FAIL: cross-CPU TLB shootdown observed stale AP mapping\n");
        }
    }

    tlb_test_pt[0] = 0;
    tlb_test_pd[1] = 0;
    x86_pdpt[4] = 0;
    x86_tlb_shootdown(0, test_va, 1);
    if (!page_free(p1) || !page_free(p2)) { x86_fault(); }
    x86_console_print("PASS: x86_64 cross-CPU LAPIC IPI TLB shootdown updated AP translations.\n");
}

void x86_smp_enter_user_mode(void)
{
    uint32_t expected = __atomic_load_n(&x86_aps, __ATOMIC_ACQUIRE);
    __atomic_store_n(&ap_user_mode, 1, __ATOMIC_RELEASE);
    if (expected) {
        x86_ipi(0xc0000 | X86_WORKER_VECTOR);
        if (!x86_wait_u32(&ap_user_ready, expected, false, 300)) { x86_fault(); }
    }
    x86_arm_periodic_timer();
}
