/* Per-thread EL1 stacks (kernel plan task 523).
 *
 * Each EL0 thread owns a 64 KiB kernel stack in the top 64 MiB of the
 * kernel heap arena, as large as the boot CPU's stack: system call paths
 * such as spawn over USB storage need more than 16 KiB today. A stack sits
 * in the upper half of a 128 KiB-aligned slot whose lower half is never
 * mapped, so every valid stack address has
 * bit ARCH_KSTACK_SHIFT set and an overflow clears it. vectors.S tests that
 * bit before it writes an EL1 frame and moves an overflowing CPU to its
 * emergency stack, where arch_stack_overflow() names the thread and stops.
 *
 * process_arch_enter() records where the kernel loop resumes on each CPU.
 * arch_exception_return() moves the outgoing frame to the top of the stack
 * of the thread that runs next, or below that resume point when the
 * exception returns to the kernel loop, before vectors.S restores it. */
#include "arch.h"
#include "console.h"
#include "hardening.h"
#include "cpu.h"
#include "irq.h"
#include "mmu.h"
#include "process.h"
#include "smp.h"
#include "smp_lock.h"
#include <string.h>

enum {
    KSTACK_BYTES = 1u << ARCH_KSTACK_SHIFT,
    KSTACK_SLOT = 2u * KSTACK_BYTES,
    KSTACK_PAGES = KSTACK_BYTES / PAGE_SIZE,
    KSTACK_SLOTS = (unsigned)(MMU_KSTACK_SIZE / KSTACK_SLOT),
    EMERGENCY_BYTES = 4096
};
_Static_assert(
    KSTACK_BYTES % PAGE_SIZE == 0 && (MMU_HEAP_SIZE - MMU_KSTACK_SIZE) % KSTACK_SLOT == 0,
    "kernel stack slot layout: the arena base is 1 GiB aligned");
_Static_assert(MMU_HEAP_SLOT_MIN >= 256, "vectors.S tests bit 38 for a kernel stack address");
_Static_assert(ARCH_KSTACK_SHIFT == 16, "vectors.S tests bit 16 of a kernel stack address");
_Static_assert(!(SMP_LOCK_SLOTS & SMP_WORKER_LIMIT), "vectors.S masks the CPU number with SMP_WORKER_LIMIT");
#define PAINT UINT64_C(0x6b636174736c656b) /* "kelstack" */

extern void process_arch_enter(
    const struct exception_frame *frame, uint64_t stack, uint64_t thread_pointer, uint64_t kernel_stack,
    uint64_t *resume);
extern unsigned char process_arch_return[];
extern void process_arch_park(struct task_context *save, uint64_t resume_sp);
extern void process_arch_resume(const struct task_context *context, uint64_t *resume);

_Alignas(16) unsigned char arch_emergency_stacks[SMP_LOCK_SLOTS][EMERGENCY_BYTES];
static uint64_t used_slots[KSTACK_SLOTS / 64];
static uint64_t resume_sp[SMP_LOCK_SLOTS], return_top[SMP_LOCK_SLOTS], deferred[SMP_LOCK_SLOTS];
static struct arch_kernel_stack_stats stats;

#ifdef OUROS_THREAD_KERNEL_STACKS
static bool enabled = true;
#else
static bool enabled;
#endif

/* -DebugMemory builds check heap arena accesses against a shadow map. */
static void shadow(uint64_t bottom, bool accessible)
{
#ifdef OUROS_DEBUG_MEMORY
    hardening_shadow(bottom, KSTACK_PAGES, accessible ? KSTACK_BYTES : 0);
#else
    (void)bottom;
    (void)accessible;
#endif
}

