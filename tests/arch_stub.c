/* Stub definitions of the out-of-line architecture interface (include/arch.h).
 * scripts/check-arch-interface.py links the shared core against this file
 * for a non-AArch64 target, so every architecture operation the core needs
 * must be listed in arch.h and defined here. Nothing here runs. */
#include "arch.h"
#include "console.h"
#include "cpu.h"
#include "fpsimd.h"
#include "irq.h"
#include "mmu.h"
#include "smp.h"
#include "task.h"
#include "user_mmu.h"

extern unsigned char process_arch_return[];
uint64_t irq_test_registers(uint64_t duration_ticks);

void mmu_switch_context(uint64_t ttbr0) { (void)ttbr0; }
void mmu_invalidate_asid(uint16_t asid) { (void)asid; }
unsigned mmu_asid_bits(void) { return 8; }
void mmu_tlb_sync(void) {}
void mmu_clean_user_code(uint64_t physical) { (void)physical; }
void mmu_publish_user_code(void) {}
bool mmu_user_page(uint64_t physical) { return physical != 0; }
bool mmu_dma_buffer(uint64_t physical, size_t bytes) { return physical && bytes; }
bool mmu_dma_compatible(void) { return true; }
bool mmu_enabled(void) { return false; }
uint64_t mmu_kernel_return_pstate(void) { return 0; }

enum user_mmu_result user_mmu_build(
    struct user_tables *tables, const uint64_t kernel_root[512], const struct user_mapping *maps, unsigned count,
    struct memory_range writeback, const struct user_table_ops *ops)
{
    (void)tables;
    (void)kernel_root;
    (void)maps;
    (void)count;
    (void)writeback;
    (void)ops;
    return USER_MMU_MEMORY;
}
bool user_mmu_release(struct user_tables *tables, const struct user_table_ops *ops)
{
    (void)tables;
    (void)ops;
    return true;
}
bool user_mmu_lookup(const struct user_tables *tables, uint64_t virtual_address, struct user_translation *out)
{
    (void)tables;
    (void)virtual_address;
    (void)out;
    return false;
}
const char *user_mmu_result_text(enum user_mmu_result result) { return result == USER_MMU_OK ? "ok" : "error"; }

void arch_enter_user(
    const struct exception_frame *frame, uint64_t stack, uint64_t thread_pointer, uint64_t kernel_stack)
{
    (void)frame;
    (void)stack;
    (void)thread_pointer;
    (void)kernel_stack;
}
bool arch_kernel_stack_alloc(uint64_t *top)
{
    *top = 0;
    return false;
}
void arch_kernel_stack_free(uint64_t top) { (void)top; }
unsigned arch_kernel_stack_pages(uint64_t top)
{
    (void)top;
    return 0;
}
void arch_kernel_stack_select(uint64_t top) { (void)top; }
struct arch_kernel_stack_stats arch_kernel_stack_stats(void) { return (struct arch_kernel_stack_stats){0}; }
void arch_kernel_park(struct task_context *save) { (void)save; }
void arch_kernel_resume(const struct task_context *context) { (void)context; }
unsigned char process_arch_return[4];
void task_context_switch(struct task_context *old, const struct task_context *next)
{
    (void)old;
    (void)next;
}
uint64_t task_context_selftest(unsigned rounds) { return rounds; }

void arch_debug_program(bool step, uint64_t watch)
{
    (void)step;
    (void)watch;
}
bool arch_debug_watch_available(void) { return false; }

void fp_save(struct fp_state *state) { (void)state; }
void fp_load(const struct fp_state *state) { (void)state; }
void fp_zero(void) {}
void fp_access(bool el0) { (void)el0; }

uint64_t irq_save(void) { return 0; }
void irq_restore(uint64_t saved) { (void)saved; }
void irq_process_deadline(uint64_t deadline) { (void)deadline; }
void irq_process_tickless(uint64_t deadline) { (void)deadline; }
uint64_t irq_timer_interrupts(void) { return 0; }
void irq_idle_wait(uint64_t saved, uint64_t deadline, bool poll)
{
    (void)saved;
    (void)deadline;
    (void)poll;
}
uint64_t irq_timer_delivered(void) { return 0; }
bool irq_timer_running(void) { return false; }
struct irq_counters irq_read_counters(void) { return (struct irq_counters){0}; }
void irq_fatal_stop(void) {}
uint64_t irq_test_registers(uint64_t duration_ticks) { return duration_ticks; }
uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 1; }

unsigned smp_current_slot(void) { return 0; }
struct smp_worker_counts smp_count_workers(void) { return (struct smp_worker_counts){0}; }
void smp_user_kick(void) {}
void smp_user_cut(uint64_t at) { (void)at; }
void smp_user_round(
    struct smp_user_slice *slices, unsigned worker_mask, uint64_t kernel_root, const struct smp_user_slice *boot_slice,
    void (*run_boot)(void *), void *context)
{
    (void)slices;
    (void)worker_mask;
    (void)kernel_root;
    (void)boot_slice;
    (void)run_boot;
    (void)context;
}
unsigned smp_user_workers(unsigned *mask)
{
    *mask = 0;
    return 0;
}
unsigned smp_park_io_worker(unsigned worker_mask, unsigned sequence)
{
    (void)worker_mask;
    (void)sequence;
    return 0;
}
bool smp_resume_io_worker(unsigned slot) { return slot == 0; }
bool smp_set_cpu_online(unsigned cpu, bool enable, bool *routed)
{
    (void)cpu;
    (void)enable;
    *routed = false;
    return false;
}

void uart_putc(char c) { (void)c; }
void user_mmu_audit(uint64_t root_physical, uint64_t user_first, uint64_t user_end, struct user_mmu_audit *out)
{
    (void)root_physical;
    (void)user_first;
    (void)user_end;
    *out = (struct user_mmu_audit){0};
}

bool irq_console_interrupts(void) { return false; }
