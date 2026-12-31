#include "tcp.h"
#include "net_wire.h"
#include "host_assert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char local_mac[] = {2, 0, 0, 0, 0, 1}, remote_mac[] = {2, 0, 0, 0, 0, 2};
static const unsigned char local_ip[] = {192, 0, 2, 1}, remote_ip[] = {192, 0, 2, 2}, mask[] = {255, 255, 255, 0},
                           secret[32] = {7};
static const struct uos_tcp_peer ep = {{192, 0, 2, 2}, 4041, 0};
static unsigned sends;
static struct tcp_packet last;
static unsigned char sent[TCP_FRAME_MAX];
static uint16_t port;

static enum block_result tx(void *ctx, const struct tcp_packet *p)
{
    (void)ctx;
    size_t bytes;
    assert(tcp_packet_pending(p) && tcp_encode(p, sent, sizeof(sent), &bytes));
    last = *p;
    ++sends;
    port = p->local_port;
    if (p->peer_mac) {
        assert(
            !net_checksum(sent + 14, 20, 0) &&
            !net_transport_checksum(sent + 14, sent + 34, net_be16(sent + 16) - 20, 6));
    }
    return BLOCK_OK;
}
static void tick(uint64_t now) { assert(tcp_service(tx, NULL, now) == BLOCK_OK); }
static void arp(void)
{
    unsigned char p[60] = {0};
    const unsigned char header[] = {8, 6, 0, 1, 8, 0, 6, 4, 0, 2};
    memcpy(p, local_mac, 6);
    memcpy(p + 6, remote_mac, 6);
    memcpy(p + 12, header, sizeof(header));
    memcpy(p + 22, remote_mac, 6);
    memcpy(p + 28, remote_ip, 4);
    memcpy(p + 32, local_mac, 6);
    memcpy(p + 38, local_ip, 4);
    tcp_receive(p, sizeof(p));
}
static void
segment(unsigned flags, uint32_t seq, uint32_t ack, unsigned window, const char *data, size_t n, bool corrupt)
{
    unsigned char p[TCP_FRAME_MAX];
    size_t bytes;
    const struct tcp_packet packet = {
        .local_mac = remote_mac,
        .local_ip = remote_ip,
        .peer_mac = local_mac,
        .peer_ip = local_ip,
        .seq = seq,
        .ack = ack,
        .local_port = 4041,
        .peer_port = port,
        .window = (uint16_t)window,
        .flags = flags,
        .payload = data,
        .bytes = n};
    assert(tcp_encode(&packet, p, sizeof(p), &bytes));
    if (corrupt) { p[50] ^= 1; }
    tcp_receive(p, bytes);
}
static void negotiated_segment(struct tcp_packet packet)
{
    unsigned char wire[TCP_FRAME_MAX];
    size_t bytes;
    packet.local_mac = remote_mac;
    packet.local_ip = remote_ip;
    packet.peer_mac = local_mac;
    packet.peer_ip = local_ip;
    packet.local_port = 4041;
    packet.peer_port = port;
    assert(tcp_encode(&packet, wire, sizeof(wire), &bytes));
    tcp_receive(wire, bytes);
}

static void timestamp_negotiation(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t handle = tcp_open(1, &ep, 0);
    assert(handle > 0);
    tick(0);
    arp();
    tick(1);
    assert(last.timestamp && last.ts_value == 1 && last.ts_echo == 0);
    uint32_t local = last.seq + 1, peer = 5001;
    struct tcp_packet packet = {
        .flags = TCP_SYN | TCP_ACK,
        .seq = peer - 1,
        .ack = local,
        .window = 1024,
        .timestamp = true,
        .ts_value = UINT32_MAX - 1,
        .ts_echo = last.ts_value,
        .sack_permitted = true};
    negotiated_segment(packet);
    tick(2);
    assert(last.timestamp && last.ts_echo == UINT32_MAX - 1 && last.ts_value == 2);
    packet.flags = TCP_ACK | TCP_PSH;
    packet.seq = peer;
    packet.payload = "x";
    packet.bytes = 1;
    packet.ts_value = UINT32_MAX - 2;
    negotiated_segment(packet);
    char data;
    assert(tcp_read(1, handle, &data, 1) == UOS_EAGAIN);
    tick(3);
    assert(last.ack == peer && last.ts_echo == UINT32_MAX - 1);
    packet.timestamp = false;
    negotiated_segment(packet);
    assert(tcp_read(1, handle, &data, 1) == UOS_EAGAIN);
    packet.timestamp = true;
    packet.ts_value = 1; /* Serial-number wrap must not make a valid packet stale. */
    negotiated_segment(packet);
    assert(tcp_read(1, handle, &data, 1) == 1 && data == 'x');
    tick(4);
    assert(last.ack == peer + 1 && last.ts_echo == 1);
    for (unsigned i = 0; i < 4; ++i) {
        packet.seq = peer + 3 + 2 * i;
        packet.ts_value = 2 + i;
        negotiated_segment(packet);
    }
    tick(5);
    assert(last.timestamp && last.ts_echo == 1 && last.sack_count == 3);
    assert(last.sack[0].left == peer + 9);
    assert((sent[46] >> 4) == 14); /* Timestamp and three SACK blocks fit the maximum header. */
    /* Four SACK blocks plus a timestamp would exceed the 60-byte TCP header. */
    struct tcp_packet oversized = last;
    oversized.sack_count = 4;
    unsigned char wire[TCP_FRAME_MAX];
    size_t bytes;
    assert(!tcp_encode(&oversized, wire, sizeof(wire), &bytes));
    tcp_link_down();
    /* Passive peers negotiate the same option, and an ACK without it cannot
     * finish a timestamp-enabled handshake. */
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t listener = tcp_listen(1, 8080);
    assert(listener > 0);
    port = 8080;
    packet = (struct tcp_packet){.flags = TCP_SYN, .seq = 1000, .window = 1024, .timestamp = true, .ts_value = 90};
    negotiated_segment(packet);
    tick(6);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.timestamp && last.ts_echo == 90);
    packet.flags = TCP_ACK;
    packet.seq = 1001;
    packet.ack = last.seq + 1;
    packet.timestamp = false;
    negotiated_segment(packet);
    assert(tcp_accept(1, listener) == UOS_EAGAIN);
    packet.timestamp = true;
    packet.ts_value = 91;
    packet.ts_echo = last.ts_value;
    negotiated_segment(packet);
    assert(tcp_accept(1, listener) > 0);
    tcp_link_down();
    puts("PASS: TCP timestamps, PAWS stale/missing rejection, wrap and SACK option bounds.");
}

