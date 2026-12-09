#include "user.h"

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
    struct preempt_ctx *ctx=arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<1)) { return 1; }
    while (__atomic_load_n(&ctx->count,__ATOMIC_ACQUIRE)<6) {
        if (__atomic_load_n(&ctx->turn,__ATOMIC_ACQUIRE)==0) {
            __atomic_fetch_add(&ctx->count,1,__ATOMIC_ACQ_REL);
            __atomic_store_n(&ctx->turn,1,__ATOMIC_RELEASE);
        }
    }
    return 0;
}

static int preempt_worker_b(void *arg)
{
    struct preempt_ctx *ctx=arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<1)) { return 1; }
    while (__atomic_load_n(&ctx->count,__ATOMIC_ACQUIRE)<6) {
        if (__atomic_load_n(&ctx->turn,__ATOMIC_ACQUIRE)==1) {
            __atomic_fetch_add(&ctx->count,1,__ATOMIC_ACQ_REL);
            __atomic_store_n(&ctx->turn,0,__ATOMIC_RELEASE);
        }
    }
    return 0;
}

static int tlb_worker(void *arg)
{
    struct tlb_ctx *ctx=arg;
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<2)) { return 1; }
    struct uos_cpu_schedule sc;
    if (uos_sched_control(UOS_SCHED_CPU_GET,0,(uintptr_t)&sc) || sc.cpu!=2) { return 2; }
    if (*ctx->data!=0x11111111U) { return 3; }
    __atomic_store_n(&ctx->ctrl[0],1,__ATOMIC_RELEASE);
    while (__atomic_load_n(&ctx->ctrl[1],__ATOMIC_ACQUIRE)!=1) { __asm__ volatile("pause"); }
    if (*ctx->data!=0x22222222U) { return 4; }
    __atomic_store_n(&ctx->ctrl[0],2,__ATOMIC_RELEASE);
    while (__atomic_load_n(&ctx->ctrl[1],__ATOMIC_ACQUIRE)!=2) { __asm__ volatile("pause"); }
    if (*ctx->data!=0x22222222U) { return 5; }
    /* Must fault (#PF) after mprotect(..., UOS_READ) + cross-CPU TLB shootdown. */
    *ctx->data=0x33333333U;
    return 6;
}

static int check_multicore_workers(void)
{
    struct uos_cpu_schedule sc;
    if (uos_sched_control(UOS_SCHED_CPU_GET,0,(uintptr_t)&sc) || (sc.online&0x0f)!=0x0f) { return 1; }
    struct uos_cpu_time before,after;
    if (uos_cpu_time(&before) || (before.online&0x0f)!=0x0f) { return 1; }

    int64_t pids[3];
    for (unsigned cpu=1;cpu<=3;++cpu) {
        int64_t pid=uos_fork();
        if (pid<0) { return 1; }
        if (!pid) {
            if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<cpu)) { return 2; }
            struct uos_cpu_schedule child_sc;
            if (uos_sched_control(UOS_SCHED_CPU_GET,0,(uintptr_t)&child_sc) || child_sc.cpu!=cpu) { return 3; }
            int64_t end=uos_time_ms()+50;
            volatile uint64_t acc=0;
            while (uos_time_ms()<end) { acc+=1; }
            return acc ? 0 : 4;
        }
        pids[cpu-1]=pid;
    }
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<0)) { return 1; }
    int64_t self_end=uos_time_ms()+40;
    volatile uint64_t self_acc=0;
    while (uos_time_ms()<self_end) { self_acc+=1; }
    for (unsigned i=0;i<3;++i) {
        if (uos_wait((uint64_t)pids[i])!=0) { return 1; }
    }
    (void)uos_sched_control(UOS_SCHED_AFFINITY,0,0x0f);
    if (!self_acc || uos_cpu_time(&after)) { return 1; }
    for (unsigned c=0;c<4;++c) {
        if (after.user[c]<=before.user[c]) { return 1; }
    }
    return 0;
}

static int check_ap_preemption(void)
{
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<0)) { return 1; }
    struct preempt_ctx ctx={.turn=0,.count=0};
    int64_t ta=uos_thread_create(preempt_worker_a,&ctx,0);
    int64_t tb=uos_thread_create(preempt_worker_b,&ctx,0);
    if (ta<0 || tb<0) { return 1; }
    if (uos_thread_join((uint64_t)ta)!=0 || uos_thread_join((uint64_t)tb)!=0) { return 1; }
    if (ctx.count<6) { return 1; }
    (void)uos_sched_control(UOS_SCHED_AFFINITY,0,0x0f);
    return 0;
}

static int check_tlb_shootdown(void)
{
    if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<0)) { return 1; }
    int64_t ctrl_addr=uos_mmap(NULL,4096,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,0,0);
    int64_t data_addr=uos_mmap(NULL,4096,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,0,0);
    if (ctrl_addr<=0 || data_addr<=0) { return 1; }
    volatile uint32_t *ctrl=(void *)(uintptr_t)ctrl_addr;
    volatile uint32_t *data=(void *)(uintptr_t)data_addr;
    *data=0x11111111U;

    struct tlb_ctx ctx={.ctrl=ctrl,.data=data};
    int64_t tid=uos_thread_create(tlb_worker,&ctx,0);
    if (tid<0) { return 1; }
    while (__atomic_load_n(&ctrl[0],__ATOMIC_ACQUIRE)!=1) { uos_yield(); }

    if (uos_munmap((void *)data_addr,4096)!=0) { return 1; }
    if (uos_mmap((void *)data_addr,4096,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,0,0)!=data_addr) { return 1; }
    *data=0x22222222U;
    __atomic_store_n(&ctrl[1],1,__ATOMIC_RELEASE);

    while (__atomic_load_n(&ctrl[0],__ATOMIC_ACQUIRE)!=2) { uos_yield(); }
    if (uos_mprotect((void *)data_addr,4096,UOS_READ)!=0) { return 1; }
    __atomic_store_n(&ctrl[1],2,__ATOMIC_RELEASE);

    int64_t status=uos_thread_join((uint64_t)tid);
    if (status!=125 || *data!=0x22222222U) { return 1; }
    if (uos_munmap((void *)data_addr,4096) || uos_munmap((void *)ctrl_addr,4096)) { return 1; }
    (void)uos_sched_control(UOS_SCHED_AFFINITY,0,0x0f);
    return 0;
}

int app_main(void)
{
    if (check_multicore_workers() || check_ap_preemption() || check_tlb_shootdown()) { return 1; }
    uos_puts("PASS: x86_64 AP preemptive Ring 3 scheduling and cross-CPU TLB shootdown verified.\n");
    return 0;
}
