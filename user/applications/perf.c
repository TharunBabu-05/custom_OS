#include "libc.h"
#include "tcp_io.h"
#include "tls_net.h"

enum {
    PAGE = 4096,
    COPY_BYTES = 512 * 1024,
    COPIES = 64,
    FAULT_PAGES = 256,
    FORKS = 24,
    IO_BYTES = 256 * 1024,
    PACKET_BYTES = 512,
    FSYNC_SAMPLES = 12
};
static unsigned char block[4096], check[4096];

static bool result(const char *name, uint64_t amount, uint64_t start)
{
    int64_t elapsed = uos_time_us() - (int64_t)start;
    if (elapsed <= 0) { return false; }
    printf(
        "PERF {\"name\":\"%s\",\"amount\":%llu,\"us\":%llu}\n", name, (unsigned long long)amount,
        (unsigned long long)elapsed);
    return true;
}

static bool fork_bench(void)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < FORKS; ++i) {
        int64_t begin = uos_time_us();
        int64_t pid = uos_fork();
        if (!pid) { exit(0); }
        uint64_t elapsed = (uint64_t)(uos_time_us() - begin);
        if (pid < 0 || uos_wait((uint64_t)pid)) { return false; }
        total += elapsed;
    }
    printf("PERF {\"name\":\"fork\",\"amount\":%u,\"us\":%llu}\n", FORKS, (unsigned long long)total);
    return total != 0;
}

static unsigned char *arena(size_t bytes)
{
    int64_t base = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    return base < 0 ? NULL : (void *)(uintptr_t)base;
}

static bool memory_bench(void)
{
    size_t bytes = FAULT_PAGES * PAGE;
    unsigned char *area = arena(bytes);
    if (!area) { return false; }
    volatile unsigned char *touch = area;
    uint64_t start = (uint64_t)uos_time_us();
    for (size_t at = 0; at < bytes; at += PAGE) { touch[at] = (unsigned char)(at / PAGE); }
    bool ok = result("page-fault", FAULT_PAGES, start);
    for (size_t at = 0; ok && at < bytes; at += PAGE) { ok = touch[at] == (unsigned char)(at / PAGE); }
    if (uos_munmap(area, bytes) || !ok) { return false; }
    area = arena(2 * COPY_BYTES);
    if (!area) { return false; }
    unsigned char *dest = area + COPY_BYTES;
    memset(area, 0x53, COPY_BYTES);
    memset(dest, 0, COPY_BYTES);
    start = (uint64_t)uos_time_us();
    for (unsigned i = 0; i < COPIES; ++i) { memcpy(dest, area, COPY_BYTES); }
    ok = result("memcpy", COPY_BYTES * COPIES, start) && !memcmp(area, dest, COPY_BYTES);
    return !uos_munmap(area, 2 * COPY_BYTES) && ok;
}

static bool transfer(unsigned fd, bool reading, size_t count)
{
    size_t at = 0;
    while (at < count) {
        size_t chunk = count - at < PACKET_BYTES ? count - at : PACKET_BYTES;
        int64_t n = reading ? uos_nfd_read(fd, check + at, chunk) : uos_nfd_write(fd, block + at, chunk);
        if (n == UOS_EAGAIN) {
            struct uos_poll_fd ready = {.fd = fd, .events = reading ? UOS_EVENT_READ : UOS_EVENT_WRITE};
            if (uos_poll(&ready, 1, 5000) <= 0) { return false; }
            continue;
        }
        if (n <= 0 || n > (int64_t)chunk) { return false; }
        at += (size_t)n;
    }
    return true;
}

static bool pipe_bench(void)
{
    int fd[2];
    if (uos_pipe(fd, 0)) { return false; }
    int64_t child = uos_fork();
    if (!child) {
        bool ok = uos_nfd_close(fd[0]) == 0;
        for (size_t sent = 0; ok && sent < IO_BYTES; sent += sizeof(block)) {
            ok = transfer(fd[1], false, sizeof(block));
        }
        exit(ok && !uos_nfd_close(fd[1]) ? 0 : 1);
    }
    bool ok = !uos_nfd_close(fd[1]) && child > 0;
    uint64_t start = (uint64_t)uos_time_us();
    for (size_t received = 0; ok && received < IO_BYTES; received += sizeof(block)) {
        ok = transfer(fd[0], true, sizeof(check)) && !memcmp(block, check, sizeof(block));
    }
    bool measured = ok && result("pipe", IO_BYTES, start);
    bool closed = uos_nfd_close(fd[0]) == 0;
    bool reaped = child > 0 && uos_wait((uint64_t)child) == 0;
    return measured && closed && reaped;
}

static bool tcp_bench(const char *address, const char *port)
{
    struct uos_tcp_peer peer;
    if (!tls_net_peer(address, port, &peer)) { return false; }
    int64_t fd = uos_tcp_open(&peer);
    if (fd < 0) { return false; }
    int64_t deadline = uos_time_ms() + 60000;
    bool ok = tcp_wait_connected((uint64_t)fd, deadline) == 0;
    uint64_t start = (uint64_t)uos_time_us();
    for (size_t sent = 0; ok && sent < IO_BYTES; sent += sizeof(block)) {
        ok = !tcp_write_all(fd, block, sizeof(block), deadline) &&
            !tcp_read_exact(fd, check, sizeof(check), deadline) && !memcmp(block, check, sizeof(block));
    }
    bool measured = ok && result("tcp", IO_BYTES, start);
    if (measured) {
        (void)uos_tcp_shutdown_write(fd);
        (void)uos_socket_wait(UOS_EVENT_TCP, fd, UOS_EVENT_FIN_ACK, 1000);
    }
    return !uos_tcp_close(fd) && measured;
}

static bool sync_bench(const char *path)
{
    if (strncmp(path, "/data/", 6) || !path[6]) { return false; }
    int64_t fd = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (fd < 0) { return false; }
    uint64_t total = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < FSYNC_SAMPLES; ++i) {
        block[0] = (unsigned char)i;
        ok = uos_pwrite(fd, block, PACKET_BYTES, (i % 8) * PACKET_BYTES) == PACKET_BYTES;
        int64_t start = uos_time_us();
        ok = ok && !uos_sync();
        total += (uint64_t)(uos_time_us() - start);
    }
    if (ok) {
        ok = uos_pread(fd, check, PACKET_BYTES, ((FSYNC_SAMPLES - 1) % 8) * PACKET_BYTES) == PACKET_BYTES &&
            !memcmp(block, check, PACKET_BYTES);
    }
    if (uos_close(fd)) { ok = false; }
    if (uos_remove(path, 0) || uos_sync()) { ok = false; }
    if (ok && total) {
        printf("PERF {\"name\":\"extent-sync\",\"amount\":%u,\"us\":%llu}\n", FSYNC_SAMPLES, (unsigned long long)total);
    }
    return ok && total;
}

