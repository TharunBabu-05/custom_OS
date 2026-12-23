/* Emulator-only peer for the actual EL0 socket ABI and worker scheduler. */
#include <string.h>
#include "network_worker.h"
#include "process.h"
#include "cpu.h"
#include "udp.h"
#include "tcp.h"
#include "user_timers.h"

static const unsigned char local_mac[] = {2, 0, 0, 0, 0, 1}, peer_mac[] = {2, 0, 0, 0, 0, 2};
static const unsigned char local_ip[] = {192, 0, 2, 1}, mask[] = {255, 255, 255, 0};
struct udp_test_peer {
    unsigned char frame[UDP_FRAME_MAX];
    size_t bytes;
    unsigned probes;
    bool lost;
};
static void reply_arp(unsigned char *p, const unsigned char *mac, const unsigned char *ip, const unsigned char *target)
{
    const unsigned char arp[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 2};
    memset(p, 0, 60);
    memcpy(p, mac, 6);
    memcpy(p + 6, peer_mac, 6);
    memcpy(p + 12, arp, sizeof(arp));
    memcpy(p + 22, peer_mac, 6);
    memcpy(p + 28, target, 4);
    memcpy(p + 32, mac, 6);
    memcpy(p + 38, ip, 4);
}

static enum block_result echo_tx(void *context, const struct udp_packet *packet)
{
    struct udp_test_peer *peer = context;
    if (!packet->peer_mac) {
        reply_arp(peer->frame, packet->local_mac, packet->local_ip, packet->peer_ip);
        peer->bytes = 60;
    } else if (packet->peer_port == 32002) {
        peer->lost = true;
    } else {
        unsigned char mismatch[16];
        const void *payload = packet->payload;
        if (packet->peer_port == 32003 || packet->peer_port == 32004) {
            if (packet->bytes != sizeof(mismatch)) { return BLOCK_IO; }
            ++peer->probes;
            if (packet->peer_port == 32004 || peer->probes == 1) { return BLOCK_OK; }
            if (peer->probes == 2) {
                memcpy(mismatch, payload, sizeof(mismatch));
                mismatch[15] ^= 1;
                payload = mismatch;
            }
        }
        const struct udp_packet reply = {peer_mac,          packet->peer_ip,    packet->local_mac, packet->local_ip,
                                         packet->peer_port, packet->local_port, payload,           packet->bytes};
        if (!udp_encode(&reply, peer->frame, sizeof(peer->frame), &peer->bytes)) { return BLOCK_IO; }
    }
    return BLOCK_OK;
}
static void test_link(void *context)
{
    struct udp_test_peer *peer = context;
    if (!udp_link_up(local_mac, local_ip, mask)) { return; }
    while (!peer->lost && network_worker_pause()) {
        uint64_t now = timer_ticks() * 1000 / timer_frequency();
        if (peer->bytes) {
            udp_receive(peer->frame, peer->bytes, now);
            peer->bytes = 0;
        }
        if (udp_service(echo_tx, peer, now) != BLOCK_OK) { break; }
    }
    udp_link_down();
}
static bool test_app(const char *command, bool loss, int status, unsigned probes)
{
    struct udp_test_peer peer = {0};
    struct app_args args;
    if (!app_args_parse(command, &args) || !network_worker_start(test_link, &peer)) { return false; }
    bool ok = process_terminal(&args, probes ? 8 : 4) == status && peer.lost == loss && peer.probes == probes &&
        !udp_open_count();
    return network_worker_stop() && ok;
}
bool udp_worker_test(void)
{
    return test_app("/boot/UDPCHK.ELF model", false, 0, 0) && test_app("/boot/UDPCHK.ELF loss", true, 0, 0) &&
        test_app("/boot/UDPCHK.ELF waitloss", true, 0, 0) &&
        test_app("/boot/UDPCHK.ELF probe 192.0.2.2 32003 3", false, 0, 5) &&
        test_app("/boot/UDPCHK.ELF probe 192.0.2.2 32004 1", false, 1, 3);
}

