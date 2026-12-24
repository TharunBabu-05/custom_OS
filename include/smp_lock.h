#ifndef OS_SMP_LOCK_H
#define OS_SMP_LOCK_H
#include "smp.h"
#include "io_lock_order.h"
#include <stdint.h>

enum { SMP_LOCK_SLOTS = SMP_WORKER_LIMIT + 1, SMP_LOCK_BOOT = SMP_WORKER_LIMIT };
/* Without an atomic word this is Lamport's bakery algorithm over plain
 * loads and stores, which works on Normal-NC memory where the BCM2712
 * aborts exclusive transactions. A bound word must be Normal-WB inner
 * shareable on every participating CPU; acquire then uses LDAXR/STXR. */
struct smp_lock {
    uint32_t tickets[SMP_LOCK_SLOTS];
    uint32_t *word;
};

/* One writer per slot. Only foreground EL1 code may acquire it. Zero the
 * lock before use or after all users are known to have stopped. */
bool smp_lock_acquire(struct smp_lock *, unsigned slot, uint64_t start, uint64_t budget);
void smp_lock_release(struct smp_lock *, unsigned slot);
bool smp_lock_idle(const struct smp_lock *);
/* Bind an idle lock to a zeroed cacheable word before any other CPU can
 * use it. Returns false and keeps the bakery path when the lock is busy. */
bool smp_lock_bind_atomic(struct smp_lock *, uint32_t *word);
bool smp_lock_atomic(const struct smp_lock *);
bool smp_io_lock_acquire(struct smp_lock *, enum io_lock_rank, enum io_lock_rank *);
void smp_io_lock_release(struct smp_lock *, enum io_lock_rank, enum io_lock_rank previous);
enum smp_lock_class {
    LOCK_UNCLASSIFIED,
    LOCK_CURSOR,
    LOCK_NAMESPACE,
    LOCK_SOCKET,
    LOCK_HEAP,
    LOCK_PAGES,
    LOCK_DESCRIPTOR,
    LOCK_TEST_A,
    LOCK_TEST_B,
    LOCK_CLASS_COUNT
};
#ifdef OUROS_DEBUG_MEMORY
bool smp_lock_acquire_class(struct smp_lock *, unsigned, uint64_t, uint64_t, enum smp_lock_class);
bool smp_lock_may_block(unsigned slot);
bool smp_lock_debug_command(const char *line);
/* IRQ handler context for the lock validator; no lock is IRQ-safe today. */
void smp_lock_irq_enter(unsigned slot);
void smp_lock_irq_exit(unsigned slot);
#else
static inline void smp_lock_irq_enter(unsigned slot) { (void)slot; }
static inline void smp_lock_irq_exit(unsigned slot) { (void)slot; }
#define smp_lock_acquire_class(lock, slot, start, budget, class_id) smp_lock_acquire(lock, slot, start, budget)
static inline bool smp_lock_may_block(unsigned slot)
{
    (void)slot;
    return true;
}
#endif
#endif
