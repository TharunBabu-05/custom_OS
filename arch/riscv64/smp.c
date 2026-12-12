#include "virt.h"
#include "run_queue.h"

extern void rv_secondary_start(void);
static volatile unsigned online,worker_loop_ready,selftest_mode;
static volatile unsigned received[RV_HARTS],finished[RV_HARTS],dispatch[RV_HARTS];
static unsigned host_worker_hart=1;
static void (*volatile worker_fn)(void *);
static void *volatile worker_arg;
static volatile uint64_t worker_seq,worker_done_seq;
static struct run_queue queue;
static struct run_link tasks[3];

static void wait_for(const volatile unsigned *value,unsigned expected)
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

static void worker_loop(void)
{
    uint64_t done=0;
    __atomic_store_n(&worker_loop_ready,1,__ATOMIC_RELEASE);
    for (;;) {
        uint64_t seq;
        __asm__ volatile("csrci sstatus,2" ::: "memory");
        while ((seq=__atomic_load_n(&worker_seq,__ATOMIC_ACQUIRE))==done) {
            __asm__ volatile("wfi" ::: "memory");
            __asm__ volatile("csrsi sstatus,2; csrci sstatus,2" ::: "memory");
        }
        __asm__ volatile("csrsi sstatus,2" ::: "memory");
        void (*fn)(void *)=worker_fn;
        void *arg=worker_arg;
        if (fn) { fn(arg); }
        done=seq;
        __atomic_store_n(&worker_done_seq,done,__ATOMIC_RELEASE);
    }
}

void rv_secondary(unsigned long hart,unsigned long boot)
{
    rv_init_hart(RV_SIP_SOFT|RV_SIP_TIMER);
    __atomic_store_n(&online,1,__ATOMIC_RELEASE);
    if (__atomic_load_n(&selftest_mode,__ATOMIC_ACQUIRE)) {
        wait_for(&received[hart],1);
        rv_user_run(__atomic_load_n(&dispatch[hart],__ATOMIC_ACQUIRE));
        __atomic_store_n(&finished[hart],1,__ATOMIC_RELEASE);
        send((unsigned)boot);
    }
    worker_loop();
}

bool rv_smp_ensure_worker(unsigned boot)
{
    if (__atomic_load_n(&worker_loop_ready,__ATOMIC_ACQUIRE)) { return true; }
    unsigned secondary=boot^1;
    host_worker_hart=secondary;
    if (!__atomic_load_n(&online,__ATOMIC_ACQUIRE)) {
        const long already_started=-6;
        long started=rv_sbi(0x48534d,0,secondary,(uintptr_t)rv_secondary_start,boot);
        if (started && started!=already_started) { return false; }
        uint64_t deadline=rv_time()+20000000;
        while (!__atomic_load_n(&online,__ATOMIC_ACQUIRE)) {
            if (rv_time()>=deadline) { return false; }
        }
    }
    uint64_t deadline=rv_time()+20000000;
    while (!__atomic_load_n(&worker_loop_ready,__ATOMIC_ACQUIRE)) {
        if (rv_time()>=deadline) { return false; }
    }
    return true;
}

bool rv_smp_worker_start(void (*fn)(void *),void *arg)
{
    if (!fn || !__atomic_load_n(&worker_loop_ready,__ATOMIC_ACQUIRE)) { return false; }
    if (__atomic_load_n(&worker_done_seq,__ATOMIC_ACQUIRE)!=worker_seq) { return false; }
    uint64_t seq=worker_seq+1;
    worker_fn=fn;
    worker_arg=arg;
    __atomic_store_n(&worker_seq,seq,__ATOMIC_RELEASE);
    send(host_worker_hart);
    return true;
}

void rv_smp_worker_join(void)
{
    uint64_t seq=__atomic_load_n(&worker_seq,__ATOMIC_ACQUIRE);
    uint64_t deadline=rv_time()+20000000;
    while (__atomic_load_n(&worker_done_seq,__ATOMIC_ACQUIRE)!=seq) {
        if (rv_time()>=deadline) { rv_fail("SBI secondary worker timeout"); }
    }
}

void rv_smp_worker_kick(void)
{
    if (__atomic_load_n(&worker_loop_ready,__ATOMIC_ACQUIRE)) {
        (void)rv_sbi(0x735049,0,1UL<<host_worker_hart,0,0);
    }
}

unsigned rv_smp_worker_hart(void) { return host_worker_hart; }

void rv_smp_run(unsigned boot)
{
    unsigned secondary=boot^1;
    host_worker_hart=secondary;
    __atomic_store_n(&selftest_mode,1,__ATOMIC_RELEASE);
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
