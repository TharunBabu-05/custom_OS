/* Lockup and hang detection (task 585).
 *
 * Every CPU counts its own progress (returns to its scheduling loop,
 * exceptions from user mode, idle waits, hypervisor guest exits) and its own
 * timer interrupts.
 *
 * - Soft lockup: a CPU keeps taking timer interrupts but makes no progress for
 *   LOCKUP_SOFT_MS. Its own timer interrupt reports it, with the backtrace of
 *   the interrupted code.
 * - Hard lockup: neither counter of an armed CPU moves for LOCKUP_HARD_MS,
 *   which means it ran with interrupts masked all that time. Another CPU
 *   reports it: the boot CPU watches the workers and the lowest armed worker
 *   watches the boot CPU. AArch64 has no NMI here (the Pi 5's non-secure
 *   GIC-400 cannot raise FIQ at EL1), so the backtrace starts where the stuck
 *   CPU masked interrupts: the outermost irq_save() caller or the exception
 *   it entered.
 *
 * A CPU is armed while it is expected to take timer interrupts: the boot CPU
 * from timerstart, a worker while its local timer is routed (it keeps a
 * LOCKUP_WATCHDOG_MS watchdog timer armed, also when idle).
 *
 * Reports go to the UART: "LOCKUP: soft cpu=N ...", "LOCKUP: hard cpu=N ..."
 * and "LOCKUP: cpu=N recovered after M ms". CPU 0 is the boot CPU and CPU
 * slot + 1 is worker slot. Built with OUROS_LOCKUP (QEMU targets).
 */
#ifndef OUROS_LOCKUP_H
#define OUROS_LOCKUP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    LOCKUP_SOFT_MS = 2000,
    LOCKUP_HARD_MS = 5000,
    LOCKUP_WATCHDOG_MS = 500,
    LOCKUP_CHECK_MS = 100,
    /* A longer pause between an observer's own checks restarts its evidence:
     * the observer stalled, not necessarily the CPU it watches. */
    LOCKUP_SOFT_GAP_MS = 1500,
    LOCKUP_HARD_GAP_MS = 2000
};

/* Policy (kernel/scheduler/lockup_policy.c, host tested). */
enum lockup_verdict { LOCKUP_NONE, LOCKUP_STUCK, LOCKUP_RECOVERED };
struct lockup_watch {
    uint64_t value, since, checked;
    bool started, reported;
};
/* One observation at now of a counter that moves while the watched CPU makes
 * progress. STUCK once the counter has not moved for limit ticks, then
 * RECOVERED when it moves again; *stuck_for (if not NULL) is how long it had
 * not moved. A gap longer than gap since the previous observation restarts
 * the evidence (unless already reported). */
enum lockup_verdict
lockup_observe(struct lockup_watch *, uint64_t value, uint64_t now, uint64_t limit, uint64_t gap, uint64_t *stuck_for);
void lockup_watch_reset(struct lockup_watch *);

struct exception_frame;
#ifdef OUROS_LOCKUP
/* Hooks (kernel/core/lockup.c). All take the calling CPU from arch_cpu_local. */
void lockup_progress(void);
/* A timer interrupt on this CPU; lockup_interrupt then runs the checks with
 * the interrupted frame. */
void lockup_tick(void);
void lockup_interrupt(const struct exception_frame *);
/* This CPU starts or stops being expected to take timer interrupts. */
void lockup_arm(bool armed);
/* Boot CPU: report soft lockups in this scope. Returns the previous scope.
 * Off by default and while a monitor command runs (commands are synchronous
 * and may run for minutes); on in the monitor loop and in user rounds. */
bool lockup_soft_scope(bool on);
/* The outermost interrupt mask on this CPU: irq_save() (pc and frame of its
 * caller) or an exception entry (0 pc clears). last_pc/last_fp record every
 * irq_save(), for where a masked CPU still runs. */
struct lockup_mask {
    uint64_t pc, fp, vector, elr, last_pc, last_fp;
};
extern struct lockup_mask lockup_masks[];
bool lockup_command(const char *line);
#else
static inline void lockup_progress(void) {}
static inline void lockup_tick(void) {}
static inline void lockup_interrupt(const struct exception_frame *f) { (void)f; }
static inline void lockup_arm(bool armed) { (void)armed; }
static inline bool lockup_soft_scope(bool on)
{
    (void)on;
    return false;
}
static inline bool lockup_command(const char *line)
{
    (void)line;
    return false;
}
#endif
#endif
