#include "user.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            uos_puts("FAIL: " #condition "\n"); \
            return 1; \
        } \
    } while (0)

struct mutation {
    const char *directory, *create, *unlink;
};

static int mutate(const struct mutation *job)
{
    if (uos_mkdir(job->directory) || uos_replace(job->create, "lane", 4) != 4 ||
        (job->unlink && uos_remove(job->unlink, 0))) {
        return 2;
    }
    return uos_mkdir("/tmp/worker-race") == 0 ? 0 : 1;
}

struct waiter {
    unsigned fd;
    bool poll;
    bool started;
};

static int wait_for_close(void *context)
{
    struct waiter *job = context;
    __atomic_store_n(&job->started, true, __ATOMIC_RELEASE);
    int64_t result;
    unsigned events;
    if (job->poll) {
        struct uos_poll_fd row = {.fd = (int)job->fd, .events = UOS_EVENT_READ};
        result = uos_poll(&row, 1, 1500);
        events = row.revents;
    } else {
        struct uos_event row = {.source = UOS_EVENT_FD, .object = job->fd, .events = UOS_EVENT_READ};
        result = uos_event_wait(&row, 1, 1500);
        events = row.revents;
    }
    return result == 1 && (events & (UOS_EVENT_HANGUP | UOS_EVENT_ERROR)) && !(events & UOS_EVENT_READ) ? 0 : 1;
}

static int wait_for_cancel(void *context)
{
    unsigned fd = *(const unsigned *)context;
    struct uos_poll_fd row = {.fd = (int)fd, .events = UOS_EVENT_READ, .flags = UOS_POLL_EDGE};
    return uos_poll(&row, 1, 1500) == UOS_EINTR && !row.revents && !row.cursor ? 0 : 1;
}

static void stat_sample(unsigned mode, unsigned cpu, uint64_t elapsed)
{
    char line[] = "Local  stat 128 cpu=0 us=00000000000000000000\n";
    const char *label = mode ? "Broker" : "Local ";
    for (unsigned i = 0; i < 6; ++i) { line[i] = label[i]; }
    line[20] = (char)('0' + cpu);
    unsigned at = sizeof(line) - 3;
    do {
        line[at--] = (char)('0' + elapsed % 10);
        elapsed /= 10;
    } while (elapsed);
    uos_puts(line);
}

static int stat_reads(unsigned cpu)
{
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << cpu));
    uos_yield();
    struct uos_cpu_schedule schedule;
    CHECK(!uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule) && schedule.cpu == cpu);
    struct uos_credentials identity = {0};
    CHECK(!uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&identity));
    CHECK(identity.uid == 0 && identity.gid == 0 && identity.capabilities == UOS_POLICY_ALL && !identity.reserved);
    CHECK(uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, 0) == UOS_EFAULT);
    const char *paths[] = {"/tmp/worker-stat", "tmp/worker-stat"};
    for (unsigned mode = 0; mode < 2; ++mode) {
        int64_t file = uos_nfd_open(paths[mode], UOS_READ);
        CHECK(file >= 0);
        int64_t begin = uos_time_us();
        for (unsigned n = 0; n < 128; ++n) {
            struct uos_entry entry;
            CHECK(!uos_stat(paths[mode], &entry) && entry.type == UOS_FILE && entry.bytes == 4);
        }
        int64_t end = uos_time_us();
        struct uos_file_info info;
        CHECK(!uos_nfd_fstat((unsigned)file, &info) && info.bytes == 4 && (info.flags & UOS_READ));
        CHECK(!uos_nfd_close((unsigned)file) && uos_nfd_fstat((unsigned)file, &info) == UOS_EBADF);
        CHECK(end >= begin);
        stat_sample(mode, cpu, (uint64_t)(end - begin));
    }
    return 0;
}

extern void uos_signal_restorer(void);
static volatile unsigned signal_order, signal_bad;
static uintptr_t alt_base;
static bool fault_on_signal;

