#include "user.h"
#include "uos_mutex.h"
#include "libc.h"

struct test_group {
    struct uos_pi_mutex first, second;
    uint32_t middle_locked;
    unsigned mask;
};

static int failure(unsigned line)
{
    printf("FAIL: RTCHK line %u\n", line);
    return 1;
}
#define CHECK(expr) \
    do { \
        if (!(expr)) { return failure(__LINE__); } \
    } while (0)

static int schedule_info(struct uos_cpu_schedule *out)
{ return (int)uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)out); }

static int middle(void *argument)
{
    struct test_group *group = argument;
    struct uos_cpu_schedule info;
    CHECK(!schedule_info(&info) && info.cpuset == group->mask && info.affinity == group->mask);
    CHECK(uos_sched_control(UOS_SCHED_AFFINITY, 0, group->mask ^ 15) == UOS_EACCES);
    CHECK(!uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_NORMAL));
    CHECK(!uos_pi_mutex_lock(&group->second, 1000));
    __atomic_store_n(&group->middle_locked, 1, __ATOMIC_RELEASE);
    CHECK(!uos_pi_mutex_lock(&group->first, 1000));
    CHECK(!uos_pi_mutex_unlock(&group->first) && !uos_pi_mutex_unlock(&group->second));
    return 0;
}

static int high(void *argument)
{
    struct test_group *group = argument;
    CHECK(!uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_HIGH));
    CHECK(uos_pi_mutex_unlock(&group->first) == UOS_EACCES);
    CHECK(!uos_pi_mutex_lock(&group->second, 1000));
    CHECK(!uos_pi_mutex_unlock(&group->second));
    return 0;
}

static int competing_deadline(void *argument)
{
    (void)argument;
    const struct uos_deadline_schedule request = {8000, 16000, 24000, 0};
    CHECK(uos_sched_control(UOS_SCHED_DEADLINE, 0, (uintptr_t)&request) == UOS_EBUSY);
    return 0;
}

static int departing_owner(void *argument)
{
    struct test_group *group = argument;
    CHECK(!uos_pi_mutex_lock(&group->first, 1000));
    __atomic_store_n(&group->middle_locked, 2, __ATOMIC_RELEASE);
    CHECK(!uos_sleep_ms(50));
    return 0;
}

int app_main(void)
{
    struct uos_cpu_schedule info;
    CHECK(!schedule_info(&info) && info.online == 15);
    unsigned cpu = (unsigned)(uos_getpid() - 2) & 3, mask = 1u << cpu;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, mask));
    CHECK(!uos_sched_control(UOS_SCHED_CPUSET, 0, mask));
    CHECK(!schedule_info(&info) && info.cpu == cpu && info.visited == mask);
    CHECK(!uos_sched_control(UOS_SCHED_WEIGHTED, 0, UOS_SCHED_LOW));
    struct test_group group = {.mask = mask};
    CHECK(!uos_pi_mutex_lock(&group.first, 500));
    CHECK(uos_pi_mutex_lock(&group.first, 0) == UOS_EDEADLK);
    int64_t peer = uos_thread_create(middle, &group, 0);
    CHECK(peer > 0);
    int64_t until = uos_time_us() + 500000;
    while (!__atomic_load_n(&group.middle_locked, __ATOMIC_ACQUIRE) && uos_time_us() < until) { (void)uos_yield(); }
    CHECK(group.middle_locked);
    int64_t waiter = uos_thread_create(high, &group, 0);
    CHECK(waiter > 0);
    CHECK(!uos_sched_control(UOS_SCHED_WEIGHTED, (uint64_t)waiter, UOS_SCHED_HIGH));
    until = uos_time_us() + 500000;
    do {
        CHECK(!schedule_info(&info));
        if (info.effective_priority == UOS_SCHED_HIGH) { break; }
        (void)uos_yield();
    } while (uos_time_us() < until);
    CHECK(info.effective_priority == UOS_SCHED_HIGH && info.base_priority == UOS_SCHED_LOW);
    CHECK(!uos_pi_mutex_unlock(&group.first));
    CHECK(!uos_thread_join((uint64_t)peer) && !uos_thread_join((uint64_t)waiter));
    CHECK(!schedule_info(&info) && info.effective_priority == UOS_SCHED_LOW);
    peer = uos_thread_create(departing_owner, &group, 0);
    CHECK(peer > 0);
    until = uos_time_us() + 500000;
    while (__atomic_load_n(&group.middle_locked, __ATOMIC_ACQUIRE) != 2 && uos_time_us() < until) { (void)uos_yield(); }
    CHECK(__atomic_load_n(&group.middle_locked, __ATOMIC_ACQUIRE) == 2);
    CHECK(uos_pi_mutex_lock(&group.first, 1000) == UOS_EOWNERDEAD);
    CHECK(!uos_pi_mutex_unlock(&group.first) && !uos_thread_join((uint64_t)peer));

    int64_t snapshot = uos_sched_control(UOS_SCHED_SNAPSHOT, 0, 0);
    unsigned required = UOS_SNAPSHOT_PROCESS | UOS_SNAPSHOT_ROOT | UOS_SNAPSHOT_BOOT | UOS_SNAPSHOT_LOOPBACK;
    CHECK(
        snapshot >= 0 && ((unsigned)snapshot & required) == required &&
        (unsigned)snapshot >> UOS_SNAPSHOT_CPU_SHIFT == cpu);
    const struct uos_deadline_schedule request = {8000, 16000, 24000, 0};
    CHECK(!uos_sched_control(UOS_SCHED_DEADLINE, 0, (uintptr_t)&request));
    peer = uos_thread_create(competing_deadline, NULL, 0);
    CHECK(peer > 0 && !uos_thread_join((uint64_t)peer));
    until = uos_time_us() + 135000;
    while (uos_time_us() < until) { __asm__ volatile("" ::: "memory"); }
    CHECK(
        !schedule_info(&info) && info.releases >= 4 && info.throttles >= 3 && info.deadline_cpu == cpu &&
        info.visited == mask);
    CHECK(!uos_sched_control(UOS_SCHED_WEIGHTED, 0, 0));
    const unsigned char expected[] = "\xa8\xc7\xef\x11\xb4\x4f\x99\xd2\x4c\xa0\x5a\x81\xa5\xce\xe1\xbe"
                                     "\x9e\xd0\x5f\x4e\xa2\xf1\x2d\xf3\xb8\x3b\xc2\xb9\x0e\x85\x1a\xa3";
    unsigned char digest[32];
    CHECK(!uos_filehash("/boot/LARGE.BIN", digest) && !memcmp(digest, expected, sizeof(digest)));
    printf("PASS: RTCHK CPU %u affinity, cpuset, transitive PI, RCU, EDF and resumable file hash.\n", cpu);
    return 0;
}
