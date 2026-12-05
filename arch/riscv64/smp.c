#include "virt.h"
#include "run_queue.h"

extern void rv_secondary_start(void);
static unsigned online;
static unsigned received[RV_HARTS],finished[RV_HARTS],dispatch[RV_HARTS];
static struct run_queue queue;
static struct run_link tasks[3];

static void wait_for(const unsigned *value,unsigned expected)
{
    uint64_t deadline=rv_time()+20000000;
    while (__atomic_load_n(value,__ATOMIC_ACQUIRE)!=expected) {
        if (rv_time()>=deadline) { rv_fail("SBI hart or IPI timeout"); }
    }
}

static void send(unsigned hart)
{
    if (rv_sbi(0x735049,0,1UL<<hart,0,0)) { rv_fail("SBI send IPI"); }
}

void rv_ipi(unsigned hart)
{
    __asm__ volatile("csrci sip,2" ::: "memory");
    __atomic_add_fetch(&received[hart],1,__ATOMIC_RELEASE);
}

void rv_secondary(unsigned long hart,unsigned long boot)
{
    rv_init_hart(RV_SIP_SOFT);
    __atomic_store_n(&online,1,__ATOMIC_RELEASE);
    wait_for(&received[hart],1);
    rv_user_run(__atomic_load_n(&dispatch[hart],__ATOMIC_ACQUIRE));
    __atomic_store_n(&finished[hart],1,__ATOMIC_RELEASE);
    send((unsigned)boot);
    for (;;) { __asm__ volatile("wfi"); }
}

void rv_smp_run(unsigned boot)
{
    unsigned secondary=boot^1;
    if (rv_sbi(0x48534d,0,secondary,(uintptr_t)rv_secondary_start,boot)) {
        rv_fail("SBI HSM hart start");
    }
    wait_for(&online,1);
    queue.online=(1u<<RV_HARTS)-1;
    run_queue_push_policy(&queue,&tasks[2],2,boot,1u<<boot,0,false,200);
    run_queue_push_policy(&queue,&tasks[0],0,boot,1u<<boot,0,false,100);
    run_queue_push_policy(&queue,&tasks[1],1,secondary,1u<<secondary,0,false,100);
    unsigned slots[RUN_QUEUE_CPUS],stolen;
    if (run_queue_select(&queue,slots,&stolen)!=queue.online || stolen ||
        slots[boot]!=0 || slots[secondary]!=1 || queue.ready!=1) {
        rv_fail("shared C run queue deadline or hart affinity");
    }
    run_queue_remove(&queue,&tasks[2]);
    __atomic_store_n(&dispatch[secondary],slots[secondary],__ATOMIC_RELEASE);
    send(secondary);
    rv_user_run(slots[boot]);
    wait_for(&received[boot],1);
    wait_for(&finished[secondary],1);
    if (!rv_user_check()) { rv_fail("U-mode task results"); }
    rv_print("PASS: shared C run queue chose earliest deadline and dispatched both harts\n");
    rv_print("PASS: two harts started via SBI HSM and exchanged IPIs\n");
}
