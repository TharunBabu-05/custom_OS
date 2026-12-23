#include "user.h"
#include "libc.h"

static int failed(unsigned line)
{
    printf("Governance check failed at line %u\n", line);
    return 1;
}
#define CHECK(condition) \
    do { \
        if (!(condition)) { return failed(__LINE__); } \
    } while (0)

static int busy_child(bool memory)
{
    if (memory) {
        CHECK(!uos_sleep_ms(20));
        struct uos_cgroup_limits nested = {.pages = 220, .quota_us = 40000, .period_us = 40000};
        CHECK(!uos_cgroup_create(&nested));
        struct uos_cgroup_info info;
        CHECK(!uos_cgroup_info(&info) && info.depth == 3);
        int64_t blocks[8];
        unsigned used = 0;
        while (used < 8) {
            int64_t address = uos_alloc_pages(2);
            if (address < 0) {
                CHECK(address == UOS_ENOMEM);
                break;
            }
            blocks[used++] = address;
        }
        CHECK(used && used < 8);
        while (used) { CHECK(!uos_free_pages((void *)(uintptr_t)blocks[--used])); }
        CHECK(!uos_cgroup_info(&info));
        nested.pages = info.pages + 1;
        CHECK(!uos_cgroup_create(&nested));
        CHECK(uos_fork() == UOS_ENOMEM);
    }
    int64_t until = uos_time_us() + 250000;
    volatile unsigned accumulator = 1;
    while (uos_time_us() < until) {
        for (unsigned i = 0; i < 3000; ++i) { accumulator = accumulator * 33u + i; }
    }
    return 0;
}

static int group_check(void)
{
    struct uos_cgroup_limits limits = {.pages = UINT32_MAX, .quota_us = 12000, .period_us = 40000};
    struct uos_cgroup_limits outer = {.pages = UINT32_MAX, .quota_us = 160000, .period_us = 40000};
    CHECK(!uos_cgroup_create(&outer));
    struct uos_cgroup_info baseline, after;
    CHECK(!uos_cgroup_info(&baseline) && baseline.depth == 1);
    limits.pages = baseline.pages * 3 + 6;
    CHECK(!uos_cgroup_create(&limits));
    int64_t start = uos_time_us();
    int64_t first = uos_fork();
    if (!first) { return busy_child(true); }
    CHECK(first > 0);
    int64_t second = uos_fork();
    if (!second) { return busy_child(false); }
    CHECK(second > 0);
    CHECK(!uos_wait((uint64_t)first) && !uos_wait((uint64_t)second));
    int64_t elapsed = uos_time_us() - start;
    CHECK(elapsed >= 250000 && !uos_cgroup_info(&after));
    printf(
        "Group pages baseline=%u final=%u peak=%u limit=%u refusals=%llu cpu_us=%llu wall_us=%llu\n", baseline.pages,
        after.pages, after.peak_pages, limits.pages, (unsigned long long)after.memory_refusals,
        (unsigned long long)after.cpu_us, (unsigned long long)elapsed);
    CHECK(after.pages == baseline.pages && after.peak_pages <= limits.pages && after.memory_refusals);
    CHECK(
        after.throttled_periods >= 2 &&
        after.cpu_us <= ((uint64_t)elapsed / limits.period_us + 2) * limits.quota_us + 4000);
    printf(
        "PASS: aggregate memory and CPU quotas, nested groups and reap cleanup (%llu throttled periods).\n",
        (unsigned long long)after.throttled_periods);
    return 0;
}

static int filter_check(void)
{
    struct uos_syscall_filter filter = {0};
    filter.rule[UOS_SYS_GETPID] = (uint8_t)-UOS_EACCES;
    CHECK(!uos_call4(UOS_SYS_POLICY_RESTRICT, UOS_POLICY_FILTER, (uintptr_t)&filter, UOS_SYS_CGROUP + 1, 0));
    CHECK(uos_getpid() == UOS_EACCES);
    filter.rule[UOS_SYS_GETCWD] = UOS_FILTER_KILL;
    CHECK(!uos_filter_restrict(&filter) && uos_getpid() == UOS_EACCES);
    filter.rule[UOS_SYS_GETPID] = (uint8_t)-UOS_ENOMEM;
    filter.rule[UOS_SYS_GETTID] = (uint8_t)-UOS_EACCES;
    CHECK(uos_filter_restrict(&filter) == UOS_EACCES && uos_getpid() == UOS_EACCES && uos_gettid() > 0);
    filter = (struct uos_syscall_filter){0};
    CHECK(!uos_filter_restrict(&filter) && uos_getpid() == UOS_EACCES);
    int64_t child = uos_fork();
    if (!child) {
        CHECK(uos_getpid() == UOS_EACCES);
        char path[64];
        (void)uos_getcwd(path, sizeof(path));
        return failed(__LINE__);
    }
    int status = 0;
    CHECK(
        child > 0 && uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) == child &&
        status == UOS_SIGSYS);
    struct app_args args;
    CHECK(app_args_parse("/boot/GOVCHK.ELF exec", &args));
    (void)uos_exec(&args);
    return failed(__LINE__);
}

int app_main(void)
{
    char mode[12];
    CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
    if (!strcmp(mode, "groups")) { return group_check(); }
    if (!strcmp(mode, "filter")) { return filter_check(); }
    CHECK(!strcmp(mode, "exec") && uos_getpid() == UOS_EACCES && uos_gettid() > 0);
    uos_puts("PASS: irreversible syscall filters, errno, SIGSYS and fork/exec inheritance.\n");
    return 0;
}