struct tcp_test_peer {
    unsigned char frame[TCP_FRAME_MAX];
    size_t bytes;
    uint64_t now, reply_at, first_data, last_data;
    unsigned delay_ms;
    uint32_t seq, expect;
    unsigned target, echoed, syns;
    bool fin, client_first;
};
static enum block_result tcp_echo_tx(void *context, const struct tcp_packet *p)
{
    struct tcp_test_peer *peer = context;
    /* One reply frame at a time: further segments wait, as on a busy NIC. */
    if (peer->bytes) { return BLOCK_NOT_READY; }
    if (!tcp_packet_pending(p)) { return BLOCK_IO; }
    if (!p->peer_mac) {
        reply_arp(peer->frame, p->local_mac, p->local_ip, p->peer_ip);
        peer->bytes = 60;
        return BLOCK_OK;
    }
    struct tcp_packet reply = {
        .local_mac = peer_mac,
        .local_ip = p->peer_ip,
        .peer_mac = p->local_mac,
        .peer_ip = p->local_ip,
        .local_port = p->peer_port,
        .peer_port = p->local_port,
        .window = 1024,
        .flags = TCP_ACK,
        .seq = peer->seq,
        .ack = peer->expect};
    if (p->flags & TCP_SYN) {
        if (++peer->syns == 1) { return BLOCK_OK; } /* Lose the first SYN. */
        if (peer->syns != 2) { return BLOCK_IO; }
        reply.seq = 1000;
        reply.ack = peer->expect = p->seq + 1;
        peer->seq = 1001;
        reply.flags |= TCP_SYN;
    } else if (p->bytes) {
        if (p->seq != peer->expect || p->ack != peer->seq || peer->fin) { return BLOCK_IO; }
        if (!peer->echoed) { peer->first_data = peer->now; }
        peer->last_data = peer->now;
        peer->reply_at = peer->now + peer->delay_ms;
        peer->expect += (uint32_t)p->bytes;
        peer->seq += (uint32_t)p->bytes;
        peer->echoed += (unsigned)p->bytes;
        reply.ack = peer->expect;
        reply.payload = p->payload;
        reply.bytes = p->bytes;
        reply.flags |= TCP_PSH;
        if (peer->echoed == peer->target && !peer->client_first) {
            reply.flags |= TCP_FIN;
            ++peer->seq;
            peer->fin = true;
        }
    } else if (p->flags & TCP_FIN) {
        if (peer->echoed != peer->target || p->seq != peer->expect || p->ack != peer->seq) { return BLOCK_IO; }
        reply.ack = ++peer->expect;
        if (peer->client_first) {
            static const char trailer[] = "ouros-fin-ok";
            reply.payload = trailer;
            reply.bytes = sizeof(trailer) - 1;
            reply.flags |= TCP_PSH | TCP_FIN;
            peer->seq += (uint32_t)reply.bytes + 1;
            peer->fin = true;
        } else if (!peer->fin) {
            return BLOCK_IO;
        }
    } else {
        return BLOCK_OK;
    }
    return tcp_encode(&reply, peer->frame, sizeof(peer->frame), &peer->bytes) ? BLOCK_OK : BLOCK_IO;
}
static void tcp_test_link(void *context)
{
    struct tcp_test_peer *peer = context;
    const unsigned char secret[32] = {3};
    if (!tcp_link_up(local_mac, local_ip, mask, secret)) { return; }
    while (network_worker_pause()) {
        peer->now = timer_ticks() * 1000 / timer_frequency();
        if (peer->bytes) {
            if (peer->now < peer->reply_at) { continue; }
            tcp_receive(peer->frame, peer->bytes);
            peer->bytes = 0;
            peer->reply_at = 0;
        }
        if (tcp_service(tcp_echo_tx, peer, peer->now) != BLOCK_OK) { break; }
    }
    tcp_link_down();
}

struct test_uplink {
    enum net_link_id interface;
    const uint8_t *mac, *ip, *gateway;
    struct tcp_test_peer tcp;
    struct udp_test_peer udp;
    bool ready;
};

