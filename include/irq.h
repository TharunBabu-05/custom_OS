#ifndef OS_IRQ_H
#define OS_IRQ_H
#include <stdint.h>
#include <stdbool.h>
#include "gic.h"
void irq_setup(const char *board, uintptr_t dtb);
bool irq_command(const char *line);
/* IRQ_ROUND_RETURN: a worker ended its user slice early and the round
 * should be cut (task 582). */
enum { IRQ_PERIODIC_TICK = 1, IRQ_PROCESS_DEADLINE = 2, IRQ_ROUND_RETURN = 4, IRQ_USER_WAKE = 8 };
bool irq_dispatch(unsigned *timer_events);
/* Foreground only, with no kernel lock or masked interrupt held. */
void irq_run_deferred(void);
uint64_t irq_save(void);
void irq_restore(uint64_t saved);
void irq_fatal_stop(void);
bool irq_timer_running(void);
/* Console input arrives by UART receive interrupt on the boot CPU, so an idle
 * loop that reads the console need not keep the periodic tick (task 543). */
bool irq_console_interrupts(void);
bool irq_ensure_periodic(void);
/* Boot CPU only, entered and returned with IRQs masked. Zero uses the next
 * periodic tick. Polling caps the sleep at the next periodic tick. */
void irq_idle_wait(uint64_t saved, uint64_t deadline, bool poll);
/* Boot CPU only, with IRQs masked. Zero cancels the EL0 compare. */
void irq_process_deadline(uint64_t deadline);
/* Arm a nonzero EL0 deadline in place of the periodic tick. */
void irq_process_tickless(uint64_t deadline);
/* Delivered IRQs since timerstart; snapshot with CPU IRQs briefly masked. */
uint64_t irq_timer_delivered(void);
uint64_t irq_timer_interrupts(void);
struct irq_counters {
    uint64_t delivered, skipped, unexpected;
    bool timer_running;
};
struct irq_counters irq_read_counters(void);
struct gic_state;
/* Foreground reservation. The returned controller has immutable banked I/O. */
const struct gic_state *irq_claim_sgi(void);
bool irq_release_sgi(void);
/* Quiesce a serial IRQ route owned by a worker in the supplied slot mask. */
bool irq_release_worker_serial(unsigned worker_mask);
/* Synchronous probes open with their source disabled. Close masks delivery
 * and waits for the worker. An unverified source retains its route claim. */
struct irq_worker_route {
    struct gic_spi_route saved;
    unsigned ticket, worker;
    bool bound;
};
bool irq_worker_open(
    struct irq_worker_route *, const char *owner, unsigned id, const char *affinity, bool edge, bool (*ack)(void *),
    void *context);
bool irq_worker_close(struct irq_worker_route *, bool source_quiescent);
struct irq_peripheral_route {
    struct gic_spi_route saved;
    unsigned ticket, intid;
    bool bound;
};
bool irq_peripheral_open(
    struct irq_peripheral_route *, const char *owner, unsigned id, bool edge, bool (*ack)(void *),
    void (*deferred)(void *), void *context);
bool irq_peripheral_close(struct irq_peripheral_route *, bool source_quiescent);
#endif
