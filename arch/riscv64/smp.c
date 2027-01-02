#include "virt.h"
#include "run_queue.h"
#include "cpu.h"

extern void rv_secondary_start(void);
static volatile unsigned online[RV_HARTS], worker_loop_ready[RV_HARTS], selftest_mode;
static volatile unsigned received[RV_HARTS], finished[RV_HARTS], dispatch[RV_HARTS];
static unsigned host_worker_hart = 1;
static void (*volatile worker_fn[RV_HARTS])(void *);
static void *volatile worker_arg[RV_HARTS];
static volatile uint64_t worker_seq[RV_HARTS], worker_done_seq[RV_HARTS];
static struct run_queue queue;
static struct run_link tasks[3];

static void wait_for(const volatile unsigned *value, unsigned expected)
{
    uint64_t deadline = rv_time() + 20000000;
    while (__atomic_load_n(value, __ATOMIC_ACQUIRE) != expected) {
        if (rv_time() >= deadline) { rv_fail("SBI hart or IPI timeout"); }
    }
}

void rv_smp_send_ipi(unsigned hart)
{
    if (rv_sbi(0x735049, 0, 1UL << hart, 0, 0)) { rv_fail("SBI send IPI"); }
}

void rv_ipi(unsigned hart)
{
    __asm__ volatile("csrci sip,2" ::: "memory");
    __atomic_add_fetch(&received[hart], 1, __ATOMIC_RELEASE);
}

static void worker_loop(unsigned hart)
{
    uint64_t done = 0;
    __atomic_store_n(&worker_loop_ready[hart], 1, __ATOMIC_RELEASE);
    for (;;) {
        uint64_t seq;
        __asm__ volatile("csrci sstatus,2" ::: "memory");
        while ((seq = __atomic_load_n(&worker_seq[hart], __ATOMIC_ACQUIRE)) == done) {
            __asm__ volatile("wfi" ::: "memory");
            __asm__ volatile("csrsi sstatus,2; csrci sstatus,2" ::: "memory");
        }
        __asm__ volatile("csrsi sstatus,2" ::: "memory");
        void (*fn)(void *) = worker_fn[hart];
        if (fn) { fn(worker_arg[hart]); }
        done = seq;
        __atomic_store_n(&worker_done_seq[hart], done, __ATOMIC_RELEASE);
    }
}

void rv_secondary(unsigned long hart, unsigned long boot)
{
    rv_init_hart(RV_SIP_SOFT | RV_SIP_TIMER);
    rv_smp_register_hart();
    if (hart == (boot ^ 1) && __atomic_load_n(&selftest_mode, __ATOMIC_ACQUIRE)) {
        wait_for(&received[hart], 1);
        rv_user_run(__atomic_load_n(&dispatch[hart], __ATOMIC_ACQUIRE));
        __atomic_store_n(&finished[hart], 1, __ATOMIC_RELEASE);
        rv_smp_send_ipi((unsigned)boot);
    }
    worker_loop((unsigned)hart);
}

bool rv_smp_ensure_hart(unsigned boot, unsigned hart)
{
    if (hart >= RV_HARTS || hart == boot) { return false; }
    if (__atomic_load_n(&worker_loop_ready[hart], __ATOMIC_ACQUIRE)) { return true; }
    if (!__atomic_load_n(&online[hart], __ATOMIC_ACQUIRE)) {
        const long already_started = -6;
        long started = rv_sbi(0x48534d, 0, hart, (uintptr_t)rv_secondary_start, boot);
        if (started && started != already_started) { return false; }
    }
    uint64_t deadline = rv_time() + 20000000;
    while (!__atomic_load_n(&worker_loop_ready[hart], __ATOMIC_ACQUIRE)) {
        if (rv_time() >= deadline) { return false; }
    }
    return true;
}

bool rv_smp_ensure_worker(unsigned boot)
{
    host_worker_hart = boot ^ 1;
    return rv_smp_ensure_hart(boot, host_worker_hart);
}