static uint64_t slot_base(unsigned slot) { return MMU_KSTACK_BASE + (uint64_t)slot * KSTACK_SLOT; }
static uint64_t stack_bottom(uint64_t top) { return top - KSTACK_BYTES; }
static bool on_stack(uint64_t top, uint64_t sp) { return sp > stack_bottom(top) - KSTACK_BYTES && sp <= top; }
static uint64_t current_sp(void)
{
    uint64_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

static bool valid_top(uint64_t top)
{
    return top >= MMU_KSTACK_BASE + KSTACK_SLOT && top <= MMU_KSTACK_BASE + MMU_KSTACK_SIZE &&
        !((top - MMU_KSTACK_BASE) % KSTACK_SLOT);
}

static unsigned slot_of(uint64_t top) { return (unsigned)((top - MMU_KSTACK_BASE) / KSTACK_SLOT) - 1; }

static void release(uint64_t top)
{
    const uint64_t *word = (const uint64_t *)(uintptr_t)stack_bottom(top);
    unsigned untouched = 0;
    while (untouched < KSTACK_BYTES / 8 && word[untouched] == PAINT) { ++untouched; }
    uint64_t depth = KSTACK_BYTES - (uint64_t)untouched * 8;
    if (depth > stats.deepest) { stats.deepest = depth; }
    unsigned slot = slot_of(top);
    shadow(stack_bottom(top), false);
    if (mmu_heap_unmap(stack_bottom(top), KSTACK_PAGES)) {
        used_slots[slot / 64] &= ~(1ULL << (slot % 64));
        --stats.live;
        ++stats.freed;
    } else {
        ++stats.failures; /* The slot stays reserved; its pages are the heap's to account for. */
    }
}

/* A stack that was current when its thread was freed is released once the
 * CPU runs elsewhere. */
static void release_deferred(unsigned cpu)
{
    uint64_t top = deferred[cpu];
    if (top && !on_stack(top, current_sp())) {
        deferred[cpu] = 0;
        release(top);
    }
}

bool arch_kernel_stack_alloc(uint64_t *top)
{
    *top = 0;
    if (!enabled) { return false; }
    uint64_t flags = irq_save();
    unsigned cpu = smp_current_slot();
    release_deferred(cpu);
    bool ok = false;
    for (unsigned slot = 0; slot < KSTACK_SLOTS && !ok; ++slot) {
        if (used_slots[slot / 64] & (1ULL << (slot % 64))) { continue; }
        uint64_t bottom = slot_base(slot) + KSTACK_BYTES;
        if (mmu_heap_map_at(bottom, KSTACK_PAGES) != MMU_HEAP_OK) { break; }
        shadow(bottom, true);
        uint64_t *word = (uint64_t *)(uintptr_t)bottom;
        for (unsigned i = 0; i < KSTACK_BYTES / 8; ++i) { word[i] = PAINT; }
        used_slots[slot / 64] |= 1ULL << (slot % 64);
        *top = bottom + KSTACK_BYTES;
        ok = true;
    }
    if (ok) {
        ++stats.allocated;
        if (++stats.live > stats.peak) { stats.peak = stats.live; }
    } else {
        ++stats.failures;
    }
    irq_restore(flags);
    return ok;
}

void arch_kernel_stack_free(uint64_t top)
{
    if (!top || !valid_top(top)) { return; }
    uint64_t flags = irq_save();
    unsigned cpu = smp_current_slot();
    for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) {
        if (return_top[i] == top) { return_top[i] = 0; }
    }
    if (on_stack(top, current_sp())) {
        release_deferred(cpu);
        if (deferred[cpu]) { release(deferred[cpu]); }
        deferred[cpu] = top;
    } else {
        release(top);
    }
    irq_restore(flags);
}

unsigned arch_kernel_stack_pages(uint64_t top) { return top ? KSTACK_PAGES : 0; }

void arch_kernel_stack_select(uint64_t top) { return_top[smp_current_slot()] = top; }

struct arch_kernel_stack_stats arch_kernel_stack_stats(void)
{
    uint64_t flags = irq_save();
    release_deferred(smp_current_slot());
    struct arch_kernel_stack_stats out = stats;
    for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) { out.deferred += deferred[i] != 0; }
    irq_restore(flags);
    return out;
}

void arch_enter_user(const struct exception_frame *frame, uint64_t stack, uint64_t thread_pointer, uint64_t top)
{
    unsigned cpu = smp_current_slot();
    return_top[cpu] = top;
    process_arch_enter(frame, stack, thread_pointer, top, &resume_sp[cpu]);
    /* Back on the kernel loop's stack: a stack freed while it was current
     * can go now, before the caller checks its resources. */
    uint64_t flags = irq_save();
    release_deferred(smp_current_slot());
    irq_restore(flags);
}

void arch_kernel_park(struct task_context *save)
{
    unsigned cpu = smp_current_slot();
    ++stats.parked;
    process_arch_park(save, resume_sp[cpu]);
}

void arch_kernel_resume(const struct task_context *context)
{
    unsigned cpu = smp_current_slot();
    ++stats.resumed;
    process_arch_resume(context, &resume_sp[cpu]);
    uint64_t flags = irq_save();
    release_deferred(smp_current_slot());
    irq_restore(flags);
}

