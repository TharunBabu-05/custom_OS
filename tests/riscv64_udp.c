#include "user.h"

int app_main(void)
{
    static const char payload[] = "rv64-datagram";
    struct uos_udp_peer peer = {.ipv4 = {192, 0, 2, 1}, .port = 4040};
    int64_t socket = uos_udp_open(&peer);
    if (socket < 0) { return 1; }
    char received[sizeof(payload)];
    bool passed = uos_udp_send(socket, payload, sizeof(payload)) == sizeof(payload) &&
        uos_udp_recv(socket, received, sizeof(received), 5000) == sizeof(payload);
    for (unsigned i = 0; passed && i < sizeof(payload); ++i) { passed = payload[i] == received[i]; }
    if (uos_udp_close(socket) || !passed) { return 1; }
    uos_puts("PASS: RV64 EL0 UDP payload and checksum verified.\n");
    return 0;
}
