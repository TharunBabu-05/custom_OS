#include "tcp_io.h"
#include "sha256.h"
#include "ipv6.h"

enum { ECHO_BYTES = 16384, ECHO_TIMEOUT_MS = 24000, ECHO_STEP_MS = 5000, CONNECT_MS = 8000 };

static int64_t step_deadline(int64_t limit, unsigned step_ms)
{
    int64_t deadline = uos_time_ms() + step_ms;
    return deadline < limit ? deadline : limit;
}

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static unsigned number(const char **text, unsigned limit)
{
    const char *p = *text;
    unsigned n = 0;
    if (*p < '0' || *p > '9') { return limit + 1; }
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p++ - '0');
        if (n > (limit - digit) / 10) { return limit + 1; }
        n = n * 10 + digit;
    }
    *text = p;
    return n;
}
static int parse_ip(const char *p, uint8_t ip[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned n = number(&p, 255);
        if (n > 255 || *p != (i == 3 ? 0 : '.')) { return 0; }
        ip[i] = (uint8_t)n;
        ++p;
    }
    return 1;
}
static int error(int64_t result)
{
    if (result == UOS_ENETDOWN) {
        uos_puts("TCP requires an active TCP network session.\n");
    } else if (result == UOS_EHOSTUNREACH) {
        uos_puts("TCP peer did not answer ARP or is off-subnet.\n");
    } else if (result == UOS_ECONNRESET) {
        uos_puts("TCP peer refused or reset the connection.\n");
    } else if (result == UOS_ETIMEDOUT) {
        uos_puts("TCP operation timed out.\n");
    } else if (result == UOS_EINTR) {
        uos_puts("TCP operation interrupted.\n");
    } else {
        uos_puts("TCP file echo failed.\n");
    }
    return 1;
}

static int hold_for_link_loss(const struct uos_tcp_peer *peer)
{
    int64_t handle = uos_tcp_open(peer);
    if (handle <= 0) { return error(handle); }
    int64_t result = tcp_wait_connected((uint64_t)handle, uos_time_ms() + CONNECT_MS);
    if (result) {
        (void)uos_tcp_close((uint64_t)handle);
        return error(result);
    }
    uos_puts("TCP connected. Disconnect the wired link now.\n");
    int64_t deadline = uos_time_ms() + 60000;
    while (!result && uos_time_ms() < deadline) {
        result = uos_sleep_ms(100);
        if (!result) { result = uos_tcp_status((uint64_t)handle); }
    }
    (void)uos_tcp_close((uint64_t)handle);
    if (result != UOS_ENETDOWN) { return error(result ? result : UOS_ETIMEDOUT); }
    uos_puts("PASS: established TCP socket reported network down after link loss.\n");
    return 0;
}
static int64_t finish_send(uint64_t socket)
{
    int64_t result = uos_tcp_shutdown_write(socket);
    if (result) { return result; }
    if (uos_tcp_write(socket, "x", 1) != UOS_EPIPE ||
        uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_WRITE, 0) != UOS_EVENT_WRITE_CLOSED) {
        return UOS_ERROR;
    }
    return 0;
}

static int64_t receive_after_finish(uint64_t socket, int64_t limit)
{
    static const char expected[] = "ouros-fin-ok";
    char trailer[sizeof(expected) - 1];
    int64_t left = limit - uos_time_ms();
    if (left <= 0) { return UOS_ETIMEDOUT; }
    unsigned wait = left < ECHO_STEP_MS ? (unsigned)left : ECHO_STEP_MS;
    int64_t result = uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_FIN_ACK, wait);
    if (result < 0) { return result; }
    if (!result) { return UOS_ETIMEDOUT; }
    if (result != UOS_EVENT_FIN_ACK) {
        int64_t status = uos_tcp_status(socket);
        return status ? status : UOS_ERROR;
    }
    struct uos_socket_info info;
    if (uos_socket_info(UOS_EVENT_TCP, socket, &info) || info.version != UOS_SOCKET_INFO_VERSION ||
        info.state != UOS_SOCKET_ESTABLISHED || info.tx_bytes || info.error ||
        (info.ready & (UOS_EVENT_FIN_ACK | UOS_EVENT_WRITE_CLOSED)) != (UOS_EVENT_FIN_ACK | UOS_EVENT_WRITE_CLOSED)) {
        return UOS_ERROR;
    }
    result = tcp_read_exact(socket, trailer, sizeof(trailer), step_deadline(limit, ECHO_STEP_MS));
    if (result) { return result; }
    for (size_t i = 0; i < sizeof(trailer); ++i) {
        if (trailer[i] != expected[i]) { return UOS_ERROR; }
    }
    return 0;
}

