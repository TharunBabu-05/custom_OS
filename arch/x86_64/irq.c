#include "runtime_internal.h"

void x86_print_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buf[17];
    for (unsigned i = 0; i < 16; ++i) { buf[15 - i] = digits[(value >> (i * 4)) & 15]; }
    buf[16] = 0;
    x86_console_print(buf);
}

_Noreturn void x86_fault_detail(const char *tag, const struct exception_frame *frame, uint64_t cr2)
{
    x86_console_print(tag);
    if (frame) {
        x86_console_print(" v=");
        x86_print_hex64(frame->vector);
        x86_console_print(" e=");
        x86_print_hex64(frame->error);
        x86_console_print(" rip=");
        x86_print_hex64(frame->rip);
        x86_console_print(" cs=");
        x86_print_hex64(frame->cs);
        x86_console_print(" rsp=");
        x86_print_hex64(frame->rsp);
        x86_console_print(" cr2=");
        x86_print_hex64(cr2);
    }
    x86_console_print("\n");
    x86_fault();
}

static void handle_user_fault(struct exception_frame *frame, uint64_t vector, uint64_t cr2)
{
    struct cpu_local *cpu = x86_this_cpu();
    struct process *p = cpu->active;
    if (frame->rflags & 0x200u) { __asm__ volatile("sti" ::: "memory"); }
    if (vector == 14 && p && (frame->error & 7) == 7 && cr2 >= USER_BASE && cr2 - USER_BASE < USER_SLOTS * PAGE) {
        unsigned slot = (unsigned)((cr2 - USER_BASE) / PAGE);
        bool shootdown = false;
        struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
        uint64_t cr3 = (uintptr_t)p->mm->pml4;
        bool ok = x86_break_cow_locked(p->mm, slot, &shootdown);
        x86_unlock(vg);
        if (ok) {
            if (shootdown) { x86_tlb_shootdown(cr3, USER_BASE + (uint64_t)slot * PAGE, 1); }
            (void)x86_irq_save();
            return;
        }
    }
    if (!p || (!p->parent_pid && !p->is_thread)) { x86_fault_detail("user-fault-root", frame, cr2); }
    p->core = (struct uos_child_core){
        .version = UOS_CORE_VERSION,
        .architecture = UOS_CORE_X86_64,
        .register_count = 15,
        .fault =
            {.pid = p->pid,
             .pc = frame->rip,
             .esr = frame->error,
             .far = vector == 14 ? cr2 : 0,
             .reason = UOS_STOP_FAULT,
             .code = EXIT_FAULT,
             .flags = vector == 14 ? UOS_FAULT_FAR_VALID : 0},
        .stack_pointer = frame->rsp,
        .status = frame->rflags};
    /* Preserve the published core dump register order across the internal
     * trap frame migration. */
    const uint64_t registers[] = {frame->r15, frame->r14, frame->r13, frame->r12, frame->r11,
                                  frame->r10, frame->r9,  frame->r8,  frame->rbp, frame->rdi,
                                  frame->rsi, frame->rdx, frame->rcx, frame->rbx, frame->rax};
    memcpy(p->core.registers, registers, sizeof(registers));
    memcpy(p->core.image_sha256, p->mm->image_sha256, sizeof(p->core.image_sha256));
    x86_terminate_current(frame, EXIT_FAULT, UOS_SIGSEGV);
}

