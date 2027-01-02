/* The architecture interface of the shared kernel core (ADR 0007 stage 2).
 *
 * The shared core (kernel/process, kernel/syscall and kernel/scheduler)
 * reaches the CPU only through what this header lists. An architecture
 * supplies two things:
 *
 * 1. arch_<name>.h with the saved frame layouts and the inline operations
 *    below. AArch64 is the only implementation today; arch_stub.h is a
 *    deliberately different one for host builds. Architecture code
 *    (arch/, boards/) may use the frame fields directly; the core may not.
 * 2. The out-of-line operations listed between the "begin" and "end" marks
 *    at the end of this file, defined in arch/<name>/ and the timer and
 *    console drivers of that architecture.
 *
 * scripts/check-arch-interface.py compiles every core source against
 * arch_stub.h for another instruction set and links the result against the
 * stub definitions in tests/arch_stub.c. Inline assembly, a frame field or a
 * call into arch/aarch64 that is not listed here then fails the check.
 *
 * Inline operations (macros may be assigned to):
 *
 *   Saved user frame (struct exception_frame)
 *     ARCH_SYSCALL_NUMBER(f), ARCH_SYSCALL_ARG(f, n), ARCH_SYSCALL_RESULT(f)
 *         system call number, argument n (< ARCH_SYSCALL_ARGS) and result.
 *     ARCH_CALL_ARG(f, n)        argument n of the function a user entry calls
 *                                (thread entry, signal handler, interpreter).
 *     arch_syscall_args(f)       ARCH_SYSCALL_ARGS consecutive arguments.
 *     arch_frame_copy_registers(f, out, capacity)
 *                                Copy general registers in the published
 *                                order. Zero unused destination slots.
 *     arch_frame_pc / arch_frame_set_pc / arch_frame_set_return_address
 *     arch_frame_fp(f), arch_frame_link(f), ARCH_FRAME_RECORD_NEXT, ARCH_FRAME_RECORD_RETURN
 *                                the frame pointer and the offsets of the
 *                                caller's frame pointer and return address
 *                                in a frame record (profiler, task 606).
 *     arch_frame_status(f)       processor status as core dumps report it.
 *     arch_frame_init_user(f, pc)          a fresh user frame entering pc.
 *     arch_frame_keep_user_status(f, from) user mode, condition flags of from.
 *     arch_frame_restore_user(f, saved)    a clean user frame holding only the
 *                                general registers, pc and condition flags
 *                                of an untrusted saved frame (task 579).
 *     arch_frame_restart_syscall(f)        re-execute the system call.
 *     arch_frame_to_user(f)                returning to user mode.
 *     arch_frame_return_to_kernel(f, pc)   return to kernel code at pc.
 *     arch_frame_trap(f)                   why the CPU left user mode.
 *     arch_frame_fault(f)                  decoded memory fault.
 *     arch_frame_syndrome(f), arch_frame_fault_address(f)
 *                                raw cause and address, saved for reports.
 *     arch_syndrome_has_address(syndrome)  the saved fault address is valid.
 *     arch_syndrome_permission_fault(syndrome, instruction)
 *     arch_frame_set_debug(f, enabled, step), arch_frame_stepping(f)
 *   User registers outside the frame
 *     arch_user_registers_save(&sp, &thread_pointer), arch_user_registers_restore
 *   User memory, with user permissions in the current address space
 *     ARCH_USER_ADDRESS_LIMIT, arch_user_page_accessible(page, write)
 *     arch_user_load64 / arch_user_store64 / arch_user_load8 / arch_user_store8
 *   Address space
 *     arch_address_space_current(), mmu_tagged_root (mmu.h)
 *   Kernel context (struct task_context)
 *     arch_task_context_entry(context, pc)
 *   CPU
 *     arch_cpu_relax(), arch_load_acquire32(word), arch_random64(&value)
 *     arch_cpu_local()                     this CPU's per-CPU pointer.
 *     ARCH_CORE_ID                         uos_child_core architecture value.
 *     ARCH_IRQ_MASKED(flags)               irq_save() result had IRQs masked.
 *     ARCH_IRQ_MASKED_STATE                initial saved state with IRQs masked.
 */