static bool sendfile_bench(const char *path, const char *host, const char *port)
{
    struct uos_file_info info;
    struct uos_tcp_peer peer;
    if (!tls_net_peer(host, port, &peer)) { return false; }
    int64_t file = uos_open(path, UOS_READ);
    if (file < 0) { return false; }
    bool ok = !uos_fstat(file, &info) && info.bytes > 0;
    int64_t socket = ok ? uos_nfd_tcp_open(&peer) : UOS_EBADF;
    int64_t start = uos_time_us();
    uint64_t offset = 0;
    while (socket >= 0 && ok && offset < info.bytes) {
        size_t bytes = info.bytes - offset < PACKET_BYTES ? (size_t)(info.bytes - offset) : PACKET_BYTES;
        int64_t sent = uos_sendfile((unsigned)socket, file, offset, bytes);
        if (sent == UOS_EAGAIN) {
            int64_t ready = uos_socket_wait(UOS_EVENT_FD, socket, UOS_EVENT_WRITE, 1500);
            ok = ready > 0 && (ready & UOS_EVENT_WRITE);
            continue;
        }
        if (sent <= 0 || sent > (int64_t)bytes || uos_pread(file, block, (size_t)sent, offset) != sent) {
            ok = false;
            break;
        }
        for (size_t got = 0; ok && got < (size_t)sent;) {
            size_t left = (size_t)sent - got;
            int64_t n = uos_nfd_read((unsigned)socket, check + got, left > 512 ? 512 : left);
            if (n == UOS_EAGAIN) {
                int64_t ready = uos_socket_wait(UOS_EVENT_FD, socket, UOS_EVENT_READ, 1500);
                ok = ready > 0 && (ready & UOS_EVENT_READ);
            } else if (n <= 0) {
                ok = false;
            } else {
                got += (size_t)n;
            }
        }
        ok = ok && !memcmp(block, check, (size_t)sent);
        offset += (uint64_t)sent;
    }
    if (socket >= 0 && uos_nfd_close((unsigned)socket)) { ok = false; }
    if (uos_close(file)) { ok = false; }
    return ok && socket >= 0 && result("sendfile-echo", offset, (uint64_t)start);
}

static bool ring_pipe_check(void)
{
    struct uos_ioring ring;
    int pipefd[2];
    char reply[4];
    const char *path = "/tmp/perf-splice";
    if (uos_ioring_setup(&ring) < 0 || uos_pipe(pipefd, 0) < 0) { return false; }
    struct uos_io_submission receive = {
        .operation = UOS_IO_RECV, .handle = (unsigned)pipefd[0], .address = (uintptr_t)reply, .bytes = sizeof(reply)};
    ring.submission[ring.sq_tail++] = receive;
    if (uos_ioring_wait(&ring, 1, 5) != UOS_ETIMEDOUT || ring.sq_head != 1 || ring.cq_tail != 1 ||
        ring.completion[ring.cq_head++].result != UOS_ETIMEDOUT) {
        return false;
    }
    ring.submission[ring.sq_tail++] = receive;
    int64_t child = uos_fork();
    if (child < 0) { return false; }
    if (!child) {
        (void)uos_sleep_ms(40);
        (void)uos_call2(UOS_SYS_EXIT, uos_nfd_write((unsigned)pipefd[1], "ring", 4) == 4 ? 0 : 1, 0);
        return false;
    }
    if (uos_ioring_wait(&ring, 1, 1000) != 1 || ring.completion[ring.cq_head++].result != 4 ||
        memcmp(reply, "ring", 4) || uos_wait((uint64_t)child)) {
        return false;
    }
    int64_t file = uos_nfd_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (file < 0 || uos_nfd_write((unsigned)file, "file", 4) != 4) { return false; }
    ring.submission[ring.sq_tail++] = (struct uos_io_submission){
        .operation = UOS_IO_SPLICE, .handle = (uint64_t)file, .file = (unsigned)pipefd[1], .bytes = 4};
    ring.submission[ring.sq_tail++] = (struct uos_io_submission){
        .operation = UOS_IO_SPLICE, .handle = (unsigned)pipefd[0], .file = (uint64_t)file, .offset = 4, .bytes = 4};
    if (uos_ioring_wait(&ring, 2, 1000) != 2 || ring.completion[ring.cq_head++].result != 4 ||
        ring.completion[ring.cq_head++].result != 4 || uos_nfd_seek((unsigned)file, 4, 0) != 4 ||
        uos_nfd_read((unsigned)file, reply, 4) != 4 || memcmp(reply, "file", 4) || uos_nfd_close((unsigned)file) ||
        uos_nfd_close((unsigned)pipefd[0]) || uos_nfd_close((unsigned)pipefd[1]) || uos_remove(path, 0)) {
        return false;
    }
    uos_puts("PASS: blocking ring timeout, delayed pipe readiness and bidirectional file splice.\n");
    return true;
}

static bool ring_bench(const char *path)
{
    enum { PASSES = 32, BYTES = 32 };
    struct uos_ioring ring;
    unsigned char sample[UOS_IORING_ENTRIES][BYTES];
    int64_t file = uos_open(path, UOS_READ);
    if (file < 0) { return false; }
    bool ok = uos_pread(file, check, BYTES, 0) == BYTES && uos_ioring_setup(&ring) == UOS_IORING_ENTRIES;
    uint64_t start = (uint64_t)uos_time_us();
    for (unsigned i = 0; ok && i < PASSES * UOS_IORING_ENTRIES; ++i) {
        ok = uos_pread(file, sample[0], BYTES, 0) == BYTES && !memcmp(sample[0], check, BYTES);
    }
    if (ok) { ok = result("pread", PASSES * UOS_IORING_ENTRIES, start); }
    /* Exercise both ring indices crossing UINT32_MAX in the first batch. */
    ring.sq_head = ring.sq_tail = ring.cq_head = ring.cq_tail = UINT32_MAX - 7;
    start = (uint64_t)uos_time_us();
    for (unsigned pass = 0; ok && pass < PASSES; ++pass) {
        for (unsigned i = 0; i < UOS_IORING_ENTRIES; ++i) {
            unsigned index = ring.sq_tail++ % UOS_IORING_ENTRIES;
            ring.submission[index] = (struct uos_io_submission){
                .tag = (uint64_t)pass * UOS_IORING_ENTRIES + i,
                .address = (uintptr_t)sample[i],
                .handle = (uint64_t)file,
                .bytes = BYTES,
                .operation = UOS_IO_PREAD};
        }
        ok = uos_ioring_wait(&ring, UOS_IORING_ENTRIES, 1000) == UOS_IORING_ENTRIES && ring.sq_head == ring.sq_tail;
        for (unsigned i = 0; ok && i < UOS_IORING_ENTRIES; ++i) {
            const struct uos_io_completion *entry = &ring.completion[ring.cq_head++ % UOS_IORING_ENTRIES];
            ok = entry->tag == (uint64_t)pass * UOS_IORING_ENTRIES + i && entry->result == BYTES &&
                !memcmp(sample[i], check, BYTES);
        }
        ok = ok && ring.cq_head == ring.cq_tail;
    }
    if (ok) { ok = result("ioring-pread", PASSES * UOS_IORING_ENTRIES, start); }
    if (ok) {
        ring.submission[ring.sq_tail++ % UOS_IORING_ENTRIES] = (struct uos_io_submission){
            .tag = 99, .operation = UOS_IO_PREAD, .handle = (uint64_t)file, .address = (uintptr_t)&ring, .bytes = 1};
        ring.cq_head = ring.cq_tail - UOS_IORING_ENTRIES;
        ok = uos_ioring_enter(&ring) == 0 && ring.sq_tail - ring.sq_head == 1;
        ring.cq_head = ring.cq_tail;
        ok = ok && uos_ioring_enter(&ring) == 1 && ring.completion[ring.cq_head % UOS_IORING_ENTRIES].tag == 99 &&
            ring.completion[ring.cq_head % UOS_IORING_ENTRIES].result == UOS_EFAULT;
    }
    if (uos_close(file)) { ok = false; }
    if (ok) { uos_puts("PASS: ring completions, wraparound, full queue and buffer validation.\n"); }
    return ok && ring_pipe_check();
}

