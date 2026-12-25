/* The seeded data race for `kcsantest` (task 566). This object is built with
 * the race detector's instrumentation: every CPU increments one plain
 * counter with no lock, so a read on one CPU and a write on another
 * overlap. The compiler barrier keeps each increment a separate load and
 * store. */
#include "hardening.h"
#ifdef OUROS_KCSAN
#include "cpu.h"
#include "smp.h"

static unsigned long seeded_counter;

static void spin(const uint64_t *until)
{
    while (timer_ticks() < *until) {
        ++seeded_counter;
        __asm__ volatile("" ::: "memory");
    }
}

static void lane(unsigned slot, void *context)
{
    (void)slot;
    spin(context);
}

static void boot_lane(void *context) { spin(context); }

bool race_probe_run(unsigned milliseconds, uintptr_t *counter_address, unsigned *cpus_used);
bool race_probe_run(unsigned milliseconds, uintptr_t *counter_address, unsigned *cpus_used)
{
    unsigned mask = 0, count = smp_hv_workers(&mask);
    if (!count) { return false; }
    smp_hv_fn lanes[SMP_WORKER_LIMIT];
    void *contexts[SMP_WORKER_LIMIT];
    static uint64_t until;
    until = timer_ticks() + timer_frequency() * milliseconds / 1000;
    for (unsigned i = 0; i < count; ++i) {
        lanes[i] = lane;
        contexts[i] = &until;
    }
    smp_hv_round(lanes, contexts, mask, boot_lane, &until);
    *counter_address = (uintptr_t)&seeded_counter;
    *cpus_used = count + 1;
    return true;
}
#endif
