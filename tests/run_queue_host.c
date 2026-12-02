#include "host_assert.h"
#include "run_queue.h"
#include <stdio.h>

int main(void)
{
    unsigned picks[RUN_QUEUE_CPUS],stolen;
    struct run_queue q={.online=0xf};
    for (unsigned i=0;i<RUN_QUEUE_SLOTS;++i) { run_queue_push(&q,i,RUN_QUEUE_CPUS); }
    assert(q.ready==UINT32_MAX);
    for (unsigned round=0;round<RUN_QUEUE_SLOTS/RUN_QUEUE_CPUS;++round) {
        assert(run_queue_select(&q,picks,&stolen)==0xf && !stolen);
        for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
            assert(picks[cpu]==round*RUN_QUEUE_CPUS+cpu);
        }
    }
    assert(!q.ready && !run_queue_select(&q,picks,&stolen) && !stolen);

    q=(struct run_queue){.online=0xd};
    run_queue_push(&q,31,3);
    run_queue_push(&q,31,0);
    assert(q.ready==(UINT32_C(1)<<31));
    assert(run_queue_select(&q,picks,&stolen)==8 && picks[3]==31 && !stolen);
    run_queue_push(&q,31,1);
    assert(run_queue_select(&q,picks,&stolen)==1 && picks[0]==31 && !stolen);

    for (unsigned i=0;i<7;++i) { run_queue_push(&q,i,3); }
    run_queue_remove(&q,0);
    run_queue_remove(&q,3);
    run_queue_remove(&q,6);
    run_queue_remove(&q,6);
    run_queue_push(&q,6,2);
    assert(run_queue_select(&q,picks,&stolen)==0xd && stolen==1);
    assert(picks[3]==1 && picks[2]==6 && picks[0]==2);
    assert(run_queue_select(&q,picks,&stolen)==9 && stolen==1);
    assert(picks[3]==4 && picks[0]==5 && !q.ready);

    q=(struct run_queue){.online=0xf};
    for (unsigned i=0;i<8;++i) { run_queue_push(&q,i,i<3 ? 1 : 2); }
    assert(run_queue_select(&q,picks,&stolen)==0xf && stolen==2);
    assert(picks[1]==0 && picks[2]==3 && picks[0]==4 && picks[3]==5);
    assert(run_queue_select(&q,picks,&stolen)==0xf && stolen==2);
    assert(picks[1]==1 && picks[2]==6 && picks[0]==2 && picks[3]==7 && !q.ready);
    run_queue_push(&q,RUN_QUEUE_SLOTS,0);
    run_queue_remove(&q,RUN_QUEUE_SLOTS);
    assert(!q.ready);
    puts("PASS: per-CPU FIFO, sparse topology, cancellation, slot reuse and oldest-task stealing.");
    return 0;
}