static void newreno_and_sack(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t h = tcp_open(1, &ep, 0);
    assert(h > 0);
    tick(0);
    arp();
    tick(1);
    uint32_t local = last.seq + 1, peer = 5000;
    negotiated_segment((struct tcp_packet){
        .flags = TCP_SYN | TCP_ACK,
        .seq = peer - 1,
        .ack = local,
        .window = 600,
        .window_scaled = true,
        .window_shift = 2,
        .sack_permitted = true});
    tick(2);
    assert(last.window == 2048);
    segment(TCP_ACK, peer, local, 600, NULL, 0, false);
    char data[512] = {0};
    for (unsigned i = 0; i < 8; ++i) { assert(tcp_write(1, h, data, sizeof(data)) == sizeof(data)); }
    for (unsigned i = 0; i < 5; ++i) {
        tick(3 + i);
        assert(last.seq == local + 512 * i);
    }
    assert(last.bytes == 352); /* A 600-unit peer window is 2400 bytes after scaling. */
    unsigned count = sends;
    tick(8);
    assert(sends == count);
    for (unsigned i = 1; i <= 3; ++i) {
        negotiated_segment((struct tcp_packet){
            .flags = TCP_ACK,
            .seq = peer,
            .ack = local,
            .window = 600,
            .sack_count = 2,
            .sack = {{local + 512, local + 1024}, {local + 1536, local + 2048}}});
        tick(8 + i);
        assert(sends == count + (i == 3));
    }
    assert(last.seq == local && last.bytes == 512);
    segment(TCP_ACK, peer, local + 1024, 600, NULL, 0, false);
    tick(12);
    assert(last.seq == local + 1024 && last.bytes == 512);
    segment(TCP_ACK, peer, local + 2400, 600, NULL, 0, false);
    struct uos_tcp_stats stats;
    tcp_stats(&stats);
    assert(stats.retransmissions == 2 && !stats.timeouts);
    tcp_link_down();

    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    h = tcp_open(1, &ep, 0);
    assert(h > 0);
    tick(0);
    arp();
    tick(1);
    local = last.seq + 1;
    negotiated_segment((struct tcp_packet){
        .flags = TCP_SYN | TCP_ACK, .seq = peer - 1, .ack = local, .window = 600, .sack_permitted = true});
    tick(2);
    assert(last.window == 4096);
    segment(TCP_ACK, peer + 4, local, 600, "ef", 2, false);
    segment(TCP_ACK, peer + 2, local, 600, "cd", 2, false);
    tick(3);
    assert(last.ack == peer && last.sack_count == 1 && last.sack[0].left == peer + 2 && last.sack[0].right == peer + 6);
    assert(tcp_read(1, h, data, sizeof(data)) == UOS_EAGAIN);
    segment(TCP_ACK, peer, local, 600, "ab", 2, false);
    tick(4);
    assert(last.ack == peer + 6 && !last.sack_count);
    assert(tcp_read(1, h, data, sizeof(data)) == 6 && !memcmp(data, "abcdef", 6));
    tcp_link_down();
}
static void large_window(void)
{
    tcp_set_large_default(true);
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t h = tcp_open(1, &ep, 0);
    assert(h > 0);
    tick(0);
    arp();
    tick(1);
    assert(last.window == 65535 && last.window_shift == 2);
    uint32_t local = last.seq + 1, peer = 9000;
    negotiated_segment((struct tcp_packet){
        .flags = TCP_SYN | TCP_ACK,
        .seq = peer - 1,
        .ack = local,
        .window = 65535,
        .window_scaled = true,
        .window_shift = 2,
        .sack_permitted = true});
    tick(2);
    assert(last.window == 32768);
    char data[512] = {0x23};
    for (unsigned i = 0; i < 192; ++i) {
        assert(tcp_write(1, h, data, sizeof(data)) == sizeof(data));
        segment(TCP_ACK, peer + i * sizeof(data), local, 65535, data, sizeof(data), false);
    }
    tick(3);
    assert(last.ack == peer + 192 * sizeof(data));
    for (unsigned i = 0; i < 192; ++i) {
        char out[512];
        assert(tcp_read(1, h, out, sizeof(out)) == sizeof(out) && !memcmp(out, data, sizeof(out)));
    }
    tcp_link_down();
    tcp_set_large_default(false);
}