static void nested_signal(int signal)
{
    volatile int marker = signal;
    uintptr_t sp = (uintptr_t)&marker;
    if (fault_on_signal) { *(volatile unsigned char *)(alt_base - 1) = 1; }
    if (sp < alt_base || sp >= alt_base + 8192) { signal_bad = 1; }
    if (signal == UOS_SIGUSR1 && signal_order == 0) {
        signal_order = 1;
        if (uos_signal_send((uint64_t)uos_getpid(), UOS_SIGALRM) || signal_order != 2) { signal_bad = 1; }
        signal_order = 3;
    } else if (signal == UOS_SIGALRM && signal_order == 1) {
        signal_order = 2;
    } else if (signal == UOS_SIGALRM && signal_order == 3) {
        signal_order = 4;
    } else {
        signal_bad = 1;
    }
}

static int async_signals(bool fault)
{
    int64_t address = uos_mmap(NULL, 12288, 0, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    CHECK(address > 0);
    alt_base = (uintptr_t)address + 4096;
    CHECK(!uos_mprotect((void *)alt_base, 8192, UOS_READ | UOS_WRITE));
    struct uos_sigstack stack = {(uint64_t)address, 8192, 0}, old;
    CHECK(uos_call4(UOS_SYS_SIGACTION, 0, (uintptr_t)&stack, 0, UOS_SIG_STACK) == UOS_EFAULT);
    stack.base = alt_base;
    CHECK(
        !uos_call4(UOS_SYS_SIGACTION, 0, (uintptr_t)&stack, (uintptr_t)&old, UOS_SIG_STACK) &&
        old.flags == UOS_SS_DISABLE);
    struct uos_sigaction_ex action = {{(uintptr_t)nested_signal, (uintptr_t)uos_signal_restorer}, 0, UOS_SA_ONSTACK};
    CHECK(!uos_call4(UOS_SYS_SIGACTION, UOS_SIGUSR1, (uintptr_t)&action, 0, UOS_SIG_EXTENDED));
    CHECK(!uos_call4(UOS_SYS_SIGACTION, UOS_SIGALRM, (uintptr_t)&action, 0, UOS_SIG_EXTENDED));
    if (fault) {
        fault_on_signal = true;
        (void)uos_signal_send((uint64_t)uos_getpid(), UOS_SIGUSR1);
        return 2;
    }
    action.code.handler = alt_base;
    CHECK(uos_call4(UOS_SYS_SIGACTION, UOS_SIGUSR1, (uintptr_t)&action, 0, UOS_SIG_EXTENDED) == UOS_EFAULT);
    uint64_t mask = 1u << UOS_SIGUSR1;
    CHECK(!uos_call4(UOS_SYS_SIGACTION, UOS_SIG_BLOCK, (uintptr_t)&mask, 0, UOS_SIG_MASK));
    CHECK(!uos_signal_send((uint64_t)uos_getpid(), UOS_SIGUSR1));
    CHECK(!uos_sleep_ms(10) && !signal_order);
    CHECK(!uos_call4(UOS_SYS_SIGACTION, UOS_SIG_UNBLOCK, (uintptr_t)&mask, 0, UOS_SIG_MASK));
    CHECK(signal_order == 3 && !signal_bad);
    int64_t timer = uos_timer_open();
    CHECK(timer > 0 && !uos_timer_notify((uint64_t)timer, true) && !uos_timer_arm((uint64_t)timer, 30, 0));
    int64_t sleep_result = uos_sleep_ms(200);
    CHECK(sleep_result == UOS_EINTR);
    CHECK(signal_order == 4 && !signal_bad);
    CHECK(!uos_timer_close((uint64_t)timer));
    stack.flags = UOS_SS_DISABLE;
    CHECK(!uos_call4(UOS_SYS_SIGACTION, 0, (uintptr_t)&stack, 0, UOS_SIG_STACK));
    CHECK(!uos_munmap((void *)(uintptr_t)address, 12288));
    uos_puts("PASS: masked, nested and timer signals used a guarded alternate stack.\n");
    return 0;
}

static int cold_file_reads(void *unused)
{
    (void)unused;
    for (unsigned i = 0; i < 8; ++i) {
        int64_t file = uos_nfd_open("/boot/WORKIO.ELF", UOS_READ);
        char bytes[256];
        if (file < 0 || uos_nfd_read((unsigned)file, bytes, sizeof(bytes)) != (int64_t)sizeof(bytes) ||
            bytes[0] != 127 || uos_nfd_close((unsigned)file)) {
            return 1;
        }
    }
    return 0;
}

static int stream_writer(void *context)
{
    unsigned fd = *(const unsigned *)context;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 4) && !uos_sleep_ms(25));
    CHECK(uos_nfd_write(fd, "w", 1) == 1 && !uos_sleep_ms(25));
    CHECK(!uos_nfd_close(fd));
    return 0;
}

