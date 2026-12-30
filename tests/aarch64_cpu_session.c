#include "user.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            uos_puts("FAIL: CPU hotplug workload\n"); \
            return 1; \
        } \
    } while (0)

static unsigned stage;

static bool schedule(struct uos_cpu_schedule *info)
{ return !uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)info); }

static bool wait_online(unsigned mask, struct uos_cpu_schedule *info)
{
    int64_t until = uos_time_ms() + 20000;
    do {
        if (!schedule(info) || !(info->online & (1u << info->cpu))) { return false; }
        if (info->online == mask) { return true; }
        if (uos_sleep_ms(1)) { return false; }
    } while (uos_time_ms() < until);
    return false;
}

static int worker(void *context)
{
    unsigned cycles = *(const unsigned *)context;
    struct uos_cpu_schedule info;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 4) && schedule(&info) && info.cpu == 2 && info.online == 15);
    __atomic_store_n(&stage, 1, __ATOMIC_RELEASE);
    int64_t until = uos_time_ms() + 20000;
    while (__atomic_load_n(&stage, __ATOMIC_ACQUIRE) == 1) { CHECK(uos_time_ms() < until && !uos_sleep_ms(1)); }
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 6));
    for (unsigned i = 0; i < cycles; ++i) {
        /* Enter each cycle on CPU 2. Keep a second eligible CPU for the
         * drain, then verify the same thread resumes there. */
        CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 4) && schedule(&info) && info.cpu == 2);
        CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 6));
        uos_puts("CPU workload ready to migrate\n");
        CHECK(wait_online(11, &info) && info.cpu == 1);
        uos_puts("CPU workload resumed on logical CPU 1\n");
        CHECK(wait_online(15, &info));
    }
    return 0;
}

int app_main(void)
{
    char mode[8];
    struct uos_cpu_schedule info;
    CHECK(uos_argc() == 2 && uos_arg(1, mode, sizeof(mode)) > 0);
    if (mode[0] == 's') { return schedule(&info) && info.online == 15 && info.cpu > 0 ? 0 : 1; }
    if (mode[0] == 'i') {
        CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 4) && schedule(&info) && info.online == 15 && info.cpu == 2);
        uos_puts("PASS: init child ran on logical CPU 2\n");
        return 0;
    }
    unsigned cycles = 0;
    for (const char *p = mode; *p; ++p) {
        CHECK(*p >= '0' && *p <= '9' && cycles <= 100);
        cycles = cycles * 10 + (unsigned)(*p - '0');
    }
    CHECK(cycles > 0 && cycles <= 100);
    int64_t tid = uos_thread_create(worker, &cycles, 0);
    CHECK(tid > 0);
    int64_t until = uos_time_ms() + 20000;
    while (!__atomic_load_n(&stage, __ATOMIC_ACQUIRE)) { CHECK(uos_time_ms() < until && !uos_sleep_ms(1)); }
    uos_puts("CPU workload pinned to logical CPU 2\n");
    CHECK(uos_readkey(20000) == 'g');
    __atomic_store_n(&stage, 2, __ATOMIC_RELEASE);
    CHECK(!uos_thread_join((uint64_t)tid));
    uos_puts("PASS: CPU hotplug thread joined after every migration\n");
    return 0;
}
