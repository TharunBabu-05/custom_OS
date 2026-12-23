#include "sntp.h"
#include "app_args.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "network_session.h"
#include "network_worker.h"
#include "rng200.h"
#include "trust_time.h"
#include "udp.h"

bool sntp_command(const char *line)
{
    const char *verb = "ntpdate";
    while (*verb && *verb == *line) {
        ++verb;
        ++line;
    }
    if (*verb || (*line && *line != ' ')) { return false; }
    struct uos_udp_peer peer = {.port = 123};
    struct app_args args;
    unsigned port = 123;
    if (!app_args_parse(line, &args) || !args.count || args.count > 2 || !network_parse_ipv4(args.bytes, peer.ipv4) ||
        (args.count == 2 && (!app_args_uint(args.bytes + args.offset[1], 65535, &port) || !port))) {
        console_write("Usage: ntpdate IPv4 [PORT] (use a trusted local time server)\n");
        return true;
    }
    peer.port = (uint16_t)port;
    uint64_t hz = timer_frequency();
    if (!hz || !network_worker_active()) {
        console_write("SNTP requires an active network session.\n");
        return true;
    }
    unsigned char nonce[8], packet[SNTP_PACKET_BYTES];
    if (platform_random_bytes(nonce, sizeof(nonce)) != BLOCK_OK || !sntp_request(packet, nonce)) {
        crypto_wipe(nonce, sizeof(nonce));
        console_write("SNTP requires entropy.\n");
        return true;
    }
    const uint64_t owner = 1;
    int64_t socket = udp_open(owner, &peer);
    uint64_t start = timer_ticks(), now = (start / hz) * 1000 + (start % hz) * 1000 / hz, value = 0;
    bool ok = false;
    if (socket > 0 && udp_send(owner, (uint64_t)socket, packet, sizeof(packet), now) == sizeof(packet)) {
        do {
            network_worker_service();
            int64_t bytes = udp_recv(owner, (uint64_t)socket, packet, sizeof(packet));
            if (bytes >= 0 && sntp_reply(packet, (size_t)bytes, nonce, &value)) {
                ok = true;
                break;
            }
            if (bytes < 0 && bytes != UOS_EAGAIN && bytes != UOS_EMSGSIZE) { break; }
        } while (timer_ticks() - start < 5 * hz && console_getc() != 3);
    }
    if (socket > 0) { (void)udp_close(owner, (uint64_t)socket); }
    crypto_wipe(packet, sizeof(packet));
    crypto_wipe(nonce, sizeof(nonce));
    if (!ok) {
        console_write("SNTP reply unavailable or rejected.\n");
    } else if (system_utc_set_network(value)) {
        console_write("SNTP UTC synchronized.\n");
    }
    return true;
}