static int64_t echo_file(uint64_t socket, uint64_t file, bool half_close, bool echo_close, int64_t limit)
{
    struct sha256 hash;
    sha256_init(&hash);
    unsigned char part[UOS_TCP_MAX_BYTES], reply[UOS_TCP_MAX_BYTES], digest[32];
    for (unsigned total = 0; total < ECHO_BYTES;) {
        int64_t n = uos_read(file, part, sizeof(part));
        if (n <= 0 || (uint64_t)n > ECHO_BYTES - total) { return UOS_ERROR; }
        int64_t result = tcp_write_all(socket, part, (size_t)n, step_deadline(limit, ECHO_STEP_MS));
        if (result) { return result; }
        if (half_close && total + (size_t)n == ECHO_BYTES) {
            result = finish_send(socket);
            if (result) { return result; }
        }
        result = tcp_read_exact(socket, reply, (size_t)n, step_deadline(limit, ECHO_STEP_MS));
        if (result) { return result; }
        for (size_t i = 0; i < (size_t)n; ++i) {
            if (reply[i] != part[i]) { return UOS_ERROR; }
        }
        sha256_update(&hash, reply, (size_t)n);
        total += (unsigned)n;
    }
    if (half_close) {
        int64_t result = receive_after_finish(socket, limit);
        if (result) { return result; }
    }
    if (echo_close) {
        int64_t result = finish_send(socket);
        if (result) { return result; }
    }
    int64_t end = tcp_read_until(socket, reply, 1, step_deadline(limit, ECHO_STEP_MS));
    if (end) { return end < 0 ? end : UOS_ERROR; }
    sha256_final(&hash, digest);
    const char *digits = "0123456789abcdef";
    char hex[65];
    for (unsigned i = 0; i < 32; ++i) {
        hex[2 * i] = digits[digest[i] >> 4];
        hex[2 * i + 1] = digits[digest[i] & 15];
    }
    hex[64] = '\n';
    uos_puts("PASS: TCP echoed 16384 bytes. SHA-256 ");
    uos_write(hex, sizeof(hex));
    if (half_close) {
        uos_puts("PASS: TCP write half-close acknowledged and final reply received before EOF.\n");
        uos_puts("PASS: owned TCP socket snapshot confirmed FIN acknowledgment and drained send queue.\n");
    }
    return 0;
}
static int model(void)
{
    static const struct uos_tcp_peer p = {{192, 0, 2, 2}, 34001, 0};
    if (uos_tcp_open((const void *)(uintptr_t)1) != UOS_EFAULT) { return 10; }
    int64_t h = uos_tcp_open(&p);
    if (h <= 0) { return 11; }
    uint64_t socket = (uint64_t)h;
    if (tcp_wait_connected(socket, uos_time_ms()) != UOS_ETIMEDOUT ||
        tcp_wait_connected(socket, uos_time_ms() + 4000)) {
        return 12;
    }
    if (uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_READ | UOS_EVENT_WRITE, 0) != UOS_EVENT_WRITE) { return 17; }
    if (uos_tcp_read(socket, (void *)(uintptr_t)&p, 1) != UOS_EFAULT ||
        uos_tcp_write(socket, (void *)(uintptr_t)1, 1) != UOS_EFAULT) {
        return 13;
    }
    unsigned char data[] = {1, 0, 2, 3, 4}, reply[5];
    int64_t deadline = uos_time_ms() + 40;
    if (tcp_read_until(socket, reply, 1, deadline) != UOS_ETIMEDOUT || uos_time_ms() < deadline) { return 18; }
    /* The 4 KiB send queue accepts the write and still reports room for a
     * full-size write; oversized writes are refused before any copy. */
    if (uos_tcp_write(socket, data, sizeof(data)) != sizeof(data) ||
        uos_tcp_write(socket, data, UOS_TCP_MAX_BYTES + 1) != UOS_EMSGSIZE ||
        uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_WRITE, 0) != UOS_EVENT_WRITE) {
        return 14;
    }
    for (size_t at = 0; at < sizeof(reply);) {
        int64_t n = tcp_read_until(socket, reply + at, 1, uos_time_ms() + 4000);
        if (n != 1 || reply[at] != data[at]) { return 15; }
        ++at;
    }
    if (uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_READ, 1000) != UOS_EVENT_READ ||
        tcp_read_exact(socket, reply, 1, uos_time_ms() + 1000) != UOS_EOF || uos_tcp_close(socket) ||
        uos_tcp_status(socket) != UOS_EBADF ||
        uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_READ, 0) != UOS_EVENT_HANGUP) {
        return 16;
    }
    uos_puts("PASS: EL0 TCP connect, checked buffers, ordered stream, EOF and close.\n");
    uos_puts("PASS: TCP runtime rejects expired deadlines and reports short EOF.\n");
    return 0;
}
static int64_t scale_watch(uint64_t set, unsigned source, uint64_t object, unsigned cookie)
{
    struct uos_event_set_ctl ctl = {
        .op = UOS_ESET_ADD,
        .flags = UOS_ESET_ONESHOT,
        .cookie = cookie,
        .event = {.object = object, .source = source, .events = UOS_EVENT_READ}};
    return uos_call(UOS_SYS_EVENT_WAIT, UOS_ESET_CTL, set, (uintptr_t)&ctl, UOS_EVENT_SET, 0, 0);
}