struct exception_frame *arch_exception_return(struct exception_frame *f)
{
    unsigned cpu = smp_current_slot();
    uint64_t target;
    if (arch_frame_to_user(f)) {
        /* A thread without a kernel stack takes its next exception where
         * the per-CPU design put it, below the kernel loop, never on the
         * stack of the thread that ran before it (which may be parked). */
        target = return_top[cpu] ? return_top[cpu] : resume_sp[cpu];
    } else if (f->elr == (uintptr_t)process_arch_return && resume_sp[cpu]) {
        target = resume_sp[cpu];
    } else {
        return f;
    }
    if (!target) { return f; }
    struct exception_frame *destination = (struct exception_frame *)(uintptr_t)(target - sizeof(*f));
    if (destination != f) { memmove(destination, f, sizeof(*f)); }
    return destination;
}

/* Entered from vectors.S on this CPU's emergency stack. The interrupted x0
 * and x1 are lost; overflowed holds the stack pointer that overflowed. */
void arch_stack_overflow(uint64_t overflowed)
{
    irq_fatal_stop();
    uint64_t elr, esr, far, mpidr;
    __asm__ volatile("mrs %0, elr_el1; mrs %1, esr_el1; mrs %2, far_el1; mrs %3, mpidr_el1"
                     : "=r"(elr), "=r"(esr), "=r"(far), "=r"(mpidr));
    uint64_t top = (overflowed & ~(uint64_t)(KSTACK_SLOT - 1)) + KSTACK_SLOT;
    console_write("FATAL: kernel stack overflow on CPU ");
    console_u64((mpidr ^ mpidr >> 8) & SMP_WORKER_LIMIT); /* the emergency stack index vectors.S used */
    console_write(" stack=");
    console_hex(stack_bottom(top));
    console_write("-");
    console_hex(top);
    console_write(" sp=");
    console_hex(overflowed);
    console_write(" pc=");
    console_hex(elr);
    console_write(" far=");
    console_hex(far);
    console_write(" esr=");
    console_hex(esr);
    console_write("\n");
    process_report_kernel_stack(top);
    console_write("CPU halted. Reset the board or close the emulator.\n");
    cpu_halt();
}

#ifdef OUROS_SELFTESTS
extern uint64_t arch_call_on_stack(uint64_t top, uint64_t (*fn)(uint64_t), uint64_t argument);
static volatile uint64_t sink;
static uint64_t recurse(uint64_t depth)
{
    volatile unsigned char frame[192];
    frame[0] = (unsigned char)depth;
    sink += frame[0];
    return depth ? recurse(depth - 1) + 1 : 0;
}

static bool kstack_test(bool overflow)
{
    uint64_t top;
    if (!arch_kernel_stack_alloc(&top)) {
        console_write("kstacktest: no kernel stack (disabled or unavailable).\n");
        return false;
    }
    uint64_t levels = overflow ? 1000000 : 32;
    if (overflow) { console_write("kstacktest: recursing past the guard page.\n"); }
    uint64_t result = arch_call_on_stack(top, recurse, levels);
    arch_kernel_stack_free(top);
    return result == levels;
}
#endif

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool arch_kernel_stack_command(const char *line)
{
    if (same(line, "kstackinfo")) {
        struct arch_kernel_stack_stats s = arch_kernel_stack_stats();
        console_write("Kernel stacks: enabled=");
        console_write(enabled ? "yes" : "no");
        console_write(" bytes=");
        console_u64(KSTACK_BYTES);
        console_write(" live=");
        console_u64(s.live);
        console_write(" peak=");
        console_u64(s.peak);
        console_write(" allocated=");
        console_u64(s.allocated);
        console_write(" freed=");
        console_u64(s.freed);
        console_write(" deferred=");
        console_u64(s.deferred);
        console_write(" failures=");
        console_u64(s.failures);
        console_write(" deepest=");
        console_u64(s.deepest);
        console_write(" parked=");
        console_u64(s.parked);
        console_write(" resumed=");
        console_u64(s.resumed);
        console_write("\n");
        return true;
    }
#ifdef OUROS_SELFTESTS
    if (same(line, "kstacktest")) {
        console_write(
            kstack_test(false) ? "PASS: kernel stack call, return and release.\n" : "FAIL: kernel stack self-test.\n");
        return true;
    }
    if (same(line, "kstacktest overflow")) {
        (void)kstack_test(true);
        console_write("FAIL: kernel stack overflow was not caught.\n");
        return true;
    }
#endif
    return false;
}
