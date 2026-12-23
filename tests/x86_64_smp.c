#include "user.h"
#include "libc.h"

struct preempt_ctx {
    volatile uint32_t turn;
    volatile uint32_t count;
};

struct tlb_ctx {
    volatile uint32_t *ctrl;
    volatile uint32_t *data;
};

static int preempt_worker_a(void *arg)
{
    struct preempt_ctx *ctx = arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 1)) { return 1; }
    while (__atomic_load_n(&ctx->count, __ATOMIC_ACQUIRE) < 6) {
        if (__atomic_load_n(&ctx->turn, __ATOMIC_ACQUIRE) == 0) {
            __atomic_fetch_add(&ctx->count, 1, __ATOMIC_ACQ_REL);
            __atomic_store_n(&ctx->turn, 1, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

static int preempt_worker_b(void *arg)
{
    struct preempt_ctx *ctx = arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 1)) { return 1; }
    while (__atomic_load_n(&ctx->count, __ATOMIC_ACQUIRE) < 6) {
        if (__atomic_load_n(&ctx->turn, __ATOMIC_ACQUIRE) == 1) {
            __atomic_fetch_add(&ctx->count, 1, __ATOMIC_ACQ_REL);
            __atomic_store_n(&ctx->turn, 0, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

static int tlb_worker(void *arg)
{
    struct tlb_ctx *ctx = arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 2)) { return 1; }
    struct uos_cpu_schedule sc;
    if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&sc) || sc.cpu != 2) { return 2; }
    if (*ctx->data != 0x11111111U) { return 3; }
    __atomic_store_n(&ctx->ctrl[0], 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ctx->ctrl[1], __ATOMIC_ACQUIRE) != 1) { __asm__ volatile("pause"); }
    if (*ctx->data != 0x22222222U) { return 4; }
    __atomic_store_n(&ctx->ctrl[0], 2, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ctx->ctrl[1], __ATOMIC_ACQUIRE) != 2) { __asm__ volatile("pause"); }
    if (*ctx->data != 0x22222222U) { return 5; }
    /* Must fault (#PF) after mprotect(..., UOS_READ) + cross-CPU TLB shootdown. */
    *ctx->data = 0x33333333U;
    return 6;
}

static bool ring3_timer_sample(unsigned cpu, uint64_t baseline)
{
    int64_t start = uos_time_ms();
    if (start < 0) { return false; }
    do {
        /* Give the local APIC timer a genuine Ring 3 interval. Polling time
         * in a tight syscall loop can put every sampled tick in Ring 0. */
        for (unsigned i = 0; i < 100000; ++i) { __asm__ volatile("pause"); }
        struct uos_cpu_time sample;
        if (uos_cpu_time(&sample)) { return false; }
        if (sample.user[cpu] > baseline) { return true; }
    } while (uos_time_ms() - start < 500);
    return false;
}

static int check_multicore_workers(void)
{
    struct uos_cpu_schedule sc;
    if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&sc) || (sc.online & 0x0f) != 0x0f) { return 1; }
    struct uos_cpu_time before, after;
    if (uos_cpu_time(&before) || (before.online & 0x0f) != 0x0f) { return 1; }

    int64_t pids[3];
    for (unsigned cpu = 1; cpu <= 3; ++cpu) {
        int64_t pid = uos_fork();
        if (pid < 0) { return 1; }
        if (!pid) {
            if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << cpu)) { return 2; }
            struct uos_cpu_schedule child_sc;
            if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&child_sc) || child_sc.cpu != cpu) { return 3; }
            return ring3_timer_sample(cpu, before.user[cpu]) ? 0 : 4;
        }
        pids[cpu - 1] = pid;
    }
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 0)) { return 1; }
    if (!ring3_timer_sample(0, before.user[0])) {
        uos_puts("x86 SMP: BSP timer sample timed out\n");
        return 1;
    }
    for (unsigned i = 0; i < 3; ++i) {
        int64_t status = uos_wait((uint64_t)pids[i]);
        if (status) {
            if (status == 2) {
                uos_puts("x86 SMP: child affinity failed\n");
            } else if (status == 3) {
                uos_puts("x86 SMP: child resumed on the wrong CPU\n");
            } else if (status == 4) {
                uos_puts("x86 SMP: child did not execute its workload\n");
            } else {
                uos_puts("x86 SMP: unexpected child status\n");
            }
            return 1;
        }
    }
    (void)uos_sched_control(UOS_SCHED_AFFINITY, 0, 0x0f);
    if (uos_cpu_time(&after)) { return 1; }
    for (unsigned c = 0; c < 4; ++c) {
        if (after.user[c] <= before.user[c]) {
            uos_puts("x86 SMP: missing Ring 3 timer sample\n");
            return 1;
        }
    }
    return 0;
}

