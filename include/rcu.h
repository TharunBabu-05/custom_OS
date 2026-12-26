#ifndef OS_RCU_H
#define OS_RCU_H
#include <stdbool.h>
#include <stdint.h>

/* One reader slot per CPU: the boot CPU and up to seven workers
 * (SMP_WORKER_LIMIT). Callers pass the boot CPU as 0, worker N as N + 1. */
enum { RCU_SLOTS = 3, RCU_CPUS = 8 };
struct rcu_domain {
    uint64_t epoch;
    uint64_t readers[RCU_CPUS]; /* epoch+1, or zero at a quiescent point */
};

/* One writer per domain. A read section owns its CPU slot and stays on that
 * CPU until unlock. Published objects are immutable until their grace period. */
static inline unsigned rcu_read_lock(struct rcu_domain *domain, unsigned cpu)
{
    uint64_t epoch;
    /* Order reader announcements, validation and writer scans together.
     * A reader that validates before retirement must appear in the scan
     * unless it already unlocked or entered a newer epoch. */
    do {
        epoch = __atomic_load_n(&domain->epoch, __ATOMIC_SEQ_CST);
        __atomic_store_n(&domain->readers[cpu], epoch + 1, __ATOMIC_SEQ_CST);
    } while (epoch != __atomic_load_n(&domain->epoch, __ATOMIC_SEQ_CST));
    return (unsigned)(epoch % RCU_SLOTS);
}

static inline void rcu_read_unlock(struct rcu_domain *domain, unsigned cpu)
{ __atomic_store_n(&domain->readers[cpu], 0, __ATOMIC_SEQ_CST); }

static inline unsigned rcu_current(const struct rcu_domain *domain)
{ return (unsigned)(__atomic_load_n(&domain->epoch, __ATOMIC_ACQUIRE) % RCU_SLOTS); }

static inline bool rcu_write_slot(const struct rcu_domain *domain, unsigned *slot)
{
    uint64_t next = __atomic_load_n(&domain->epoch, __ATOMIC_RELAXED) + 1;
    if (next == UINT64_MAX) { return false; }
    if (next >= RCU_SLOTS) {
        for (unsigned cpu = 0; cpu < RCU_CPUS; ++cpu) {
            if (__atomic_load_n(&domain->readers[cpu], __ATOMIC_SEQ_CST) == next - RCU_SLOTS + 1) { return false; }
        }
    }
    *slot = (unsigned)(next % RCU_SLOTS);
    return true;
}

static inline void rcu_publish(struct rcu_domain *domain)
{
    uint64_t next = __atomic_load_n(&domain->epoch, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&domain->epoch, next, __ATOMIC_SEQ_CST);
}
#endif
