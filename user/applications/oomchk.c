#include "user.h"

enum { PAGE = 4096, MIB = 1024 * 1024 };

static volatile unsigned char *populate(unsigned bytes)
{
    int64_t address = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (address <= 0) { return 0; }
    volatile unsigned char *data = (void *)(uintptr_t)address;
    for (unsigned offset = 0; offset < bytes; offset += PAGE) { data[offset] = (unsigned char)(offset / PAGE + 17); }
    return data;
}

static bool intact(volatile unsigned char *data, unsigned bytes)
{
    for (unsigned offset = 0; offset < bytes; offset += PAGE) {
        if (data[offset] != (unsigned char)(offset / PAGE + 17)) { return false; }
    }
    return true;
}

static int fail(const char *reason)
{
    uos_puts("FAIL: OOMCHK ");
    uos_puts(reason);
    uos_puts("\n");
    return 1;
}

static void put_field(const char *name, uint64_t value)
{
    char digits[21];
    unsigned at = sizeof(digits) - 1;
    digits[at] = 0;
    do {
        digits[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    uos_puts(name);
    uos_puts(digits + at);
}

struct swap_check {
    volatile unsigned char *data;
    unsigned bytes;
};

static int swap_peer(void *argument)
{
    struct swap_check *test = argument;
    for (unsigned offset = PAGE; offset < test->bytes; offset += 2 * PAGE) {
        if (test->data[offset] != (unsigned char)(offset / PAGE + 17)) { return 1; }
        if (offset % (128 * PAGE) == PAGE) { (void)uos_sleep_ms(1); }
    }
    return 0;
}

static int oom_peer(void *argument)
{
    volatile unsigned *marker = argument;
    for (unsigned i = 0; i < 8; ++i) {
        if (*marker != 12345) { return 1; }
        (void)uos_sleep_ms(2);
    }
    return 0;
}

static int swap_roundtrip(bool pause, bool threaded)
{
    const unsigned limit = 56 * MIB, block = (unsigned)UOS_HUGE_PAGE_SIZE;
    unsigned flags = UOS_MAP_ANON | UOS_MAP_PRIVATE, rw = UOS_READ | UOS_WRITE;
    int64_t reserve = uos_mmap(0, block, rw, flags | UOS_MAP_HUGETLB, 0, 0);
    /* Counting evictions by free pages needs one page per touch, so this
     * mapping opts out of transparent 2 MiB blocks. */
    int64_t mapping = uos_mmap(0, limit, rw, flags | UOS_MAP_NOHUGE, 0, 0);
    if (reserve <= 0 || mapping <= 0) { return fail("swap setup"); }
    *(volatile unsigned char *)(uintptr_t)reserve = 1;
    volatile unsigned char *data = (void *)(uintptr_t)mapping;
    struct uos_system_stats before, after;
    if (uos_system_stats(&before)) { return fail("initial swap statistics"); }
    unsigned kept = 0, evictions = 0;
    while (kept < limit && evictions < 68) {
        data[kept] = (unsigned char)(kept / PAGE + 17);
        kept += PAGE;
        if (uos_system_stats(&after)) { return fail("swap statistics"); }
        if (after.free_pages >= before.free_pages) { ++evictions; }
        before = after;
    }
    if (evictions != 68 || uos_munmap((void *)(uintptr_t)reserve, block)) { return fail("swap pressure or reserve"); }
    if (pause) {
        uos_puts("Swap test waiting with live evictions.\n");
        for (unsigned i = 0; i < 5; ++i) { (void)uos_sleep_ms(1000); }
    }
    struct swap_check test = {data, kept};
    int64_t peer = threaded ? uos_thread_create(swap_peer, &test, 0) : 0;
    if ((threaded && peer <= 0) || !intact(data, kept) || (peer > 0 && uos_thread_join((uint64_t)peer)) ||
        uos_munmap((void *)(uintptr_t)mapping, limit)) {
        return fail("swap page-in or release");
    }
    uos_puts("PASS: memory pressure paged anonymous data out and back in byte-for-byte.\n");
    if (threaded) { uos_puts("PASS: shared VM thread recovered swapped pages.\n"); }
    return 0;
}

static int hold(uint64_t parent, unsigned bytes)
{
    if (uos_open("/boot/HELLO.ELF", UOS_READ) <= 0 || uos_timer_open() <= 0 || !populate(bytes)) {
        return fail("holder setup");
    }
    struct uos_message message = {.peer = parent, .bytes = 1, .data = {'R'}};
    if (uos_ipc_send(&message, 5000) < 0) { return fail("holder ready"); }
    /* The parent may take more than one IPC timeout to fault in its pages. */
    int64_t received;
    do {
        received = uos_ipc_recv(parent, &message, UOS_WAIT_MAX_MS);
    } while (received == UOS_ETIMEDOUT);
    if (received < 0) { return fail("holder IPC"); }
    return message.bytes == 1 && message.data[0] == 'Q' ? 0 : fail("holder reply");
}

/* oomchk pressurefd: a memory-pressure descriptor becomes readable while
 * this process fills memory, before anything is stopped (task 536). */
static int pressure_notice(void)
{
    int64_t fd = uos_nfd_pressure_open();
    if (fd < 0) { return fail("pressure descriptor open"); }
    struct uos_pressure_notice notice;
    if (uos_nfd_read((unsigned)fd, &notice, sizeof(notice)) != UOS_EAGAIN) { return fail("idle pressure notice"); }
    int64_t base = uos_mmap(0, 40 * MIB, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (base <= 0) { return fail("pressure mapping"); }
    volatile unsigned char *data = (void *)(uintptr_t)base;
    for (unsigned at = 0; at < 40 * MIB; at += PAGE) {
        data[at] = (unsigned char)(at / PAGE + 1);
        if (at % (64 * PAGE)) { continue; }
        struct uos_poll_fd event = {.fd = (int32_t)fd, .events = UOS_EVENT_READ};
        if (uos_poll(&event, 1, 0) == 1 && (event.revents & UOS_EVENT_READ)) {
            /* A read reports either new reclaim or OOM events (the sequence
             * moved) or free memory below the low watermark. The second can
             * come before the first background reclaim run, which waits
             * for the next scheduler tick, so the sequence may still be 0. */
            int64_t read = uos_nfd_read((unsigned)fd, &notice, sizeof(notice));
            bool pressure = notice.sequence || notice.free_pages < notice.low_pages;
            if (read != (int64_t)sizeof(notice) || !pressure || !notice.low_pages ||
                notice.min_pages >= notice.low_pages) {
                put_field("oomchk: read=", read < 0 ? (uint64_t)-read : (uint64_t)read);
                put_field(read < 0 ? " (negative) sequence=" : " sequence=", notice.sequence);
                put_field(" free=", notice.free_pages);
                put_field(" min=", notice.min_pages);
                put_field(" low=", notice.low_pages);
                put_field(" reclaim_runs=", notice.reclaim_runs);
                uos_puts("\n");
                return fail("pressure notice contents");
            }
            (void)uos_munmap((void *)(uintptr_t)base, 40 * MIB);
            (void)uos_nfd_close((unsigned)fd);
            uos_puts("PASS: memory-pressure descriptor reported pressure before any stop.\n");
            return 0;
        }
    }
    return fail("no pressure notice while filling memory");
}

int app_main(void)
{
    if (uos_argc() == 2) {
        char mode[16];
        int64_t length = uos_arg(1, mode, sizeof(mode));
        if (length > 0 && mode[0] == 'p') { return pressure_notice(); }
        if (length > 0 && mode[0] == 's') {
            return swap_roundtrip(length > 4 && mode[4] == 'w', length > 4 && mode[4] == 't');
        }
        (void)populate(54 * MIB);
        return fail("expected physical exhaustion");
    }
    uint64_t self = (uint64_t)uos_getpid();
    int64_t large = uos_fork();
    if (large < 0) { return fail("large fork"); }
    if (!large) { return hold(self, 14 * MIB); }
    struct uos_message message;
    if (uos_ipc_recv((uint64_t)large, &message, 10000) < 0 || message.data[0] != 'R') { return fail("large ready"); }
    int64_t small = uos_fork();
    if (small < 0) { return fail("small fork"); }
    if (!small) { return hold(self, 128 * 1024); }
    if (uos_ipc_recv((uint64_t)small, &message, 10000) < 0 || message.data[0] != 'R') { return fail("small ready"); }

    unsigned marker = 12345;
    int64_t peer = uos_thread_create(oom_peer, &marker, 0);
    if (peer <= 0) { return fail("pressure thread"); }
    const unsigned bytes = 36 * MIB;
    int64_t mapping = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (mapping <= 0) { return fail("requester mapping"); }
    volatile unsigned char *data = (void *)(uintptr_t)mapping;
    struct uos_child_info child;
    unsigned touched = 0;
    do {
        data[touched] = (unsigned char)(touched / PAGE + 17);
        touched += PAGE;
        if (uos_child_poll((uint64_t)large, &child)) { return fail("large child query"); }
        /* Once OOM reaps the large child, further allocations test a second
         * exhaustion and can legitimately kill the smaller child. */
    } while (!child.finished && touched < bytes);
    if (!child.finished || !intact(data, touched)) { return fail("requester did not recover under pressure"); }
    struct uos_fault_info stop;
    if (uos_child_fault((uint64_t)large, &stop) || stop.reason != UOS_STOP_OOM || stop.code != 137 || stop.esr ||
        uos_wait((uint64_t)large) != 137) {
        return fail("victim status");
    }
    if (uos_child_poll((uint64_t)small, &child) || child.finished) { return fail("small child did not survive"); }
    message = (struct uos_message){.peer = (uint64_t)small, .bytes = 1, .data = {'Q'}};
    if (uos_ipc_send(&message, 5000) < 0 || uos_wait((uint64_t)small) || uos_thread_join((uint64_t)peer) ||
        uos_munmap((void *)data, bytes)) {
        return fail("recovery cleanup");
    }
    uos_puts("PASS: physical pressure reaped the largest child, retried the fault and preserved the smaller child.\n");
    return 0;
}