bool rv_smp_start_hart(unsigned hart, void (*fn)(void *), void *arg)
{
    if (hart >= RV_HARTS || !fn || !__atomic_load_n(&worker_loop_ready[hart], __ATOMIC_ACQUIRE)) { return false; }
    if (__atomic_load_n(&worker_done_seq[hart], __ATOMIC_ACQUIRE) != worker_seq[hart]) { return false; }
    uint64_t seq = worker_seq[hart] + 1;
    worker_fn[hart] = fn;
    worker_arg[hart] = arg;
    __atomic_store_n(&worker_seq[hart], seq, __ATOMIC_RELEASE);
    rv_smp_send_ipi(hart);
    return true;
}

void rv_smp_join_hart(unsigned hart)
{
    uint64_t seq = worker_seq[hart];
    uint64_t deadline = rv_time() + 20000000;
    uint64_t kick = rv_time() + timer_frequency() / 100;
    while (__atomic_load_n(&worker_done_seq[hart], __ATOMIC_ACQUIRE) != seq) {
        uint64_t now = rv_time();
        if (now >= deadline) { rv_fail("SBI secondary worker timeout"); }
        if (now >= kick) {
            rv_smp_send_ipi(hart);
            kick = now + timer_frequency() / 100;
        }
    }
}

bool rv_smp_worker_start(void (*fn)(void *), void *arg) { return rv_smp_start_hart(host_worker_hart, fn, arg); }

void rv_smp_worker_join(void) { rv_smp_join_hart(host_worker_hart); }

void rv_smp_worker_kick(void)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < RV_HARTS; ++i) {
        if (i != rv_hart() && __atomic_load_n(&worker_loop_ready[i], __ATOMIC_ACQUIRE)) { mask |= 1u << i; }
    }
    if (mask) { (void)rv_sbi(0x735049, 0, mask, 0, 0); }
}

unsigned rv_smp_worker_hart(void) { return host_worker_hart; }

void rv_smp_register_hart(void) { __atomic_store_n(&online[rv_hart()], 1, __ATOMIC_RELEASE); }

unsigned rv_smp_peer_mask(void)
{
    unsigned mask = 0, current = rv_hart();
    for (unsigned i = 0; i < RV_HARTS; ++i) {
        if (i != current && __atomic_load_n(&online[i], __ATOMIC_ACQUIRE)) { mask |= 1u << i; }
    }
    return mask;
}

void rv_smp_run(unsigned boot)
{
    unsigned secondary = boot ^ 1;
    host_worker_hart = secondary;
    __atomic_store_n(&selftest_mode, 1, __ATOMIC_RELEASE);
    if (rv_sbi(0x48534d, 0, secondary, (uintptr_t)rv_secondary_start, boot)) { rv_fail("SBI HSM hart start"); }
    wait_for(&online[secondary], 1);
    queue.online = (1u << boot) | (1u << secondary);
    run_queue_push_policy(&queue, &tasks[2], 2, boot, 1u << boot, 0, false, 200);
    run_queue_push_policy(&queue, &tasks[0], 0, boot, 1u << boot, 0, false, 100);
    run_queue_push_policy(&queue, &tasks[1], 1, secondary, 1u << secondary, 0, false, 100);
    unsigned slots[RUN_QUEUE_CPUS], stolen;
    if (run_queue_select(&queue, slots, &stolen) != queue.online || stolen || slots[boot] != 0 ||
        slots[secondary] != 1 || queue.ready != 1) {
        rv_fail("shared C run queue deadline or hart affinity");
    }
    run_queue_remove(&queue, &tasks[2]);
    __atomic_store_n(&dispatch[secondary], slots[secondary], __ATOMIC_RELEASE);
    rv_smp_send_ipi(secondary);
    rv_user_run(slots[boot]);
    wait_for(&received[boot], 1);
    wait_for(&finished[secondary], 1);
    if (!rv_user_check()) { rv_fail("U-mode task results"); }
    rv_user_tlb_check(boot);
    rv_print("PASS: shared C run queue chose earliest deadline and dispatched both harts\n");
    rv_print("PASS: two harts started via SBI HSM and exchanged IPIs\n");
}
