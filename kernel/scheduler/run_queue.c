#include "run_queue.h"

void run_queue_push(struct run_queue *q,unsigned slot,unsigned preferred_cpu)
{
    if (slot>=RUN_QUEUE_SLOTS || !q->online || (q->ready&(UINT32_C(1)<<slot))) { return; }
    unsigned cpu=preferred_cpu;
    if (cpu>=RUN_QUEUE_CPUS || !(q->online&(1u<<cpu))) {
        cpu=(unsigned)__builtin_ctz(q->online);
        for (unsigned i=cpu+1;i<RUN_QUEUE_CPUS;++i) {
            if ((q->online&(1u<<i)) && q->cpu[i].count<q->cpu[cpu].count) { cpu=i; }
        }
    }
    unsigned tail=q->cpu[cpu].tail;
    q->link[slot].cpu=cpu;
    q->link[slot].previous=tail;
    q->link[slot].next=0;
    if (tail) { q->link[tail-1].next=slot+1; }
    else { q->cpu[cpu].head=slot+1; }
    q->cpu[cpu].tail=slot+1;
    ++q->cpu[cpu].count;
    q->ready|=UINT32_C(1)<<slot;
}

void run_queue_remove(struct run_queue *q,unsigned slot)
{
    if (slot>=RUN_QUEUE_SLOTS || !(q->ready&(UINT32_C(1)<<slot))) { return; }
    unsigned cpu=q->link[slot].cpu,previous=q->link[slot].previous,next=q->link[slot].next;
    if (previous) { q->link[previous-1].next=next; }
    else { q->cpu[cpu].head=next; }
    if (next) { q->link[next-1].previous=previous; }
    else { q->cpu[cpu].tail=previous; }
    --q->cpu[cpu].count;
    q->ready&=~(UINT32_C(1)<<slot);
}

unsigned run_queue_select(struct run_queue *q,unsigned slots[RUN_QUEUE_CPUS],unsigned *stolen)
{
    unsigned assigned=0;
    *stolen=0;
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
        if (!(q->online&(1u<<cpu)) || !q->cpu[cpu].head) { continue; }
        slots[cpu]=q->cpu[cpu].head-1;
        run_queue_remove(q,slots[cpu]);
        assigned|=1u<<cpu;
    }
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS && q->ready;++cpu) {
        if (!(q->online&(1u<<cpu)) || (assigned&(1u<<cpu))) { continue; }
        unsigned donor=0;
        for (unsigned i=1;i<RUN_QUEUE_CPUS;++i) {
            if (q->cpu[i].count>q->cpu[donor].count) { donor=i; }
        }
        slots[cpu]=q->cpu[donor].head-1;
        run_queue_remove(q,slots[cpu]);
        assigned|=1u<<cpu;
        ++*stolen;
    }
    return assigned;
}