static void half_close(void)
{
    assert(tcp_shutdown_write(1, 1) == UOS_ENETDOWN);
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t h = tcp_open(1, &ep, 0);
    assert(h > 0 && tcp_shutdown_write(1, h) == UOS_EAGAIN && tcp_shutdown_write(2, h) == UOS_EBADF);
    tick(0);
    arp();
    tick(1);
    uint32_t local = last.seq + 1, peer = 401;
    segment(TCP_SYN | TCP_ACK, peer - 1, local, 512, NULL, 0, false);
    assert(tcp_write(1, h, "abc", 3) == 3);
    assert(!tcp_shutdown_write(1, h) && !tcp_shutdown_write(1, h));
    assert(tcp_ready(1, h) == UOS_EVENT_WRITE_CLOSED && tcp_write(1, h, "x", 1) == UOS_EPIPE);
    struct uos_socket_info info = {.version = UINT32_MAX};
    assert(tcp_socket_info(2, h, &info) == UOS_EBADF && info.version == UINT32_MAX);
    assert(
        !tcp_socket_info(1, h, &info) && info.state == UOS_SOCKET_ESTABLISHED && info.ready == UOS_EVENT_WRITE_CLOSED &&
        info.flags == UOS_SOCKET_TX_PENDING && info.tx_bytes == 3 && info.peer_port == 4041 &&
        info.local_port == port && !memcmp(info.peer_ip, remote_ip, 4));
    tick(2);
    assert(last.bytes == 3 && !(last.flags & TCP_FIN));
    segment(TCP_ACK, peer, local + 1, 512, NULL, 0, false);
    tick(3);
    assert(last.bytes == 3);
    tick(1003);
    assert(last.seq == local + 1 && last.bytes == 2 && !(last.flags & TCP_FIN));
    local += 3;
    segment(TCP_ACK, peer, local, 512, NULL, 0, false);
    tick(1004);
    assert(last.flags == (TCP_FIN | TCP_ACK) && last.seq == local);
    tick(2004);
    assert(last.flags == (TCP_FIN | TCP_ACK) && last.seq == local);
    assert(!(tcp_ready(1, h) & UOS_EVENT_FIN_ACK));

    segment(TCP_ACK, peer, local + 1, 512, NULL, 0, false);
    assert(tcp_ready(1, h) == (UOS_EVENT_WRITE_CLOSED | UOS_EVENT_FIN_ACK));
    segment(TCP_ACK | TCP_FIN, peer, local + 1, 512, "reply", 5, false);
    assert(
        !tcp_socket_info(1, h, &info) && info.rx_bytes == 5 && info.tx_bytes == 0 &&
        info.flags == (UOS_SOCKET_RX_PENDING | UOS_SOCKET_PEER_FIN) && (info.ready & UOS_EVENT_FIN_ACK));
    peer += 6;
    tick(2005);
    assert(last.flags == TCP_ACK && last.ack == peer);
    segment(TCP_RST, peer, 0, 0, NULL, 0, false);
    char buffer[8];
    assert(tcp_status(1, h) == 0 && tcp_read(1, h, buffer, sizeof(buffer)) == 5 && !memcmp(buffer, "reply", 5));
    assert(tcp_read(1, h, buffer, sizeof(buffer)) == 0 && (tcp_ready(1, h) & UOS_EVENT_READ));
    assert(!tcp_close(1, h, 2006) && tcp_ready(1, h) == UOS_EVENT_HANGUP);
    struct uos_tcp_stats stats;
    tcp_stats(&stats);
    assert(stats.session.online && stats.session.used == 1 && stats.closing == 1 && !stats.established);
    tick(2006);
    tick(2007);
    segment(TCP_ACK | TCP_FIN, peer - 1, local + 1, 512, NULL, 0, false);
    tick(2008);
    assert(last.flags == TCP_ACK && last.ack == peer && !tcp_open_count());
    tcp_stats(&stats);
    assert(
        stats.time_wait == 1 && !stats.closing && stats.bytes_tx == 5 && stats.bytes_rx == 5 &&
        stats.arp_requests == 1 && stats.retransmissions == 2 && stats.fin_acked == 1);
    uint64_t session = stats.session.generation;
    tcp_link_down();
    tcp_stats(&stats);
    assert(
        !stats.session.online && !stats.session.used && !stats.session.prefix && !stats.time_wait &&
        stats.session.generation == session && stats.fin_acked == 1 && stats.bytes_rx == 5);
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    tcp_stats(&stats);
    assert(
        stats.session.generation == session + 1 && stats.session.prefix == 24 &&
        !memcmp(stats.session.ipv4, local_ip, 4) && !stats.arp_requests && !stats.fin_acked && !stats.bytes_rx);
    tcp_link_down();
}
/* A segment from any MAC/IP/port pair to this host. */
static void frame_from(
    const unsigned char *mac, const unsigned char *ip, uint16_t from, uint16_t to, unsigned flags, uint32_t seq,
    uint32_t ack, unsigned window, const char *data, size_t n)
{
    unsigned char p[TCP_FRAME_MAX];
    size_t bytes;
    const struct tcp_packet packet = {
        .local_mac = mac,
        .local_ip = ip,
        .peer_mac = local_mac,
        .peer_ip = local_ip,
        .seq = seq,
        .ack = ack,
        .local_port = from,
        .peer_port = to,
        .window = (uint16_t)window,
        .flags = flags,
        .payload = data,
        .bytes = n};
    assert(tcp_encode(&packet, p, sizeof(p), &bytes));
    tcp_receive(p, bytes);
}
static void arp_from(const unsigned char *mac, const unsigned char *ip)
{
    unsigned char p[60] = {0};
    const unsigned char header[] = {8, 6, 0, 1, 8, 0, 6, 4, 0, 2};
    memcpy(p, local_mac, 6);
    memcpy(p + 6, mac, 6);
    memcpy(p + 12, header, sizeof(header));
    memcpy(p + 22, mac, 6);
    memcpy(p + 28, ip, 4);
    memcpy(p + 32, local_mac, 6);
    memcpy(p + 38, local_ip, 4);
    tcp_receive(p, sizeof(p));
}
/* Several MSS segments in flight up to the peer window, then go-back-N. */
static void windowed(bool cubic)
{
    tcp_set_cubic_default(cubic);
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t h = tcp_open(1, &ep, 0);
    assert(h > 0);
    tick(0);
    arp();
    tick(1);
    uint32_t una = last.seq + 1, peer = 901;
    segment(TCP_SYN | TCP_ACK, peer - 1, una, 1500, NULL, 0, false);
    char block[512];
    for (unsigned i = 0; i < sizeof(block); ++i) { block[i] = (char)i; }
    unsigned queued = 0;
    while (tcp_write(1, h, block, sizeof(block)) == (int64_t)sizeof(block)) { queued += sizeof(block); }
    assert(queued == 4096 && tcp_write(1, h, block, 1) == UOS_EAGAIN && !(tcp_ready(1, h) & UOS_EVENT_WRITE));
    unsigned before_sends = sends;
    tick(2);
    assert(last.seq == una && last.bytes == 512);
    tick(3);
    assert(last.seq == una + 512 && last.bytes == 512);
    tick(4);
    assert(last.seq == una + 1024 && last.bytes == 476); /* 1500-byte window */
    tick(5);
    assert(sends == before_sends + 3);
    segment(TCP_ACK, peer, una + 1024, 1500, NULL, 0, false);
    tick(6);
    assert(last.seq == una + 1500 && last.bytes == 512 && sends == before_sends + 4);
    tick(7);
    assert(last.seq == una + 2012 && last.bytes == 512);
    tick(8);
    assert(sends == before_sends + 5);
    /* No further ACK: the timer expires and resending starts at una. */
    tick(1006);
    assert(last.seq == una + 1024 && last.bytes == 512);
    tick(1007);
    assert(sends == before_sends + 6); /* RTO collapses the congestion window to one MSS. */
    struct uos_tcp_stats stats;
    tcp_stats(&stats);
    assert(stats.retransmissions == 1);
    segment(TCP_ACK, peer, una + 2524, 4096, NULL, 0, false);
    assert(tcp_ready(1, h) & UOS_EVENT_WRITE);
    struct uos_socket_info info;
    assert(!tcp_socket_info(1, h, &info) && info.tx_bytes == 4096 - 2524);
    tcp_close_owner(1, 1008);
    tcp_link_down();
    tcp_set_cubic_default(false);
}
/* Passive open: listen, SYN, SYN-ACK, handshake ACK with data, accept. */
static void passive(void)
{
    assert(tcp_listen(1, 8080) == UOS_ENETDOWN && tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t listener = tcp_listen(1, 8080);
    assert(listener > 0 && tcp_listen(2, 8080) == UOS_EBUSY && tcp_listen(1, 0) == UOS_ERROR);
    assert(!tcp_ready(1, listener) && tcp_accept(1, listener) == UOS_EAGAIN && tcp_accept(2, listener) == UOS_EBADF);
    struct uos_socket_info info;
    assert(!tcp_socket_info(1, listener, &info) && info.state == UOS_SOCKET_LISTENING && info.local_port == 8080);
    frame_from(remote_mac, remote_ip, 40001, 8080, TCP_SYN, 5000, 0, 1024, NULL, 0);
    tick(10);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.ack == 5001 && last.local_port == 8080 && last.peer_port == 40001);
    uint32_t isn = last.seq;
    assert(tcp_accept(1, listener) == UOS_EAGAIN);
    /* A repeated SYN means the SYN-ACK was lost: it is sent again. */
    unsigned before = sends;
    frame_from(remote_mac, remote_ip, 40001, 8080, TCP_SYN, 5000, 0, 1024, NULL, 0);
    tick(11);
    assert(sends == before + 1 && last.flags == (TCP_SYN | TCP_ACK) && last.seq == isn);
    frame_from(remote_mac, remote_ip, 40001, 8080, TCP_ACK | TCP_PSH, 5001, isn + 1, 1024, "hi", 2);
    assert(tcp_ready(1, listener) == UOS_EVENT_READ);
    int64_t c = tcp_accept(1, listener);
    assert(c > 0 && c != listener && !tcp_status(1, c) && tcp_accept(1, listener) == UOS_EAGAIN);
    char buffer[4];
    assert(tcp_read(1, c, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "hi", 2));
    assert(tcp_write(1, c, "ok", 2) == 2);
    tick(12);
    assert(last.seq == isn + 1 && last.ack == 5003 && last.bytes == 2 && !memcmp(sent + 54, "ok", 2));
    /* Closing the listener keeps accepted connections. */
    assert(!tcp_close(1, listener, 13) && tcp_socket_info(1, listener, &info) == UOS_EBADF && !tcp_status(1, c));
    int64_t again = tcp_listen(1, 8080);
    assert(again > 0);
    /* Pi regression: after the server closes its connection and stops
     * listening, the closing/TIME-WAIT connection must not block a new
     * listener on the same port. */
    assert(!tcp_close(1, c, 14) && !tcp_close(1, again, 14));
    struct uos_tcp_stats closing;
    tcp_stats(&closing);
    assert(closing.closing == 1);
    assert(tcp_listen(1, 8080) > 0);
    tcp_close_owner(1, 14);
    tcp_link_down();
    assert(!tcp_open_count());
}
static void prepared_receive(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t listener = tcp_listen(1, 8080), handles[2];
    uint32_t acknowledgments[2];
    assert(listener > 0);
    for (unsigned i = 0; i < 2; ++i) {
        frame_from(remote_mac, remote_ip, (uint16_t)(40001 + i), 8080, TCP_SYN, 5000, 0, 1024, NULL, 0);
        tick(10 + i);
        acknowledgments[i] = last.seq + 1;
        frame_from(
            remote_mac, remote_ip, (uint16_t)(40001 + i), 8080, TCP_ACK, 5001, acknowledgments[i], 1024, NULL, 0);
        handles[i] = tcp_accept(1, listener);
        assert(handles[i] > 0);
    }
    unsigned char frames[3][TCP_FRAME_MAX];
    const char payload[] = "abc";
    size_t lengths[3];
    struct tcp_rx_work work[3], rejected;
    for (unsigned i = 0; i < 3; ++i) {
        struct tcp_packet packet = {
            .local_mac = remote_mac,
            .local_ip = remote_ip,
            .peer_mac = local_mac,
            .peer_ip = local_ip,
            .local_port = (uint16_t)(40001 + i % 2),
            .peer_port = 8080,
            .seq = 5001 + i / 2,
            .ack = acknowledgments[i % 2],
            .window = 1024,
            .flags = TCP_ACK | TCP_PSH,
            .payload = &payload[i],
            .bytes = 1};
        assert(tcp_encode(&packet, frames[i], sizeof(frames[i]), &lengths[i]));
        assert(tcp_rx_prepare(NET_LINK_PRIMARY, frames[i], lengths[i], &work[i]));
    }
    assert(work[0].slot == work[2].slot && work[0].slot != work[1].slot);
    frames[0][50] ^= 1;
    assert(tcp_rx_prepare(NET_LINK_PRIMARY, frames[0], lengths[0], &rejected) && !tcp_rx_apply(&rejected));
    frames[0][50] ^= 1;
    assert(!tcp_rx_prepare(NET_LINK_PRIMARY, frames[0], 53, &rejected));
    tcp_trace_start(8080);
    assert(!tcp_rx_prepare(NET_LINK_PRIMARY, frames[0], lengths[0], &rejected));
    tcp_trace_stop();
    /* Independent lanes may finish out of order, with each lane FIFO. */
    assert(tcp_rx_apply(&work[1]) && tcp_rx_apply(&work[0]) && tcp_rx_apply(&work[2]));
    char data[2];
    assert(tcp_read(1, handles[0], data, sizeof(data)) == 2 && !memcmp(data, "ac", 2));
    assert(tcp_read(1, handles[1], data, sizeof(data)) == 1 && data[0] == 'b');
    tcp_close_owner(1, 20);
    tcp_link_down();
    puts("PASS: prepared TCP receive validates frames, preserves each flow's order and honors tracing fallback.");
}

