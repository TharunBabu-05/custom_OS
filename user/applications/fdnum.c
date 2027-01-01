#include "user.h"

static const char program[] = "FDNUM.ELF";
static const char scratch[] = "/tmp/fd-numbered";

static bool ready(unsigned fd, unsigned interests, unsigned expected, unsigned ms)
{
    struct uos_poll_fd event = {.fd = (int32_t)fd, .events = (uint16_t)interests};
    return uos_poll(&event, 1, ms) == (expected != 0) && event.revents == expected;
}
static int files(void)
{
    if (uos_nfd_open(scratch, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL | UOS_CLOEXEC) != 3) { return 1; }
    if (uos_nfd_dup2(3, 1, 0) != 1 || uos_puts("abc") != 3 || uos_nfd_dup2(2, 1, 0) != 1 ||
        uos_nfd_dup2(3, 6, 0) != 6 ||
        !ready(6, UOS_EVENT_READ | UOS_EVENT_WRITE, UOS_EVENT_READ | UOS_EVENT_WRITE, 0) ||
        uos_nfd_seek(6, 0, UOS_SEEK_SET) != 0) {
        return 2;
    }
    char ch;
    if (uos_nfd_read(3, &ch, 1) != 1 || ch != 'a' || uos_nfd_read(6, NULL, 1) != UOS_EFAULT ||
        uos_nfd_dup2(15, 6, 0) != UOS_EBADF || uos_nfd_close(UOS_NUMBERED_FD_MAX) != UOS_EBADF ||
        !ready(15, UOS_EVENT_READ, UOS_EVENT_ERROR, 0)) {
        return 3;
    }
    for (unsigned i = 4; i < UOS_NUMBERED_FD_MAX; ++i) {
        if (i != 6 && uos_nfd_dup2(3, i, UOS_CLOEXEC) != i) { return 4; }
    }
    if (uos_nfd_open("/README.txt", UOS_READ) != UOS_ENOSPC) { return 5; }
    struct uos_fd_table table;
    if (uos_fd_list(&table) || table.count) { return 6; }
    static const char command[] = "/boot/FDNUM.ELF post";
    struct app_args args;
    if (!app_args_parse(command, &args)) { return 7; }
    (void)uos_exec(&args);
    return 8;
}
static int after_exec(void)
{
    char sample[2];
    if (!ready(3, UOS_EVENT_READ, UOS_EVENT_ERROR, 0) || !ready(15, UOS_EVENT_READ, UOS_EVENT_ERROR, 0) ||
        uos_nfd_read(6, sample, sizeof(sample)) != 2 || sample[0] != 'b' || sample[1] != 'c' ||
        !ready(6, UOS_EVENT_READ, UOS_EVENT_READ, 0) || uos_nfd_read(6, sample, 1) != 0) {
        return 9;
    }
    if (uos_nfd_dup2(6, 0, 0) != 0 || uos_nfd_close(6) || uos_nfd_seek(0, 0, UOS_SEEK_SET) != 0 ||
        uos_stdin(sample, 1) != 1 || sample[0] != 'a' || uos_nfd_close(0) || uos_stdin(sample, 1) != UOS_EBADF ||
        uos_remove(scratch, 0)) {
        return 10;
    }
    uos_puts("PASS: numbered files, shared offsets, dup2, permissions and exec cleanup.\n");
    return 0;
}
static int limited(void)
{
    char sample;
    if (uos_nfd_open(scratch, UOS_WRITE | UOS_CREATE) != UOS_EACCES || uos_nfd_open("/README.txt", UOS_READ) != 3 ||
        uos_nfd_write(3, "x", 1) != UOS_EACCES || uos_nfd_read(3, &sample, 1) != 1 || uos_nfd_close(3)) {
        return 11;
    }
    uos_puts("PASS: numbered descriptor write policy.\n");
    return 0;
}
static int produce(void)
{
    if (!ready(1, UOS_EVENT_WRITE, UOS_EVENT_WRITE, 0) || uos_nfd_dup2(1, 4, 0) != 4 || uos_nfd_close(1)) { return 12; }
    char bytes[512];
    for (unsigned i = 0; i < sizeof(bytes); ++i) { bytes[i] = (char)('A' + i % 26); }
    for (unsigned i = 0; i < 3; ++i) {
        if (uos_nfd_write(4, bytes, sizeof(bytes)) != sizeof(bytes)) { return 13; }
    }
    if (uos_nfd_close(4)) { return 14; }
    /* The reader should see EOF while the writer process is still live. */
    return uos_sleep_ms(250) < 0 ? 15 : 0;
}
static int consume(void)
{
    if (uos_nfd_dup2(0, 4, 0) != 4 || uos_nfd_close(0)) { return 16; }
    unsigned total = 0;
    char bytes[333];
    for (;;) {
        struct uos_poll_fd event = {.fd = 4, .events = UOS_EVENT_READ};
        if (uos_poll(&event, 1, 1000) != 1 || !(event.revents & UOS_EVENT_READ)) { return 17; }
        int64_t n = uos_nfd_read(4, bytes, sizeof(bytes));
        if (!n) {
            if (!(event.revents & UOS_EVENT_HANGUP)) { return 18; }
            break;
        }
        if (n < 0 || n > 1536 - total) { return 19; }
        for (int64_t i = 0; i < n; ++i, ++total) {
            if (bytes[i] != (char)('A' + (total % 512) % 26)) { return 20; }
        }
    }
    if (total != 1536 || uos_nfd_close(4)) { return 21; }
    uos_puts("PASS: numbered pipe aliases, poll, binary reads and EOF.\n");
    return 0;
}
static int tty(void)
{
    static const char prompt[] = "FDNUM ready: send K\n";
    if (uos_nfd_dup2(0, 4, 0) != 4 || uos_nfd_close(0) ||
        uos_nfd_write(2, prompt, sizeof(prompt) - 1) != sizeof(prompt) - 1) {
        return 22;
    }
    for (unsigned i = 0; i < 4; ++i) {
        char ch;
        if (!ready(4, UOS_EVENT_READ, UOS_EVENT_READ, 2500) || uos_nfd_read(4, &ch, 1) != 1) { return 23; }
        if (ch == 'K') {
            uos_puts("PASS: numbered terminal input and output.\n");
            return uos_nfd_close(4) < 0;
        }
    }
    return 24;
}
static int timer(void)
{
    uint64_t count;
    if (uos_nfd_timer_open() != 3 || uos_nfd_dup2(3, 4, 0) != 4 || uos_nfd_close(3) ||
        uos_nfd_read(4, &count, sizeof(count)) != UOS_EAGAIN || uos_nfd_timer_arm_us(4, 30000, 0) ||
        !ready(4, UOS_EVENT_READ, UOS_EVENT_READ, 1000) || uos_nfd_read(4, NULL, sizeof(count)) != UOS_EFAULT ||
        uos_nfd_read(4, &count, 1) != UOS_EMSGSIZE || uos_nfd_read(4, &count, sizeof(count)) != sizeof(count) ||
        count != 1 || !ready(4, UOS_EVENT_READ, 0, 0) || uos_nfd_timer_disarm(4) || uos_nfd_close(4)) {
        return 27;
    }
    struct app_args args;
    if (uos_nfd_timer_open() != 3 || uos_nfd_timer_arm_us(3, 500000, 500000) ||
        !app_args_parse("/boot/FDNUM.ELF timer-exec", &args)) {
        return 28;
    }
    (void)uos_exec(&args);
    return 29;
}
static int timer_exec(void)
{
    if (!ready(3, UOS_EVENT_READ, UOS_EVENT_ERROR, 0) || uos_nfd_timer_open() != 3 || uos_nfd_close(3)) { return 30; }
    uos_puts("PASS: numbered timer aliases, expiry counts and exec cleanup.\n");
    return 0;
}
static bool pass_udp(unsigned fd)
{
    int64_t transport = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    static const char name[] = "/tmp/fdnum-datagram";
    if (transport < 0 || uos_bind((unsigned)transport, name) || uos_connect((unsigned)transport, name)) {
        return false;
    }
    struct uos_local_msgvec vector = {.message = {.fd = -1}, .count = 1, .entries = {{(int32_t)fd, 0}}};
    if (uos_sendmsgv((unsigned)transport, &vector) || uos_nfd_close(fd) || uos_recvmsgv((unsigned)transport, &vector) ||
        vector.count != 1 || vector.entries[0].fd != (int32_t)fd || uos_nfd_close((unsigned)transport)) {
        return false;
    }
    return true;
}
static int udp(void)
{
    static const struct uos_udp_peer peer = {{192, 0, 2, 2}, 32001, 39000};
    char data[5];
    if (uos_nfd_udp_open(NULL) != UOS_EFAULT || uos_nfd_udp_open(&peer) != 3 || uos_nfd_dup2(3, 4, 0) != 4 ||
        uos_nfd_close(3) || uos_nfd_udp_open(&peer) != UOS_EBUSY || uos_nfd_timer_open() != 3 || !pass_udp(4) ||
        uos_nfd_timer_arm_us(3, 1500000, 0)) {
        return 31;
    }
    struct uos_poll_fd events[] = {{.fd = 4, .events = UOS_EVENT_READ}, {.fd = 3, .events = UOS_EVENT_READ}};
    if (uos_nfd_write(4, "hello", 5) != 5 || uos_poll(events, 2, 2000) != 1 || events[0].revents != UOS_EVENT_READ ||
        events[1].revents || uos_nfd_read(4, data, sizeof(data)) != 5 || data[0] != 'h' || data[4] != 'o' ||
        uos_nfd_close(4) || uos_nfd_udp_open(&peer) != 4) {
        return 32;
    }
    if (uos_policy_restrict(UOS_POLICY_ALL & ~UOS_ALLOW_NETWORK) || !ready(4, UOS_EVENT_READ, UOS_EVENT_ERROR, 0) ||
        uos_nfd_udp_open(&peer) != UOS_EACCES || uos_nfd_close(3)) {
        return 33;
    }
    uos_puts("PASS: numbered UDP alias, mixed socket/timer wait and policy cleanup.\n");
    uos_puts("PASS: numbered UDP survives local descriptor transfer.\n");
    return 0;
}
static int tcp(void)
{
    static const struct uos_tcp_peer peer = {{192, 0, 2, 2}, 34001, 0};
    char data[5];
    if (uos_nfd_tcp_open(&peer) != 3 || uos_nfd_dup2(3, 4, 0) != 4 || uos_nfd_close(3) ||
        !ready(4, UOS_EVENT_WRITE, UOS_EVENT_WRITE, 3500) || uos_nfd_write(4, "hello", 5) != 5 ||
        !ready(4, UOS_EVENT_READ, UOS_EVENT_READ, 1500) || uos_nfd_read(4, data, sizeof(data)) != 5 || data[0] != 'h' ||
        data[4] != 'o' || uos_nfd_read(4, data, sizeof(data)) != 0 || uos_nfd_tcp_shutdown_write(4) ||
        !ready(4, UOS_EVENT_FIN_ACK, UOS_EVENT_FIN_ACK, 1500) || uos_nfd_close(4)) {
        return 34;
    }
    uos_puts("PASS: numbered TCP connect, alias I/O, EOF and half-close.\n");
    return 0;
}
static int tcp_server(void)
{
    static const char request[] = "ouros-server-check";
    char data[32];
    if (uos_nfd_tcp_listen(7100) != 3 || !ready(3, UOS_EVENT_READ, UOS_EVENT_READ, 2500) ||
        uos_nfd_tcp_accept(3) != 4 || uos_nfd_close(3)) {
        return 35;
    }
    int64_t n = uos_nfd_read(4, data, sizeof(data));
    if (n != sizeof(request) - 1 || uos_nfd_write(4, data, (size_t)n) != n ||
        !ready(4, UOS_EVENT_READ, UOS_EVENT_READ, 1500) || uos_nfd_read(4, data, sizeof(data)) ||
        uos_nfd_tcp_shutdown_write(4) || !ready(4, UOS_EVENT_FIN_ACK, UOS_EVENT_FIN_ACK, 1500) || uos_nfd_close(4)) {
        return 36;
    }
    uos_puts("PASS: numbered TCP listen, poll, accept and connection teardown.\n");
    return 0;
}
static bool match(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool bytes_equal(const unsigned char *left, const unsigned char *right, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (left[i] != right[i]) { return false; }
    }
    return true;
}
static int boot_reads(void)
{
    static const char path[] = "/boot/FORKCHK.ELF";
    int64_t token = uos_open(path, UOS_READ);
    int64_t fd = uos_nfd_open(path, UOS_READ), address = uos_alloc_pages(2);
    if (token <= 0 || fd < 3 || address <= 0) { return 37; }
    uint64_t handle = (uint64_t)token;
    unsigned char *split = (void *)(uintptr_t)(address + 4094);
    unsigned char sample[16], expected[16], boundary[16];
    if (uos_pread(handle, boundary, sizeof(boundary), 507) != sizeof(boundary)) { return 38; }
    for (unsigned i = 0; i < 24; ++i) {
        unsigned offset = i * sizeof(expected);
        struct uos_file_info stat;
        if (uos_pread(handle, expected, sizeof(expected), offset) != sizeof(expected) ||
            uos_pread(handle, split, sizeof(boundary), 507) != sizeof(boundary) ||
            !bytes_equal(split, boundary, sizeof(boundary)) ||
            uos_read(handle, split, sizeof(expected)) != sizeof(expected) ||
            !bytes_equal(split, expected, sizeof(expected)) ||
            uos_nfd_read((unsigned)fd, split, sizeof(expected)) != sizeof(expected) ||
            !bytes_equal(split, expected, sizeof(expected)) || uos_stdin(sample, sizeof(sample)) != sizeof(sample) ||
            !bytes_equal(sample, expected, sizeof(sample)) || uos_fstat(handle, &stat) ||
            stat.offset != offset + sizeof(expected) || uos_sleep_ms(75)) {
            return 39;
        }
    }
    if (uos_pread(handle, 0, 1, 0) != UOS_EFAULT || uos_pread(handle, sample, sizeof(sample), UINT64_MAX) != 0 ||
        uos_close(handle) || uos_nfd_close((unsigned)fd) || uos_free_pages((void *)(uintptr_t)address)) {
        return 40;
    }
    uos_puts("PASS: warm boot reads, descriptor cursors and cross-page buffers.\n");
    return 0;
}
static int ramfs_io(const char *path)
{
    int64_t token = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (token < 0 || uos_write_file((uint64_t)token, "abcd", 4) != 4) { return 41; }
    int64_t alias = uos_fd_dup((uint64_t)token, 0, 0);
    if (alias < 0) { return 42; }
    char data[4];
    for (unsigned i = 0; i < 16; ++i) {
        if (uos_seek((uint64_t)alias, 0, 0) || uos_write_file((uint64_t)token, "AB", 2) != 2 ||
            uos_pwrite((uint64_t)alias, "CD", 2, 2) != 2 || uos_read((uint64_t)token, data, 2) != 2 ||
            !bytes_equal((const unsigned char *)data, (const unsigned char *)"CD", 2) ||
            uos_pread((uint64_t)alias, data, sizeof(data), 0) != sizeof(data) ||
            !bytes_equal((const unsigned char *)data, (const unsigned char *)"ABCD", 4) || uos_sleep_ms(10)) {
            return 43;
        }
    }
    if (uos_close((uint64_t)alias) || uos_close((uint64_t)token)) { return 44; }
    uos_puts("PASS: RAMFS writes, positioned reads and shared descriptor cursors.\n");
    return 0;
}
int app_main(void)
{
    if (uos_argc() == 1) { return files(); }
    char mode[16];
    if (uos_arg(1, mode, sizeof(mode)) <= 0) { return 25; }
    if (match(mode, "post")) { return after_exec(); }
    if (match(mode, "limited")) { return limited(); }
    if (match(mode, "produce")) { return produce(); }
    if (match(mode, "consume")) { return consume(); }
    if (match(mode, "tty")) { return tty(); }
    if (match(mode, "timer")) { return timer(); }
    if (match(mode, "timer-exec")) { return timer_exec(); }
    if (match(mode, "udp")) { return udp(); }
    if (match(mode, "tcp")) { return tcp(); }
    if (match(mode, "tcp-server")) { return tcp_server(); }
    bool worker_boot = match(mode, "boot-worker"), worker_ram = match(mode, "ram-worker");
    if (worker_boot || worker_ram) {
        struct uos_cpu_schedule schedule;
        if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule)) { return 45; }
        unsigned workers = schedule.online & schedule.cpuset & ~1u;
        if (!workers || uos_sched_control(UOS_SCHED_AFFINITY, 0, workers)) { return 45; }
    }
    if (worker_boot || match(mode, "bootio")) { return boot_reads(); }
    if (worker_ram || match(mode, "ramio")) {
        char path[64];
        return uos_arg(2, path, sizeof(path)) > 0 ? ramfs_io(path) : 41;
    }
    uos_puts(program);
    return 26;
}
