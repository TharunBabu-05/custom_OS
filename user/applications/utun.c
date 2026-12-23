
#include "chacha_aead.h"
#include "crypto.h"
#include "ipv6.h"
#include "native_dev.h"
#include "net_wire.h"
#include "p256.h"
#include "tls_net.h"

enum {
    HELLO = 1,
    REPLY = 2,
    DATA = 3,
    ACK = 4,
    PUBLIC = 64,
    AUTH = 32,
    HELLO_BYTES = 1 + PUBLIC + AUTH,
    HEADER = 13,
    TAG = 16,
    ACK_BYTES = 9 + TAG,
    FRAGMENT = UOS_UDP_MAX_BYTES - HEADER - TAG
};
static const char protocol[] = "OurOS tunnel authenticated P256 v1";
struct session {
    uint64_t socket, tx_sequence, rx_sequence;
    uint8_t scalar[32], public[64], remote[64], psk[32], tx[32], rx[32];
    bool initiator;
};

static bool authenticate(const struct session *s, const uint8_t *msg, const uint8_t *initial, uint8_t tag[32])
{
    const struct crypto_span parts[] = {
        {protocol, sizeof(protocol) - 1}, {msg, 1 + PUBLIC}, {initial, initial ? PUBLIC : 0}};
    return hmac_sha256(s->psk, sizeof(s->psk), parts, initial ? 3 : 2, tag);
}
static bool hello(const struct session *s, unsigned kind, uint8_t packet[HELLO_BYTES])
{
    packet[0] = (uint8_t)kind;
    memcpy(packet + 1, s->public, PUBLIC);
    return authenticate(s, packet, kind == REPLY ? s->remote : NULL, packet + 1 + PUBLIC);
}
static bool check_hello(const struct session *s, const uint8_t *packet, unsigned kind)
{
    uint8_t tag[AUTH];
    bool ok = packet[0] == kind && authenticate(s, packet, kind == REPLY ? s->public : NULL, tag) &&
        crypto_equal(tag, packet + 1 + PUBLIC, AUTH);
    crypto_wipe(tag, sizeof(tag));
    return ok;
}
static bool derive(struct session *s)
{
    uint8_t point[64], info[sizeof(protocol) + 2 * PUBLIC], keys[64];
    memcpy(info, protocol, sizeof(protocol));
    memcpy(info + sizeof(protocol), s->initiator ? s->public : s->remote, PUBLIC);
    memcpy(info + sizeof(protocol) + PUBLIC, s->initiator ? s->remote : s->public, PUBLIC);
    bool good = p256_multiply(s->scalar, s->remote, point) &&
        hkdf_sha256(s->psk, sizeof(s->psk), point, 32, info, sizeof(info), keys, sizeof(keys));
    if (good) {
        memcpy(s->tx, keys + (s->initiator ? 0 : 32), 32);
        memcpy(s->rx, keys + (s->initiator ? 32 : 0), 32);
    }
    crypto_wipe(point, sizeof(point));
    crypto_wipe(keys, sizeof(keys));
    crypto_wipe(s->scalar, sizeof(s->scalar));
    return good;
}
static bool exchange(struct session *s)
{
    uint8_t generator[64], packet[UOS_UDP_MAX_BYTES], out[HELLO_BYTES];
    p256_generator(generator);
    bool valid = false;
    for (unsigned i = 0; i < 4 && !valid; ++i) {
        valid = !uos_random(s->scalar, sizeof(s->scalar)) && p256_scalar_valid(s->scalar);
    }
    if (!valid || !p256_multiply(s->scalar, generator, s->public)) { return false; }
    int64_t until = uos_time_ms() + 12000, next = 0;
    while (uos_time_ms() < until) {
        if (s->initiator && uos_time_ms() >= next) {
            if (!hello(s, HELLO, out)) { return false; }
            (void)uos_udp_send(s->socket, out, sizeof(out));
            next = uos_time_ms() + 500;
        }
        int64_t bytes = uos_udp_recv(s->socket, packet, sizeof(packet), 150);
        if (bytes != HELLO_BYTES || !check_hello(s, packet, s->initiator ? REPLY : HELLO)) { continue; }
        memcpy(s->remote, packet + 1, PUBLIC);
        if (!derive(s)) { return false; }
        if (!s->initiator) {
            if (!hello(s, REPLY, out) || uos_udp_send(s->socket, out, sizeof(out)) != (int64_t)sizeof(out)) {
                return false;
            }
        }
        return true;
    }
    return false;
}
static uint64_t number64(const uint8_t *data) { return (uint64_t)net_be32(data) << 32 | net_be32(data + 4); }
static void nonce_for(uint8_t nonce[12], uint64_t sequence)
{
    memset(nonce, 0, 4);
    net_put32(nonce + 4, (uint32_t)(sequence >> 32));
    net_put32(nonce + 8, (uint32_t)sequence);
}
static int64_t send_fragment(struct session *s, const struct uos_tun_io *tun, size_t from)
{
    unsigned size = tun->bytes - (unsigned)from;
    if (size > FRAGMENT) { size = FRAGMENT; }
    if (s->tx_sequence == UINT64_MAX) { return UOS_ERROR; }
    uint8_t packet[UOS_UDP_MAX_BYTES], nonce[12];
    nonce_for(nonce, s->tx_sequence + 1);
    packet[0] = DATA;
    memcpy(packet + 1, nonce + 4, 8);
    net_put16(packet + 9, (unsigned)from);
    net_put16(packet + 11, tun->bytes);
    memcpy(packet + HEADER, tun->packet + from, size);
    chacha_seal(s->tx, nonce, packet, HEADER, packet + HEADER, size, packet + HEADER + size);
    int64_t sent = uos_udp_send(s->socket, packet, HEADER + size + TAG);
    if (sent <= 0) { return sent; }
    return size;
}
static bool
receive_fragment(struct session *s, struct uos_tun_io *tun, size_t *used, uint8_t *packet, size_t bytes, uint64_t *ack)
{
    if (bytes <= HEADER + TAG || packet[0] != DATA) { return false; }
    uint64_t sequence = number64(packet + 1);
    if (!sequence || sequence < s->rx_sequence) { return false; }
    unsigned offset = net_be16(packet + 9), total = net_be16(packet + 11);
    size_t fragment = bytes - HEADER - TAG;
    if (total > UOS_TUN_MTU || offset >= total || fragment > total - offset) { return false; }
    uint8_t nonce[12];
    nonce_for(nonce, sequence);
    if (!chacha_open(s->rx, nonce, packet, HEADER, packet + HEADER, fragment, packet + HEADER + fragment)) {
        return false;
    }
    *ack = sequence;
    if (sequence == s->rx_sequence) { return false; }
    bool contiguous = sequence == s->rx_sequence + 1;
    s->rx_sequence = sequence;
    if (!offset) {
        *used = 0;
        tun->bytes = total;
    } else if (!contiguous || offset != *used || tun->bytes != total) {
        *used = 0;
        return false;
    }
    memcpy(tun->packet + offset, packet + HEADER, fragment);
    *used += fragment;
    return *used == total;
}
static bool receive_ack(const struct session *s, uint8_t packet[ACK_BYTES])
{
    if (packet[0] != ACK || number64(packet + 1) != s->tx_sequence + 1) { return false; }
    uint8_t nonce[12];
    nonce_for(nonce, s->tx_sequence + 1);
    nonce[0] = 1;
    return chacha_open(s->rx, nonce, packet, 9, NULL, 0, packet + 9);
}
static bool transmit_ack(const struct session *s, uint64_t sequence)
{
    uint8_t nonce[12], packet[ACK_BYTES] = {ACK};
    nonce_for(nonce, sequence);
    nonce[0] = 1;
    memcpy(packet + 1, nonce + 4, 8);
    chacha_seal(s->tx, nonce, packet, 9, NULL, 0, packet + 9);
    return uos_udp_send(s->socket, packet, sizeof(packet)) == (int64_t)sizeof(packet);
}
static void relay(struct session *s, unsigned device)
{
    struct uos_tun_io outgoing = {0}, incoming = {0};
    size_t offset = 0, received = 0;
    unsigned flight = 0, tries = 0;
    int64_t retry = 0;
    uint64_t ack = 0;
    bool reported = false, pending = false;
    int64_t limit = uos_time_ms() + 120000;
    while (uos_time_ms() < limit) {
        int64_t now = uos_time_ms();
        bool send = outgoing.bytes && now >= retry;
        struct uos_event events[] = {
            {.source = UOS_EVENT_UDP,
             .object = s->socket,
             .events = UOS_EVENT_READ | ((ack || send) ? UOS_EVENT_WRITE : 0)},
            {.source = UOS_EVENT_FD,
             .object = device,
             .events = (outgoing.bytes ? 0 : UOS_EVENT_READ) | (pending ? UOS_EVENT_WRITE : 0)}};
        unsigned count = events[1].events ? 2 : 1;
        if (uos_event_wait(events, count, 40) < 0 || (events[0].revents & UOS_EVENT_HANGUP)) { return; }
        if (!outgoing.bytes && !uos_ioctl(device, UOS_IOCTL_TUN_READ, &outgoing, sizeof(outgoing))) { offset = 0; }
        if (ack && transmit_ack(s, ack)) { ack = 0; }
        if (!ack && outgoing.bytes && uos_time_ms() >= retry) {
            if (tries >= 8) { return; }
            int64_t n = send_fragment(s, &outgoing, offset);
            if (n > 0) {
                flight = (unsigned)n;
                retry = uos_time_ms() + 150;
                ++tries;
            } else if (n != UOS_EAGAIN && n != UOS_ETIMEDOUT) {
                return;
            }
        }
        if (events[0].revents & UOS_EVENT_READ) {
            uint8_t packet[UOS_UDP_MAX_BYTES];
            int64_t n = uos_udp_recv(s->socket, packet, sizeof(packet), 0);
            if (!s->initiator && n == HELLO_BYTES && packet[0] == HELLO &&
                crypto_equal(packet + 1, s->remote, PUBLIC) && check_hello(s, packet, HELLO)) {
                if (hello(s, REPLY, packet)) { (void)uos_udp_send(s->socket, packet, HELLO_BYTES); }
            } else if (n == ACK_BYTES && flight && receive_ack(s, packet)) {
                ++s->tx_sequence;
                offset += flight;
                flight = tries = 0;
                retry = 0;
                if (offset == outgoing.bytes) { outgoing.bytes = 0; }
            } else if (n > 0 && !pending) {
                pending = receive_fragment(s, &incoming, &received, packet, (size_t)n, &ack);
            }
        }
        if (pending) {
            int64_t result = uos_ioctl(device, UOS_IOCTL_TUN_WRITE, &incoming, sizeof(incoming));
            if (result != UOS_EAGAIN) {
                if (!reported && !result) {
                    uos_puts("PASS: utun authenticated and delivered an IP packet.\n");
                    reported = true;
                }
                pending = false;
                received = 0;
            }
        }
    }
}
int app_main(void)
{
    char role[16], outer[32], port[12], inner4[96], key[DEV_PATH];
    struct uos_tcp_peer endpoint;
    struct uos_tun_config config = {0};
    unsigned argc = uos_argc();
    if (argc != 6 || uos_arg(1, role, sizeof(role)) <= 0 || uos_arg(2, outer, sizeof(outer)) <= 0 ||
        uos_arg(3, port, sizeof(port)) <= 0 || !tls_net_peer(outer, port, &endpoint) ||
        uos_arg(4, inner4, sizeof(inner4)) <= 0 || uos_arg(5, key, sizeof(key)) <= 0) {
        uos_puts("Usage: utun dial|listen|dial-forward|listen-forward PEER-IP UDP-PORT INNERv4,INNERv6 PSK\n");
        return 2;
    }
    char *inner6 = strchr(inner4, ',');
    if (!inner6) { return 2; }
    *inner6++ = 0;
    bool dial = !strcmp(role, "dial") || !strcmp(role, "dial-forward");
    bool forward = !strcmp(role, "dial-forward") || !strcmp(role, "listen-forward");
    if (!dial && !forward && strcmp(role, "listen")) { return 2; }
    struct uos_tcp_peer inner;
    if ((strcmp(inner4, "-") && !tls_net_peer(inner4, port, &inner)) ||
        (strcmp(inner6, "-") && !ipv6_parse(inner6, config.peer6))) {
        return 2;
    }
    if (strcmp(inner4, "-")) { memcpy(config.peer4, inner.ipv4, 4); }
    if (forward) { config.flags = UOS_TUN_FORWARD; }
    if (endpoint.port < 1024) { return 2; }
    config.carrier = endpoint.port;
    struct session s = {.initiator = dial};
    size_t key_bytes;
    int64_t dev = -1, socket = -1;
    bool ok = dev_read(key, s.psk, sizeof(s.psk), &key_bytes) && key_bytes == sizeof(s.psk);
    struct uos_udp_peer peer = {.port = endpoint.port, .local_port = endpoint.port};
    memcpy(peer.ipv4, endpoint.ipv4, 4);
    if (ok) {
        dev = uos_nfd_open("/dev/tun0", UOS_READ | UOS_WRITE);
        socket = uos_udp_open(&peer);
        ok = dev >= 0 && socket >= 0;
    }
    if (ok) {
        s.socket = (uint64_t)socket;
        ok = exchange(&s) && !uos_ioctl((unsigned)dev, UOS_IOCTL_TUN_ATTACH, &config, sizeof(config));
    }
    if (ok) {
        uos_puts("utun: authenticated peer, tunnel ready\n");
        relay(&s, (unsigned)dev);
        (void)uos_ioctl((unsigned)dev, UOS_IOCTL_TUN_DETACH, NULL, 0);
    } else {
        uos_puts("utun: device, key exchange or route setup failed\n");
    }
    if (socket >= 0) { (void)uos_udp_close((uint64_t)socket); }
    if (dev >= 0) { (void)uos_nfd_close((unsigned)dev); }
    crypto_wipe(&s, sizeof(s));
    return ok ? 0 : 1;
}
