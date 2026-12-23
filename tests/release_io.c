#include "libc.h"
#include "user.h"

enum { BLOCK_BYTES = 512, WRITE_COUNT = 24, READ_COUNT = 64, DISPATCH_COUNT = 8, TCP_COUNT = 64 };
static unsigned char source[BLOCK_BYTES], target[BLOCK_BYTES];

static void report(const char *name, unsigned count, unsigned bytes, int64_t start)
{ printf("ACCEPTBENCH %s %u %u %llu\n", name, count, bytes, (unsigned long long)(uos_time_us() - start)); }

static bool socket_ready(int64_t fd, unsigned events)
{
    struct uos_poll_fd row = {.fd = (int)fd, .events = events};
    return uos_poll(&row, 1, 2000) == 1 && (row.revents & events);
}

static bool tcp_loopback(void)
{
    const struct uos_tcp_peer peer = {.ipv4 = {127, 0, 0, 1}, .port = 7158};
    int64_t listener = uos_nfd_tcp_listen(peer.port);
    int64_t client = uos_nfd_tcp_open(&peer);
    if (listener < 0 || client < 0 || !socket_ready(listener, UOS_EVENT_READ)) { return false; }
    int64_t server = uos_nfd_tcp_accept((unsigned)listener);
    if (server < 0 || !socket_ready(client, UOS_EVENT_WRITE)) { return false; }
    int64_t start = uos_time_us();
    for (unsigned i = 0; i < TCP_COUNT; ++i) {
        if (!socket_ready(client, UOS_EVENT_WRITE) ||
            uos_nfd_write((unsigned)client, source, BLOCK_BYTES) != BLOCK_BYTES) {
            return false;
        }
        for (unsigned offset = 0; offset < BLOCK_BYTES;) {
            if (!socket_ready(server, UOS_EVENT_READ)) { return false; }
            int64_t received = uos_nfd_read((unsigned)server, target + offset, BLOCK_BYTES - offset);
            if (received <= 0 || received > BLOCK_BYTES - offset) { return false; }
            offset += (unsigned)received;
        }
        if (memcmp(source, target, BLOCK_BYTES)) { return false; }
    }
    report("tcp-loopback", TCP_COUNT, TCP_COUNT * BLOCK_BYTES, start);
    return true;
}

int app_main(void)
{
    const char *path = "/data/bench-temp";
    for (unsigned i = 0; i < BLOCK_BYTES; ++i) { source[i] = (unsigned char)(i * 11u + 7u); }
    if (uos_replace(path, source, BLOCK_BYTES) != BLOCK_BYTES) { return 1; }
#if defined(__aarch64__)
    int64_t writer = uos_open(path, UOS_READ | UOS_WRITE);
    if (writer < 0) { return 2; }
    int64_t start = uos_time_us();
    for (unsigned i = 0; i < WRITE_COUNT; ++i) {
        if (uos_pwrite((uint64_t)writer, source, 16, i * 16) != 16) { return 3; }
    }
    if (uos_sync()) { return 4; }
    report("v7-positioned-write", WRITE_COUNT, WRITE_COUNT * 16, start);
    if (uos_close((uint64_t)writer) || uos_replace(path, source, BLOCK_BYTES) != BLOCK_BYTES) { return 5; }
#else
    int64_t start = uos_time_us();
    for (unsigned i = 0; i < WRITE_COUNT; ++i) {
        if (uos_replace(path, source, BLOCK_BYTES) != BLOCK_BYTES) { return 6; }
    }
    if (uos_sync()) { return 7; }
    report("v7-whole-file-write", WRITE_COUNT, WRITE_COUNT * BLOCK_BYTES, start);
#endif
    start = uos_time_us();
    for (unsigned i = 0; i < READ_COUNT; ++i) {
        int64_t reader = uos_open(path, UOS_READ);
        if (reader < 0 || uos_read((uint64_t)reader, target, BLOCK_BYTES) != BLOCK_BYTES ||
            memcmp(source, target, BLOCK_BYTES) || uos_close((uint64_t)reader)) {
            return 8;
        }
    }
    report("v7-read", READ_COUNT, READ_COUNT * BLOCK_BYTES, start);
    start = uos_time_us();
    for (unsigned i = 0; i < DISPATCH_COUNT; ++i) {
        int64_t child = uos_fork();
        if (!child) { return 42; }
        if (child < 0 || uos_wait((uint64_t)child) != 42) { return 9; }
    }
    report("scheduler-child-roundtrip", DISPATCH_COUNT, 0, start);
    return tcp_loopback() ? 0 : 10;
}