#ifndef OUROS_ARCH_H
#define OUROS_ARCH_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Why the CPU entered the kernel from user mode. */
enum arch_trap {
    ARCH_TRAP_SYSCALL,
    ARCH_TRAP_IRQ,
    ARCH_TRAP_DATA_ABORT,
    ARCH_TRAP_INSTRUCTION_ABORT,
    ARCH_TRAP_FP, /* first FP/SIMD use while access traps */
    ARCH_TRAP_STEP,
    ARCH_TRAP_WATCHPOINT,
    ARCH_TRAP_BREAKPOINT,
    ARCH_TRAP_FAULT, /* any other synchronous exception from user mode */
    ARCH_TRAP_OTHER /* not a user synchronous exception or IRQ */
};

enum arch_fault_kind { ARCH_FAULT_OTHER, ARCH_FAULT_TRANSLATION, ARCH_FAULT_ACCESS_FLAG, ARCH_FAULT_PERMISSION };

/* A decoded data or instruction abort. level is the translation table
 * level (0-3) for translation, access flag and permission faults. */
struct arch_fault {
    uint64_t address;
    enum arch_fault_kind kind;
    unsigned level;
    bool write; /* the access was a write */
    bool address_valid; /* address holds the faulting address */
    bool table_walk; /* the fault happened during a table walk */
    bool cache_maintenance; /* raised by a cache maintenance instruction */
    bool external; /* external abort classification bit */
};

/* AArch64 is the default, also for native host tests of AArch64 code;
 * OUROS_ARCH_STUB selects the stub for the interface check. */
#if defined(OUROS_ARCH_STUB)
#include "arch_stub.h"
#elif defined(OUROS_ARCH_RISCV64)
#include "arch_riscv64.h" /* shared core on RV64 (task 557) */
#elif defined(OUROS_ARCH_X86_64)
#include "arch_x86_64.h" /* shared core on x86-64 (task 558) */
#else
#include "arch_aarch64.h"
#endif

#if !defined(OUROS_ARCH_X86_64) || defined(OUROS_ARCH_STUB)
static inline void arch_frame_copy_registers(const struct exception_frame *f, uint64_t *out, size_t capacity)
{
    const uint64_t *registers = arch_frame_registers(f);
    for (size_t i = 0; i < capacity; ++i) { out[i] = i < ARCH_FRAME_REGISTERS ? registers[i] : 0; }
}
#endif

/* User mapping descriptors. Physical addresses are page-aligned. A block
 * is a 2 MiB leaf in the middle table. The caller publishes table changes
 * and synchronizes TLBs after changing access or permission bits. */
static inline uint64_t arch_user_pte_table(uint64_t physical)
{ return (physical >> ARCH_PTE_ADDRESS_SHIFT) | ARCH_PTE_TABLE_BITS; }

static inline uint64_t arch_user_pte_physical(uint64_t entry)
{ return (entry & ARCH_PTE_ADDRESS_MASK) << ARCH_PTE_ADDRESS_SHIFT; }

static inline uint64_t arch_user_pte_relocate(uint64_t entry, uint64_t physical)
{ return (entry & ~ARCH_PTE_ADDRESS_MASK) | (physical >> ARCH_PTE_ADDRESS_SHIFT); }

static inline bool arch_user_pte_valid(uint64_t entry) { return (entry & ARCH_PTE_VALID_BIT) != 0; }
static inline bool arch_user_pte_writable(uint64_t entry)
{ return (entry & ARCH_PTE_WRITE_BIT) != ARCH_PTE_READONLY_BITS; }

static inline bool arch_user_pte_executable(uint64_t entry)
{ return (entry & ARCH_PTE_EXEC_BIT) == ARCH_PTE_EXEC_BITS; }

static inline uint64_t arch_user_pte_readonly(uint64_t entry)
{ return (entry & ~ARCH_PTE_WRITE_BIT) | ARCH_PTE_READONLY_BITS; }