static int stream_replace(void *context)
{
    unsigned fd = *(const unsigned *)context;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 4) && !uos_sleep_ms(25));
    CHECK(uos_nfd_dup2(fd, 0, 0) == 0);
    return 0;
}

static int worker_stream_wait(void)
{
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, 2));
    int pair[2];
    CHECK(!uos_pipe(pair, 0));
    CHECK(uos_nfd_dup2((unsigned)pair[0], 0, 0) == 0);
    CHECK(!uos_nfd_close((unsigned)pair[0]));
    unsigned writer = (unsigned)pair[1];
    int64_t thread = uos_thread_create(stream_writer, &writer, 0);
    CHECK(thread > 0);
    char byte = 0;
    CHECK(uos_stdin(&byte, 1) == 1 && byte == 'w');
    CHECK(uos_stdin(&byte, 1) == 0);
    CHECK(!uos_thread_join((uint64_t)thread));

    int new_pair[2];
    CHECK(!uos_pipe(pair, 0) && !uos_pipe(new_pair, 0));
    CHECK(uos_nfd_dup2((unsigned)pair[0], 0, 0) == 0);
    CHECK(uos_nfd_write((unsigned)new_pair[1], "n", 1) == 1);
    unsigned reader = (unsigned)new_pair[0];
    thread = uos_thread_create(stream_replace, &reader, 0);
    CHECK(thread > 0 && uos_stdin(&byte, 1) == UOS_EBADF);
    CHECK(!uos_thread_join((uint64_t)thread));
    CHECK(uos_stdin(&byte, 1) == 1 && byte == 'n');
    CHECK(!uos_nfd_close(0) && !uos_nfd_close((unsigned)pair[0]) && !uos_nfd_close((unsigned)pair[1]));
    CHECK(!uos_nfd_close((unsigned)new_pair[0]) && !uos_nfd_close((unsigned)new_pair[1]));
    uos_puts("PASS: worker stream waited for cross-lane data, peer close and descriptor replacement.\n");
    return 0;
}