static bool splice_echo(const char *address, const char *port)
{
    struct uos_tcp_peer peer;
    struct uos_ioring ring;
    int tx[2], rx[2];
    char echoed;
    if (!tls_net_peer(address, port, &peer) || uos_pipe(tx, 0) < 0 || uos_pipe(rx, 0) < 0 ||
        uos_ioring_setup(&ring) < 0 || uos_nfd_write((unsigned)tx[1], "E", 1) != 1) {
        return false;
    }
    int64_t socket = uos_nfd_tcp_open(&peer);
    if (socket < 0) { return false; }
    ring.submission[ring.sq_tail++] = (struct uos_io_submission){
        .operation = UOS_IO_SPLICE, .handle = (unsigned)tx[0], .file = (uint64_t)socket, .bytes = 1};
    ring.submission[ring.sq_tail++] = (struct uos_io_submission){
        .operation = UOS_IO_SPLICE, .handle = (uint64_t)socket, .file = (unsigned)rx[1], .bytes = 1};
    if (uos_ioring_wait(&ring, 2, 5000) != 2 || ring.completion[0].result != 1 || ring.completion[1].result != 1 ||
        uos_nfd_read((unsigned)rx[0], &echoed, 1) != 1 || echoed != 'E' || uos_nfd_close((unsigned)socket)) {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (uos_nfd_close((unsigned)tx[i]) || uos_nfd_close((unsigned)rx[i])) { return false; }
    }
    uos_puts("PASS: blocking batch spliced a pipe to TCP and the echo back into a pipe.\n");
    return true;
}

static bool ucc_bench(const char *plain, const char *optimized)
{
    struct app_args sample[2] = {0};
    const char *paths[] = {plain, optimized};
    uint64_t elapsed[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        size_t n = strlen(paths[i]) + 1;
        if (n > sizeof(sample[i].bytes)) { return false; }
        sample[i].count = 1;
        sample[i].used = (unsigned)n;
        memcpy(sample[i].bytes, paths[i], n);
    }
    enum { REPEATS = 5 };
    for (unsigned pass = 0; pass < REPEATS; ++pass) {
        for (unsigned j = 0; j < 2; ++j) {
            unsigned i = (pass + j) & 1;
            int64_t start = uos_time_us();
            int64_t pid = uos_spawn_ex(&sample[i], 8, NULL, 0);
            if (pid < 0 || uos_wait((uint64_t)pid) != 0) { return false; }
            int64_t amount = uos_time_us() - start;
            if (amount <= 0) { return false; }
            elapsed[i] += (uint64_t)amount;
        }
    }
    printf(
        "PERF ucc baseline_us=%llu optimized_us=%llu samples=%u ratio=%llu%%\n",
        (unsigned long long)(elapsed[0] / REPEATS), (unsigned long long)(elapsed[1] / REPEATS), REPEATS,
        (unsigned long long)(elapsed[1] * 100 / elapsed[0]));
    return true;
}

static bool io_child(unsigned receiver, bool cancel, unsigned cpu)
{
    int64_t mapped = uos_mmap(NULL, PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    int64_t file = uos_open("/data/.perf-drain", UOS_READ | UOS_WRITE | UOS_CREATE);
    if (mapped < 0 || file < 0 || uos_sched_control(UOS_SCHED_AFFINITY, 0, cpu)) { return false; }
    unsigned char *data = (void *)(uintptr_t)mapped;
    struct uos_ioring ring;
    if (uos_ioring_setup(&ring) != UOS_IORING_ENTRIES) { return false; }
    ring.submission[0] = (struct uos_io_submission){
        .tag = 1, .operation = UOS_IO_PREAD, .handle = (uint64_t)file, .address = (uintptr_t)data, .bytes = 1};
    ring.submission[1] = (struct uos_io_submission){
        .tag = 2, .operation = UOS_IO_RECV, .handle = receiver, .address = (uintptr_t)(data + 1), .bytes = 1};
    ring.submission[2] = (struct uos_io_submission){
        .tag = 3, .operation = UOS_IO_PWRITE, .handle = (uint64_t)file, .address = (uintptr_t)(data + 1), .bytes = 1};
    ring.sq_tail = 3;
    int64_t result = uos_ioring_wait(&ring, 3, 5000);
    if (result != (cancel ? UOS_EINTR : 3) || ring.cq_tail != 3 || ring.sq_head != 3) { return false; }
    for (unsigned i = 0; i < 3; ++i) {
        if (ring.completion[i].tag != i + 1 || ring.completion[i].result != (i && cancel ? UOS_EINTR : 1)) {
            return false;
        }
    }
    unsigned char actual;
    struct uos_cpu_schedule schedule;
    return uos_pread(file, &actual, 1, 0) == 1 && actual == (cancel ? data[0] : 'Y') &&
        !uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule) && schedule.affinity == cpu &&
        (cpu & (1u << schedule.cpu)) && !uos_close(file) && !uos_munmap(data, PAGE);
}

static bool recv_marker_before(unsigned fd, unsigned timeout_ms)
{
    while (timeout_ms) {
        unsigned step = timeout_ms < UOS_WAIT_MAX_MS ? timeout_ms : UOS_WAIT_MAX_MS;
        int64_t ready = uos_socket_wait(UOS_EVENT_FD, fd, UOS_EVENT_READ, step);
        if (ready) {
            char marker = 0;
            return ready > 0 && (ready & UOS_EVENT_READ) && uos_nfd_read(fd, &marker, 1) == 1 && marker == 'R';
        }
        timeout_ms -= step;
    }
    return false;
}

static bool recv_marker(unsigned fd) { return recv_marker_before(fd, 5000); }

static bool io_drain_worker(const int ready[2], const int proceed[2])
{
    struct uos_cgroup_limits limits = {.pages = 2048, .quota_us = 100000, .period_us = 100000};
    if (uos_cgroup_create(&limits)) { return false; }
    for (unsigned i = 0; i < 100; ++i) {
        int endpoints[2];
        if (i & 1) {
            endpoints[0] = (int)uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
            endpoints[1] = (int)uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
            if (endpoints[0] < 0 || endpoints[1] < 0 || uos_bind(endpoints[0], "/perf-drain") ||
                uos_connect(endpoints[1], "/perf-drain")) {
                return false;
            }
        } else if (uos_pipe(endpoints, 0)) {
            return false;
        }
        int64_t file = uos_open("/data/.perf-drain", UOS_WRITE | UOS_CREATE);
        if (file < 0 || uos_pwrite(file, "X", 1, 0) != 1 || uos_close(file)) { return false; }
        bool cancel = (i & 2) != 0;
        int64_t child = uos_fork();
        if (child < 0) { return false; }
        if (!child) {
            (void)uos_call2(UOS_SYS_EXIT, io_child(endpoints[0], cancel, 2u << (i % 3)) ? 0 : 1, 0);
            return false;
        }
        struct uos_cgroup_io_info io = {0};
        int64_t deadline = uos_time_ms() + 3000;
        do {
            if (uos_cgroup_io_info(&io)) { return false; }
            if (io.pinned_pages) { break; }
            (void)uos_yield();
        } while (uos_time_ms() < deadline);
        if (io.pinned_pages != 1) { return false; }
        if (!i) {
            if (uos_nfd_write(ready[1], "R", 1) != 1 || !recv_marker(proceed[0])) { return false; }
        }
        if (cancel ? uos_cgroup_cancel_io() != 1 || uos_cgroup_cancel_io() != 0
                   : uos_nfd_write(endpoints[1], "Y", 1) != 1) {
            return false;
        }
        if (uos_wait(child) || uos_cgroup_io_info(&io) || io.pinned_pages || io.peak_pinned_pages != 1 ||
            uos_nfd_close(endpoints[0]) || uos_nfd_close(endpoints[1])) {
            return false;
        }
    }
    uos_puts("PASS: 100 queued pipe/socket and disk batches completed or cancelled exactly once.\n");
    return true;
}