static void handle_timer_irq(struct exception_frame *frame)
{
    x86_lapic[0xb0 / 4] = 0;
    struct cpu_local *cpu = x86_this_cpu();
    if (cpu->is_bsp) {
        uint64_t tick = __atomic_add_fetch(&x86_ticks, 1, __ATOMIC_RELAXED);
        struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
        x86_wake_pipe_waiters_locked(tick);
        for (unsigned i = 0; i < sizeof(x86_processes) / sizeof(*x86_processes); ++i) {
            struct process *p = &x86_processes[i];
            if (p->state != PROC_BLOCKED) { continue; }
            bool interrupted_wait = p->wait_kind == WAIT_POSIX_CHILD &&
                (p->cancel_pending || (p->deadline_tick && tick >= p->deadline_tick));
            if (p->wait_kind != WAIT_EVENT && p->wait_kind != WAIT_RECORD && !interrupted_wait) { continue; }
            p->state = PROC_RUNNABLE;
            p->wait_kind = WAIT_NONE;
            if (interrupted_wait) { p->wait_pid = 0; }
            x86_wakeup_idle_cpu_locked(p->affinity);
        }
        x86_unlock(guard);
    }
    ++cpu->ticks;
    if ((frame->cs & 3) != 3 || !cpu->active) { return; }

    __atomic_add_fetch(&cpu->user_ticks, 1, __ATOMIC_RELAXED);
    struct process *p = cpu->active;
    uint64_t t = x86_now_ticks();
    if (p->cancel_pending) {
        x86_terminate_current(frame, EXIT_CANCEL, UOS_SIGTERM);
        return;
    }
    if (p->deadline_tick && t >= p->deadline_tick) {
        x86_terminate_current(frame, EXIT_TIMEOUT, 0);
        return;
    }

    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    ++p->user_ticks;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *peer = &x86_processes[i];
        if (peer->state == PROC_RUNNABLE && (peer->affinity & (1u << cpu->slot))) { ++peer->ready_ticks; }
    }
    uint64_t now = t * 10000;
    bool disallowed = !(p->affinity & (1u << cpu->slot));
    if (p->edf.period) {
        edf_charge(&p->edf, 10000);
        edf_refresh(&p->edf, now, true);
        disallowed |= p->edf.cpu != cpu->slot || p->edf.closed || !p->edf.remaining;
    }
    struct process *urgent = x86_deadline_next_locked(cpu->slot, now);
    bool earlier = urgent && (!p->edf.period || urgent->edf.deadline < p->edf.deadline || urgent->cancel_pending);
    bool need_preempt = disallowed || earlier || (!p->edf.period && (!p->slice_left || --p->slice_left == 0));
    if (need_preempt) {
        struct process *next = x86_pick_next_locked(cpu->slot);
        if (next) {
            p->frame = *frame;
            __asm__ volatile("fxsave64 %0" : "=m"(p->fpu)::"memory");
            p->state = PROC_RUNNABLE;
            next->state = PROC_RUNNING;
            next->last_cpu = cpu->slot;
            next->visited_mask |= 1u << cpu->slot;
            next->slice_left = x86_quantum(next);
            cpu->active = next;
            *frame = next->frame;
            __asm__ volatile("fxrstor64 %0" ::"m"(next->fpu) : "memory");
            x86_load_mm_cr3(next->mm);
            x86_wrmsr(0xc0000100, next->fs_base);
            if (disallowed) { x86_wakeup_idle_cpu_locked(p->affinity); }
            x86_unlock(sg);
            return;
        }
        if (disallowed) {
            p->frame = *frame;
            __asm__ volatile("fxsave64 %0" : "=m"(p->fpu)::"memory");
            p->state = PROC_RUNNABLE;
            cpu->active = NULL;
            x86_load_mm_cr3(NULL);
            x86_wrmsr(0xc0000100, 0);
            x86_wakeup_idle_cpu_locked(p->affinity);
            x86_unlock(sg);
            x86_enter_idle(cpu->sched_rsp);
        }
        p->slice_left = x86_quantum(p);
    }
    x86_unlock(sg);
}