static int scale_server(unsigned external)
{
    enum { CONNECTIONS = 256, TIMERS = 64, ENTRIES = CONNECTIONS + TIMERS };
    static uint64_t sockets[CONNECTIONS], clients[CONNECTIONS], timers[TIMERS];
    static struct uos_event_ready events[ENTRIES];
    static bool seen[ENTRIES];
    int64_t listener = uos_tcp_listen(7000),
            set = uos_call(UOS_SYS_EVENT_WAIT, UOS_ESET_CREATE, 0, 0, UOS_EVENT_SET, 0, 0);
    if (listener <= 0 || set <= 0) { return 30; }
    uos_puts("TCP scale: listening\n");
    for (unsigned i = 0; i < CONNECTIONS; ++i) {
        if (i >= external) {
            static const struct uos_tcp_peer peer = {{127, 0, 0, 1}, 7000, 0};
            int64_t client = uos_tcp_open(&peer);
            if (client <= 0 || tcp_wait_connected((uint64_t)client, uos_time_ms() + 10000)) { return 42; }
            clients[i] = (uint64_t)client;
        }
        if (uos_socket_wait(UOS_EVENT_TCP, (uint64_t)listener, UOS_EVENT_READ, UOS_WAIT_MAX_MS) != UOS_EVENT_READ) {
            return 31;
        }
        int64_t socket = uos_tcp_accept((uint64_t)listener);
        if (socket <= 0 || scale_watch((uint64_t)set, UOS_EVENT_TCP, (uint64_t)socket, i) ||
            (i < external && tcp_write_all((uint64_t)socket, "A", 1, uos_time_ms() + 10000))) {
            return 32;
        }
        sockets[i] = (uint64_t)socket;
    }
    if (uos_tcp_close((uint64_t)listener)) { return 33; }
    for (unsigned i = 0; i < TIMERS; ++i) {
        int64_t timer = uos_timer_open();
        if (timer <= 0 || scale_watch((uint64_t)set, UOS_EVENT_TIMER, (uint64_t)timer, CONNECTIONS + i) ||
            uos_timer_arm((uint64_t)timer, 20 + i, 0)) {
            return 34;
        }
        timers[i] = (uint64_t)timer;
    }
    uos_puts("TCP scale: 320 entries registered\n");
    int64_t deadline = uos_time_ms() + 30000;
    for (unsigned i = external; i < CONNECTIONS; ++i) {
        char value = (char)i;
        if (tcp_write_all(clients[i], &value, 1, deadline)) { return 43; }
    }
    unsigned completed = 0;
    while (completed < ENTRIES && uos_time_ms() < deadline) {
        int64_t count =
            uos_call(UOS_SYS_EVENT_WAIT, UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)events, UOS_EVENT_SET, ENTRIES, 1000);
        if (count < 0) { return 35; }
        for (int64_t i = 0; i < count; ++i) {
            uint64_t cookie = events[i].cookie;
            if (cookie >= ENTRIES || seen[cookie] || events[i].revents != UOS_EVENT_READ) { return 36; }
            seen[cookie] = true;
            if (cookie < CONNECTIONS) {
                char data;
                if (events[i].source != UOS_EVENT_TCP || uos_tcp_read(sockets[cookie], &data, 1) != 1 ||
                    (unsigned char)data != cookie || tcp_write_all(sockets[cookie], &data, 1, deadline)) {
                    return 37;
                }
            } else {
                uint64_t pending;
                if (events[i].source != UOS_EVENT_TIMER || uos_timer_read(timers[cookie - CONNECTIONS], &pending) ||
                    pending != 1 || uos_timer_close(timers[cookie - CONNECTIONS])) {
                    return 38;
                }
            }
            ++completed;
        }
    }
    if (completed != ENTRIES) { return 39; }
    for (unsigned i = external; i < CONNECTIONS; ++i) {
        unsigned char value;
        if (tcp_read_exact(clients[i], &value, 1, deadline) || value != i || uos_tcp_close(clients[i])) { return 44; }
    }
    for (unsigned i = 0; i < CONNECTIONS; ++i) {
        if (uos_tcp_close(sockets[i])) { return 40; }
    }
    if (uos_call(UOS_SYS_EVENT_WAIT, UOS_ESET_CLOSE, (uint64_t)set, 0, UOS_EVENT_SET, 0, 0)) { return 41; }
    uos_puts("PASS: TCP scale 256 connections and 64 timers in one event set.\n");
    return 0;
}