static void listener_quota(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t limited = tcp_listen_config(1, 8080, 1, 512, 0), other = tcp_listen(2, 8081);
    assert(limited > 0 && other > 0);
    port = 8080;
    segment(TCP_SYN, 100, 0, 4096, NULL, 0, false);
    tick(1);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.window == 512);
    uint32_t ack = last.seq + 1;
    segment(TCP_ACK, 101, ack, 4096, NULL, 0, false);
    int64_t connection = tcp_accept(1, limited);
    assert(connection > 0);
    char data[512] = {0};
    segment(TCP_ACK, 101, ack, 4096, data, sizeof(data), false);
    tick(2);
    assert(last.window == 0 && last.ack == 101 + sizeof(data));
    segment(TCP_ACK, 613, ack, 4096, "x", 1, false);
    tick(3);
    assert(last.window == 0 && last.ack == 613);
    assert(tcp_read(1, connection, data, sizeof(data)) == sizeof(data));
    tick(4);
    assert(last.window == 512);
    port = 8081;
    segment(TCP_SYN, 101, 0, 4096, NULL, 0, false);
    tick(5);
    assert(last.local_port == 8081 && last.window == 4096);
    tcp_link_down();
}

static void passive_peer_first_close(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    for (unsigned i = 0; i < 6; ++i) {
        uint64_t now = i * 20;
        uint16_t client = (uint16_t)(41000 + i);
        int64_t listener = tcp_listen(1, 8080);
        assert(listener > 0);
        frame_from(remote_mac, remote_ip, client, 8080, TCP_SYN, 5000, 0, 1024, NULL, 0);
        tick(now);
        assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == client);
        uint32_t seq = last.seq + 1;
        frame_from(remote_mac, remote_ip, client, 8080, TCP_ACK, 5001, seq, 1024, NULL, 0);
        int64_t conn = tcp_accept(1, listener);
        assert(conn > 0 && !tcp_close(1, listener, now));
        frame_from(remote_mac, remote_ip, client, 8080, TCP_ACK | TCP_FIN, 5001, seq, 1024, NULL, 0);
        char byte;
        assert(tcp_read(1, conn, &byte, 1) == 0 && !tcp_shutdown_write(1, conn));
        tick(now + 1);
        assert(last.flags == (TCP_ACK | TCP_FIN) && last.seq == seq && last.ack == 5002);
        if (i % 2) { assert(!tcp_close(1, conn, now + 2)); }
        frame_from(remote_mac, remote_ip, client, 8080, TCP_ACK, 5002, seq + 1, 1024, NULL, 0);
        if (!(i % 2)) {
            assert(tcp_ready(1, conn) & UOS_EVENT_FIN_ACK);
            assert(!tcp_close(1, conn, now + 2));
        }
        tick(now + 3);
        struct uos_tcp_stats stats;
        tcp_stats(&stats);
        assert(!stats.session.used && !stats.time_wait && stats.fin_acked == i + 1 && !tcp_open_count());
    }
    tcp_link_down();
}
/* A server that closes first leaves each connection in TIME-WAIT for 60 s.
 * With every slot in TIME-WAIT, a new SYN reuses the slot closest to
 * expiry instead of being dropped, and TIME-WAIT connections no longer
 * count against the listener's limit. */