static bool io_drain(void)
{
    int ready[2], proceed[2];
    if (uos_pipe(ready, 0) || uos_pipe(proceed, 0)) { return false; }
    int64_t runner = uos_fork();
    if (runner < 0) { return false; }
    if (!runner) {
        (void)uos_call2(UOS_SYS_EXIT, io_drain_worker(ready, proceed) ? 0 : 1, 0);
        return false;
    }
    if (!recv_marker(ready[0])) { return false; }
    int64_t base = uos_mmap(NULL, PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile unsigned char *page = (void *)(uintptr_t)base;
    *page = 17;
    return *page == 17 && !uos_munmap((void *)(uintptr_t)base, PAGE) && uos_nfd_write(proceed[1], "R", 1) == 1 &&
        !uos_wait(runner);
}

static bool io_pin_quota(void)
{
    struct uos_cgroup_limits limits = {.pages = 2048, .quota_us = 100000, .period_us = 100000};
    struct uos_cgroup_info info;
    struct uos_cgroup_io_info io;
    int64_t mapped = uos_mmap(NULL, PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    int pipe[2];
    struct uos_ioring ring;
    if (mapped < 0 || uos_pipe(pipe, 0) || uos_ioring_setup(&ring) != UOS_IORING_ENTRIES) { return false; }
    volatile unsigned char *byte = (void *)(uintptr_t)mapped;
    *byte = 5;
    if (uos_cgroup_create(&limits) || uos_cgroup_info(&info)) { return false; }
    limits.pages = info.pages;
    if (uos_cgroup_create(&limits)) { return false; }
    ring.submission[ring.sq_tail++] = (struct uos_io_submission){
        .tag = 9, .operation = UOS_IO_RECV, .handle = (uint64_t)pipe[0], .address = (uintptr_t)byte, .bytes = 1};
    if (uos_ioring_wait(&ring, 1, 1000) != UOS_ENOMEM || ring.sq_head != 1 || ring.cq_tail != 1 ||
        ring.completion[0].tag != 9 || ring.completion[0].result != UOS_ENOMEM || uos_cgroup_io_info(&io) ||
        io.pinned_pages || io.pin_refusals != 1 || *byte != 5 || uos_munmap((void *)(uintptr_t)mapped, PAGE)) {
        return false;
    }
    uos_puts("PASS: nested group rejected pin charge and released the mapping.\n");
    return true;
}

static int blocked_io(void *argument)
{
    struct uos_ioring *ring = argument;
    return uos_ioring_wait(ring, 1, 5000) == UOS_EINTR ? 0 : 1;
}

static bool io_pin_exit(void)
{
    const struct uos_cgroup_limits limits = {.pages = 256, .quota_us = 100000, .period_us = 100000};
    struct uos_cgroup_io_info info;
    int pipe[2];
    int64_t mapped = uos_mmap(NULL, 2 * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (mapped < 0 || uos_pipe(pipe, 0) || uos_cgroup_create(&limits)) { return false; }
    struct uos_ioring *ring = (void *)(uintptr_t)mapped;
    void *data = (void *)(uintptr_t)(mapped + PAGE);
    if (uos_ioring_setup(ring) != UOS_IORING_ENTRIES) { return false; }
    ring->submission[ring->sq_tail++] = (struct uos_io_submission){
        .tag = 1, .operation = UOS_IO_RECV, .handle = (uint64_t)pipe[0], .address = (uintptr_t)data, .bytes = 1};
    int64_t child = uos_clone(blocked_io, ring, 0);
    if (child < 0) { return false; }
    int64_t deadline = uos_time_ms() + 3000;
    do {
        if (uos_cgroup_io_info(&info)) { return false; }
        if (info.pinned_pages) { break; }
        (void)uos_yield();
    } while (uos_time_ms() < deadline);
    if (info.pinned_pages != 2 || uos_ioring_setup(ring) != UOS_EBUSY || uos_munmap(data, PAGE) != UOS_EBUSY ||
        uos_mprotect(data, PAGE, UOS_READ) != UOS_EBUSY || uos_cgroup_cancel_io() != 1 || uos_thread_join(child) ||
        uos_cgroup_io_info(&info) || info.pinned_pages || uos_munmap(ring, 2 * PAGE)) {
        return false;
    }
    child = uos_fork();
    if (child < 0) { return false; }
    if (!child) {
        (void)uos_call2(UOS_SYS_EXIT, io_child(pipe[0], false, 2) ? 0 : 1, 0);
        return false;
    }
    deadline = uos_time_ms() + 3000;
    do {
        if (uos_cgroup_io_info(&info)) { return false; }
        if (info.pinned_pages) { break; }
        (void)uos_yield();
    } while (uos_time_ms() < deadline);
    if (info.pinned_pages != 1 || uos_child_cancel(child) || uos_wait(child) != 130 || uos_cgroup_io_info(&info) ||
        info.pinned_pages) {
        return false;
    }
    uos_puts("PASS: active mappings resisted unmap and protection changes until waiter exit.\n");
    return true;
}

static bool group_backing(void)
{
    enum { PAGES = 4 };
    int ready[2], done[2];
    const struct uos_cgroup_limits limits = {.pages = 1024, .quota_us = 200000, .period_us = 100000};
    struct uos_cgroup_vm_info before, local, shared, after;
    struct uos_cgroup_info budget;
    if (uos_cgroup_create(&limits) || uos_pipe(ready, 0) || uos_pipe(done, 0) || uos_cgroup_vm_info(&before)) {
        return false;
    }
    int64_t base = uos_mmap(NULL, PAGES * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile unsigned char *data = (void *)(uintptr_t)base;
    for (unsigned i = 0; i < PAGES; ++i) { data[i * PAGE] = (unsigned char)i; }
    if (uos_cgroup_vm_info(&local) || local.mappings != before.mappings + PAGES ||
        local.unique != before.unique + PAGES) {
        return false;
    }
    int64_t child = uos_fork();
    if (child < 0) { return false; }
    if (!child) {
        bool ok = uos_nfd_write(ready[1], "R", 1) == 1 && recv_marker(done[0]) && data[3 * PAGE] == 3;
        (void)uos_call2(UOS_SYS_EXIT, !ok, 0);
        return false;
    }
    bool ok = recv_marker(ready[0]) && !uos_cgroup_vm_info(&shared) && !uos_cgroup_info(&budget) &&
        shared.mappings == 2 * local.mappings && shared.unique == local.unique && shared.charged == budget.pages &&
        shared.charged > local.charged && !shared.pinned;
    bool released = uos_nfd_write(done[1], "R", 1) == 1 && !uos_wait(child);
    if (!ok || !released || uos_munmap((void *)(uintptr_t)base, PAGES * PAGE) || uos_cgroup_vm_info(&after) ||
        before.mappings != after.mappings || before.unique != after.unique) {
        return false;
    }
    printf(
        "PASS: group VM backing maps=%llu unique=%llu charged=%llu\n", (unsigned long long)shared.mappings,
        (unsigned long long)shared.unique, (unsigned long long)shared.charged);
    return true;
}

static bool vm_pressure(void)
{
    enum { PAGES = 48 };
    int64_t base = uos_mmap(NULL, PAGES * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile unsigned char *data = (void *)(uintptr_t)base;
    for (unsigned i = 0; i < PAGES; ++i) { data[i * PAGE] = (unsigned char)(i + 1); }
    for (unsigned i = PAGES; i > 0; --i) {
        if (data[(i - 1) * PAGE] != i) { return false; }
    }
    if (uos_munmap((void *)(uintptr_t)base, PAGES * PAGE)) { return false; }
    uos_puts("PASS: 48 anonymous pages survived reclamation and were unmapped.\n");
    return true;
}

static bool pressure_quota(void)
{
    enum { PAGES = 24 };
    struct uos_cgroup_limits limits = {.pages = 1024, .quota_us = 100000, .period_us = 100000};
    struct uos_cgroup_info current;
    struct uos_cgroup_pressure_info pressure = {0};
    int pipefd[2];
    if (uos_cgroup_create(&limits) || uos_pipe(pipefd, 0) || uos_cgroup_info(&current)) { return false; }
    int64_t area = uos_mmap(NULL, PAGES * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (area < 0) { return false; }
    limits.pages = current.pages + 8;
    if (uos_cgroup_create(&limits)) { return false; }
    int64_t written = 0;
    char byte;
    for (unsigned i = 0; i < PAGES; ++i) {
        written = uos_nfd_write((unsigned)pipefd[1], (const void *)(uintptr_t)(area + i * PAGE), 1);
        if (written != 1) { break; }
        if (uos_nfd_read((unsigned)pipefd[0], &byte, 1) != 1) { return false; }
    }
    if (written != UOS_EFAULT || uos_munmap((void *)(uintptr_t)area, PAGES * PAGE) ||
        uos_cgroup_pressure_info(&pressure) || !pressure.quota_refusals || !pressure.sequence ||
        pressure.events[(pressure.sequence - 1) % UOS_PRESSURE_HISTORY].kind != UOS_PRESSURE_QUOTA) {
        return false;
    }
    uos_puts("PASS: group pressure reports a quota refusal in event order.\n");
    return true;
}

static bool mixed_worker(const char *address, const char *port, unsigned ready, unsigned stop)
{
    enum { PAGES = 48 };
    const struct uos_cgroup_limits limits = {.pages = 1024, .quota_us = 200000, .period_us = 100000};
    struct uos_tcp_peer peer;
    if (uos_cgroup_create(&limits) || !tls_net_peer(address, port, &peer)) { return false; }
    int64_t base = uos_mmap(NULL, PAGES * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    int64_t file = uos_nfd_open("/data/.perf-mixed", UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (base < 0 || file < 0) { return false; }
    int64_t begin = uos_time_us(), deadline = uos_time_ms() + 45000;
    int64_t socket = uos_tcp_open(&peer);
    /* Closed connections keep their TCP slots during TIME_WAIT. */
    while (socket == UOS_ENOSPC && uos_time_ms() < deadline) {
        if (uos_sleep_ms(250)) { return false; }
        socket = uos_tcp_open(&peer);
    }
    if (socket < 0 || tcp_wait_connected(socket, deadline)) { return false; }
    printf("MIXED admission_us=%llu\n", (unsigned long long)(uos_time_us() - begin));
    deadline = uos_time_ms() + 45000;
    volatile unsigned char *pages = (void *)(uintptr_t)base;
    enum { SPANS = 128 };
    static struct {
        int64_t start, touched, synced, echoed;
    } spans[SPANS];
    unsigned rounds = 0;
    int64_t stopped;
    char marker = 0;
    do {
        int64_t start = uos_time_us();
        for (unsigned i = 0; i < PAGES; ++i) {
            if (rounds && pages[i * PAGE] != (unsigned char)(rounds - 1 + i)) { return false; }
            pages[i * PAGE] = (unsigned char)(rounds + i);
        }
        int64_t scratch = uos_mmap(NULL, PAGE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
        if (scratch < 0) { return false; }
        *(volatile unsigned char *)(uintptr_t)scratch = (unsigned char)rounds;
        if (uos_munmap((void *)(uintptr_t)scratch, PAGE)) { return false; }
        int64_t touched = uos_time_us();
        block[0] = (unsigned char)rounds;
        if (uos_nfd_seek((unsigned)file, 0, UOS_SEEK_SET) ||
            uos_nfd_write((unsigned)file, block, PACKET_BYTES) != PACKET_BYTES || uos_nfd_sync((unsigned)file)) {
            return false;
        }
        int64_t synced = uos_time_us();
        if (tcp_write_all(socket, block, PACKET_BYTES, deadline) ||
            tcp_read_exact(socket, check, PACKET_BYTES, deadline) || memcmp(block, check, PACKET_BYTES)) {
            return false;
        }
        if (rounds < SPANS) {
            spans[rounds].start = start;
            spans[rounds].touched = touched;
            spans[rounds].synced = synced;
            spans[rounds].echoed = uos_time_us();
        }
        if (++rounds == 1 && uos_nfd_write(ready, "R", 1) != 1) { return false; }
        (void)uos_sleep_ms(5);
        stopped = uos_nfd_read(stop, &marker, 1);
    } while (stopped == UOS_EAGAIN && uos_time_ms() < deadline);
    if (stopped != 1 || marker != 'R' || uos_tcp_close(socket) || uos_nfd_close((unsigned)file) ||
        uos_remove("/data/.perf-mixed", 0) || uos_munmap((void *)(uintptr_t)base, PAGES * PAGE)) {
        return false;
    }
    for (unsigned i = 0; i < rounds && i < SPANS; ++i) {
        printf(
            "MIXED span %llu %llu %llu %llu\n", (unsigned long long)spans[i].start,
            (unsigned long long)spans[i].touched, (unsigned long long)spans[i].synced,
            (unsigned long long)spans[i].echoed);
    }
    struct uos_cgroup_vm_info vm;
    struct uos_cgroup_info group;
    struct uos_cgroup_pressure_info pressure;
    struct uos_cgroup_writeback_info writeback;
    if (uos_cgroup_vm_info(&vm) || uos_cgroup_info(&group) || uos_cgroup_pressure_info(&pressure) ||
        uos_cgroup_writeback_info(&writeback) || writeback.completed != rounds || writeback.queued ||
        writeback.failed || writeback.cancelled || pressure.local_reclaims + pressure.global_reclaims != vm.reclaimed) {
        return false;
    }
    unsigned events = pressure.sequence < UOS_PRESSURE_HISTORY ? (unsigned)pressure.sequence : UOS_PRESSURE_HISTORY;
    for (uint64_t i = pressure.sequence - events; i < pressure.sequence; ++i) {
        if (pressure.events[i % UOS_PRESSURE_HISTORY].sequence != i + 1) { return false; }
    }
    printf(
        "MIXED writeback peak=%llu limit=%llu wait_us=%llu sync_us=%llu peak_pages=%u\n",
        (unsigned long long)writeback.peak, (unsigned long long)writeback.queue_limit,
        (unsigned long long)writeback.max_wait_us, (unsigned long long)writeback.max_sync_us, group.peak_pages);
    printf(
        "MIXED totals rounds=%u synced=%u tcp_bytes=%u page_touches=%u reclaimed=%llu\n", rounds, rounds,
        rounds * PACKET_BYTES, rounds * (PAGES + 1), (unsigned long long)vm.reclaimed);
    return rounds >= 2 && vm.reclaimed > 0;
}

/* perf timer COUNT: COUNT 1 ms sleeps, then the wakeup latency percentiles
 * (time past the requested wakeup) as PERF lines (tasks 543 and 546). */
enum { TIMER_SAMPLES_MAX = 4000 };
static uint32_t timer_late[TIMER_SAMPLES_MAX];

static bool timer_bench(const char *text)
{
    unsigned count = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || count > TIMER_SAMPLES_MAX) { return false; }
        count = count * 10 + (unsigned)(*p - '0');
    }
    if (count < 10 || count > TIMER_SAMPLES_MAX) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        int64_t start = uos_time_us();
        if (uos_sleep_us(1000)) { return false; }
        int64_t slept = uos_time_us() - start;
        if (slept < 1000) { return false; } /* woke early */
        timer_late[i] = slept - 1000 > UINT32_MAX ? UINT32_MAX : (uint32_t)(slept - 1000);
    }
    for (unsigned i = 1; i < count; ++i) {
        uint32_t value = timer_late[i];
        unsigned at = i;
        for (; at && timer_late[at - 1] > value; --at) { timer_late[at] = timer_late[at - 1]; }
        timer_late[at] = value;
    }
    static const struct {
        const char *name;
        unsigned permille;
    } marks[] = {{"timer-p50", 500}, {"timer-p99", 990}, {"timer-max", 1000}};
    for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); ++i) {
        unsigned index = (unsigned)((uint64_t)(count - 1) * marks[i].permille / 1000);
        printf("PERF {\"name\":\"%s\",\"amount\":%u,\"us\":%u}\n", marks[i].name, count, timer_late[index]);
    }
    return true;
}

/* perf lookup COUNT PATH: stat PATH COUNT times (VFS name cache, task 552). */
static bool lookup_bench(const char *count_text, const char *path)
{
    unsigned count = 0;
    for (const char *p = count_text; *p; ++p) {
        if (*p < '0' || *p > '9' || count > 100000) { return false; }
        count = count * 10 + (unsigned)(*p - '0');
    }
    if (!count || count > 100000) { return false; }
    struct uos_entry entry;
    uint64_t start = (uint64_t)uos_time_us();
    /* A missing path measures negative lookups, so its error counts too.
     * PATH "-" stats the empty path, which fails before any VFS work: the
     * system call floor to subtract. */
    bool floor = path[0] == '-' && !path[1];
    for (unsigned i = 0; i < count; ++i) {
        int64_t found = uos_stat(floor ? "" : path, &entry);
        if (found && found != UOS_ENOENT && found != UOS_ERROR) { return false; }
    }
    return result(floor ? "lookup-floor" : "lookup", count, start);
}

/* perf churn: map, touch and unmap 4 MiB of anonymous memory until
 * cancelled; the memory load for "perf timer COUNT load" (task 546). */
static bool churn(void)
{
    enum { CHURN_BYTES = 4u << 20 };
    for (unsigned round = 0;; ++round) {
        int64_t base = uos_mmap(NULL, CHURN_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
        if (base < 0) { return false; }
        volatile unsigned char *data = (void *)(uintptr_t)base;
        for (size_t at = 0; at < CHURN_BYTES; at += PAGE) { data[at] = (unsigned char)round; }
        if (uos_munmap((void *)(uintptr_t)base, CHURN_BYTES)) { return false; }
    }
}

/* Cyclictest-style run (task 546): the timer measurement while a CPU
 * spinner and a memory churner run beside it. */
static bool timer_under_load(const char *count)
{
    struct app_args spin, memory;
    if (!app_args_parse("/boot/SPIN.ELF", &spin) || !app_args_parse("/boot/PERF.ELF churn", &memory)) { return false; }
    int64_t cpu = uos_spawn_ex(&spin, 120, 0, 0), mem = uos_spawn_ex(&memory, 120, 0, 0);
    bool ok = cpu > 0 && mem > 0 && !uos_sleep_ms(200) && timer_bench(count);
    if (cpu > 0) { ok = !uos_child_cancel((uint64_t)cpu) && uos_wait((uint64_t)cpu) == 130 && ok; }
    if (mem > 0) { ok = !uos_child_cancel((uint64_t)mem) && uos_wait((uint64_t)mem) == 130 && ok; }
    return ok;
}

static bool mixed_load(const char *address, const char *port)
{
    int ready[2], stop[2];
    struct app_args command;
    if (!app_args_parse("/boot/SHELL.ELF -c 'echo mixed-probe'", &command)) { return false; }
    int64_t worker = -1;
    bool ok = true;
    if (address) {
        if (uos_pipe(ready, 0) || uos_pipe(stop, 0)) { return false; }
        worker = uos_fork();
        if (worker < 0) { return false; }
        if (!worker) {
            (void)uos_call2(UOS_SYS_EXIT, mixed_worker(address, port, ready[1], stop[0]) ? 0 : 1, 0);
            return false;
        }
        ok = recv_marker_before(ready[0], 50000);
    }
    for (unsigned i = 0; ok && i < 128; ++i) {
        uint64_t start = (uint64_t)uos_time_us();
        int64_t shell = uos_spawn(&command, 5);
        ok = shell >= 0 && !uos_wait(shell);
        if (ok) {
            uint64_t end = (uint64_t)uos_time_us();
            printf("MIXED shell %u %llu %llu\n", i + 1, (unsigned long long)start, (unsigned long long)end);
        }
        (void)uos_sleep_ms(5);
    }
    if (worker < 0) { return ok; }
    bool stopped = uos_nfd_write(stop[1], "R", 1) == 1;
    return !uos_wait(worker) && stopped && ok;
}

static bool queue_writer(const char *path, unsigned bytes)
{
    const struct uos_cgroup_limits limits = {.pages = 1024, .quota_us = 100000, .period_us = 100000};
    int64_t result = uos_cgroup_create(&limits);
    if (result) {
        printf("writeback %u group=%lld\n", bytes, (long long)result);
        return false;
    }
    int64_t fd = uos_nfd_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (fd < 0) {
        printf("writeback %u open=%lld\n", bytes, (long long)fd);
        return false;
    }
    bool ok = true;
    unsigned completed = 0;
    for (; completed < 8; ++completed) {
        int64_t seek = uos_nfd_seek((unsigned)fd, 0, UOS_SEEK_SET);
        unsigned written = 0;
        while (!seek && written < bytes) {
            unsigned count = bytes - written < PACKET_BYTES ? bytes - written : PACKET_BYTES;
            if (uos_nfd_write((unsigned)fd, block + written, count) != count) { break; }
            written += count;
        }
        int64_t synced = written == bytes ? uos_nfd_sync((unsigned)fd) : 0;
        if (seek || written != bytes || synced) {
            printf(
                "writeback %u round=%u seek=%lld wrote=%u sync=%lld\n", bytes, completed, (long long)seek, written,
                (long long)synced);
            ok = false;
            break;
        }
        (void)uos_sleep_ms(5);
    }
    struct uos_cgroup_writeback_info info = {0};
    ok = !uos_cgroup_writeback_info(&info) && info.completed == completed && !info.queued && !info.failed &&
        !info.cancelled && ok;
    int64_t closed = uos_nfd_close((unsigned)fd), removed = uos_remove(path, 0);
    if (!ok || closed || removed) {
        printf(
            "writeback %u completed=%llu queued=%llu failed=%llu cancelled=%llu close=%lld remove=%lld\n", bytes,
            (unsigned long long)info.completed, (unsigned long long)info.queued, (unsigned long long)info.failed,
            (unsigned long long)info.cancelled, (long long)closed, (long long)removed);
    }
    return !closed && !removed && ok;
}

static bool writeback_queue(void)
{
    const char *const paths[] = {"/data/.perf-bulk", "/data/.perf-small"};
    int64_t writers[2];
    for (unsigned i = 0; i < 2; ++i) {
        writers[i] = uos_fork();
        if (!writers[i]) { exit(queue_writer(paths[i], i ? 32 : sizeof(block)) ? 0 : 1); }
        if (writers[i] < 0) { return false; }
    }
    struct app_args shell;
    if (!app_args_parse("/boot/SHELL.ELF -c 'echo queue-alive'", &shell)) { return false; }
    int64_t probe = uos_spawn_ex(&shell, 5, NULL, 0);
    bool first = !uos_wait(writers[0]), second = !uos_wait(writers[1]);
    int64_t shell_status = probe < 0 ? probe : uos_wait(probe);
    if (!first || !second || shell_status) {
        printf("writeback writer1=%u writer2=%u shell=%lld\n", first, second, (long long)shell_status);
        return false;
    }
    uos_puts("PASS: both writeback groups completed and released their reservations.\n");
    return true;
}

/* perf read PATH [PASSES]: read a file sequentially in 512-byte calls (the
 * numbered read limit), first cold after boot and then warm, and report
 * both passes (task 533). With more than two passes it also reports the
 * total; every pass must read the same bytes. */
static bool read_bench(const char *path, unsigned passes)
{
    uint64_t sums[2] = {0}, sizes[2] = {0}, all = (uint64_t)uos_time_us(), total = 0;
    for (unsigned pass = 0; pass < passes; ++pass) {
        int64_t fd = uos_nfd_open(path, UOS_READ);
        if (fd < 0) { return false; }
        uint64_t start = (uint64_t)uos_time_us(), sum = 0, size = 0;
        for (;;) {
            int64_t n = uos_nfd_read((unsigned)fd, check, 512);
            if (n < 0) {
                (void)uos_nfd_close((unsigned)fd);
                return false;
            }
            if (!n) { break; }
            for (int64_t i = 0; i < n; i += 61) { sum = sum * 31 + check[i]; }
            size += (uint64_t)n;
        }
        total += size;
        if (uos_nfd_close((unsigned)fd) || (pass < 2 && !result(pass ? "read-warm" : "read-cold", size, start))) {
            return false;
        }
        if (pass < 2) {
            sums[pass] = sum;
            sizes[pass] = size;
        } else if (sum != sums[0] || size != sizes[0]) {
            return false;
        }
    }
    return sizes[0] && sizes[0] == sizes[1] && sums[0] == sums[1] && (passes == 2 || result("read-total", total, all));
}

/* perf fill MIB: map, touch and check MIB MiB of anonymous memory, so the
 * kernel must reclaim cached file pages to provide it (task 534). */
static bool fill_bench(const char *text)
{
    uint64_t mib = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || mib > 1024) { return false; }
        mib = mib * 10 + (uint64_t)(*p - '0');
    }
    if (!mib || mib > 1024) { return false; }
    size_t bytes = (size_t)mib << 20;
    uint64_t start = (uint64_t)uos_time_us();
    int64_t base = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile unsigned char *data = (void *)(uintptr_t)base;
    for (size_t at = 0; at < bytes; at += PAGE) { data[at] = (unsigned char)(at / PAGE * 7 + 1); }
    for (size_t at = 0; at < bytes; at += PAGE) {
        if (data[at] != (unsigned char)(at / PAGE * 7 + 1)) { return false; }
    }
    /* Unmap in 1 MiB pieces: one munmap of the whole region frees every page
     * in a single kernel stretch, longer than the latency budget. */
    for (size_t at = 0; at < bytes; at += 1u << 20) {
        if (uos_munmap((void *)(uintptr_t)(base + at), 1u << 20)) { return false; }
    }
    return result("fill", bytes, start);
}

/* perf collapse MIB: fault MIB MiB of anonymous memory in 4 KiB pages (it
 * starts read-only, which no transparent block takes), make it read-write
 * and fill it, sleep three seconds so the kernel's idle pass can collapse
 * the populated 2 MiB slots into blocks, then check and rewrite every page
 * (task 567). */
static bool collapse_bench(const char *text)
{
    uint64_t mib = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || mib > 256) { return false; }
        mib = mib * 10 + (uint64_t)(*p - '0');
    }
    if (!mib || mib > 256) { return false; }
    size_t bytes = (size_t)mib << 20;
    uint64_t start = (uint64_t)uos_time_us();
    int64_t base = uos_mmap(NULL, bytes, UOS_READ, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile unsigned char *data = (void *)(uintptr_t)base;
    unsigned sum = 0;
    for (size_t at = 0; at < bytes; at += PAGE) { sum += data[at]; }
    if (sum || uos_mprotect((void *)(uintptr_t)base, bytes, UOS_READ | UOS_WRITE)) { return false; }
    for (size_t at = 0; at < bytes; at += PAGE) { data[at] = (unsigned char)(at / PAGE * 13 + 5); }
    for (unsigned i = 0; i < 30; ++i) { (void)uos_sleep_ms(100); }
    for (size_t at = 0; at < bytes; at += PAGE) {
        if (data[at] != (unsigned char)(at / PAGE * 13 + 5)) { return false; }
        data[at] = (unsigned char)(at / PAGE * 3 + 1);
    }
    for (size_t at = 0; at < bytes; at += PAGE) {
        if (data[at] != (unsigned char)(at / PAGE * 3 + 1)) { return false; }
    }
    for (size_t at = 0; at < bytes; at += 1u << 20) {
        if (uos_munmap((void *)(uintptr_t)(base + at), 1u << 20)) { return false; }
    }
    return result("collapse", bytes, start);
}

/* perf swap MIB: write every page of MIB MiB of anonymous memory with
 * words derived from its index, then read every page back and check it
 * (task 535). More than the guest's RAM forces pages through swap. */
static uint64_t swap_word(uint64_t page, uint64_t word)
{
    uint64_t x = page * 0x9e3779b97f4a7c15ULL ^ (word + 1) * 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 31;
    return x * 0x94d049bb133111ebULL;
}

/* Unbuffered, so progress shows while the run is still going. */
static void swap_progress(const char *what, size_t mib)
{
    char line[48] = "perf: swap ", digits[21];
    unsigned at = 11, end = sizeof(digits) - 1;
    while (*what) { line[at++] = *what++; }
    line[at++] = ' ';
    digits[end] = 0;
    do {
        digits[--end] = (char)('0' + mib % 10);
        mib /= 10;
    } while (mib);
    while (digits[end]) { line[at++] = digits[end++]; }
    for (const char *tail = " MiB\n"; *tail;) { line[at++] = *tail++; }
    line[at] = 0;
    uos_puts(line);
}

/* perf dense-write|dense-check PATH FIRST_MIB COUNT_MIB (task 568): write
 * or check FIRST..FIRST+COUNT MiB of a large OurFS v7 file, so a test can
 * cover a 4 GiB file in slices within its run budget. Each 8-byte word
 * holds its own file offset plus DENSE_SALT, so a misplaced, stale or
 * missing block fails the check and a host can rebuild the expected bytes.
 * Writes use 64 KiB v7 stream calls. Reads use the 512-byte read limit. */
enum { DENSE_CHUNK = 64 * 1024, DENSE_READ = 512, DENSE_MAX_MIB = 8192 };
#define DENSE_SALT UINT64_C(0x4f7552465337d000)
static uint64_t dense_chunk[DENSE_CHUNK / 8];

static bool dense_mib(const char *text, uint64_t *mib)
{
    *mib = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || *mib > DENSE_MAX_MIB) { return false; }
        *mib = *mib * 10 + (uint64_t)(*p - '0');
    }
    return *text && *mib <= DENSE_MAX_MIB;
}

