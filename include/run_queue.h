#ifndef OS_RUN_QUEUE_H
#define OS_RUN_QUEUE_H
#include <stdbool.h>
#include <stdint.h>

enum { RUN_QUEUE_CPUS=4 };
struct run_link {
    struct run_link *previous,*next;
    unsigned slot,cpu,affinity,priority;
    uint64_t deadline;
    bool queued,inherited;
};
struct run_queue {
    unsigned online,ready,inherited;
    struct { struct run_link *head,*tail;unsigned count; } cpu[RUN_QUEUE_CPUS];
};

/* The boot CPU owns the queues and transfers tasks only between rounds. */
void run_queue_push(struct run_queue *,struct run_link *,unsigned slot,unsigned preferred_cpu);
void run_queue_push_policy(struct run_queue *,struct run_link *,unsigned slot,unsigned preferred_cpu,
    unsigned affinity,unsigned priority,bool inherited,uint64_t deadline);
void run_queue_remove(struct run_queue *,struct run_link *);
/* At most one pick per online CPU. Each CPU takes its own head first.
 * Idle CPUs then take the oldest task from the longest remaining queue. */
unsigned run_queue_select(struct run_queue *,unsigned slots[RUN_QUEUE_CPUS],unsigned *stolen);
#endif