static void time_wait_reuse(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t listener = tcp_listen_config(1, 8090, 2, 4096, 0);
    assert(listener > 0);
    for (unsigned i = 0; i < 6; ++i) {
        uint64_t now = 100 + i * 10;
        uint16_t client = (uint16_t)(42000 + i);
        frame_from(remote_mac, remote_ip, client, 8090, TCP_SYN, 7000, 0, 1024, NULL, 0);
        tick(now);
        assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == client);
        uint32_t seq = last.seq + 1;
        frame_from(remote_mac, remote_ip, client, 8090, TCP_ACK, 7001, seq, 1024, NULL, 0);
        int64_t conn = tcp_accept(1, listener);
        assert(conn > 0 && !tcp_shutdown_write(1, conn));
        tick(now + 1);
        assert((last.flags & TCP_FIN) && last.seq == seq && last.peer_port == client);
        frame_from(remote_mac, remote_ip, client, 8090, TCP_ACK, 7001, seq + 1, 1024, NULL, 0);
        frame_from(remote_mac, remote_ip, client, 8090, TCP_ACK | TCP_FIN, 7001, seq + 1, 1024, NULL, 0);
        assert(!tcp_close(1, conn, now + 2));
        tick(now + 3);
        assert(last.flags == TCP_ACK && last.ack == 7002);
        tick(now + 4);
        struct uos_tcp_stats stats;
        tcp_stats(&stats);
        assert(stats.time_wait == (i < 4 ? i + 1 : 4));
    }
    assert(!tcp_close(1, listener, 200));
    tcp_link_down();
}