static enum block_result uplink_tcp(void *context, const struct tcp_packet *p)
{
    struct test_uplink *link = context;
    if (!net_equal(p->local_ip, link->ip, 4) || (!p->peer_mac && !net_equal(p->peer_ip, link->gateway, 4))) {
        return BLOCK_IO;
    }
    return tcp_echo_tx(&link->tcp, p);
}

static void test_uplink_entry(void *context)
{
    struct test_uplink *link = context;
    const uint8_t secret[32] = {7};
    enum net_link_id id = link->interface;
    bool tcp = tcp_link_up_on(id, link->mac, link->ip, mask, secret);
    bool udp = udp_link_up_on(id, link->mac, link->ip, mask);
    link->ready = tcp && udp && tcp_set_gateway_on(id, link->gateway) && udp_set_gateway_on(id, link->gateway);
    while (link->ready && network_worker_pause()) {
        uint64_t now = timer_ticks() * 1000 / timer_frequency();
        link->tcp.now = now;
        if (link->tcp.bytes) {
            tcp_receive_on(id, link->tcp.frame, link->tcp.bytes);
            link->tcp.bytes = 0;
        }
        if (link->udp.bytes) {
            udp_receive_on(id, link->udp.frame, link->udp.bytes, now);
            link->udp.bytes = 0;
        }
        if (tcp_service_on(id, uplink_tcp, link, now) != BLOCK_OK ||
            udp_service_on(id, echo_tx, &link->udp, now) != BLOCK_OK) {
            break;
        }
    }
    link->ready = false;
    if (udp) { udp_link_down_on(id); }
    if (tcp) { tcp_link_down_on(id); }
}

static bool test_uplink_connect(enum net_link_id expected, const struct uos_tcp_peer *peer, int64_t *handle)
{
    enum net_link_id observed;
    if (!tcp_route4(peer->ipv4, &observed, NULL, NULL) || observed != expected) { return false; }
    uint64_t hz = timer_frequency(), start = timer_ticks();
    *handle = tcp_open(1, peer, start * 1000 / hz);
    if (*handle <= 0) { return false; }
    int64_t status;
    do {
        network_worker_service();
        status = tcp_status(1, (uint64_t)*handle);
    } while (status == UOS_EAGAIN && timer_ticks() - start < 3 * hz);
    return status == 0;
}

bool network_uplink_test(void)
{
    static const uint8_t wifi_mac[6] = {2, 0, 0, 0, 1, 1}, wifi_ip[4] = {198, 51, 100, 2},
                         wifi_gateway[4] = {198, 51, 100, 1};
    static const uint8_t wired_gateway[4] = {192, 0, 2, 2};
    const struct uos_tcp_peer peer = {.ipv4 = {203, 0, 113, 5}, .port = 4041};
    const struct uos_udp_peer datagram = {.ipv4 = {203, 0, 113, 5}, .port = 32001};
    struct test_uplink wired = {
        .interface = NET_LINK_PRIMARY, .mac = local_mac, .ip = local_ip, .gateway = wired_gateway};
    struct test_uplink wifi = {.interface = NET_LINK_WIFI, .mac = wifi_mac, .ip = wifi_ip, .gateway = wifi_gateway};
    if (network_worker_active()) { return false; }
    int64_t first = 0, fallback = 0, restored = 0;
    bool ok = network_worker_start_on(NETWORK_WORKER_DEFAULT, test_uplink_entry, &wifi) && wifi.ready &&
        network_worker_start_on(NETWORK_WORKER_WIRED, test_uplink_entry, &wired) && wired.ready &&
        test_uplink_connect(NET_LINK_PRIMARY, &peer, &first) && wired.tcp.syns == 2 && !wifi.tcp.syns;
    int64_t udp = udp_open(1, &datagram);
    ok = ok && udp > 0 && network_worker_stop_on(NETWORK_WORKER_WIRED) && wifi.ready &&
        tcp_status(1, (uint64_t)first) == UOS_ENETDOWN && udp_send(1, (uint64_t)udp, "x", 1, 0) == UOS_ENETDOWN &&
        test_uplink_connect(NET_LINK_WIFI, &peer, &fallback) && wifi.tcp.syns == 2;
    memset(&wired.tcp, 0, sizeof(wired.tcp));
    ok = ok && network_worker_start_on(NETWORK_WORKER_WIRED, test_uplink_entry, &wired) && wired.ready &&
        test_uplink_connect(NET_LINK_PRIMARY, &peer, &restored) && wired.tcp.syns == 2 &&
        tcp_status(1, (uint64_t)fallback) == 0;
    bool stopped = network_worker_stop();
    return ok && stopped && !network_worker_active() && !tcp_open_count() && !udp_open_count();
}

