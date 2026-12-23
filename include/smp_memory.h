#ifndef OS_SMP_MEMORY_H
#define OS_SMP_MEMORY_H
#include <stdbool.h>

enum { SMP_MEMORY_MAX_ROUNDS = 16, SMP_MEMORY_DEFAULT_ROUNDS = 4 };

/* Each worker owns its leases and calls the synchronized PMM directly.
 * Boot reads live leases only at the barrier or after verified quiescence. */
bool smp_memory_begin(unsigned workers);
void smp_memory_service(void);
void smp_memory_abort(void);
/* Only participants that acknowledged the current round may be reclaimed.
 * Unacknowledged owners remain retained until verified quiescence. */
bool smp_memory_finish(unsigned acknowledged);
/* Boot CPU only, after the specified worker has stopped accessing leases. */
bool smp_memory_reclaim(unsigned slot);
void smp_memory_print(unsigned slot);

/* The worker discards all aliases before returning, including on errors. */
bool smp_memory_worker(unsigned slot, unsigned rounds);
bool smp_heap_cycle(unsigned seed);
#endif
