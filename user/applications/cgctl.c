/* cgctl: run a program in a new resource group (task 583).
 *   cgctl [cpu.weight=N] [memory.max=PAGES] [memory.high=PAGES] [pids.max=N]
 *         [io.weight=N] [--] PROGRAM [ARGS...]
 * creates a group for itself, applies the controls, runs PROGRAM as its
 * child and prints the group's counters. Workloads for tests:
 *   cgctl burn MS        spin for MS ms of wall time, print CPU time used
 *   cgctl hold N         start N children that sleep, count refusals
 *   cgctl alloc KIB      allocate and touch up to KIB KiB, print how much
 *   cgctl sync MS PATH   write and fsync PATH for MS ms, print completions */
#include "native_dev.h"
#include "user.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct {
    const char *name;
    unsigned control;
} controls[] = {
    {"cpu.weight", UOS_CG_CPU_WEIGHT},
    {"memory.max", UOS_CG_MEMORY_MAX},
    {"memory.high", UOS_CG_MEMORY_HIGH},
    {"pids.max", UOS_CG_PIDS_MAX},
    {"io.weight", UOS_CG_IO_WEIGHT}};

static int64_t control(unsigned action, unsigned which, uint64_t *value)
{
    struct uos_cgroup_control c = {which, 0, *value};
    int64_t r = uos_call4(UOS_SYS_CGROUP, action, (uintptr_t)&c, sizeof(c), 0);
    *value = c.value;
    return r;
}
static uint64_t get(unsigned which)
{
    uint64_t v = 0;
    return control(UOS_CGROUP_GET, which, &v) ? 0 : v;
}
static uint64_t cpu_us(void)
{
    struct uos_cpu_times t = {0};
    (void)uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_TIMES, (uintptr_t)&t, sizeof(t), 0);
    return t.user_us + t.system_us;
}

/* CPU time is reported for the window from 1 s to MS - 1 s, while every
 * burner started together is running. */
static int burn(unsigned ms)
{
    int64_t start = uos_time_ms(), end = start + ms;
    uint64_t at_start = 0, at_end = 0;
    bool opened = false, closed = false;
    volatile uint64_t x = 1;
    while (uos_time_ms() < end) {
        for (unsigned i = 0; i < 20000; ++i) { x = x * 6364136223846793005ULL + 1; }
        int64_t now = uos_time_ms();
        if (!opened && now >= start + 1000) {
            at_start = cpu_us();
            opened = true;
        }
        if (!closed && now >= end - 1000) {
            at_end = cpu_us();
            closed = true;
        }
    }
    printf(
        "cgctl burn window_cpu_us=%llu cpu.weight=%llu\n",
        (unsigned long long)(closed && opened ? at_end - at_start : 0), (unsigned long long)get(UOS_CG_CPU_WEIGHT));
    return 0;
}

static int hold(unsigned n)
{
    unsigned started = 0, refused = 0, other = 0;
    pid_t children[64];
    for (unsigned i = 0; i < n && i < 64; ++i) {
        pid_t child = fork();
        if (!child) {
            usleep(300000);
            _exit(0);
        }
        if (child > 0) {
            children[started++] = child;
        } else if (errno == EAGAIN) {
            ++refused;
        } else {
            ++other;
        }
    }
    for (unsigned i = 0; i < started; ++i) { (void)waitpid(children[i], NULL, 0); }
    printf("cgctl hold started=%u refused=%u other=%u\n", started, refused, other);
    return 0;
}

/* Touch KIB of anonymous memory a page at a time. Past memory.max the
 * kernel stops the process; the progress line shows how far it got. */
static int alloc(unsigned kib)
{
    unsigned char *p = mmap(NULL, (size_t)kib * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        printf("cgctl alloc: mmap refused\n");
        return 1;
    }
    unsigned got = 0;
    for (; got < kib; got += 4) {
        p[(size_t)got * 1024] = 0x5a;
        if (got % 256 == 0) { printf("cgctl alloc progress kib=%u\n", got); }
    }
    printf(
        "cgctl alloc kib=%u of=%u memory.current=%llu memory.high_events=%llu\n", got, kib,
        (unsigned long long)get(UOS_CG_MEMORY_CURRENT), (unsigned long long)get(UOS_CG_MEMORY_HIGH_EVENTS));
    return 0;
}

