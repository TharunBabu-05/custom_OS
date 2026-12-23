#include "user.h"

static int check_udp_wire(void)
{
    static const char payload[] = "x86_64-udp-datagram";
    struct uos_udp_peer peer = {.ipv4 = {192, 0, 2, 1}, .port = 4040};
    int64_t sock = uos_udp_open(&peer);
    if (sock < 0) { return 1; }
    if (uos_udp_send((uint64_t)sock, payload, sizeof(payload)) != (int64_t)sizeof(payload)) { return 1; }
    int64_t ev = uos_socket_wait(UOS_EVENT_UDP, (uint64_t)sock, UOS_EVENT_READ, 5000);
    if (ev <= 0 || !(ev & UOS_EVENT_READ)) { return 1; }
    struct uos_socket_info info;
    if (uos_socket_info(UOS_EVENT_UDP, (uint64_t)sock, &info) || info.state != UOS_SOCKET_DATAGRAM ||
        info.rx_bytes != sizeof(payload)) {
        return 1;
    }
    char received[sizeof(payload)];
    int64_t n = uos_udp_recv((uint64_t)sock, received, sizeof(received), 0);
    if (n != (int64_t)sizeof(payload)) { return 1; }
    for (unsigned i = 0; i < sizeof(payload); ++i) {
        if (received[i] != payload[i]) { return 1; }
    }
    return uos_udp_close((uint64_t)sock) ? 1 : 0;
}

static int tcp_write_all(uint64_t sock, const unsigned char *buf, size_t len, int64_t limit)
{
    size_t sent = 0;
    while (sent < len) {
        int64_t now = uos_time_ms();
        if (now >= limit) { return 1; }
        int64_t ev = uos_socket_wait(UOS_EVENT_TCP, sock, UOS_EVENT_WRITE, (unsigned)(limit - now));
        if (ev <= 0 || !(ev & UOS_EVENT_WRITE)) { return 1; }
        size_t chunk = len - sent;
        if (chunk > UOS_TCP_MAX_BYTES) { chunk = UOS_TCP_MAX_BYTES; }
        int64_t n = uos_tcp_write(sock, buf + sent, chunk);
        if (n == UOS_EAGAIN) { continue; }
        if (n <= 0) { return 1; }
        sent += (size_t)n;
    }
    return 0;
}

static int tcp_read_exact(uint64_t sock, unsigned char *buf, size_t len, int64_t limit)
{
    size_t got = 0;
    while (got < len) {
        int64_t now = uos_time_ms();
        if (now >= limit) { return 1; }
        int64_t ev = uos_socket_wait(UOS_EVENT_TCP, sock, UOS_EVENT_READ, (unsigned)(limit - now));
        if (ev <= 0 || !(ev & UOS_EVENT_READ)) { return 1; }
        size_t chunk = len - got;
        if (chunk > UOS_TCP_MAX_BYTES) { chunk = UOS_TCP_MAX_BYTES; }
        int64_t n = uos_tcp_read(sock, buf + got, chunk);
        if (n == UOS_EAGAIN) { continue; }
        if (n <= 0) { return 1; }
        got += (size_t)n;
    }
    return 0;
}

