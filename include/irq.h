#ifndef OS_IRQ_H
#define OS_IRQ_H
#include <stdint.h>
#include <stdbool.h>
void irq_setup(const char *board,uintptr_t dtb);
bool irq_command(const char *line);
enum { IRQ_PERIODIC_TICK=1, IRQ_PROCESS_DEADLINE=2 };
bool irq_dispatch(unsigned *timer_events);
/* Foreground only, with no kernel lock or masked interrupt held. */
void irq_run_deferred(void);
uint64_t irq_save(void);
void irq_restore(uint64_t saved);
void irq_fatal_stop(void);
bool irq_timer_running(void);
bool irq_ensure_periodic(void);
/* Boot CPU only, entered and returned with IRQs masked. Zero uses the next
 * periodic tick. Polling caps the sleep at the next periodic tick. */
void irq_idle_wait(uint64_t saved,uint64_t deadline,bool poll);
/* Boot CPU only, with IRQs masked. Zero cancels the EL0 compare. */
void irq_process_deadline(uint64_t deadline);
/* Delivered IRQs since timerstart; snapshot with CPU IRQs briefly masked. */
uint64_t irq_timer_delivered(void);
struct irq_counters { uint64_t delivered,skipped,unexpected; bool timer_running; };
struct irq_counters irq_read_counters(void);
struct gic_state;
/* Foreground reservation. The returned controller has immutable banked I/O. */
const struct gic_state *irq_claim_sgi(void);
bool irq_release_sgi(void);
/* Quiesce a serial IRQ route owned by a worker in the supplied slot mask. */
bool irq_release_worker_serial(unsigned worker_mask);
#endif
