#include "exception.h"
#include "mmu.h"
#include "irq.h"
#include "console.h"
#include "process.h"
#include "smp.h"
#include "smp_lock.h"
#include "task.h"
#include "flight.h"
#include "cpu.h"
#include "lockup.h"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "debug_rsp.h"
#endif
static bool dispatching, testing, observed;
static uint64_t sync_count, irq_count;
extern unsigned char exception_test_trap[], exception_test_resume[];
extern unsigned char exception_mmio_load[], exception_mmio_store[], exception_mmio_resume[];
extern uint64_t exception_test_registers(void);
const char *exception_class(uint64_t esr)
{
    switch ((esr >> 26) & 63) {
        case 0: return "undefined/unknown instruction";
        case 0x15: return "AArch64 SVC";
        case 0x20:
        case 0x21: return "instruction abort";
        case 0x24:
        case 0x25: return "data abort";
        case 0x22: return "PC alignment";
        case 0x26: return "SP alignment";
        case 0x3c: return "AArch64 BRK";
        default: return "unhandled exception class";
    }
}
static void dispatch(struct exception_frame *f)
{
    struct smp_worker *worker = smp_current_worker();
    if (worker) {
        smp_worker_exception(worker, f);
        return;
    }
    if (!f || dispatching) {
        if (f) { exception_frame_fatal(f); }
        for (;;) { __asm__ volatile("wfi"); }
    }
    dispatching = true;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (debug_rsp_exception(f)) {
        dispatching = false;
        return;
    }
#endif
    if (f->vector == 9) {
        ++irq_count;
        unsigned events;
        smp_lock_irq_enter(SMP_LOCK_BOOT);
        bool good = irq_dispatch(&events);
        smp_lock_irq_exit(SMP_LOCK_BOOT);
        lockup_interrupt(f);
        if (process_exception(f, events, good)) {
            dispatching = false;
            return;
        }
    }
    if (f->vector == 8) {
        ++sync_count;
        if (process_exception(f, false, true)) {
            dispatching = false;
            return;
        }
    }
    if (f->vector == 5) {
        unsigned events = 0;
        ++irq_count;
        smp_lock_irq_enter(SMP_LOCK_BOOT);
        bool good = irq_dispatch(&events);
        smp_lock_irq_exit(SMP_LOCK_BOOT);
        lockup_interrupt(f);
        if (!good) { f->spsr |= 0x80; }
        dispatching = false;
        if (good && (events & IRQ_PERIODIC_TICK)) { task_timer_preempt(); }
        return;
    }
    if (f->vector == 4) {
        ++sync_count;
        if (testing && f->elr == (uintptr_t)exception_test_trap && f->esr == 0xf2000043ULL) {
            observed = true;
            testing = false;
            f->elr = (uintptr_t)exception_test_resume;
            dispatching = false;
            return;
        }
        if (exception_mmio_abort(f, (uintptr_t)exception_mmio_load, false) ||
            exception_mmio_abort(f, (uintptr_t)exception_mmio_store, true)) {
            f->elr = (uintptr_t)exception_mmio_resume;
            dispatching = false;
            return;
        }
        uintptr_t resume = mmu_handle_probe_abort(f->esr, f->elr, f->far);
        if (resume) {
            f->elr = resume;
            f->spsr &= ~(3ULL << 10); /* A contained branch-target fault leaves PSTATE.BTYPE set. */
            dispatching = false;
            return;
        }
    }
    irq_fatal_stop();
    exception_frame_fatal(f);
}
void exception_dispatch_handoff(bool dispatch)
{
    if (!smp_current_worker()) { dispatching = dispatch; }
}

static struct exception_frame *dispatch_frame(struct exception_frame *f);
#ifdef OUROS_LOCKUP
/* Lockup detection (task 585): an exception from user mode is progress,
 * and an exception taken with interrupts on masks them until it returns. A
 * long masked handler then restarts the soft evidence (the stall gap). */
struct exception_frame *exception_dispatch(struct exception_frame *f)
{
    struct lockup_mask *mask = NULL;
    if (f && !(f->spsr & 0x80)) {
        unsigned slot = smp_current_slot();
        if (slot <= SMP_LOCK_BOOT) {
            mask = &lockup_masks[slot];
            mask->vector = f->vector;
            mask->elr = f->elr;
            mask->fp = (uintptr_t)__builtin_frame_address(0);
            mask->pc = (uintptr_t)__builtin_return_address(0) - 4;
        }
    }
    if (f && (f->spsr & 15) == 0) { lockup_progress(); }
    struct exception_frame *next = dispatch_frame(f);
    if (mask) { mask->pc = 0; }
    return next;
}
#else
struct exception_frame *exception_dispatch(struct exception_frame *f) { return dispatch_frame(f); }
#endif

static struct exception_frame *dispatch_frame(struct exception_frame *f)
{
    if (f && f->vector == 8 && ((f->esr >> 26) & 63) == 0x15 &&
        (flight_active() || flight_hook_active(PROBE_SYSCALL))) {
        uint64_t begin = timer_ticks(), call = f->x[8];
        dispatch(f);
        flight_syscall(call, begin);
        return arch_exception_return(f);
    }
    if (f && (f->vector == 4 || f->vector == 8) && flight_active()) {
        unsigned ec = (f->esr >> 26) & 63;
        if (ec == 0x24 || ec == 0x25 || ec == 0x20 || ec == 0x21) {
            flight_record(FLIGHT_FAULT, timer_ticks(), f->esr, f->far, 0);
        }
    }
    dispatch(f);
    return arch_exception_return(f);
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool exception_command(const char *line)
{
    if (same(line, "excinfo")) {
        uint64_t flags = irq_save(), sync = sync_count, irqs = irq_count;
        irq_restore(flags);
        console_write("Exception frames: x0..x30, ELR/SPSR/ESR/FAR/vector; 288 bytes, 16-byte aligned.\nsynchronous=");
        console_u64(sync);
        console_write(" IRQ=");
        console_u64(irqs);
        console_write(
            "\nEL0 SVC/IRQ/faults use process policy. Armed EL1 probes resume; unexpected kernel exceptions halt.\n");
        return true;
    }
    if (same(line, "exctest")) {
        uint64_t flags = irq_save();
        testing = true;
        observed = false;
        uint64_t bad = exception_test_registers();
        bool good = observed && !testing && !bad;
        testing = false;
        irq_restore(flags);
        console_write(
            good ? "PASS: synchronous exception returned with all 31 GPRs, SP and NZCV preserved.\n"
                 : "FAIL: exception register-return test.\n");
        return true;
    }
    return false;
}