static int check_tcp_wire(void)
{
    struct uos_tcp_peer peer = {.ipv4 = {192, 0, 2, 1}, .port = 4041};
    int64_t h = uos_tcp_open(&peer);
    if (h < 0) { return 1; }
    int64_t limit = uos_time_ms() + 10000;
    int64_t ev = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)h, UOS_EVENT_WRITE, 5000);
    if (ev <= 0 || !(ev & UOS_EVENT_WRITE) || uos_tcp_status((uint64_t)h) != 0) { return 1; }

    unsigned char tx[2048], rx[2048];
    for (unsigned i = 0; i < sizeof(tx); ++i) { tx[i] = (unsigned char)((i * 17 + 5) & 0xff); }
    if (tcp_write_all((uint64_t)h, tx, sizeof(tx), limit)) { return 1; }
    if (tcp_read_exact((uint64_t)h, rx, sizeof(rx), limit)) { return 1; }
    for (unsigned i = 0; i < sizeof(tx); ++i) {
        if (tx[i] != rx[i]) { return 1; }
    }

    if (uos_tcp_shutdown_write((uint64_t)h) || uos_tcp_write((uint64_t)h, "x", 1) != UOS_EPIPE) { return 1; }
    ev = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)h, UOS_EVENT_FIN_ACK, 5000);
    if (ev <= 0 || !(ev & UOS_EVENT_FIN_ACK)) { return 1; }

    static const char trailer_expected[] = "x86-fin-ok";
    unsigned char trailer[sizeof(trailer_expected) - 1];
    if (tcp_read_exact((uint64_t)h, trailer, sizeof(trailer), limit)) { return 1; }
    for (unsigned i = 0; i < sizeof(trailer); ++i) {
        if (trailer[i] != trailer_expected[i]) { return 1; }
    }
    ev = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)h, UOS_EVENT_READ, 5000);
    if (ev <= 0 || uos_tcp_read((uint64_t)h, trailer, 1) != 0) { return 1; }
    if (uos_tcp_close((uint64_t)h)) { return 1; }

    struct uos_net_stats stats;
    if (uos_net_stats(&stats) || !stats.udp.datagrams_tx || !stats.udp.datagrams_rx || stats.tcp.segments_tx < 4 ||
        !stats.tcp.fin_acked) {
        return 1;
    }
    return 0;
}

static int check_tcp_loopback(void)
{
    int64_t listener = uos_tcp_listen(4042);
    if (listener < 0) { return 1; }
    int64_t pid = uos_fork();
    if (pid < 0) { return 1; }
    if (!pid) {
        struct uos_tcp_peer loop = {.ipv4 = {127, 0, 0, 1}, .port = 4042};
        int64_t client = uos_tcp_open(&loop);
        if (client < 0) { return 2; }
        int64_t limit = uos_time_ms() + 5000;
        int64_t ev = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)client, UOS_EVENT_WRITE, 5000);
        if (ev <= 0 || !(ev & UOS_EVENT_WRITE)) { return 3; }
        static const unsigned char msg[] = "loop-ping";
        if (tcp_write_all((uint64_t)client, msg, sizeof(msg), limit)) { return 4; }
        unsigned char reply[10];
        if (tcp_read_exact((uint64_t)client, reply, sizeof(reply), limit)) { return 5; }
        static const char expected[] = "loop-pong";
        for (unsigned i = 0; i < sizeof(reply); ++i) {
            if (reply[i] != (unsigned char)expected[i]) { return 6; }
        }
        return uos_tcp_close((uint64_t)client) ? 7 : 0;
    }
    int64_t limit = uos_time_ms() + 5000;
    int64_t ev = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)listener, UOS_EVENT_READ, 5000);
    if (ev <= 0 || !(ev & UOS_EVENT_READ)) { return 1; }
    int64_t conn = uos_tcp_accept((uint64_t)listener);
    if (conn < 0) { return 1; }
    unsigned char buf[10];
    if (tcp_read_exact((uint64_t)conn, buf, sizeof(buf), limit)) { return 1; }
    static const char ping[] = "loop-ping", pong[] = "loop-pong";
    for (unsigned i = 0; i < sizeof(buf); ++i) {
        if (buf[i] != (unsigned char)ping[i]) { return 1; }
    }
    if (tcp_write_all((uint64_t)conn, (const unsigned char *)pong, sizeof(pong), limit)) { return 1; }
    if (uos_wait((uint64_t)pid) != 0) { return 1; }
    if (uos_tcp_close((uint64_t)conn) || uos_tcp_close((uint64_t)listener)) { return 1; }
    return 0;
}

int app_main(void)
{
    if (check_udp_wire() || check_tcp_wire() || check_tcp_loopback()) { return 1; }
    uos_puts("PASS: x86_64 EL0 UDP and TCP sockets verified.\n");
    return 0;
}
