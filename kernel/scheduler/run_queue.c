#include "run_queue.h"

void run_queue_push(struct run_queue *q,struct run_link *link,unsigned slot,unsigned preferred_cpu)
{
    if (!q->online || link->queued) { return; }
    unsigned cpu=preferred_cpu;
    if (cpu>=RUN_QUEUE_CPUS || !(q->online&(1u<<cpu))) {
        cpu=(unsigned)__builtin_ctz(q->online);
        for (unsigned i=cpu+1;i<RUN_QUEUE_CPUS;++i) {
            if ((q->online&(1u<<i)) && q->cpu[i].count<q->cpu[cpu].count) { cpu=i; }
        }
    }
    struct run_link *tail=q->cpu[cpu].tail;
    *link=(struct run_link){.previous=tail,.slot=slot,.cpu=cpu,.queued=true};
    if (tail) { tail->next=link; }
    else { q->cpu[cpu].head=link; }
    q->cpu[cpu].tail=link;
    ++q->cpu[cpu].count;
    ++q->ready;
}

void run_queue_remove(struct run_queue *q,struct run_link *link)
{
    if (!link->queued) { return; }
    unsigned cpu=link->cpu;
    struct run_link *previous=link->previous,*next=link->next;
    if (previous) { previous->next=next; }
    else { q->cpu[cpu].head=next; }
    if (next) { next->previous=previous; }
    else { q->cpu[cpu].tail=previous; }
    --q->cpu[cpu].count;
    --q->ready;
    *link=(struct run_link){0};
}

unsigned run_queue_select(struct run_queue *q,unsigned slots[RUN_QUEUE_CPUS],unsigned *stolen)
{
    unsigned assigned=0;
    *stolen=0;
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
        if (!(q->online&(1u<<cpu)) || !q->cpu[cpu].head) { continue; }
        struct run_link *link=q->cpu[cpu].head;
        slots[cpu]=link->slot;
        run_queue_remove(q,link);
        assigned|=1u<<cpu;
    }
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS && q->ready;++cpu) {
        if (!(q->online&(1u<<cpu)) || (assigned&(1u<<cpu))) { continue; }
        unsigned donor=0;
        for (unsigned i=1;i<RUN_QUEUE_CPUS;++i) {
            if (q->cpu[i].count>q->cpu[donor].count) { donor=i; }
        }
        struct run_link *link=q->cpu[donor].head;
        slots[cpu]=link->slot;
        run_queue_remove(q,link);
        assigned|=1u<<cpu;
        ++*stolen;
    }
    return assigned;
}