static int check_ap_preemption(void)
{
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 0)) { return 1; }
    struct preempt_ctx ctx = {.turn = 0, .count = 0};
    int64_t ta = uos_thread_create(preempt_worker_a, &ctx, 0);
    int64_t tb = uos_thread_create(preempt_worker_b, &ctx, 0);
    if (ta < 0 || tb < 0) { return 1; }
    if (uos_thread_join((uint64_t)ta) != 0 || uos_thread_join((uint64_t)tb) != 0) { return 1; }
    if (ctx.count < 6) { return 1; }
    (void)uos_sched_control(UOS_SCHED_AFFINITY, 0, 0x0f);
    return 0;
}

static int deadline_peer(void *arg)
{
    volatile uint32_t *state = arg;
    while (!__atomic_load_n(&state[0], __ATOMIC_ACQUIRE)) { __atomic_fetch_add(&state[1], 1, __ATOMIC_RELAXED); }
    return 0;
}

static int check_deadline(void)
{
    struct uos_deadline_schedule request = {.runtime_us = 20000, .deadline_us = 50000, .period_us = 100000};
    struct uos_deadline_schedule invalid = request;
    invalid.runtime_us = 1;
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 1) ||
        uos_sched_control(UOS_SCHED_DEADLINE, 0, (uintptr_t)&invalid) != UOS_ERROR ||
        uos_sched_control(UOS_SCHED_DEADLINE, 0, (uintptr_t)&request)) {
        return 1;
    }
    volatile uint32_t state[2] = {0, 0};
    int64_t peer = uos_thread_create(deadline_peer, (void *)state, 0);
    if (peer < 0) { return 1; }
    struct uos_cpu_schedule info;
    struct uos_deadline_schedule excessive = {.runtime_us = 40000, .deadline_us = 50000, .period_us = 100000};
    if (uos_sched_control(UOS_SCHED_DEADLINE, (uint64_t)peer, (uintptr_t)&excessive) != UOS_EBUSY ||
        uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 2) != UOS_EBUSY) {
        return 1;
    }
    int64_t start = uos_time_ms();
    do {
        for (unsigned i = 0; i < 100000; ++i) { __asm__ volatile("pause"); }
        if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&info) || info.cpu != 1 || info.deadline_cpu != 1) {
            return 1;
        }
        if (info.throttles && info.releases > 1 && __atomic_load_n(&state[1], __ATOMIC_RELAXED)) { break; }
    } while (uos_time_ms() - start < 1000);
    bool ok = info.throttles && info.releases > 1 && __atomic_load_n(&state[1], __ATOMIC_RELAXED);
    if (uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_NORMAL) ||
        uos_sched_control(UOS_SCHED_DEADLINE, 0, (uintptr_t)&request) != UOS_EBUSY) {
        ok = false;
    }
    __atomic_store_n(&state[0], 1, __ATOMIC_RELEASE);
    if (uos_thread_join((uint64_t)peer) || uos_sched_control(UOS_SCHED_AFFINITY, 0, 0x0f)) { return 1; }
    return ok ? 0 : 1;
}