/* Off-link peers resolve and use the gateway's MAC. */
static void routed(void)
{
    static const unsigned char gateway[] = {192, 0, 2, 254}, gateway_mac[] = {2, 0, 0, 0, 0, 9};
    static const struct uos_tcp_peer far = {{198, 51, 100, 7}, 443, 0};
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    assert(tcp_open(1, &far, 0) == UOS_EHOSTUNREACH);
    assert(!tcp_set_gateway(far.ipv4) && !tcp_set_gateway(local_ip) && tcp_set_gateway(gateway));
    int64_t h = tcp_open(1, &far, 0);
    assert(h > 0);
    tick(0);
    assert(!last.peer_mac && !memcmp(last.peer_ip, gateway, 4) && !memcmp(sent + 38, gateway, 4));
    arp_from(gateway_mac, gateway);
    tick(1);
    assert(
        last.flags == TCP_SYN && !memcmp(last.peer_mac, gateway_mac, 6) && !memcmp(sent, gateway_mac, 6) &&
        !memcmp(sent + 30, far.ipv4, 4));
    uint32_t una = last.seq + 1;
    frame_from(gateway_mac, far.ipv4, 443, last.local_port, TCP_SYN | TCP_ACK, 7000, una, 2048, NULL, 0);
    assert(!tcp_status(1, h));
    assert(tcp_set_gateway(NULL));
    static const struct uos_tcp_peer other = {{203, 0, 113, 1}, 80, 0};
    assert(tcp_open(1, &other, 2) == UOS_EHOSTUNREACH);
    tcp_close_owner(1, 3);
    tcp_link_down();
}
/* RFC 6528: the ISN hashes the 4-tuple, so two connections that differ only
 * in the peer port get unrelated sequence numbers, not consecutive ones. */
static void per_connection_isn(void)
{
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    int64_t listener = tcp_listen(1, 9090);
    assert(listener > 0);
    tick(50);
    frame_from(remote_mac, remote_ip, 41000, 9090, TCP_SYN, 7000, 0, 1024, NULL, 0);
    tick(50);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == 41000);
    uint32_t first = last.seq;
    frame_from(remote_mac, remote_ip, 41001, 9090, TCP_SYN, 7000, 0, 1024, NULL, 0);
    tick(50);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == 41001);
    uint32_t second = last.seq;
    uint32_t gap = second - first;
    assert(gap > 0x10000 && gap < 0xffff0000u);
    tcp_close_owner(1, 51);
    tcp_link_down();
    /* Reusing the first 4-tuple 10 ms later starts 10 * 250 ahead, plus the
     * two ISNs drawn since: the old connection's sequence space is behind. */
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    assert(tcp_listen(1, 9090) > 0);
    tick(60);
    frame_from(remote_mac, remote_ip, 41000, 9090, TCP_SYN, 9000, 0, 1024, NULL, 0);
    tick(60);
    assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == 41000);
    assert(last.seq - first == 10 * 250 + 2);
    tcp_close_owner(1, 61);
    tcp_link_down();
}

static unsigned slot_allocations, slot_frees, allocation_budget;
static void *allocate_slot(size_t bytes)
{
    if (!allocation_budget) { return NULL; }
    void *slot = malloc(bytes);
    if (slot) {
        --allocation_budget;
        ++slot_allocations;
    }
    return slot;
}
static void release_slot(void *slot)
{
    ++slot_frees;
    free(slot);
}

