#include "tcp_io.h"
#include "user.h"

static int check_mtu(void)
{
    static const struct uos_ipv6_peer peer = {{0xfe, 0x80, [15] = 1}, 7042, 7043};
    unsigned char bytes[1400] = {0x5a};
    int64_t socket = uos_ipv6_socket(UOS_IPV6_UDP_OPEN, &peer);
    if (socket < 0) { return 8; }
    uint64_t token = (uint64_t)socket;
    if (uos_udp_send(token, bytes, sizeof(bytes)) != sizeof(bytes) ||
        uos_udp_recv(token, bytes, sizeof(bytes), 3000) != UOS_EMSGSIZE ||
        uos_udp_send(token, bytes, 1233) != UOS_EMSGSIZE || uos_udp_send(token, bytes, 1232) != 1232) {
        return 9;
    }
    if (uos_udp_recv(token, bytes, sizeof(bytes), 3000) != 1 || bytes[0] != 'y' || uos_udp_close(token)) { return 10; }
    uos_puts("PASS: IPv6 UDP path MTU error and bounded retry.\n");
    struct uos_ipv6_peer tcp_peer = peer;
    tcp_peer.local_port = 0;
    socket = uos_ipv6_socket(UOS_IPV6_TCP_OPEN, &tcp_peer);
    if (socket < 0) { return 11; }
    token = (uint64_t)socket;
    int64_t deadline = uos_time_ms() + 3000;
    if (tcp_wait_connected(token, deadline) || tcp_write_all(token, bytes, 512, deadline) ||
        tcp_read_exact(token, bytes, 1, deadline) || bytes[0] != 'z' || uos_tcp_close(token)) {
        return 12;
    }
    uos_puts("PASS: IPv6 TCP transferred on the 1280-byte path.\n");
    return 0;
}

int app_main(void)
{
    char port[8], mode[8];
    if (uos_argc() == 2 && uos_arg(1, mode, sizeof(mode)) == 4 && mode[0] == 'p' && mode[1] == 'm' && mode[2] == 't' &&
        mode[3] == 'u') {
        return check_mtu();
    }
    if (uos_argc() != 3 || uos_arg(1, port, sizeof(port)) <= 0 || uos_arg(2, mode, sizeof(mode)) <= 0) { return 2; }
    struct uos_tcp_peer peer = {.ipv4 = {10, 0, 2, 2}};
    unsigned number = 0;
    for (unsigned i = 0; port[i]; ++i) {
        if (port[i] < '0' || port[i] > '9') { return 2; }
        number = number * 10 + (unsigned)(port[i] - '0');
        if (number > 65535) { return 2; }
    }
    peer.port = (uint16_t)number;
    int64_t socket = uos_tcp_open(&peer), deadline = uos_time_ms() + 8000;
    if (socket < 0 || tcp_wait_connected((uint64_t)socket, deadline)) { return 3; }
    if (tcp_write_all((uint64_t)socket, mode, 1, deadline)) { return 4; }
    char data;
    int64_t received = tcp_read_exact((uint64_t)socket, &data, 1, mode[0] == 's' ? uos_time_ms() + 1500 : deadline);
    if (uos_tcp_close((uint64_t)socket)) { return 5; }
    if (mode[0] == 'd') { return received == UOS_ENETDOWN ? 0 : 6; }
    if (mode[0] == 's') { return received == UOS_ETIMEDOUT ? 0 : 13; }
    return !received && data == mode[0] ? 0 : 7;
}