static void handle_resched_irq(struct exception_frame *frame)
{
    x86_lapic[0xb0 / 4] = 0;
    struct cpu_local *cpu = x86_this_cpu();
    if ((frame->cs & 3) != 3 || !cpu->active) { return; }
    struct process *p = cpu->active;
    if (p->cancel_pending) {
        x86_terminate_current(frame, EXIT_CANCEL, UOS_SIGTERM);
        return;
    }
    if (!(p->affinity & (1u << cpu->slot)) || (p->edf.period && p->edf.cpu != cpu->slot)) {
        struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
        p->frame = *frame;
        __asm__ volatile("fxsave64 %0" : "=m"(p->fpu)::"memory");
        p->state = PROC_RUNNABLE;
        cpu->active = NULL;
        x86_load_mm_cr3(NULL);
        x86_wrmsr(0xc0000100, 0);
        x86_wakeup_idle_cpu_locked(p->affinity);
        x86_unlock(sg);
        if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    }
}

void x86_interrupt(struct exception_frame *frame)
{
    uint64_t vector = frame->vector;
    if (vector == X86_TIMER_VECTOR) {
        handle_timer_irq(frame);
        return;
    }
    if (vector == X86_UART_VECTOR) {
        x86_out8(COM + 1, 0);
        __atomic_add_fetch(&x86_uart_irqs, 1, __ATOMIC_RELEASE);
        x86_lapic[0xb0 / 4] = 0;
        return;
    }
    if (vector == X86_WORKER_VECTOR) {
        x86_worker_handle_ipi();
        x86_lapic[0xb0 / 4] = 0;
        return;
    }
    if (vector == X86_TLB_VECTOR) {
        x86_tlb_handle_ipi();
        x86_lapic[0xb0 / 4] = 0;
        return;
    }
    if (vector == X86_RESCHED_VECTOR) {
        handle_resched_irq(frame);
        return;
    }
    uint64_t cr2 = vector == X86_PAGE_FAULT ? arch_frame_fault_address(frame) : 0;
    if (arch_frame_to_user(frame)) {
        handle_user_fault(frame, vector, cr2);
        return;
    }
    x86_fault_detail("kernel-exc", frame, cr2);
}

static bool calibrate_pm_clock(const struct acpi_pc *platform)
{
    if (!platform) { return false; }
    uint16_t port = acpi_pc_io_port(&platform->pm_timer, 4, 3);
    unsigned bits = platform->pm_timer_bits;
    if (!port || (bits != 24 && bits != 32)) { return false; }
    const unsigned interval = ACPI_PM_TIMER_HZ / 100;
    x86_lapic[0x320 / 4] = (1u << 16) | X86_TIMER_VECTOR;
    x86_lapic[0x380 / 4] = UINT32_MAX;
    uint32_t first = x86_in32(port), apic_first = x86_lapic[0x390 / 4];
    uint64_t tsc_first = x86_read_tsc();
    for (unsigned i = 0; i < 250000; ++i) {
        uint32_t elapsed = acpi_pc_timer_delta(first, x86_in32(port), bits);
        if (elapsed < interval) { continue; }
        uint32_t ticks = apic_first - x86_lapic[0x390 / 4];
        uint64_t cycles = x86_read_tsc() - tsc_first;
        if (elapsed > 2 * interval || ticks > 20000000 || cycles > 200000000) { break; }
        uint32_t reload = (uint64_t)ticks * interval / elapsed;
        uint64_t per_us = cycles * ACPI_PM_TIMER_HZ / (UINT64_C(1000000) * elapsed);
        if (reload < 100 || !per_us) { break; }
        x86_timer_reload = reload;
        x86_tsc_per_us = per_us;
        return true;
    }
    return false;
}

