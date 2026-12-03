#include "host_assert.h"
#include "run_queue.h"
#include <stdio.h>

enum { TEST_SLOTS=96 };

int main(void)
{
    unsigned picks[RUN_QUEUE_CPUS],stolen;
    struct run_link links[TEST_SLOTS]={0};
    struct run_queue q={.online=0xf};
    for (unsigned i=0;i<TEST_SLOTS;++i) { run_queue_push(&q,&links[i],i,RUN_QUEUE_CPUS); }
    assert(q.ready==TEST_SLOTS);
    for (unsigned round=0;round<TEST_SLOTS/RUN_QUEUE_CPUS;++round) {
        assert(run_queue_select(&q,picks,&stolen)==0xf && !stolen);
        for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
            assert(picks[cpu]==round*RUN_QUEUE_CPUS+cpu);
        }
    }
    assert(!q.ready && !run_queue_select(&q,picks,&stolen) && !stolen);

    q=(struct run_queue){.online=0xd};
    run_queue_push(&q,&links[31],31,3);
    run_queue_push(&q,&links[31],31,0);
    assert(q.ready==1);
    assert(run_queue_select(&q,picks,&stolen)==8 && picks[3]==31 && !stolen);
    run_queue_push(&q,&links[31],31,1);
    assert(run_queue_select(&q,picks,&stolen)==1 && picks[0]==31 && !stolen);

    for (unsigned i=0;i<7;++i) { run_queue_push(&q,&links[i],i,3); }
    run_queue_remove(&q,&links[0]);
    run_queue_remove(&q,&links[3]);
    run_queue_remove(&q,&links[6]);
    run_queue_remove(&q,&links[6]);
    run_queue_push(&q,&links[6],6,2);
    assert(run_queue_select(&q,picks,&stolen)==0xd && stolen==1);
    assert(picks[3]==1 && picks[2]==6 && picks[0]==2);
    assert(run_queue_select(&q,picks,&stolen)==9 && stolen==1);
    assert(picks[3]==4 && picks[0]==5 && !q.ready);

    q=(struct run_queue){.online=0xf};
    for (unsigned i=0;i<8;++i) { run_queue_push(&q,&links[i],i,i<3 ? 1 : 2); }
    assert(run_queue_select(&q,picks,&stolen)==0xf && stolen==2);
    assert(picks[1]==0 && picks[2]==3 && picks[0]==4 && picks[3]==5);
    assert(run_queue_select(&q,picks,&stolen)==0xf && stolen==2);
    assert(picks[1]==1 && picks[2]==6 && picks[0]==2 && picks[3]==7 && !q.ready);
    run_queue_push(&q,&links[0],0x80000000u,0);
    assert(run_queue_select(&q,picks,&stolen)==1 && picks[0]==0x80000000u);
    assert(!q.ready);
    puts("PASS: per-CPU FIFO, sparse topology, cancellation, slot reuse and oldest-task stealing.");
    return 0;
}