static void scaled_table(void)
{
    assert(!tcp_configure_slots(1025, allocate_slot, release_slot));
    assert(!tcp_configure_slots(1024, NULL, release_slot));
    assert(tcp_configure_slots(1024, allocate_slot, release_slot));
    assert(tcp_slot_allocated() == 4 && tcp_slot_capacity() == 1024);
    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    assert(!tcp_configure_slots(4, NULL, NULL));
    allocation_budget = 1;
    uint64_t handles[1024];
    for (unsigned i = 0; i < 5; ++i) {
        int64_t h = tcp_open(1, &ep, 0);
        assert(h > 0);
        handles[i] = (uint64_t)h;
    }
    assert(tcp_slot_allocated() == 5 && tcp_open(1, &ep, 0) == UOS_ENOSPC);
    assert(!tcp_close(1, handles[4], 0));
    int64_t replacement = tcp_open(1, &ep, 0);
    assert(replacement > 0 && (uint64_t)replacement != handles[4]);
    assert(tcp_status(1, handles[4]) == UOS_EBADF);
    handles[4] = (uint64_t)replacement;
    allocation_budget = 1024;
    for (unsigned i = 5; i < 1024; ++i) {
        int64_t h = tcp_open(i == 1023 ? 2 : 1, &ep, 0);
        assert(h > 0);
        handles[i] = (uint64_t)h;
    }
    assert(tcp_slot_allocated() == 1024 && tcp_open(2, &ep, 0) == UOS_ENOSPC);
    assert(tcp_open_count() == 1024 && tcp_status(1, handles[0]) == UOS_EAGAIN);
    struct uos_tcp_stats stats;
    tcp_stats(&stats);
    assert(stats.session.used == 1024 && stats.session.limit == 1024);
    tcp_link_down();
    assert(slot_allocations == slot_frees && tcp_slot_allocated() == 4 && !tcp_open_count());

    assert(tcp_link_up(local_mac, local_ip, mask, secret));
    allocation_budget = 256;
    int64_t listener = tcp_listen_config(1, 8080, 256, 256 * 4096, 0);
    assert(listener > 0);
    uint32_t sequences[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint16_t peer = (uint16_t)(40000 + i);
        frame_from(remote_mac, remote_ip, peer, 8080, TCP_SYN, 5000 + i, 0, 1024, NULL, 0);
        tick(i + 1);
        assert(last.flags == (TCP_SYN | TCP_ACK) && last.peer_port == peer);
        sequences[i] = last.seq + 1;
        frame_from(remote_mac, remote_ip, peer, 8080, TCP_ACK, 5001 + i, sequences[i], 1024, NULL, 0);
        int64_t h = tcp_accept(1, listener);
        assert(h > 0);
        handles[i] = (uint64_t)h;
    }
    assert(tcp_slot_allocated() == 256 && tcp_open_count() == 257);
    /* A full listener may reject SYNs, but must not allocate a new slot. */
    frame_from(remote_mac, remote_ip, 41000, 8080, TCP_SYN, 7000, 0, 1024, NULL, 0);
    assert(tcp_slot_allocated() == 256);
    for (unsigned i = 0; i < 256; ++i) {
        char data = (char)i, received;
        frame_from(
            remote_mac, remote_ip, (uint16_t)(40000 + i), 8080, TCP_ACK | TCP_PSH, 5001 + i, sequences[i], 1024, &data,
            1);
        assert(tcp_read(1, handles[i], &received, 1) == 1 && received == data);
    }
    tcp_stats(&stats);
    assert(stats.established == 256);
    tcp_close_owner(1, 257);
    assert(!tcp_open_count());
    tcp_link_down();
    assert(slot_allocations == slot_frees && tcp_slot_allocated() == 4);
    assert(tcp_configure_slots(4, NULL, NULL));
    puts("PASS: 1024 on-demand TCP slots, 256 accepted streams, allocation failure and full cleanup.");
}