int app_main(void)
{
    char address[48], port[8], mode[8];
    int64_t argc = uos_argc();
    if (argc >= 2 && uos_arg(1, address, sizeof(address)) > 0 && argc == 2 && same(address, "model")) {
        return model();
    }
    if (argc == 2 && same(address, "scale")) { return scale_server(32); }
    if (argc == 2 && same(address, "scale-wire")) { return scale_server(256); }
    struct uos_tcp_peer peer = {0};
    struct uos_ipv6_peer peer6 = {0};
    bool v6 = argc >= 2 && uos_arg(1, address, sizeof(address)) > 0 && ipv6_parse(address, peer6.address);
    bool has_mode = argc == 4 && uos_arg(3, mode, sizeof(mode)) > 0;
    bool half_close = has_mode && same(mode, "half"), echo_close = has_mode && same(mode, "echo");
    bool hold = has_mode && !v6 && same(mode, "hold");
    if ((argc != 3 && !half_close && !echo_close && !hold) ||
        (!v6 && (uos_arg(1, address, sizeof(address)) <= 0 || !parse_ip(address, peer.ipv4))) ||
        uos_arg(2, port, sizeof(port)) <= 0) {
        uos_puts("Usage: TCPCHK <IPv4 or IPv6> <TCP port> [half|echo|hold]\n");
        return 2;
    }
    const char *p = port;
    unsigned value = number(&p, 65535);
    if (!value || value > 65535 || *p) { return error(UOS_ERROR); }
    peer.port = peer6.port = (uint16_t)value;
    if (hold) { return hold_for_link_loss(&peer); }
    struct uos_entry info;
    if (uos_stat("/boot/LARGE.BIN", &info) || info.bytes != ECHO_BYTES) {
        uos_puts("TCPCHK requires a 16 KiB /boot/LARGE.BIN.\n");
        return 2;
    }
    int64_t file = uos_open("/boot/LARGE.BIN", UOS_READ);
    if (file < 0) { return error(file); }
    int64_t h = v6 ? uos_ipv6_socket(UOS_IPV6_TCP_OPEN, &peer6) : uos_tcp_open(&peer), r = h;
    if (h > 0) {
        int64_t limit = uos_time_ms() + ECHO_TIMEOUT_MS;
        r = tcp_wait_connected((uint64_t)h, step_deadline(limit, CONNECT_MS));
        if (!r) { r = echo_file((uint64_t)h, (uint64_t)file, half_close, echo_close, limit); }
        (void)uos_tcp_close((uint64_t)h);
    }
    (void)uos_close((uint64_t)file);
    return r ? error(r) : 0;
}