static int check_cpuset(void)
{
    int64_t child = uos_fork();
    if (child < 0) { return 1; }
    if (child) { return uos_wait((uint64_t)child) != 0; }
    if (uos_sched_control(UOS_SCHED_CPUSET, 0, 1u << 1) ||
        uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 2) != UOS_EACCES ||
        uos_sched_control(UOS_SCHED_CPUSET, 0, 0xf) != UOS_EACCES) {
        exit(1);
    }
    struct uos_cpu_schedule info;
    if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&info) || info.cpuset != 2 || info.cpu != 1) { exit(1); }
    int64_t nested = uos_fork();
    if (nested < 0) { exit(1); }
    if (nested) { exit(uos_wait((uint64_t)nested) != 0); }
    exit(uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&info) || info.cpuset != 2 || info.affinity != 2);
}

static int check_tlb_shootdown(void)
{
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << 0)) { return 1; }
    int64_t ctrl_addr = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    int64_t data_addr = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (ctrl_addr <= 0 || data_addr <= 0) { return 1; }
    volatile uint32_t *ctrl = (void *)(uintptr_t)ctrl_addr;
    volatile uint32_t *data = (void *)(uintptr_t)data_addr;
    *data = 0x11111111U;

    struct tlb_ctx ctx = {.ctrl = ctrl, .data = data};
    int64_t tid = uos_thread_create(tlb_worker, &ctx, 0);
    if (tid < 0) { return 1; }
    while (__atomic_load_n(&ctrl[0], __ATOMIC_ACQUIRE) != 1) { uos_yield(); }

    if (uos_munmap((void *)data_addr, 4096) != 0) { return 1; }
    if (uos_mmap((void *)data_addr, 4096, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0) != data_addr) {
        return 1;
    }
    *data = 0x22222222U;
    __atomic_store_n(&ctrl[1], 1, __ATOMIC_RELEASE);

    while (__atomic_load_n(&ctrl[0], __ATOMIC_ACQUIRE) != 2) { uos_yield(); }
    if (uos_mprotect((void *)data_addr, 4096, UOS_READ) != 0) { return 1; }
    __atomic_store_n(&ctrl[1], 2, __ATOMIC_RELEASE);

    int64_t status = uos_thread_join((uint64_t)tid);
    if (status != 125 || *data != 0x22222222U) { return 1; }
    if (uos_munmap((void *)data_addr, 4096) || uos_munmap((void *)ctrl_addr, 4096)) { return 1; }
    (void)uos_sched_control(UOS_SCHED_AFFINITY, 0, 0x0f);
    return 0;
}

int app_main(void)
{
    struct uos_sched_info sched;
    struct uos_cpu_schedule cpu;
    if (uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_HIGH) || uos_sched_get(0, &sched) ||
        sched.quantum_ticks != UOS_SCHED_HIGH || uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&cpu) ||
        cpu.base_priority != UOS_SCHED_HIGH || uos_sched_control(UOS_SCHED_WEIGHTED, 0, 3) != UOS_ERROR ||
        uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_NORMAL)) {
        return 1;
    }
    uos_puts("PASS: x86_64 weighted scheduling quantum and validation.\n");
    if (check_deadline()) {
        uos_puts("FAIL: x86_64 deadline scheduling\n");
        return 1;
    }
    uos_puts("PASS: x86_64 EDF admission, CPU pinning, budget throttle and release.\n");
    if (check_cpuset()) {
        uos_puts("FAIL: x86_64 cpuset inheritance\n");
        return 1;
    }
    uos_puts("PASS: x86_64 cpuset restriction and descendant inheritance.\n");
    if (check_multicore_workers()) {
        uos_puts("FAIL: x86 SMP multicore workload\n");
        return 1;
    }
    if (check_ap_preemption()) {
        uos_puts("FAIL: x86 SMP same-CPU preemption\n");
        return 1;
    }
    if (check_tlb_shootdown()) {
        uos_puts("FAIL: x86 SMP remote TLB shootdown\n");
        return 1;
    }
    uos_puts("PASS: x86_64 AP preemptive Ring 3 scheduling and cross-CPU TLB shootdown verified.\n");
    return 0;
}
