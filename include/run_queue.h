#ifndef OS_RUN_QUEUE_H
#define OS_RUN_QUEUE_H
#include <stdint.h>

enum { RUN_QUEUE_CPUS=4, RUN_QUEUE_SLOTS=32 };
struct run_queue {
    unsigned online;
    uint32_t ready;
    struct { unsigned head,tail,count; } cpu[RUN_QUEUE_CPUS];
    /* Links store slot + 1 so zero represents the end of a list. */
    struct { unsigned previous,next,cpu; } link[RUN_QUEUE_SLOTS];
};

/* The boot CPU owns the queues and transfers tasks only between rounds. */
void run_queue_push(struct run_queue *,unsigned slot,unsigned preferred_cpu);
void run_queue_remove(struct run_queue *,unsigned slot);
/* At most one pick per online CPU. Each CPU takes its own head first.
 * Idle CPUs then take the oldest task from the longest remaining queue. */
unsigned run_queue_select(struct run_queue *,unsigned slots[RUN_QUEUE_CPUS],unsigned *stolen);
#endif