static bool test_tcp_app(const char *command, unsigned bytes, bool client_first)
{
    struct tcp_test_peer peer = {.target = bytes, .client_first = client_first};
    struct app_args args;
    if (!app_args_parse(command, &args) || !network_worker_start(tcp_test_link, &peer)) { return false; }
    bool ok =
        process_terminal(&args, 8) == 0 && peer.fin && peer.echoed == bytes && peer.syns == 2 && !tcp_open_count();
    return network_worker_stop() && ok;
}
/* Server mode: the peer connects to TCPSRV.ELF, sends a line in the
 * handshake ACK, expects the same bytes back, then closes first. */
static const unsigned char remote_ip[] = {192, 0, 2, 2};
static const char server_line[] = "ouros-server-check";
enum { SERVER_PORT = 7100, CLIENT_PORT = 40100 };
struct tcp_server_peer {
    unsigned char frame[TCP_FRAME_MAX];
    size_t bytes;
    uint64_t now, next_syn;
    uint32_t seq, expect;
    unsigned echoed, syn_acks;
    bool connected, fin_sent, fin_acked, mismatch;
    uint16_t client_port;
};
static bool server_frame(struct tcp_server_peer *peer, unsigned flags, const void *data, size_t n)
{
    const struct tcp_packet packet = {
        .local_mac = peer_mac,
        .local_ip = remote_ip,
        .peer_mac = local_mac,
        .peer_ip = local_ip,
        .seq = peer->seq,
        .ack = peer->expect,
        .local_port = peer->client_port,
        .peer_port = SERVER_PORT,
        .window = 1024,
        .flags = flags,
        .payload = data,
        .bytes = n};
    return tcp_encode(&packet, peer->frame, sizeof(peer->frame), &peer->bytes);
}
static enum block_result server_tx(void *context, const struct tcp_packet *p)
{
    struct tcp_server_peer *peer = context;
    if (peer->bytes) { return BLOCK_NOT_READY; }
    if (!tcp_packet_pending(p) || p->local_port != SERVER_PORT) { return BLOCK_IO; }
    /* Late ACKs from an earlier, finished connection: a real client drops them. */
    if (p->peer_port != peer->client_port) { return BLOCK_OK; }
    if (p->flags == (TCP_SYN | TCP_ACK)) {
        if (p->ack != 1001) { return BLOCK_IO; }
        ++peer->syn_acks;
        peer->connected = true;
        peer->seq = 1001;
        peer->expect = p->seq + 1;
        /* Handshake ACK carrying the request line. */
        if (!server_frame(peer, TCP_ACK | TCP_PSH, server_line, sizeof(server_line) - 1)) { return BLOCK_IO; }
        peer->seq += (uint32_t)(sizeof(server_line) - 1);
        return BLOCK_OK;
    }
    if (p->bytes) {
        if (p->seq != peer->expect || peer->echoed + p->bytes > sizeof(server_line) - 1) { return BLOCK_IO; }
        const unsigned char *got = p->payload;
        for (size_t i = 0; i < p->bytes; ++i) {
            if (got[i] != (unsigned char)server_line[peer->echoed + i]) { peer->mismatch = true; }
        }
        peer->echoed += (unsigned)p->bytes;
        peer->expect += (uint32_t)p->bytes;
        unsigned flags = TCP_ACK;
        if (peer->echoed == sizeof(server_line) - 1 && !peer->fin_sent) {
            flags |= TCP_FIN;
            peer->fin_sent = true;
        }
        if (!server_frame(peer, flags, NULL, 0)) { return BLOCK_IO; }
        if (flags & TCP_FIN) { ++peer->seq; }
        return BLOCK_OK;
    }
    if (p->flags & TCP_FIN) {
        if (!peer->fin_sent || p->seq != peer->expect) { return BLOCK_IO; }
        ++peer->expect;
        peer->fin_acked = true;
        return server_frame(peer, TCP_ACK, NULL, 0) ? BLOCK_OK : BLOCK_IO;
    }
    return BLOCK_OK;
}
static void tcp_server_link(void *context)
{
    struct tcp_server_peer *peer = context;
    const unsigned char secret[32] = {5};
    if (!tcp_link_up(local_mac, local_ip, mask, secret)) { return; }
    while (network_worker_pause()) {
        peer->now = timer_ticks() * 1000 / timer_frequency();
        if (peer->bytes) {
            tcp_receive(peer->frame, peer->bytes);
            peer->bytes = 0;
        }
        /* Keep offering SYNs until the listener answers. */
        if (!peer->connected && peer->now >= peer->next_syn) {
            peer->seq = 1000;
            peer->expect = 0;
            if (server_frame(peer, TCP_SYN, NULL, 0)) { tcp_receive(peer->frame, peer->bytes); }
            peer->bytes = 0;
            peer->next_syn = peer->now + 200;
        }
        if (tcp_service(server_tx, peer, peer->now) != BLOCK_OK) { break; }
    }
    tcp_link_down();
}
static bool test_tcp_server(const char *command, unsigned rounds)
{
    struct tcp_server_peer peer = {.client_port = CLIENT_PORT};
    struct app_args args;
    if (!app_args_parse(command, &args) || !network_worker_start(tcp_server_link, &peer)) { return false; }
    bool ok = true;
    /* Exceed the four connection slots with sequential peer-first closes.
     * Each client uses a fresh source port, like Windows. The worker only
     * runs inside process_terminal, so resetting the peer here is safe. */
    for (unsigned round = 0; round < rounds && ok; ++round) {
        peer = (struct tcp_server_peer){.client_port = (uint16_t)(CLIENT_PORT + round)};
        ok = process_terminal(&args, 8) == 0 && peer.connected && peer.echoed == sizeof(server_line) - 1 &&
            !peer.mismatch && peer.fin_acked && !tcp_open_count();
    }
    return network_worker_stop() && ok;
}
bool tcp_worker_test(void)
{
    return test_tcp_server("/boot/TCPSRV.ELF 7100 6", 6) && test_tcp_app("/boot/TCPCHK.ELF model", 5, false) &&
        test_tcp_app("/boot/TCPCHK.ELF 192.0.2.2 34002", 16384, false) &&
        test_tcp_app("/boot/TLSECHO.ELF transport-check", 700, false) &&
        test_tcp_app("/boot/TCPCHK.ELF 192.0.2.2 34004 half", 16384, true);
}
bool numbered_socket_test(void)
{
    return test_app("/boot/FDNUM.ELF udp", false, 0, 0) && test_tcp_app("/boot/FDNUM.ELF tcp", 5, false) &&
        test_tcp_server("/boot/FDNUM.ELF tcp-server", 1) && !user_timers_count();
}

bool tcp_worker_slow_test(void)
{
    struct tcp_test_peer peer = {.target = 16384, .client_first = true, .delay_ms = 350};
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF", &args) || !network_worker_start(tcp_test_link, &peer)) { return false; }
    bool ok = process_terminal(&args, 35) == 0 && peer.fin && peer.echoed == peer.target &&
        peer.last_data - peer.first_data > 10000 && !tcp_open_count();
    return network_worker_stop() && ok;
}