static bool dense_file(const char *path, const char *first_text, const char *count_text, bool write)
{
    uint64_t first, count;
    if (!dense_mib(first_text, &first) || !dense_mib(count_text, &count) || !count || first + count > DENSE_MAX_MIB) {
        return false;
    }
    int64_t fd = uos_open(path, write ? UOS_READ | UOS_WRITE | UOS_CREATE : UOS_READ);
    if (fd < 0) {
        printf("perf: dense open %s failed (%lld)\n", path, (long long)fd);
        return false;
    }
    uint64_t start = (uint64_t)uos_time_us(), end = (first + count) << 20;
    bool ok = true;
    for (uint64_t at = first << 20; ok && at < end; at += DENSE_CHUNK) {
        for (size_t got = 0; !write && ok && got < DENSE_CHUNK; got += DENSE_READ) {
            if (uos_pread((uint64_t)fd, (unsigned char *)dense_chunk + got, DENSE_READ, at + got) != DENSE_READ) {
                printf("perf: dense read at %llu failed\n", (unsigned long long)(at + got));
                ok = false;
            }
        }
        for (size_t w = 0; ok && w < DENSE_CHUNK / 8; ++w) {
            uint64_t expected = at + w * 8 + DENSE_SALT;
            if (write) {
                dense_chunk[w] = expected;
            } else if (dense_chunk[w] != expected) {
                printf("perf: dense word at %llu differs\n", (unsigned long long)(at + w * 8));
                ok = false;
            }
        }
        if (ok && write && uos_pwrite((uint64_t)fd, dense_chunk, DENSE_CHUNK, at) != DENSE_CHUNK) {
            printf("perf: dense write at %llu failed\n", (unsigned long long)at);
            ok = false;
        }
        if (ok && !((at + DENSE_CHUNK) % (UINT64_C(64) << 20))) {
            char line[64];
            snprintf(
                line, sizeof(line), "perf: dense %s %llu MiB\n", write ? "wrote" : "checked",
                (unsigned long long)((at + DENSE_CHUNK) >> 20));
            uos_puts(line);
        }
    }
    if (uos_close((uint64_t)fd)) { ok = false; }
    if (ok && write && uos_sync()) { ok = false; }
    return ok && result(write ? "dense-write" : "dense-check", count << 20, start);
}