static inline bool arch_user_pte_accessed(uint64_t entry) { return (entry & ARCH_PTE_ACCESSED_BIT) != 0; }
static inline uint64_t arch_user_pte_set_accessed(uint64_t entry, bool accessed)
{ return accessed ? entry | ARCH_PTE_ACCESSED_BIT : entry & ~ARCH_PTE_ACCESSED_BIT; }

/* Out-of-line operations. scripts/check-arch-interface.py reads the names
 * between the marks; each one is declared in the header named beside it.
 * arch-interface: begin
 *   Address space and TLB (mmu.h): mmu_switch_context mmu_invalidate_asid mmu_asid_bits
 *     mmu_tlb_sync mmu_clean_user_code mmu_publish_user_code mmu_user_page
 *     mmu_dma_buffer mmu_dma_compatible mmu_enabled mmu_kernel_return_pstate
 *   User page tables (user_mmu.h): user_mmu_build user_mmu_release
 *     user_mmu_lookup user_mmu_result_text user_mmu_audit
 *   User entry and kernel context switch (arch.h, process_internal.h, task.h):
 *     arch_enter_user process_arch_return task_context_switch
 *   Per-thread kernel stacks (arch.h): arch_kernel_stack_alloc
 *     arch_kernel_stack_free arch_kernel_stack_pages arch_kernel_stack_select
 *     arch_kernel_stack_stats
 *   Kernel waits (arch.h): arch_kernel_park arch_kernel_resume
 *   Hardware debug (arch.h): arch_debug_program arch_debug_watch_available
 *   FP/SIMD state (fpsimd.h): fp_save fp_load fp_zero fp_access
 *   Interrupts and timer (irq.h, cpu.h): irq_save irq_restore
 *     irq_process_deadline irq_process_tickless irq_idle_wait irq_timer_delivered irq_timer_interrupts irq_timer_running
 *     irq_console_interrupts
 *     irq_read_counters irq_fatal_stop timer_ticks timer_frequency
 *   CPUs and IPIs (smp.h): smp_current_slot smp_count_workers smp_user_kick smp_user_cut
 *     smp_user_round smp_user_workers smp_park_io_worker smp_resume_io_worker smp_set_cpu_online
 *   Console (console.h): uart_putc
 *   Self-test fixtures (task.h, irq.h): task_context_selftest irq_test_registers
 * arch-interface: end
 */

/* Enter user mode with frame, the user stack pointer and thread pointer.
 * kernel_stack is the top of the thread's kernel stack, or 0 to take EL0
 * exceptions on the caller's stack. Returns when an exception handler
 * returns the frame to process_arch_return. */
void arch_enter_user(
    const struct exception_frame *frame, uint64_t stack, uint64_t thread_pointer, uint64_t kernel_stack);

/* Per-thread kernel stacks with an unmapped guard. alloc returns false
 * (and *top = 0) when they are disabled or exhausted; the thread then uses
 * the per-CPU stack. free may be called on the current stack: the release
 * waits until the CPU runs elsewhere. pages is the memory a stack holds (0
 * for no stack). select names the stack of the thread the next return to
 * user mode resumes on this CPU. */
struct arch_kernel_stack_stats {
    uint64_t allocated, freed, deepest, parked, resumed;
    unsigned live, peak, deferred, failures;
};
bool arch_kernel_stack_alloc(uint64_t *top);
void arch_kernel_stack_free(uint64_t top);
unsigned arch_kernel_stack_pages(uint64_t top);
void arch_kernel_stack_select(uint64_t top);
struct arch_kernel_stack_stats arch_kernel_stack_stats(void);

/* A kernel path on a thread's kernel stack waits: park saves its context
 * in save and returns to this CPU's kernel loop; it returns when the loop
 * later calls resume with the same context. */
void arch_kernel_park(struct task_context *save);
void arch_kernel_resume(const struct task_context *context);

/* Program single-step and the one EL0 store watchpoint for the process that
 * is about to run. step and watch are the wanted state; 0 turns them off. */
void arch_debug_program(bool step, uint64_t watch);
bool arch_debug_watch_available(void);

#endif