void x86_interrupt_init(unsigned bsp_lapic, const struct acpi_pc *platform)
{
    for (unsigned vector = 0; vector < 32; ++vector) { x86_gate(vector, x86_exc_stubs[vector]); }
    for (unsigned vector = 32; vector < 256; ++vector) { x86_gate(vector, x86_exc_stubs[0]); }
    x86_gate(X86_TIMER_VECTOR, x86_timer_entry);
    x86_gate(X86_UART_VECTOR, x86_uart_entry);
    x86_gate(X86_WORKER_VECTOR, x86_worker_ipi);
    x86_gate(X86_TLB_VECTOR, x86_tlb_ipi);
    x86_gate(X86_RESCHED_VECTOR, x86_resched_ipi);
    x86_gate(0xff, x86_spurious_entry);
    x86_load_idt();

    if (!platform || platform->legacy_pic) {
        x86_out8(0x21, 0xff);
        x86_out8(0xa1, 0xff);
    }
    struct acpi_pc_ioapic legacy = {.address = 0xfec00000};
    const struct acpi_pc_ioapic *controllers = platform ? platform->ioapic : &legacy;
    unsigned count = platform ? platform->ioapic_count : 1;
    unsigned gsi = platform ? platform->com1_gsi : UART_IRQ;
    unsigned flags = platform ? platform->com1_flags : 0;
    volatile uint32_t *io = NULL;
    unsigned pins = 0, uart_pin = 0;
    for (unsigned index = 0; index < count; ++index) {
        const struct acpi_pc_ioapic *entry = &controllers[index];
        if (entry->address < 0xfec00000 || entry->address >= 0xfee00000 || gsi < entry->gsi) { continue; }
        volatile uint32_t *candidate = (void *)(uintptr_t)entry->address;
        candidate[0] = 1;
        unsigned n = ((candidate[4] >> 16) & 255) + 1;
        if (n <= 120 && gsi - entry->gsi < n) {
            if (io) { x86_fault_msg("FAIL: overlapping I/O APIC UART routes.\n"); }
            io = candidate;
            pins = n;
            uart_pin = gsi - entry->gsi;
        }
    }
    if (!io) { x86_fault_msg("FAIL: COM1 has no supported I/O APIC route.\n"); }
    for (unsigned pin = 0; pin < pins; ++pin) {
        io[0] = 0x10 + 2 * pin;
        io[4] = 1u << 16;
    }
    x86_lapic[0xf0 / 4] = 0x1ff;
    x86_lapic[0x3e0 / 4] = 3;
    bool calibrated = calibrate_pm_clock(platform);
    x86_lapic[0x320 / 4] = X86_TIMER_VECTOR;
    x86_tsc_base = x86_read_tsc();
    x86_lapic[0x380 / 4] = x86_timer_reload;
    while (!__atomic_load_n(&x86_ticks, __ATOMIC_RELAXED)) { __asm__ volatile("sti; hlt; cli" ::: "memory"); }
    if (!calibrated) {
        uint64_t elapsed_tsc = x86_read_tsc() - x86_tsc_base;
        x86_tsc_per_us = elapsed_tsc >= 10000 ? elapsed_tsc / 10000ULL : 1;
    }
    x86_console_print(calibrated ? "X86_CLOCK_V1 source=acpi-pm-timer\n" : "X86_CLOCK_V1 source=legacy-apic\n");
    x86_lapic[0x320 / 4] = 1u << 16 | X86_TIMER_VECTOR;
    unsigned route = X86_UART_VECTOR | ((flags & 3) == 3 ? 1u << 13 : 0) | ((flags & 12) == 12 ? 1u << 15 : 0);
    io[0] = 0x11 + 2 * uart_pin;
    io[4] = (uint32_t)bsp_lapic << 24;
    io[0] = 0x10 + 2 * uart_pin;
    io[4] = route;
    x86_out8(COM + 1, 2);
    __asm__ volatile("sti" ::: "memory");
    (void)x86_wait_u32(&x86_uart_irqs, 1, true, 300);
    __asm__ volatile("cli" ::: "memory");
    io[0] = 0x10 + 2 * uart_pin;
    io[4] = 1u << 16 | route;
    if (x86_uart_irqs != 1) { x86_fault(); }
    x86_console_print("PASS: x86_64 IDT, IOAPIC UART IRQ and local APIC timer.\n");
}