static bool swap_bench(const char *text)
{
    uint64_t mib = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || mib > 4096) { return false; }
        mib = mib * 10 + (uint64_t)(*p - '0');
    }
    if (!mib || mib > 4096) { return false; }
    size_t bytes = (size_t)mib << 20, pages = bytes / PAGE;
    uint64_t start = (uint64_t)uos_time_us();
    int64_t base = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) { return false; }
    volatile uint64_t *data = (void *)(uintptr_t)base;
    for (size_t page = 0; page < pages; ++page) {
        for (size_t word = 0; word < PAGE / 8; ++word) { data[page * (PAGE / 8) + word] = swap_word(page, word); }
        if (!((page + 1) % 16384)) { swap_progress("wrote", (page + 1) / 256); }
    }
    if (!result("swap-write", bytes, start)) { return false; }
    uint64_t check_start = (uint64_t)uos_time_us();
    for (size_t page = 0; page < pages; ++page) {
        for (size_t word = 0; word < PAGE / 8; ++word) {
            if (data[page * (PAGE / 8) + word] != swap_word(page, word)) {
                printf("perf: swap page %llu word %llu differs\n", (unsigned long long)page, (unsigned long long)word);
                return false;
            }
        }
        if (!((page + 1) % 16384)) { swap_progress("checked", (page + 1) / 256); }
    }
    if (!result("swap-verify", bytes, check_start)) { return false; }
    for (size_t at = 0; at < bytes; at += 1u << 20) {
        if (uos_munmap((void *)(uintptr_t)(base + at), 1u << 20)) { return false; }
    }
    return true;
}