static int sync_loop(unsigned ms, const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("cgctl sync: cannot open %s\n", path);
        return 1;
    }
    static char block[512];
    memset(block, 's', sizeof(block));
    unsigned syncs = 0;
    int64_t end = uos_time_ms() + ms;
    while (uos_time_ms() < end) {
        if (lseek(fd, 0, SEEK_SET) || write(fd, block, sizeof(block)) != (ssize_t)sizeof(block) || fsync(fd)) { break; }
        ++syncs;
    }
    close(fd);
    printf("cgctl sync syncs=%u io.weight=%llu\n", syncs, (unsigned long long)get(UOS_CG_IO_WEIGHT));
    return 0;
}

static bool parse(const char *text, uint64_t *out)
{
    char *end;
    unsigned long long v = strtoull(text, &end, 10);
    if (end == text || *end) { return false; }
    *out = v;
    return true;
}

int main(int argc, char **argv)
{
    uint64_t n;
    if (argc == 3 && !strcmp(argv[1], "burn") && parse(argv[2], &n)) { return burn((unsigned)n); }
    if (argc == 3 && !strcmp(argv[1], "hold") && parse(argv[2], &n)) { return hold((unsigned)n); }
    if (argc == 3 && !strcmp(argv[1], "alloc") && parse(argv[2], &n)) { return alloc((unsigned)n); }
    if (argc == 4 && !strcmp(argv[1], "sync") && parse(argv[2], &n)) { return sync_loop((unsigned)n, argv[3]); }
    /* Controls are NAME=VALUE; "--" or the first other word starts the program. */
    int first = 1, program;
    while (first < argc && strcmp(argv[first], "--") && strchr(argv[first], '=')) { ++first; }
    program = first < argc && !strcmp(argv[first], "--") ? first + 1 : first;
    if (program >= argc) {
        printf(
            "Usage: cgctl [cpu.weight=N] [memory.max=PAGES] [memory.high=PAGES] [pids.max=N] [io.weight=N] "
            "[--] PROGRAM [ARGS...]\n");
        return 2;
    }
    /* A group with no memory limit of its own and no CPU quota. */
    struct uos_cgroup_limits limits = {1u << 30, 400000, 100000, 0};
    int64_t r = uos_cgroup_create(&limits);
    if (r) {
        printf("cgctl: cannot create a group (%lld)\n", (long long)r);
        return 1;
    }
    for (int i = 1; i < first; ++i) {
        char *equal = strchr(argv[i], '=');
        unsigned which = 0;
        for (unsigned j = 0; equal && j < sizeof(controls) / sizeof(controls[0]); ++j) {
            if ((size_t)(equal - argv[i]) == strlen(controls[j].name) &&
                !memcmp(argv[i], controls[j].name, (size_t)(equal - argv[i]))) {
                which = controls[j].control;
            }
        }
        uint64_t value;
        if (!which || !parse(equal + 1, &value)) {
            printf("cgctl: unknown control %s\n", argv[i]);
            return 2;
        }
        r = control(UOS_CGROUP_SET, which, &value);
        if (r) {
            printf("cgctl: %s refused (%lld)\n", argv[i], (long long)r);
            return 1;
        }
    }
    struct app_args command = {0};
    for (int i = program; i < argc; ++i) {
        if (!dev_args_add(&command, argv[i])) { return 2; }
    }
    int64_t child = uos_spawn_ex(&command, 300, NULL, UOS_SPAWN_INHERIT_STREAMS);
    if (child < 0) {
        printf("cgctl: cannot start %s (%lld)\n", argv[program], (long long)child);
        return 1;
    }
    int64_t code = uos_wait((uint64_t)child);
    printf(
        "cgctl exit=%lld cpu.weight=%llu io.weight=%llu memory.max=%llu memory.high=%llu memory.current=%llu "
        "memory.high_events=%llu pids.max=%llu pids.refused=%llu io.completed=%llu\n",
        (long long)code, (unsigned long long)get(UOS_CG_CPU_WEIGHT), (unsigned long long)get(UOS_CG_IO_WEIGHT),
        (unsigned long long)get(UOS_CG_MEMORY_MAX), (unsigned long long)get(UOS_CG_MEMORY_HIGH),
        (unsigned long long)get(UOS_CG_MEMORY_CURRENT), (unsigned long long)get(UOS_CG_MEMORY_HIGH_EVENTS),
        (unsigned long long)get(UOS_CG_PIDS_MAX), (unsigned long long)get(UOS_CG_PIDS_REFUSALS),
        (unsigned long long)get(UOS_CG_IO_COMPLETED));
    return code < 0 ? 1 : (int)code;
}