int app_main(void)
{
    const char path[] = "/tmp/worker-old";
    if (uos_argc() == 2) {
        char side[2];
        if (uos_arg(1, side, sizeof(side)) != 1) { return 2; }
        if (side[0] == 's') { return worker_stream_wait(); }
        if (side[0] == 'g' || side[0] == 'f') { return async_signals(side[0] == 'f'); }
        if (side[0] >= '0' && side[0] <= '3') { return stat_reads((unsigned)(side[0] - '0')); }
        if (side[0] == 'm') {
            int64_t file = uos_open("/boot/WORKIO.ELF", UOS_READ);
            CHECK(file > 0);
            int64_t map = uos_mmap(NULL, 4096, UOS_READ, UOS_MAP_PRIVATE, (uint64_t)file, 0);
            CHECK(map > 0 && !uos_close((uint64_t)file));
            const volatile unsigned char *data = (const volatile unsigned char *)(uintptr_t)map;
            CHECK(data[0] == 127 && data[1] == 'E' && !uos_munmap((void *)(uintptr_t)map, 4096));
            uos_puts("PASS: mapped the executing immutable ELF.\n");
            return 0;
        }
        unsigned cpu = side[0] == 'a' ? 1 : 2;
        struct uos_cpu_schedule schedule;
        if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << cpu)) { return 3; }
        uos_yield();
        if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule) || schedule.cpu != cpu) { return 4; }
        const struct mutation job = side[0] == 'a' ? (struct mutation){"/tmp/worker-a", "/tmp/worker-a/file", path}
                                                   : (struct mutation){"/tmp/worker-b", "/tmp/worker-b/file", NULL};
        return mutate(&job);
    }
    CHECK(uos_replace(path, "old", 3) == 3);
    int64_t file = uos_open(path, UOS_READ);
    CHECK(file > 0);
    int64_t pinned = uos_mmap(NULL, 3, UOS_READ, UOS_MAP_PRIVATE, (uint64_t)file, 0);
    CHECK(pinned > 0 && *(const volatile char *)(uintptr_t)pinned == 'o');
    CHECK(uos_remove(path, 0) < 0 && !uos_munmap((void *)(uintptr_t)pinned, 3));
    struct app_args args;
    CHECK(app_args_parse("/boot/WORKIO.ELF a", &args));
    int64_t a = uos_spawn(&args, 5);
    CHECK(app_args_parse("/boot/WORKIO.ELF b", &args));
    int64_t b = uos_spawn(&args, 5);
    CHECK(a > 0 && b > 0);
    int64_t left = uos_wait((uint64_t)a), right = uos_wait((uint64_t)b);
    CHECK((left == 0 && right == 1) || (left == 1 && right == 0));
    CHECK(uos_replace(path, "new", 3) == 3);
    char bytes[3];
    CHECK(uos_read((uint64_t)file, bytes, 3) == 3 && bytes[0] == 'o' && bytes[1] == 'l' && bytes[2] == 'd');
    CHECK(uos_close((uint64_t)file) == 0 && uos_remove(path, 0) == 0);
    CHECK(
        !uos_remove("/tmp/worker-a/file", 0) && !uos_remove("/tmp/worker-b/file", 0) &&
        !uos_remove("/tmp/worker-a", 1) && !uos_remove("/tmp/worker-b", 1) && !uos_remove("/tmp/worker-race", 1));
    uos_puts("PASS: RAMFS worker namespace and pinned reader unlink.\n");

    CHECK(uos_replace("/tmp/worker-stat", "stat", 4) == 4);
    uint64_t readers[3];
    char command[] = "/boot/WORKIO.ELF 1";
    struct uos_cpu_schedule initial;
    CHECK(!uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&initial));
    for (unsigned cpu = 1; cpu < 4; ++cpu) {
        command[sizeof(command) - 2] = (char)('0' + cpu);
        CHECK(app_args_parse(command, &args));
        int64_t pid = uos_spawn_ex(&args, 5, NULL, 0);
        CHECK(pid > 0);
        readers[cpu - 1] = (uint64_t)pid;
    }
    CHECK(!stat_reads(0));
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY, 0, initial.affinity));
    for (unsigned i = 0; i < 3; ++i) { CHECK(!uos_wait(readers[i])); }
    CHECK(!uos_remove("/tmp/worker-stat", 0));
    uos_puts("PASS: stat matched local and brokered paths on four CPUs.\n");

    int cancel[2];
    CHECK(!uos_pipe(cancel, 0));
    unsigned read_fd = (unsigned)cancel[0];
    a = uos_thread_create(wait_for_cancel, &read_fd, 0);
    CHECK(a > 0);
    int64_t cancelled = UOS_EAGAIN;
    for (unsigned i = 0; i < 100 && cancelled == UOS_EAGAIN; ++i) {
        CHECK(!uos_sleep_ms(2));
        cancelled = uos_thread_cancel_wait((uint64_t)a);
    }
    CHECK(!cancelled && !uos_thread_join((uint64_t)a));
    CHECK(!uos_nfd_close(read_fd) && !uos_nfd_close((unsigned)cancel[1]));
    uos_puts("PASS: thread cancellation withdrew the blocked edge poll.\n");

    int old[2], replacement[2];
    CHECK(!uos_pipe(old, 0) && !uos_pipe(replacement, 0));
    char chunk[128] = {0};
    size_t queued = 0;
    for (unsigned i = 0; i < 128; ++i) {
        int64_t count = uos_nfd_write((unsigned)old[1], chunk, sizeof(chunk));
        if (count == UOS_EAGAIN) { break; }
        CHECK(count > 0 && count <= (int64_t)sizeof(chunk));
        queued += (size_t)count;
    }
    CHECK(queued && queued < 128 * sizeof(chunk));
    struct uos_poll_fd full = {.fd = old[1], .events = UOS_EVENT_WRITE};
    CHECK(uos_poll(&full, 1, 20) == 0);
    while (queued) {
        int64_t count = uos_nfd_read((unsigned)old[0], chunk, sizeof(chunk));
        CHECK(count > 0 && (uint64_t)count <= queued);
        queued -= (size_t)count;
    }
    CHECK(uos_poll(&full, 1, 20) == 1 && (full.revents & UOS_EVENT_WRITE));
    struct waiter waits[] = {{.fd = (unsigned)old[0], .poll = true}, {.fd = (unsigned)old[0]}};
    a = uos_thread_create(wait_for_close, &waits[0], 0);
    b = uos_thread_create(wait_for_close, &waits[1], 0);
    CHECK(a > 0 && b > 0);
    for (unsigned i = 0; i < 100 &&
         (!__atomic_load_n(&waits[0].started, __ATOMIC_ACQUIRE) ||
          !__atomic_load_n(&waits[1].started, __ATOMIC_ACQUIRE));
         ++i) {
        CHECK(!uos_sleep_ms(2));
    }
    CHECK(waits[0].started && waits[1].started && !uos_sleep_ms(40));
    CHECK(uos_nfd_write((unsigned)replacement[1], "n", 1) == 1);
    CHECK(uos_nfd_dup2((unsigned)replacement[0], (unsigned)old[0], 0) == old[0]);
    CHECK(!uos_thread_join((uint64_t)a) && !uos_thread_join((uint64_t)b));
    CHECK(uos_nfd_read((unsigned)old[0], bytes, 1) == 1 && bytes[0] == 'n');
    struct uos_poll_fd row = {.fd = old[0], .events = UOS_EVENT_READ};
    CHECK(uos_poll(&row, 1, 20) == 0 && row.revents == 0);
    CHECK(!uos_nfd_close((unsigned)replacement[1]));
    CHECK(uos_poll(&row, 1, 100) == 1 && (row.revents & UOS_EVENT_HANGUP));
    CHECK(
        !uos_nfd_close((unsigned)old[0]) && !uos_nfd_close((unsigned)old[1]) &&
        !uos_nfd_close((unsigned)replacement[0]));
    uos_puts("PASS: pipe backpressure, close, timeout, and generation-safe poll and event waits.\n");

    int64_t listener = uos_nfd_tcp_listen(7007);
    CHECK(listener >= 0);
    uos_puts("Worker I/O fixture listening.\n");
    a = uos_thread_create(cold_file_reads, NULL, 0);
    CHECK(a > 0);
    for (unsigned i = 0; i < 12; ++i) {
        int64_t began = uos_time_us();
        CHECK(began >= 0 && !uos_sleep_us(4000));
        int64_t elapsed = uos_time_us() - began;
        CHECK(elapsed >= 4000 && elapsed <= 200000);
    }
    CHECK(!uos_thread_join((uint64_t)a));
    struct uos_event incoming = {.object = (uint64_t)listener, .source = UOS_EVENT_FD, .events = UOS_EVENT_READ};
    CHECK(uos_event_wait(&incoming, 1, 5000) == 1 && (incoming.revents & UOS_EVENT_READ));
    int64_t peer = uos_nfd_tcp_accept((unsigned)listener);
    CHECK(peer >= 0);
    incoming.object = (uint64_t)peer;
    CHECK(uos_event_wait(&incoming, 1, 5000) == 1 && (incoming.revents & UOS_EVENT_READ));
    CHECK(uos_nfd_read((unsigned)peer, bytes, 1) == 1 && bytes[0] == 'p');
    CHECK(!uos_nfd_close((unsigned)peer) && !uos_nfd_close((unsigned)listener));
    uos_puts("PASS: EL0 timer wake within 200 ms during file and network service.\n");
    return 0;
}