int main(void)
{
    assert(tcp_open(1, &ep, 0) == UOS_ENETDOWN && tcp_link_up(local_mac, local_ip, mask, secret));
    struct uos_tcp_peer offsite = ep;
    offsite.ipv4[2] = 3;
    assert(tcp_open(1, &offsite, 0) == UOS_EHOSTUNREACH);
    int64_t h = tcp_open(1, &ep, 0);
    assert(h > 0 && tcp_status(1, h) == UOS_EAGAIN);
    assert(!tcp_ready(1, h) && tcp_ready(2, h) == UOS_EVENT_HANGUP);
    assert(tcp_status(2, h) == UOS_EBADF && tcp_close(2, h, 0) == UOS_EBADF && tcp_read(2, h, NULL, 0) == UOS_EBADF);
    arp();
    tick(0);
    assert(sends == 1 && !last.peer_mac);
    arp();
    tick(1);
    assert(sends == 2 && last.flags == TCP_SYN && sent[46] == 0xa0 && net_be16(sent + 56) == 512);
    assert(sent[58] == 4 && sent[59] == 2 && sent[60] == 3 && sent[61] == 3 && sent[62] == 1);
    uint32_t isn = last.seq;
    tick(999);
    assert(sends == 2);
    tick(1001);
    assert(sends == 3 && last.seq == isn && last.flags == TCP_SYN);
    uint32_t seq = UINT32_MAX - 1, ack = isn + 1;
    segment(TCP_SYN | TCP_ACK, seq, ack, 20, NULL, 0, true);
    assert(tcp_status(1, h) == UOS_EAGAIN);
    segment(TCP_SYN | TCP_ACK, seq, ack + 1, 20, NULL, 0, false);
    assert(tcp_status(1, h) == UOS_EAGAIN);
    segment(TCP_SYN | TCP_ACK, seq, ack, 20, NULL, 0, false);
    assert(tcp_status(1, h) == 0);
    ++seq;
    assert(tcp_ready(1, h) == UOS_EVENT_WRITE);
    tick(1002);
    assert(sends == 4 && last.flags == TCP_ACK && last.seq == ack && last.ack == seq);

    /* Queued data leaves room for another full write. */
    assert(tcp_write(1, h, "abcde", 5) == 5 && tcp_ready(1, h) == UOS_EVENT_WRITE);
    tick(1003);
    assert(
        sends == 5 && last.flags == (TCP_ACK | TCP_PSH) && last.seq == ack && last.bytes == 5 &&
        !memcmp(sent + 54, "abcde", 5));
    tick(1004);
    assert(sends == 5);
    tick(2003);
    assert(sends == 6 && last.seq == ack && !memcmp(sent + 54, "abcde", 5));
    /* A partial ACK with a two-byte window restarts the timer; the rest is
     * resent from the oldest byte when it expires. */
    segment(TCP_ACK, seq, ack + 2, 2, NULL, 0, false);
    ack += 2;
    tick(2004);
    assert(sends == 6);
    tick(3004);
    assert(sends == 7 && last.seq == ack && last.bytes == 2 && !memcmp(sent + 54, "cd", 2));
    segment(TCP_ACK, seq, ack + 3, 20, NULL, 0, false);
    ack += 3;
    assert(tcp_write(1, h, NULL, 0) == 0);

    char read[8];
    segment(TCP_ACK | TCP_PSH, seq + 2, ack, 20, "cd", 2, false);
    assert(tcp_read(1, h, read, sizeof(read)) == UOS_EAGAIN);
    tick(2005);
    assert(last.ack == seq);
    segment(TCP_ACK | TCP_PSH, seq, ack, 20, "abc", 3, false);
    segment(TCP_ACK | TCP_PSH, seq + 1, ack, 20, "bcde", 4, false);
    segment(TCP_ACK | TCP_PSH, seq, ack, 20, "abc", 3, false);
    seq += 5;
    assert(tcp_ready(1, h) == (UOS_EVENT_READ | UOS_EVENT_WRITE));
    assert(tcp_read(1, h, read, 2) == 2 && !memcmp(read, "ab", 2));
    assert(tcp_read(1, h, read, sizeof(read)) == 3 && !memcmp(read, "cde", 3));
    segment(TCP_RST, seq + 1, 0, 0, NULL, 0, false);
    assert(tcp_status(1, h) == 0);
    segment(TCP_ACK | TCP_FIN, seq, ack, 20, NULL, 0, false);
    ++seq;
    assert(tcp_ready(1, h) & UOS_EVENT_READ);
    assert(tcp_read(1, h, read, sizeof(read)) == 0 && (tcp_ready(1, h) & UOS_EVENT_READ));
    assert(tcp_close(1, h, 2006) == 0 && tcp_status(1, h) == UOS_EBADF);
    assert(tcp_ready(1, h) == UOS_EVENT_HANGUP);
    tick(2006);
    assert(last.flags == (TCP_FIN | TCP_ACK) && last.ack == seq && last.seq == ack);
    segment(TCP_ACK, seq, ack + 1, 20, NULL, 0, false);
    tick(2007);
    unsigned after_close = sends;
    segment(TCP_ACK | TCP_FIN, seq - 1, ack + 1, 20, NULL, 0, false);
    tick(2008);
    assert(sends == after_close);

    h = tcp_open(1, &ep, 3000);
    assert(h > 0);
    tick(3000);
    arp();
    tick(3001);
    isn = last.seq;
    segment(TCP_RST | TCP_ACK, 0, isn, 0, NULL, 0, false);
    assert(tcp_status(1, h) == UOS_EAGAIN);
    segment(TCP_RST | TCP_ACK, 0, isn + 1, 0, NULL, 0, false);
    assert(tcp_ready(1, h) == UOS_EVENT_ERROR && tcp_ready(1, h) == UOS_EVENT_ERROR);
    assert(tcp_status(1, h) == UOS_ECONNRESET && tcp_close(1, h, 3001) == 0);
    h = tcp_open(1, &ep, 4000);
    assert(h > 0);
    tick(4000);
    tick(5000);
    tick(6000);
    tick(7000);
    assert(tcp_status(1, h) == UOS_EHOSTUNREACH && tcp_close(1, h, 7000) == 0);
    h = tcp_open(1, &ep, 8000);
    assert(h > 0);
    tick(8000);
    arp();
    tick(8001);
    tick(9001);
    tick(11001);
    tick(15001);
    tick(23001);
    assert(tcp_status(1, h) == UOS_ETIMEDOUT);
    tcp_close_owner(1, 23001);
    assert(!tcp_open_count());
    struct uos_tcp_stats stats;
    tcp_stats(&stats);
    assert(stats.arp_failures == 1 && stats.resets == 1 && stats.timeouts == 1);
    h = tcp_open(1, &ep, 24000);
    assert(h > 0);
    tcp_link_down();
    assert(!tcp_open_count() && tcp_status(1, h) == UOS_ENETDOWN);
    assert(tcp_ready(1, h) == UOS_EVENT_HANGUP);
    assert(tcp_link_up(local_mac, local_ip, mask, secret) && tcp_status(1, h) == UOS_EBADF);
    tcp_link_down();
    half_close();
    windowed(false);
    windowed(true);
    large_window();
    newreno_and_sack();
    passive();
    prepared_receive();
    listener_quota();
    passive_peer_first_close();
    time_wait_reuse();
    routed();
    per_connection_isn();
    timestamp_negotiation();
    scaled_table();
    puts("PASS: initial sequence numbers hash the connection 4-tuple (RFC 6528).");
    puts(
        "PASS: TCP handshake, lost SYN/data, partial ACK, reordering, duplicate/overlap, sequence wrap, FIN, reset, timeout and ownership.");
    puts("PASS: TCP window scaling, SACK reassembly, NewReno fast recovery, timeout reduction, and gateway routing.");
    puts("PASS: six peer-first closes reclaimed their TCP connection slots.");
    puts("PASS: six server-first closes in TIME-WAIT reused the oldest of four slots for each new SYN.");
    return 0;
}
