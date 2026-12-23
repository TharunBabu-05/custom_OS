#include "user.h"

/* Run as the last stage of a pipeline starting with a 'p' byte. */
int app_main(void)
{
    char mode[16];
    bool supplied = uos_arg(1, mode, sizeof(mode)) > 0;
    if (supplied && mode[0] == 'r') {
        int listener = (int)uos_nfd_tcp_listen(7143);
        if (listener < 0 || uos_nfd_close((unsigned)listener)) { return 24; }
        uos_puts("PASS: descriptor listener reclaimed after cancellation.\n");
        return 0;
    }
    if (supplied && mode[0] == 'p') {
#if defined(__x86_64__)
        struct uos_cpu_schedule schedule;
        if (uos_call4(UOS_SYS_SCHED_CONTROL, UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule, 0) || !(schedule.online & 2) ||
            uos_call4(UOS_SYS_SCHED_CONTROL, UOS_SCHED_AFFINITY, 0, 2, 0)) {
            return 23;
        }
#endif
        if (uos_write("p", 1) != 1) { return 14; }
        int64_t until = uos_time_ms() + 400;
        for (unsigned i = 0; i < 6; ++i) {
            if (uos_replace("/data/poll-io", "disk", 4) != 4 || uos_sync()) { return 20; }
            (void)uos_yield();
        }
        while (uos_time_ms() < until) { (void)uos_yield(); }
        if (uos_nfd_close(1)) { return 21; }
        return 0;
    }
    if (supplied && mode[0] == 'c') {
        int listener = (int)uos_nfd_tcp_listen(7143);
        struct uos_poll_fd row = {.fd = listener, .events = UOS_EVENT_READ};
        if (listener < 0 || uos_poll(&row, 1, 0) != 0) { return 18; }
        uos_puts("PASS: poll armed on an idle listener.\n");
        int64_t result = uos_poll(&row, 1, 10000);
        return result == UOS_EINTR ? 124 : 19;
    }
    const struct uos_tcp_peer loopback = {.ipv4 = {127, 0, 0, 1}, .port = 7142};
    int listener = (int)uos_nfd_tcp_listen(loopback.port);
    int client = (int)uos_nfd_tcp_open(&loopback);
    if (listener < 0 || client < 0) { return 1; }
    struct uos_poll_fd row = {.fd = listener, .events = UOS_EVENT_READ};
    if (uos_poll(&row, 1, 1500) != 1 || !(row.revents & UOS_EVENT_READ)) { return 2; }
    int server = (int)uos_nfd_tcp_accept((unsigned)listener);
    row = (struct uos_poll_fd){.fd = client, .events = UOS_EVENT_WRITE};
    if (server < 0 || uos_poll(&row, 1, 1500) != 1 || !(row.revents & UOS_EVENT_WRITE) ||
        uos_nfd_write((unsigned)client, "s", 1) != 1) {
        return 3;
    }

    int file = (int)uos_nfd_open("/boot/MIXPOLL.ELF", UOS_READ);
    if (file < 0) { return 22; }
    struct uos_poll_fd mixed[] = {
        {.fd = 0, .events = UOS_EVENT_READ},
        {.fd = server, .events = UOS_EVENT_READ},
        {.fd = file, .events = UOS_EVENT_READ}};
    struct uos_poll_fd duplicate[] = {
        {.fd = server, .events = UOS_EVENT_READ}, {.fd = server, .events = UOS_EVENT_READ}};
    if (uos_poll(duplicate, 2, 1500) != 2 || !(duplicate[0].revents & UOS_EVENT_READ) ||
        duplicate[0].revents != duplicate[1].revents) {
        return 11;
    }
    unsigned seen = 0;
    for (unsigned attempt = 0; attempt < 8 && seen != 7; ++attempt) {
        if (uos_poll(mixed, 3, 1500) <= 0) { return 4; }
        for (unsigned i = 0; i < 3; ++i) {
            if (mixed[i].fd < 0 || !(mixed[i].revents & UOS_EVENT_READ)) { continue; }
            char byte;
            if (uos_nfd_read((unsigned)mixed[i].fd, &byte, 1) != 1 || byte != "ps\177"[i]) { return 5; }
            mixed[i].fd = -1;
            seen |= 1u << i;
        }
        if (mixed[0].fd >= 0 && (mixed[0].revents & UOS_EVENT_ERROR)) { return 6; }
        if (mixed[1].fd >= 0 && (mixed[1].revents & (UOS_EVENT_HANGUP | UOS_EVENT_ERROR))) { return 6; }
    }
    if (seen != 7 || uos_nfd_close((unsigned)file)) { return 6; }
    uos_puts("PASS: descriptor mixed-file-pipe-socket and duplicate rows.\n");
    row = (struct uos_poll_fd){.fd = server, .events = UOS_EVENT_READ};
    int64_t started = uos_time_ms();
    if (uos_poll(&row, 1, 40) != 0 || row.revents || uos_time_ms() - started < 30) { return 7; }
    struct uos_event event = {.source = UOS_EVENT_FD, .object = (unsigned)server, .events = UOS_EVENT_READ};
    started = uos_time_ms();
    if (uos_event_wait(&event, 1, 40) != 0 || event.revents || uos_time_ms() - started < 30) { return 25; }
    if (uos_nfd_tcp_shutdown_write((unsigned)client) || uos_poll(&row, 1, 1500) != 1 ||
        !(row.revents & (UOS_EVENT_READ | UOS_EVENT_HANGUP))) {
        return 12;
    }
    char eof;
    if (uos_nfd_read((unsigned)server, &eof, 1) != 0) { return 13; }
    uos_puts("PASS: descriptor timeout and TCP half-close.\n");
    if (uos_nfd_close((unsigned)server) || uos_poll(&row, 1, 0) != 1 ||
        !(row.revents & (UOS_EVENT_ERROR | UOS_EVENT_HANGUP))) {
        return 8;
    }
    int replacement = (int)uos_nfd_tcp_accept((unsigned)listener);
    if (replacement != UOS_EAGAIN || uos_nfd_close((unsigned)client) || uos_nfd_close((unsigned)listener)) { return 9; }
    int reused = (int)uos_nfd_tcp_listen(loopback.port + 1);
    row = (struct uos_poll_fd){.fd = reused, .events = UOS_EVENT_READ};
    if (reused != listener || uos_poll(&row, 1, 15) != 0 || row.revents || uos_nfd_close((unsigned)reused)) {
        return 10;
    }
    uos_puts("PASS: descriptor close and clean slot reuse.\n");
    row = (struct uos_poll_fd){.fd = 0, .events = UOS_EVENT_READ};
    for (unsigned i = 0; i < 3; ++i) {
        if (uos_poll(&row, 1, 1500) != 1) { return 15; }
        char byte;
        int64_t bytes = uos_nfd_read(0, &byte, 1);
        if (!bytes) {
            if (!(row.revents & UOS_EVENT_HANGUP)) { return 16; }
            break;
        }
        if (bytes != 1 || byte != '\n' || i == 2) { return 17; }
    }
    uos_puts("PASS: descriptor pipe EOF after writer teardown.\n");
    return 0;
}