int app_main(void)
{
    char mode[16], first[128], second[128], third[16];
    unsigned argc = uos_argc();
    for (size_t i = 0; i < sizeof(block); ++i) { block[i] = (unsigned char)(i * 17 + 9); }
    bool ok;
    if (argc == 1) {
        ok = fork_bench() && memory_bench() && pipe_bench();
    } else if ((argc == 3 || argc == 4) && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "read") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        unsigned passes = 2;
        if (argc == 4 && uos_arg(3, third, sizeof(third)) > 0) {
            passes = 0;
            for (const char *p = third; *p >= '0' && *p <= '9' && passes < 1000; ++p) {
                passes = passes * 10 + (unsigned)(*p - '0');
            }
        }
        ok = passes >= 2 && passes <= 1000 && read_bench(first, passes);
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "swap") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = swap_bench(first);
    } else if (argc == 5 && uos_arg(1, mode, sizeof(mode)) > 0 &&
               (!strcmp(mode, "dense-write") || !strcmp(mode, "dense-check")) && uos_arg(2, first, sizeof(first)) > 0 &&
               uos_arg(3, second, sizeof(second)) > 0 && uos_arg(4, third, sizeof(third)) > 0) {
        ok = dense_file(first, second, third, !strcmp(mode, "dense-write"));
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "fill") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = fill_bench(first);
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "collapse") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = collapse_bench(first);
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "timer") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = timer_bench(first);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "timer") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, third, sizeof(third)) > 0 && !strcmp(third, "load")) {
        ok = timer_under_load(first);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "lookup") &&
               uos_arg(2, third, sizeof(third)) > 0 && uos_arg(3, first, sizeof(first)) > 0) {
        ok = lookup_bench(third, first);
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "churn")) {
        ok = churn();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "io-drain")) {
        ok = io_drain();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "io-pin-quota")) {
        ok = io_pin_quota();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "io-pin-exit")) {
        ok = io_pin_exit();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "vm-pressure")) {
        ok = vm_pressure();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "pressure-quota")) {
        ok = pressure_quota();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "group-backing")) {
        ok = group_backing();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "writeback")) {
        ok = writeback_queue();
    } else if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "mixed-idle")) {
        ok = mixed_load(NULL, NULL);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "mixed-load") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, second, sizeof(second)) > 0) {
        ok = mixed_load(first, second);
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "sync") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = sync_bench(first);
    } else if (argc == 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "ring") &&
               uos_arg(2, first, sizeof(first)) > 0) {
        ok = ring_bench(first);
    } else if (argc == 5 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "sendfile") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, second, sizeof(second)) > 0 &&
               uos_arg(4, third, sizeof(third)) > 0) {
        ok = sendfile_bench(first, second, third);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "tcp") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, second, sizeof(second)) > 0) {
        ok = tcp_bench(first, second);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "splice") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, second, sizeof(second)) > 0) {
        ok = splice_echo(first, second);
    } else if (argc == 4 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "ucc") &&
               uos_arg(2, first, sizeof(first)) > 0 && uos_arg(3, second, sizeof(second)) > 0) {
        ok = ucc_bench(first, second);
    } else {
        uos_puts(
            "Usage: perf [io-drain | io-pin-quota | io-pin-exit | vm-pressure | mixed-load ADDRESS PORT | sync /data/NEWFILE | ring FILE | sendfile FILE ADDRESS PORT | tcp ADDRESS PORT | splice ADDRESS PORT | ucc BASELINE OPTIMIZED]\n");
        return 2;
    }
    if (!ok) { uos_puts("perf: measurement or data verification failed\n"); }
    return ok ? 0 : 1;
}
