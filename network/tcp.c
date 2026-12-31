/* Bounded TCP with NewReno recovery, optional CUBIC growth, window scaling
 * and selective ACKs. */
#include "tcp.h"
#include "udp.h"
#include "net_wire.h"
#include "crypto.h"
#include "ipv6.h"
#include <string.h>

enum {
    BASE_SLOTS = 4,
    MAX_SLOTS = 1024,
    TUPLE_BUCKETS = 2 * MAX_SLOTS,
    LISTEN_LIMIT = 4,
    PENDING_LIMIT = 2,
    SMALL_BYTES = 4096,
    TX_BYTES = 131072,
    RX_BYTES = 131072,
    RETRY_LIMIT = 4,
    RTO_MS = 1000,
    CLOSE_MS = 20000,
    TIME_WAIT_MS = 60000
};
_Static_assert((unsigned)TX_BYTES >= (unsigned)UOS_TCP_MAX_BYTES && RX_BYTES / 4 <= 65535, "TCP buffer bounds");
/* With options, IPv6 TCP always fits the smallest conforming path.
 * No PTB can lower its already smaller segment size. */
_Static_assert(40 + TCP_HEADER_MAX + UOS_TCP_MAX_BYTES <= IPV6_MIN_MTU, "IPv6 TCP segment MTU");
enum tcp_phase { FREE, ARP, SYN, SYN_RCVD, OPEN, TIME_WAIT, FAILED };
/* Assign indices when claiming slots so the large default buffers stay in BSS. */
static struct connection {
    struct connection *tuple_next;
    unsigned tuple_bucket, slot_index;
    uint64_t owner, handle, due, close_by, listener;
    enum tcp_phase phase;
    enum net_link_id interface;
    int64_t error;
    struct uos_tcp_peer peer;
    unsigned char mac[6], hop[4];
    unsigned char target6[16], source6[16], hop6[16];
    uint16_t port, mss;
    unsigned window, congestion, threshold, credit, duplicates;
    uint8_t peer_shift, sack_count;
    bool scaled, sack_permitted, recovery, fast;
    bool timestamp;
    uint32_t ts_recent, last_ack_sent;
    uint64_t ts_recent_at;
    uint32_t recover;
    uint64_t cubic_epoch, rtt_start;
    uint32_t rtt_end;
    unsigned cubic_peak, cubic_k, cubic_tcp, cubic_credit, cubic_acked, rtt;
    bool cubic, rtt_sample, large;
    struct tcp_sack sacks[TCP_SACK_MAX];
    /* una: oldest unacknowledged; next: next new sequence number to send;
     * high: one past the highest sequence number ever sent (retransmit test). */
    uint32_t una, next, high, expect, window_seq, window_ack;
    unsigned tries, tx_bytes, rx_head, rx_bytes, pending_bytes, rx_limit;
    uint32_t newest;
    bool ack, peer_fin, peer_closed_first, write_closed, fin_sent, fin_acked, accepted;
    /* Started by a listener. Stays set through closing and TIME-WAIT, so a
     * new listener can reuse the port; segments still match by 4-tuple. */
    bool passive, v6, reset;
    unsigned char tx[TX_BYTES], rx[RX_BYTES];
    unsigned char pending[RX_BYTES / 8];
} base_slots[BASE_SLOTS];
/* Slot indices are stable for a whole link lifetime, including RX worker batches. */
static struct connection *sockets[MAX_SLOTS] = {&base_slots[0], &base_slots[1], &base_slots[2], &base_slots[3]};
static struct connection *tuples[TUPLE_BUCKETS];
static unsigned slot_count = BASE_SLOTS, slot_limit = BASE_SLOTS;
static void *(*slot_allocate)(size_t);
static void (*slot_release)(void *);
static struct listener {
    uint64_t owner, handle, predecessor;
    unsigned connections, rx_limit;
    uint16_t port;
    /* dual: an IPv6 listener that also accepts IPv4 (task 588). */
    bool v6, dual;
    struct tcp_binding binding;
} listeners[LISTEN_LIMIT];
static struct tcp_link {
    bool online, routed, loopback;
    unsigned char mac[6], ip[4], gateway[4], secret[32];
    uint32_t mask;
    unsigned next;
    uint64_t service_time;
} links[NET_LINK_COUNT];
static uint64_t route_generations[NET_LINK_COUNT];
static uint8_t link_resolvers[NET_LINK_COUNT][4];
static int64_t link_errors[NET_LINK_COUNT];
static struct uos_tcp_stats counters;
static uint64_t generation, isn_sequence;
static bool default_cubic, default_large;
static uint16_t local_port = 49152;
static const unsigned char loop4[4] = {127, 0, 0, 1}, loop6[16] = {[15] = 1};

enum { TRACE_ROWS = 128 };
static struct tcp_trace_row trace_rows[TRACE_ROWS];
static unsigned trace_count, trace_next, trace_overwritten;
static uint16_t trace_port;

void tcp_trace_start(uint16_t port)
{
    trace_count = trace_next = trace_overwritten = 0;
    trace_port = port;
}
void tcp_trace_stop(void) { trace_port = 0; }
unsigned tcp_trace_count(unsigned *overwritten)
{
    *overwritten = trace_overwritten;
    return trace_count;
}
bool tcp_trace_read(unsigned index, struct tcp_trace_row *out)
{
    if (index >= trace_count) { return false; }
    *out = trace_rows[(trace_next + TRACE_ROWS - trace_count + index) % TRACE_ROWS];
    return true;
}
static void trace_tcp(
    enum tcp_trace_kind event, enum net_link_id interface, unsigned direction, unsigned family, const uint8_t *local,
    const uint8_t *peer, uint16_t local_port, uint16_t peer_port, uint32_t seq, uint32_t ack, unsigned flags,
    uint64_t now)
{
    if (!trace_port || (trace_port != local_port && trace_port != peer_port)) { return; }
    struct tcp_trace_row *row = &trace_rows[trace_next];
    *row = (struct tcp_trace_row){
        .time = now,
        .route_generation = route_generations[interface],
        .seq = seq,
        .ack = ack,
        .local_port = local_port,
        .peer_port = peer_port,
        .event = event,
        .interface = interface,
        .direction = direction,
        .flags = flags,
        .family = family};
    size_t bytes = family == 4 ? 4 : 16;
    memcpy(row->local, local, bytes);
    memcpy(row->peer, peer, bytes);
    trace_next = (trace_next + 1) % TRACE_ROWS;
    if (trace_count < TRACE_ROWS) {
        ++trace_count;
    } else {
        ++trace_overwritten;
    }
}
void tcp_trace_policy(
    unsigned direction, unsigned family, const uint8_t *local, const uint8_t *peer, const uint8_t *segment,
    bool allowed, uint64_t now)
{
    if (!trace_port) { return; }
    enum net_link_id interface = NET_LINK_PRIMARY;
    for (enum net_link_id i = NET_LINK_PRIMARY; family == 4 && i < NET_LINK_COUNT; ++i) {
        if (links[i].online && net_equal(local, links[i].ip, 4)) {
            interface = i;
            break;
        }
    }
    bool incoming = direction == UOS_FW_IN;
    trace_tcp(
        allowed ? TCP_TRACE_ALLOW : TCP_TRACE_DROP, interface, direction, family, local, peer,
        net_be16(segment + (incoming ? 2 : 0)), net_be16(segment + (incoming ? 0 : 2)), net_be32(segment + 4),
        net_be32(segment + 8), segment[13], now);
}
static void trace_connection(
    enum tcp_trace_kind event, const struct connection *s, unsigned direction, uint32_t seq, uint32_t ack,
    unsigned flags)
{
    if (!trace_port) { return; }
    const struct tcp_link *link = &links[s->interface];
    trace_tcp(
        event, s->interface, direction, s->v6 ? 6 : 4, s->v6 ? s->source6 : link->ip, s->v6 ? s->target6 : s->peer.ipv4,
        s->port, s->peer.port, seq, ack, flags, link->service_time);
}

static const struct tcp_link *preferred_link(void)
{ return links[NET_LINK_PRIMARY].online ? &links[NET_LINK_PRIMARY] : &links[NET_LINK_WIFI]; }

static bool network_online(void) { return preferred_link()->online; }

bool tcp_configure_slots(unsigned limit, void *(*allocate)(size_t), void (*release)(void *))
{
    if (network_online() || limit < BASE_SLOTS || limit > MAX_SLOTS ||
        (limit > BASE_SLOTS && (!allocate || !release))) {
        return false;
    }
    slot_limit = limit;
    slot_allocate = allocate;
    slot_release = release;
    return true;
}

unsigned tcp_slot_capacity(void) { return slot_limit; }
unsigned tcp_slot_allocated(void) { return slot_count; }

static unsigned tuple_hash(
    enum net_link_id interface, uint16_t local_port, uint16_t remote_port, const uint8_t *remote, const uint8_t *local6)
{
    uint32_t hash = ((uint32_t)local_port << 16) | remote_port;
    hash ^= (uint32_t)interface * 16777619u + (local6 != NULL);
    for (unsigned i = 0; i < (local6 ? 16u : 4u); ++i) { hash = (hash ^ remote[i]) * 16777619u; }
    /* One IPv4 address per interface. IPv6 can bind multiple local addresses. */
    if (local6) {
        for (unsigned i = 0; i < 16; ++i) { hash = (hash ^ local6[i]) * 16777619u; }
    }
    return (hash ^ (hash >> 16)) & (TUPLE_BUCKETS - 1);
}

static void unlink_tuple(struct connection *slot)
{
    if (!slot->tuple_bucket) { return; }
    struct connection **position = &tuples[slot->tuple_bucket - 1];
    while (*position != slot) { position = &(*position)->tuple_next; }
    *position = slot->tuple_next;
    slot->tuple_bucket = 0;
    slot->tuple_next = NULL;
}

static void clear_slot(struct connection *slot)
{
    unsigned index = slot->slot_index;
    unlink_tuple(slot);
    memset(slot, 0, sizeof(*slot));
    slot->slot_index = index;
}

static void index_tuple(struct connection *slot)
{
    const uint8_t *remote = slot->v6 ? slot->target6 : slot->peer.ipv4;
    unsigned bucket = tuple_hash(slot->interface, slot->port, slot->peer.port, remote, slot->v6 ? slot->source6 : NULL);
    struct connection **position = &tuples[bucket];
    /* Keep receive precedence identical if records share a bucket or tuple. */
    while (*position && (*position)->slot_index < slot->slot_index) { position = &(*position)->tuple_next; }
    slot->tuple_bucket = bucket + 1;
    slot->tuple_next = *position;
    *position = slot;
}

static struct connection *find_tuple(
    enum net_link_id interface, uint16_t local_port, uint16_t remote_port, const uint8_t *remote, const uint8_t *local,
    const uint8_t *mac)
{
    bool v6 = local != NULL;
    unsigned bucket = tuple_hash(interface, local_port, remote_port, remote, local);
    for (struct connection *s = tuples[bucket]; s; s = s->tuple_next) {
        if (s->interface == interface && s->v6 == v6 && s->phase >= SYN && s->phase <= TIME_WAIT &&
            s->port == local_port && s->peer.port == remote_port && (!mac || net_equal(s->mac, mac, 6)) &&
            (v6 ? net_equal(s->target6, remote, 16) && net_equal(s->source6, local, 16)
                : net_equal(s->peer.ipv4, remote, 4))) {
            return s;
        }
    }
    return NULL;
}

static struct connection *grow_slot(void)
{
    if (slot_count == slot_limit) { return NULL; }
    struct connection *slot = slot_allocate(sizeof(*slot));
    if (!slot) { return NULL; }
    memset(slot, 0, sizeof(*slot));
    slot->slot_index = slot_count;
    sockets[slot_count++] = slot;
    return slot;
}
static void fail(struct connection *, int64_t);

bool tcp_route4(const uint8_t *peer, enum net_link_id *interface, uint8_t source[4], uint8_t hop[4])
{
    if (!peer || !interface) { return false; }
    unsigned best = 0;
    for (enum net_link_id i = NET_LINK_PRIMARY; i < NET_LINK_COUNT; ++i) {
        const struct tcp_link *l = &links[i];
        unsigned rank = l->online ? net_link_v4_rank(peer, l->ip, l->mask, l->routed, l->loopback) : 0;
        if (rank <= best) { continue; }
        best = rank;
        *interface = i;
    }
    if (!best) { return false; }
    const struct tcp_link *l = &links[*interface];
    if (source) { memcpy(source, net_equal(peer, loop4, 4) ? loop4 : l->ip, 4); }
    if (hop) { memcpy(hop, best == 1 ? l->gateway : peer, 4); }
    return true;
}

uint64_t tcp_route_generation(enum net_link_id interface)
{ return (unsigned)interface < NET_LINK_COUNT ? route_generations[interface] : 0; }
bool tcp_link_info(enum net_link_id interface, struct tcp_link_info *out)
{
    if ((unsigned)interface >= NET_LINK_COUNT || !out) { return false; }
    const struct tcp_link *l = &links[interface];
    *out = (struct tcp_link_info){
        .prefix = net_ipv4_prefix(l->mask),
        .online = l->online,
        .routed = l->routed,
        .generation = route_generations[interface],
        .last_error = link_errors[interface]};
    memcpy(out->address, l->ip, 4);
    memcpy(out->gateway, l->gateway, 4);
    memcpy(out->resolver, link_resolvers[interface], 4);
    return true;
}
void tcp_link_resolver(enum net_link_id interface, const uint8_t *address)
{
    if ((unsigned)interface >= NET_LINK_COUNT) { return; }
    if (address) {
        memcpy(link_resolvers[interface], address, 4);
    } else {
        memset(link_resolvers[interface], 0, 4);
    }
}

void tcp_enable_loopback(void)
{
    struct tcp_link *link = &links[NET_LINK_PRIMARY];
    if (link->online && !link->loopback) {
        link->loopback = true;
        ++route_generations[NET_LINK_PRIMARY];
    }
}
bool tcp_cubic_default(void) { return default_cubic; }
void tcp_set_cubic_default(bool enabled) { default_cubic = enabled; }
bool tcp_large_default(void) { return default_large; }
void tcp_set_large_default(bool enabled) { default_large = enabled; }

void tcp_visit(tcp_emit_socket emit, void *context)
{
    static const unsigned states[] = {0, 2, 2, 3, 1, 6, 7};
    static const unsigned char none[4] = {0};
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner && !listeners[i].v6) {
            emit(
                listeners[i].binding.family ? listeners[i].binding.address : preferred_link()->ip, listeners[i].port,
                none, 0, 10, context);
        }
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *c = sockets[i];
        if (c->phase == FREE || c->v6) { continue; }
        unsigned state = states[c->phase];
        if (c->phase == OPEN) {
            if (c->peer_fin && !c->fin_sent) {
                state = 8;
            } else if (c->peer_fin) {
                state = c->peer_closed_first ? 9 : 11;
            } else if (c->fin_sent) {
                state = c->fin_acked ? 5 : 4;
            }
        }
        emit(links[c->interface].ip, c->port, c->peer.ipv4, c->peer.port, state, context);
    }
}

static bool mac_valid(const unsigned char *p)
{
    static const unsigned char empty[6] = {0};
    return p && !(p[0] & 1) && !net_equal(p, empty, 6);
}
static bool ip_valid(const unsigned char *p) { return p && p[0] && p[0] != 127 && p[0] < 224; }
static bool before(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static unsigned min(unsigned a, unsigned b) { return a < b ? a : b; }
static unsigned max(unsigned a, unsigned b) { return a > b ? a : b; }

static unsigned tx_capacity(const struct connection *s) { return s->large ? TX_BYTES : SMALL_BYTES; }
static unsigned rx_room(const struct connection *s)
{
    unsigned capacity = s->rx_limit ? s->rx_limit : s->large ? RX_BYTES : SMALL_BYTES;
    return min(capacity - s->rx_bytes, s->scaled ? capacity : 65535u);
}
static unsigned window_shift(const struct connection *s) { return s->large ? 2 : 1; }

static unsigned header_size(const struct tcp_packet *s)
{
    unsigned options = s->flags & TCP_SYN ? 4u + 2 * s->sack_permitted + 3 * s->window_scaled
        : s->sack_count                   ? 2u + 8 * s->sack_count
                                          : 0u;
    if (s->timestamp) { options += ((2u - options) & 3u) + 10; }
    return 20 + ((options + 3) & ~3u);
}

size_t tcp_segment_encode(const struct tcp_packet *s, void *buf, size_t capacity)
{
    unsigned header = header_size(s);
    if (!s->local_port || !s->peer_port || !s->flags || (s->flags & ~31u) || header > TCP_HEADER_MAX ||
        capacity < header || s->bytes > UOS_TCP_MAX_BYTES || s->bytes > capacity - header ||
        (s->bytes && !s->payload) || ((s->flags & (TCP_SYN | TCP_RST)) && s->bytes) || s->sack_count > TCP_SACK_MAX ||
        s->window_shift > 14) {
        return 0;
    }
    unsigned char *t = buf;
    memset(t, 0, header);
    net_put16(t, s->local_port);
    net_put16(t + 2, s->peer_port);
    net_put32(t + 4, s->seq);
    net_put32(t + 8, s->ack);
    t[12] = (unsigned char)(header << 2);
    t[13] = (unsigned char)s->flags;
    net_put16(t + 14, s->window);
    unsigned at = 20;
    if (s->flags & TCP_SYN) {
        t[at++] = 2;
        t[at++] = 4;
        net_put16(t + at, UOS_TCP_MAX_BYTES);
        at += 2;
        if (s->sack_permitted) {
            t[at++] = 4;
            t[at++] = 2;
        }
        if (s->window_scaled) {
            t[at++] = 3;
            t[at++] = 3;
            t[at++] = s->window_shift;
        }
    } else if (s->sack_count) {
        t[at++] = 5;
        t[at++] = (unsigned char)(2 + 8 * s->sack_count);
        for (unsigned i = 0; i < s->sack_count; ++i) {
            net_put32(t + at, s->sack[i].left);
            net_put32(t + at + 4, s->sack[i].right);
            at += 8;
        }
    }
    if (s->timestamp) {
        while ((at + 2) & 3u) { t[at++] = 1; }
        t[at++] = 8;
        t[at++] = 10;
        net_put32(t + at, s->ts_value);
        net_put32(t + at + 4, s->ts_echo);
    }
    if (s->bytes) { memcpy(t + header, s->payload, s->bytes); }
    return header + s->bytes;
}

bool tcp_encode(const struct tcp_packet *s, void *out, size_t capacity, size_t *actual)
{
    if (!actual) { return false; }
    *actual = 0;
    if (!s || !out || !mac_valid(s->local_mac) || !ip_valid(s->local_ip) || !ip_valid(s->peer_ip) ||
        net_equal(s->local_ip, s->peer_ip, 4) || s->bytes > UOS_TCP_MAX_BYTES || (s->bytes && !s->payload)) {
        return false;
    }
    if (!s->peer_mac) {
        const struct udp_packet arp = {.local_mac = s->local_mac, .local_ip = s->local_ip, .peer_ip = s->peer_ip};
        return udp_encode(&arp, out, capacity, actual);
    }
    if (!mac_valid(s->peer_mac)) { return false; }
    if (s->sack_count > TCP_SACK_MAX) { return false; }
    unsigned header = header_size(s);
    unsigned length = header + (unsigned)s->bytes, frame = 34 + length;
    if (frame < 60) { frame = 60; }
    if (header > TCP_HEADER_MAX || capacity < frame) { return false; }
    unsigned char *p = out, *v = p + 14, *t = p + 34;
    memset(p, 0, frame);
    memcpy(p, s->peer_mac, 6);
    memcpy(p + 6, s->local_mac, 6);
    net_put16(p + 12, 0x800);
    v[0] = 0x45;
    net_put16(v + 2, 20 + length);
    net_put16(v + 6, 0x4000);
    v[8] = 64;
    v[9] = 6;
    memcpy(v + 12, s->local_ip, 4);
    memcpy(v + 16, s->peer_ip, 4);
    net_put16(v + 10, net_checksum(v, 20, 0));
    if (tcp_segment_encode(s, t, length) != length) { return false; }
    net_put16(t + 16, net_transport_checksum(v, t, length, 6));
    *actual = frame;
    return true;
}

bool tcp_link_up_on(
    enum net_link_id interface, const uint8_t *mac, const uint8_t *ip, const uint8_t *mask, const uint8_t *secret)
{
    if ((unsigned)interface >= NET_LINK_COUNT || !mac_valid(mac) || !ip_valid(ip) || !mask || !secret) { return false; }
    struct tcp_link *l = &links[interface];
    uint32_t m = net_be32(mask), inverse = ~m;
    if (l->online || !m || !inverse || (inverse & (inverse + 1)) || !net_link_v4_subnet(ip, ip, m)) { return false; }
    if (!network_online()) { counters = (struct uos_tcp_stats){.session.generation = counters.session.generation + 1}; }
    memcpy(l->mac, mac, 6);
    memcpy(l->ip, ip, 4);
    memcpy(l->secret, secret, 32);
    l->mask = m;
    l->online = true;
    link_errors[interface] = 0;
    tcp_link_resolver(interface, NULL);
    ++route_generations[interface];
    return true;
}
bool tcp_link_up(
    const unsigned char mac[6], const unsigned char ip[4], const unsigned char mask[4], const unsigned char secret[32])
{ return tcp_link_up_on(NET_LINK_PRIMARY, mac, ip, mask, secret); }

bool tcp_set_gateway_on(enum net_link_id interface, const uint8_t *gateway)
{
    if ((unsigned)interface >= NET_LINK_COUNT || !links[interface].online) { return false; }
    struct tcp_link *l = &links[interface];
    if (gateway && (!net_link_v4_subnet(gateway, l->ip, l->mask) || net_equal(gateway, l->ip, 4))) { return false; }
    if (!gateway && !l->routed) { return true; }
    if (gateway && l->routed && net_equal(gateway, l->gateway, 4)) { return true; }
    if (gateway) {
        memcpy(l->gateway, gateway, 4);
    } else {
        memset(l->gateway, 0, 4);
    }
    l->routed = gateway != NULL;
    ++route_generations[interface];
    return true;
}
bool tcp_set_gateway(const unsigned char gateway[4]) { return tcp_set_gateway_on(NET_LINK_PRIMARY, gateway); }
bool tcp_packet_pending(const struct tcp_packet *p)
{
    if (!p || !network_online()) { return false; }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->phase == FREE || s->v6 || p->local_port != s->port) { continue; }
        if (!p->peer_mac) {
            if (p->peer_ip != s->hop) { continue; }
            return s->phase == ARP;
        }
        if (p->peer_ip != s->peer.ipv4) { continue; }
        if (p->flags == TCP_SYN) { return s->phase == SYN; }
        if (p->flags == (TCP_SYN | TCP_ACK)) { return s->phase == SYN_RCVD && p->seq == s->una && p->ack == s->expect; }
        if ((s->phase != OPEN && s->phase != TIME_WAIT) || p->ack != s->expect) { return false; }
        if (p->flags & TCP_FIN) { return p->seq == s->una; }
        if (p->bytes) { return !before(p->seq, s->una) && p->seq - s->una + p->bytes <= s->tx_bytes; }
        return p->seq == s->next;
    }
    return false;
}
void tcp_link_down_on(enum net_link_id interface)
{
    if ((unsigned)interface >= NET_LINK_COUNT || !links[interface].online) { return; }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->interface == interface && s->phase != FREE && s->owner) {
            trace_connection(TCP_TRACE_LOST, s, 0, s->una, s->expect, 0);
        }
    }
    crypto_wipe(&links[interface], sizeof(links[interface]));
    link_errors[interface] = UOS_ENETDOWN;
    tcp_link_resolver(interface, NULL);
    ++route_generations[interface];
    if (!network_online()) {
        memset(tuples, 0, sizeof(tuples));
        memset(base_slots, 0, sizeof(base_slots));
        while (slot_count > BASE_SLOTS) {
            --slot_count;
            crypto_wipe(sockets[slot_count], sizeof(*sockets[slot_count]));
            slot_release(sockets[slot_count]);
            sockets[slot_count] = NULL;
        }
        memset(listeners, 0, sizeof(listeners));
        return;
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->interface == interface && s->phase != FREE) { fail(s, UOS_ENETDOWN); }
    }
    if (interface == NET_LINK_PRIMARY) {
        for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
            if (listeners[i].v6 && !listeners[i].binding.family) { memset(&listeners[i], 0, sizeof(listeners[i])); }
        }
    }
}
void tcp_link_down(void) { tcp_link_down_on(NET_LINK_PRIMARY); }

static struct connection *lookup(uint64_t owner, uint64_t handle)
{
    if (!owner || !handle) { return NULL; }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->owner == owner && s->handle == handle && (!s->listener || s->accepted)) { return sockets[i]; }
    }
    return NULL;
}
static struct listener *find_listener(uint64_t owner, uint64_t handle)
{
    if (!owner || !handle) { return NULL; }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner == owner && listeners[i].handle == handle) { return &listeners[i]; }
    }
    return NULL;
}
static bool port_used(uint16_t port)
{
    for (unsigned i = 0; i < slot_count; ++i) {
        if (sockets[i]->phase != FREE && sockets[i]->port == port) { return true; }
    }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner && listeners[i].port == port) { return true; }
    }
    return false;
}
static unsigned owned(uint64_t owner)
{
    unsigned n = 0;
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        n += s->owner == owner && (!s->listener || s->accepted);
    }
    return n;
}
/* RFC 6528: ISN = M + F(local address, local port, remote address, remote
 * port, secret). F is a keyed hash of the connection, so an off-path host
 * cannot predict another connection's ISN. M advances once every 4 us (250
 * per millisecond of now), plus a counter so two connections opened within
 * the same millisecond still differ, and a reused 4-tuple starts ahead of
 * the old connection's sequence space. */
static bool initial_sequence(
    const struct tcp_link *l, const void *local, const void *remote, size_t address_bytes, uint16_t local_port,
    uint16_t remote_port, uint64_t now, uint32_t *isn)
{
    const unsigned char ports[4] = {
        (unsigned char)(local_port >> 8), (unsigned char)local_port, (unsigned char)(remote_port >> 8),
        (unsigned char)remote_port};
    unsigned char hash[32];
    const struct crypto_span input[] = {{local, address_bytes}, {remote, address_bytes}, {ports, sizeof(ports)}};
    if (!hmac_sha256(l->secret, sizeof(l->secret), input, 3, hash)) { return false; }
    *isn = net_be32(hash) + (uint32_t)(now * 250) + (uint32_t)++isn_sequence;
    crypto_wipe(hash, sizeof(hash));
    return true;
}
static bool assign_sequence(
    struct connection *slot, const struct tcp_link *l, const void *local, const void *remote, size_t address_bytes,
    uint64_t now)
{
    uint32_t isn;
    if (!initial_sequence(l, local, remote, address_bytes, slot->port, slot->peer.port, now, &isn)) {
        clear_slot(slot);
        return false;
    }
    slot->una = slot->next = slot->high = isn;
    return true;
}
/* With no free slot, give a new connection the TIME-WAIT slot closest to
 * expiry, as small stacks such as lwIP do. TIME-WAIT only protects its own
 * 4-tuple from late duplicates; a side that closes first (an SSH or HTTP
 * server) otherwise holds every slot for 60 s after a burst of sessions. */
static struct connection *reuse_time_wait(void)
{
    struct connection *oldest = NULL;
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->phase == TIME_WAIT && !s->owner && (!oldest || s->close_by < oldest->close_by)) { oldest = s; }
    }
    if (oldest) { clear_slot(oldest); }
    return oldest;
}
static struct connection *open_slot(enum net_link_id interface, uint64_t owner, uint64_t now)
{
    struct connection *slot = NULL;
    for (unsigned i = 0; i < slot_count && !slot; ++i) {
        if (sockets[i]->phase == FREE) {
            slot = sockets[i];
            slot->slot_index = i;
        }
    }
    if (owned(owner) >= slot_limit - 1 || generation == INT64_MAX) { return NULL; }
    if (!slot) { slot = grow_slot(); }
    if (!slot) { slot = reuse_time_wait(); }
    if (!slot) { return NULL; }
    do {
        local_port = local_port == 65535 ? 49152 : local_port + 1;
    } while (port_used(local_port));
    uint64_t handle = ++generation;
    clear_slot(slot);
    slot->large = default_large;
    slot->interface = interface;
    slot->phase = ARP;
    slot->owner = owner;
    slot->handle = handle;
    slot->port = local_port;
    slot->mss = UOS_TCP_MAX_BYTES;
    slot->due = now;
    return slot;
}
int64_t tcp_open(uint64_t owner, const struct uos_tcp_peer *peer, uint64_t now)
{
    if (!owner || !peer || !peer->port || peer->reserved) { return UOS_ERROR; }
    if (!network_online()) { return UOS_ENETDOWN; }
    enum net_link_id interface;
    uint8_t hop[4];
    if (!tcp_route4(peer->ipv4, &interface, NULL, hop)) { return UOS_EHOSTUNREACH; }
    struct connection *slot = open_slot(interface, owner, now);
    if (!slot) { return UOS_ENOSPC; }
    slot->peer = *peer;
    if (!assign_sequence(slot, &links[interface], links[interface].ip, peer->ipv4, 4, now)) { return UOS_ENOSPC; }
    memcpy(slot->hop, hop, 4);
    if (net_equal(peer->ipv4, loop4, 4)) {
        slot->phase = SYN;
        memcpy(slot->mac, links[interface].mac, 6);
    }
    index_tuple(slot);
    return (int64_t)slot->handle;
}
int64_t
tcp_open6(uint64_t owner, const struct uos_ipv6_peer *peer, const uint8_t *source, const uint8_t *hop, uint64_t now)
{
    if (!owner || !peer || !peer->port || peer->local_port || !source || !hop) { return UOS_ERROR; }
    if (!links[NET_LINK_PRIMARY].online) { return UOS_ENETDOWN; }
    struct connection *slot = open_slot(NET_LINK_PRIMARY, owner, now);
    if (!slot) { return UOS_ENOSPC; }
    slot->v6 = true;
    slot->peer.port = peer->port;
    if (!assign_sequence(slot, &links[NET_LINK_PRIMARY], source, peer->address, 16, now)) { return UOS_ENOSPC; }
    memcpy(slot->target6, peer->address, 16);
    memcpy(slot->source6, source, 16);
    memcpy(slot->hop6, hop, 16);
    if (links[NET_LINK_PRIMARY].loopback && net_equal(peer->address, loop6, 16)) {
        slot->phase = SYN;
        memcpy(slot->mac, links[NET_LINK_PRIMARY].mac, 6);
    }
    index_tuple(slot);
    return (int64_t)slot->handle;
}
static bool binding_equal(const struct tcp_binding *a, const struct tcp_binding *b)
{
    return a->family == b->family &&
        (!a->family || (a->interface == b->interface && net_equal(a->address, b->address, a->family == 6 ? 16 : 4)));
}
int64_t tcp_listen_bound(
    uint64_t owner, uint16_t port, bool v6, unsigned connections, unsigned bytes, uint64_t predecessor,
    const struct tcp_binding *binding)
{
    const struct tcp_binding wildcard = {0};
    if (!binding) { binding = &wildcard; }
    if (!owner || !port) { return UOS_ERROR; }
    if (binding->family) {
        if (binding->family != (v6 ? 6 : 4) || binding->interface >= NET_LINK_COUNT ||
            (v6 && binding->interface != NET_LINK_PRIMARY)) {
            return UOS_EACCES;
        }
        const struct tcp_link *link = &links[binding->interface];
        if (!link->online) { return UOS_ENETDOWN; }
        if (!v6 && !net_equal(binding->address, link->ip, 4) &&
            !(link->loopback && net_equal(binding->address, loop4, 4))) {
            return UOS_EACCES;
        }
    } else if (!(v6 ? links[NET_LINK_PRIMARY].online : network_online())) {
        return UOS_ENETDOWN;
    }
    /* Accepted connections keep the port but match by their full 4-tuple
     * first, so only listeners and active opens conflict. */
    if ((connections == 0) != (bytes == 0) || connections > (slot_limit - 1) ||
        (connections &&
         (bytes / connections < 512 || bytes % 4 || bytes / connections > (default_large ? RX_BYTES : SMALL_BYTES)))) {
        return UOS_ERROR;
    }
    bool found = false;
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        const struct listener *l = &listeners[i];
        if (!l->owner || l->port != port || (l->v6 != v6 && !l->dual)) { continue; }
        bool match = binding_equal(binding, &l->binding);
        if (!match && binding->family && l->binding.family) { continue; }
        if (!match || !predecessor || l->owner != predecessor || l->predecessor) { return UOS_EBUSY; }
        found = true;
    }
    if (predecessor && (!found || owner == predecessor)) { return UOS_ENOENT; }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->phase != FREE && s->v6 == v6 && !s->passive && s->port == port) { return UOS_EBUSY; }
    }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner) { continue; }
        if (generation == INT64_MAX) { return UOS_ENOSPC; }
        listeners[i] = (struct listener){
            .owner = owner,
            .handle = ++generation,
            .predecessor = predecessor,
            .connections = connections,
            .rx_limit = connections ? (bytes / connections) & ~3u : 0,
            .port = port,
            .v6 = v6,
            .binding = *binding};
        return (int64_t)listeners[i].handle;
    }
    return UOS_ENOSPC;
}
int64_t tcp_listen_config(uint64_t owner, uint16_t port, unsigned connections, unsigned bytes, uint64_t predecessor)
{ return tcp_listen_bound(owner, port, false, connections, bytes, predecessor, NULL); }
int64_t tcp_listen(uint64_t owner, uint16_t port) { return tcp_listen_bound(owner, port, false, 0, 0, 0, NULL); }
int64_t tcp_listen6(uint64_t owner, uint16_t port) { return tcp_listen_bound(owner, port, true, 0, 0, 0, NULL); }
/* One listener for both families: the port must be free for IPv4 as well. */
int64_t tcp_listen_dual(uint64_t owner, uint16_t port)
{
    if (!owner || !port) { return UOS_ERROR; }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner && listeners[i].port == port) { return UOS_EBUSY; }
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->phase != FREE && !s->passive && s->port == port) { return UOS_EBUSY; }
    }
    int64_t handle = tcp_listen_bound(owner, port, true, 0, 0, 0, NULL);
    for (unsigned i = 0; handle > 0 && i < LISTEN_LIMIT; ++i) {
        if (listeners[i].handle == (uint64_t)handle) { listeners[i].dual = true; }
    }
    return handle;
}
int64_t tcp_accept(uint64_t owner, uint64_t listener)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    const struct listener *entry = find_listener(owner, listener);
    if (!entry) { return UOS_EBADF; }
    if (entry->binding.family && !links[entry->binding.interface].online) { return UOS_ENETDOWN; }
    if (entry->predecessor) { return UOS_EAGAIN; }
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->listener != listener || s->accepted || s->phase != OPEN || s->owner != owner) { continue; }
        if (owned(owner) >= (slot_limit - 1) || generation == INT64_MAX) { return UOS_ENOSPC; }
        s->accepted = true;
        s->handle = ++generation;
        return (int64_t)s->handle;
    }
    return UOS_EAGAIN;
}
static int64_t result(const struct connection *s)
{ return s->phase == FAILED ? s->error : s->phase == OPEN ? 0 : UOS_EAGAIN; }
int64_t tcp_status(uint64_t owner, uint64_t handle)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    if (find_listener(owner, handle)) { return 0; }
    const struct connection *s = lookup(owner, handle);
    return s ? result(s) : UOS_EBADF;
}
int64_t tcp_write(uint64_t owner, uint64_t handle, const void *data, size_t n)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    if (result(s)) { return result(s); }
    if (n > UOS_TCP_MAX_BYTES || (n && !data)) { return UOS_EMSGSIZE; }
    if (!n) { return 0; }
    if (s->write_closed) { return UOS_EPIPE; }
    /* All or nothing: a successful write queued every byte. */
    if (n > tx_capacity(s) - s->tx_bytes) { return UOS_EAGAIN; }
    memcpy(s->tx + s->tx_bytes, data, n);
    s->tx_bytes += (unsigned)n;
    return (int64_t)n;
}
int64_t tcp_write_from(uint64_t owner, uint64_t handle, size_t bytes, tcp_fill fill, void *context)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    int64_t status = result(s);
    if (status) { return status; }
    if (s->write_closed) { return UOS_EPIPE; }
    if (!bytes) { return 0; }
    size_t room = tx_capacity(s) - s->tx_bytes;
    if (!room) { return UOS_EAGAIN; }
    if (bytes > room) { bytes = room; }
    int64_t written = fill(context, s->tx + s->tx_bytes, bytes);
    if (written > (int64_t)bytes) { return UOS_ERROR; }
    if (written > 0) { s->tx_bytes += (unsigned)written; }
    return written;
}
int64_t tcp_read(uint64_t owner, uint64_t handle, void *data, size_t n)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    if (result(s)) { return result(s); }
    if (n > UOS_TCP_MAX_BYTES || (n && !data)) { return UOS_EMSGSIZE; }
    if (!n) { return 0; }
    unsigned count = min((unsigned)n, s->rx_bytes);
    if (!count) { return s->peer_fin ? 0 : UOS_EAGAIN; }
    unsigned first = min(count, RX_BYTES - s->rx_head);
    memcpy(data, s->rx + s->rx_head, first);
    memcpy((unsigned char *)data + first, s->rx, count - first);
    memset(s->rx + s->rx_head, 0, first);
    memset(s->rx, 0, count - first);
    s->rx_head = (s->rx_head + count) % RX_BYTES;
    s->rx_bytes -= count;
    s->ack = true;
    return count;
}
unsigned tcp_ready(uint64_t owner, uint64_t handle)
{
    if (!network_online()) { return UOS_EVENT_HANGUP; }
    const struct listener *listener = find_listener(owner, handle);
    if (listener) {
        if (listener->binding.family && !links[listener->binding.interface].online) {
            return UOS_EVENT_ERROR | UOS_EVENT_HANGUP;
        }
        for (unsigned i = 0; i < slot_count; ++i) {
            const struct connection *s = sockets[i];
            if (s->listener == handle && !s->accepted && s->phase == OPEN) { return UOS_EVENT_READ; }
        }
        return 0;
    }
    const struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EVENT_HANGUP; }
    if (s->phase == FAILED) { return UOS_EVENT_ERROR | (s->error == UOS_ENETDOWN ? UOS_EVENT_HANGUP : 0); }
    if (s->phase != OPEN) { return 0; }
    unsigned ready = s->rx_bytes || s->peer_fin ? UOS_EVENT_READ : 0;
    if (s->fin_acked) { ready |= UOS_EVENT_FIN_ACK; }
    if (s->write_closed) { return ready | UOS_EVENT_WRITE_CLOSED; }
    return tx_capacity(s) - s->tx_bytes >= UOS_TCP_MAX_BYTES ? ready | UOS_EVENT_WRITE : ready;
}
int64_t tcp_shutdown_write(uint64_t owner, uint64_t handle)
{
    if (!network_online()) { return UOS_ENETDOWN; }
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    int64_t status = result(s);
    if (status) { return status; }
    s->write_closed = true;
    return 0;
}
static void detach(struct connection *s, uint64_t now)
{
    if (s->phase != OPEN) {
        clear_slot(s);
        return;
    }
    s->write_closed = true;
    s->accepted = false;
    s->listener = 0;
    s->owner = 0;
    s->close_by = now + CLOSE_MS;
    s->rx_bytes = 0;
    s->ack = true;
    memset(s->rx, 0, sizeof(s->rx));
}
static void close_listener(struct listener *l, uint64_t now)
{
    /* Connections not yet accepted close with the listener. */
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->listener == l->handle && !s->accepted) { detach(s, now); }
    }
    memset(l, 0, sizeof(*l));
}

bool tcp_publish_listener(uint64_t owner, uint64_t predecessor, uint16_t port, uint64_t now)
{
    struct listener *old = NULL, *candidate = NULL;
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        struct listener *l = &listeners[i];
        if (l->port != port || l->v6) { continue; }
        if (l->owner == predecessor && !l->predecessor) { old = l; }
        if (l->owner == owner && l->predecessor == predecessor) { candidate = l; }
    }
    if (!old || !candidate) { return false; }
    /* Accepted connections keep their original owner and tuple. */
    close_listener(old, now);
    candidate->predecessor = 0;
    return true;
}
int64_t tcp_close(uint64_t owner, uint64_t handle, uint64_t now)
{
    struct listener *l = find_listener(owner, handle);
    if (l) {
        close_listener(l, now);
        return 0;
    }
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    detach(s, now);
    return 0;
}
int64_t tcp_abort(uint64_t owner, uint64_t handle, uint64_t now)
{
    struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    if (s->phase == OPEN) {
        s->reset = true;
        s->owner = 0;
        s->close_by = now + RTO_MS;
    } else {
        clear_slot(s);
    }
    return 0;
}
void tcp_close_owner(uint64_t owner, uint64_t now)
{
    if (!owner) { return; }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) {
        if (listeners[i].owner == owner) { close_listener(&listeners[i], now); }
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        if (sockets[i]->owner == owner) { detach(sockets[i], now); }
    }
}
unsigned tcp_open_count(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < slot_count; ++i) { n += sockets[i]->owner != 0; }
    for (unsigned i = 0; i < LISTEN_LIMIT; ++i) { n += listeners[i].owner != 0; }
    return n;
}
void tcp_stats(struct uos_tcp_stats *out)
{
    *out = counters;
    out->session.limit = slot_limit;
    const struct tcp_link *l = preferred_link();
    out->session.online = l->online;
    if (l->online) {
        memcpy(out->session.ipv4, l->ip, 4);
        out->session.prefix = net_ipv4_prefix(l->mask);
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->phase == FREE) { continue; }
        ++out->session.used;
        switch (s->phase) {
            case ARP:
            case SYN:
            case SYN_RCVD: ++out->connecting; break;
            case OPEN:
                if (s->owner) {
                    ++out->established;
                } else {
                    ++out->closing;
                }
                break;
            case TIME_WAIT: ++out->time_wait; break;
            case FAILED: ++out->failed; break;
            default: break;
        }
    }
}
int64_t tcp_socket_info(uint64_t owner, uint64_t handle, struct uos_socket_info *out)
{
    const struct listener *l = find_listener(owner, handle);
    if (l) {
        *out = (struct uos_socket_info){
            .version = UOS_SOCKET_INFO_VERSION,
            .state = UOS_SOCKET_LISTENING,
            .ready = tcp_ready(owner, handle),
            .local_port = l->port};
        return 0;
    }
    const struct connection *s = lookup(owner, handle);
    if (!s) { return UOS_EBADF; }
    *out = (struct uos_socket_info){
        .version = UOS_SOCKET_INFO_VERSION,
        .state = s->phase == OPEN ? UOS_SOCKET_ESTABLISHED
            : s->phase == FAILED  ? UOS_SOCKET_FAILED
                                  : UOS_SOCKET_CONNECTING,
        .ready = tcp_ready(owner, handle),
        .error = s->error,
        .tx_bytes = s->tx_bytes,
        .rx_bytes = s->rx_bytes,
        .local_port = s->port,
        .peer_port = s->peer.port};
    if (s->tx_bytes) { out->flags |= UOS_SOCKET_TX_PENDING; }
    if (s->rx_bytes) { out->flags |= UOS_SOCKET_RX_PENDING; }
    if (s->peer_fin) { out->flags |= UOS_SOCKET_PEER_FIN; }
    memcpy(out->peer_ip, s->peer.ipv4, 4);
    return 0;
}
static void fail(struct connection *s, int64_t error)
{
    link_errors[s->interface] = error;
    if (error == UOS_EHOSTUNREACH) { ++counters.arp_failures; }
    if (error == UOS_ECONNRESET) { ++counters.resets; }
    if (error == UOS_ETIMEDOUT) { ++counters.timeouts; }
    /* A connection that was never accepted has no owner to report to. */
    bool reported = s->owner && (!s->listener || s->accepted);
    unlink_tuple(s);
    memset(s->tx, 0, sizeof(s->tx));
    memset(s->rx, 0, sizeof(s->rx));
    s->phase = reported ? FAILED : FREE;
    s->error = error;
    s->tx_bytes = s->rx_bytes = 0;
    if (!reported) { clear_slot(s); }
}
static void receive_arp(enum net_link_id interface, const unsigned char *p)
{
    const struct tcp_link *l = &links[interface];
    const unsigned char *a = p + 14;
    if (net_be16(a) != 1 || net_be16(a + 2) != 0x800 || a[4] != 6 || a[5] != 4 || net_be16(a + 6) != 2 ||
        !net_equal(a + 8, p + 6, 6) || !net_equal(a + 18, l->mac, 6) || !net_equal(a + 24, l->ip, 4)) {
        return;
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->interface == interface && !s->v6 && s->phase == ARP && s->tries && net_equal(a + 14, s->hop, 4)) {
            memcpy(s->mac, a + 8, 6);
            s->phase = SYN;
            s->due = s->tries = 0;
        }
    }
}
struct syn_options {
    unsigned mss, shift;
    bool scaled, sack, timestamp;
    uint32_t ts_value;
};
static bool read_syn(const unsigned char *t, unsigned header, struct syn_options *out)
{
    *out = (struct syn_options){.mss = UOS_TCP_MAX_BYTES};
    for (unsigned at = 20; at < header;) {
        unsigned kind = t[at++];
        if (!kind) { break; }
        if (kind == 1) { continue; }
        if (at == header || t[at] < 2 || t[at] > header - at + 1) { return false; }
        if (kind == 2) {
            if (t[at] != 4 || !net_be16(t + at + 1)) { return false; }
            out->mss = min(out->mss, net_be16(t + at + 1));
        } else if (kind == 3) {
            if (t[at] != 3 || out->scaled) { return false; }
            out->scaled = true;
            out->shift = min(14, t[at + 1]);
        } else if (kind == 4) {
            if (t[at] != 2 || out->sack) { return false; }
            out->sack = true;
        } else if (kind == 8) {
            if (t[at] != 10 || out->timestamp) { return false; }
            out->timestamp = true;
            out->ts_value = net_be32(t + at + 1);
        }
        at += t[at] - 1;
    }
    return true;
}
static void setup_congestion(struct connection *s, const struct syn_options *options)
{
    s->mss = (uint16_t)options->mss;
    s->scaled = options->scaled;
    s->peer_shift = (uint8_t)options->shift;
    s->sack_permitted = options->sack;
    s->timestamp = options->timestamp;
    s->ts_recent = options->ts_value;
    s->ts_recent_at = links[s->interface].service_time;
    s->congestion = min(10u * s->mss, max(2u * s->mss, 14600));
    s->threshold = 65535;
    s->cubic = default_cubic;
}

/* Timestamp options remain mandatory after negotiation (except RST).
 * Reject malformed options and stale timestamps in the PAWS validity
 * interval; an idle connection can recover after the 24-day aging limit. */
static bool read_timestamp(const unsigned char *t, unsigned header, uint32_t *value, uint32_t *echo)
{
    bool found = false;
    for (unsigned at = 20; at < header;) {
        unsigned kind = t[at++];
        if (!kind) { break; }
        if (kind == 1) { continue; }
        if (at == header || t[at] < 2 || t[at] > header - at + 1) { return false; }
        if (kind == 8) {
            if (found || t[at] != 10) { return false; }
            found = true;
            *value = net_be32(t + at + 1);
            *echo = net_be32(t + at + 5);
        }
        at += t[at] - 1;
    }
    return found;
}

static bool timestamp_valid(const struct connection *s, uint32_t value, uint64_t now)
{ return now - s->ts_recent_at >= 24ULL * 24 * 60 * 60 * 1000 || !before(value, s->ts_recent); }
static unsigned congestion_loss(struct connection *s)
{
    unsigned flight = s->high - s->una;
    if (!s->cubic) { return max(flight / 2, 2u * s->mss); }
    unsigned window = min(s->congestion, flight);
    /* RFC 9438 fast convergence and multiplicative decrease (beta=0.7). */
    s->cubic_peak = window < s->cubic_peak ? window * 85 / 100 : window;
    s->cubic_epoch = s->cubic_credit = s->cubic_acked = 0;
    return max(window * 7 / 10, 2u * s->mss);
}
static void cubic_grow(struct connection *s, unsigned count)
{
    uint64_t service_time = links[s->interface].service_time;
    uint64_t now = service_time ? service_time : 1;
    if (!s->cubic_epoch) {
        s->cubic_epoch = now;
        s->cubic_tcp = s->congestion;
        unsigned above = s->cubic_peak - min(s->cubic_peak, s->congestion);
        uint64_t cube = (uint64_t)above * 2500000000ULL / s->mss;
        unsigned low = 0, high = 12000;
        while (low < high) {
            unsigned mid = (low + high + 1) / 2;
            if ((uint64_t)mid * mid * mid <= cube) {
                low = mid;
            } else {
                high = mid - 1;
            }
        }
        s->cubic_k = low;
        s->cubic_peak = max(s->cubic_peak, s->congestion);
    }
    uint64_t elapsed = now - s->cubic_epoch + max(s->rtt, 1);
    int64_t t = (int64_t)(elapsed < 12000 ? elapsed : 12000) - s->cubic_k;
    int64_t target = (int64_t)s->cubic_peak + t * t * t * (2u * s->mss) / 5000000000LL;
    unsigned limit = tx_capacity(s) + 3u * s->mss;
    unsigned window = target < (int64_t)s->congestion ? s->congestion : (unsigned)target;
    /* Reno-friendly estimate uses alpha=3*(1-beta)/(1+beta)=9/17. */
    s->cubic_acked += count;
    if (s->cubic_acked >= s->cubic_tcp) {
        s->cubic_acked -= s->cubic_tcp;
        s->cubic_tcp = min(s->cubic_tcp + max(1, 9u * s->mss / 17), limit);
    }
    window = min(max(window, s->cubic_tcp), min(limit, s->congestion + max(s->mss, s->congestion / 2)));
    if (window > s->congestion) {
        s->cubic_credit += (window - s->congestion) * count;
        unsigned increase = s->cubic_credit / s->congestion;
        s->cubic_credit %= s->congestion;
        s->congestion += increase;
    }
}
static void receive_sacks(struct connection *s, const unsigned char *t, unsigned header, uint32_t ack)
{
    if (!s->sack_permitted) { return; }
    for (unsigned at = 20; at < header;) {
        unsigned kind = t[at++];
        if (!kind) { return; }
        if (kind == 1) { continue; }
        if (at == header || t[at] < 2 || t[at] > header - at + 1) { return; }
        unsigned length = t[at];
        if (kind == 5 && length >= 10 && length <= 34 && (length - 2) % 8 == 0) {
            s->sack_count = 0;
            for (unsigned j = at + 1; j < at + length - 1; j += 8) {
                uint32_t left = net_be32(t + j), right = net_be32(t + j + 4);
                if (before(ack, left) && before(left, right) && !before(s->high, right)) {
                    s->sacks[s->sack_count++] = (struct tcp_sack){left, right};
                }
            }
            return;
        }
        at += length - 1;
    }
}
static void duplicate_ack(struct connection *s)
{
    if (++s->duplicates == 3 && !s->recovery) {
        s->threshold = congestion_loss(s);
        s->congestion = s->threshold + 3u * s->mss;
        s->recovery = s->fast = true;
        s->recover = s->high;
    } else if (s->recovery) {
        s->congestion = min(s->congestion + s->mss, tx_capacity(s) + 3u * s->mss);
    }
}
static void acknowledge(struct connection *s, uint32_t ack, uint32_t timestamp_echo)
{
    unsigned count = ack - s->una;
    s->una = ack;
    s->tries = 0;
    s->due = 0;
    if (s->fin_sent) {
        s->fin_acked = true;
        __atomic_fetch_add(&counters.fin_acked, 1, __ATOMIC_RELAXED);
        return;
    }
    if (count > s->tx_bytes) { count = s->tx_bytes; }
    uint32_t timestamp_rtt = (uint32_t)links[s->interface].service_time - timestamp_echo;
    if (s->timestamp && timestamp_echo && timestamp_rtt <= RTO_MS) {
        unsigned sample = max(1, timestamp_rtt);
        s->rtt = s->rtt ? (7 * s->rtt + sample) / 8 : sample;
        s->rtt_sample = false;
    } else if (s->rtt_sample && !before(ack, s->rtt_end)) {
        uint64_t delta = links[s->interface].service_time - s->rtt_start;
        unsigned sample = delta > RTO_MS ? RTO_MS : max(1, (unsigned)delta);
        s->rtt = s->rtt ? (7 * s->rtt + sample) / 8 : sample;
        s->rtt_sample = false;
    }
    s->duplicates = 0;
    if (s->recovery) {
        if (before(ack, s->recover)) {
            s->congestion = max(s->congestion - min(s->congestion, count), s->mss);
            if (count >= s->mss) { s->congestion += s->mss; }
            s->fast = true;
        } else {
            s->congestion = min(s->threshold, max(s->high - ack, s->mss) + s->mss);
            s->fast = s->recovery = false;
        }
    } else if (s->congestion < s->threshold) {
        s->congestion += min(count, s->mss);
    } else if (s->cubic) {
        cubic_grow(s, count);
    } else {
        s->credit += count;
        if (s->credit >= s->congestion) {
            s->credit -= s->congestion;
            s->congestion += s->mss;
        }
    }
    s->congestion = min(s->congestion, tx_capacity(s) + 3u * s->mss);
    memmove(s->tx, s->tx + count, s->tx_bytes - count);
    memset(s->tx + s->tx_bytes - count, 0, count);
    s->tx_bytes -= count;
    /* After a go-back-N rewind, never resend data the peer now holds. */
    if (before(s->next, s->una)) { s->next = s->una; }
}
static bool pending_byte(const struct connection *s, uint32_t seq)
{
    unsigned i = seq % RX_BYTES;
    return (s->pending[i / 8] & (1u << (i % 8))) != 0;
}

static void
receive_payload(struct connection *s, const unsigned char *payload, uint32_t seq, unsigned bytes, unsigned flags)
{
    s->ack = true;
    if (s->peer_fin) { return; }
    unsigned skip = before(seq, s->expect) ? s->expect - seq : 0;
    if (skip > bytes) { return; }
    seq += skip;
    payload += skip;
    bytes -= skip;
    unsigned offset = seq - s->expect, room = rx_room(s);
    if (offset >= room) { return; }
    unsigned accepted = min(bytes, room - offset);
    if (offset) {
        if (!s->owner || !s->sack_permitted || !accepted) { return; }
        for (unsigned i = 0; i < accepted; ++i) {
            unsigned index = (seq + i) % RX_BYTES;
            if (pending_byte(s, seq + i)) { continue; }
            s->pending[index / 8] |= (unsigned char)(1u << (index % 8));
            ++s->pending_bytes;
            s->rx[(s->rx_head + s->rx_bytes + offset + i) % RX_BYTES] = payload[i];
        }
        s->newest = seq;
        return;
    }
    unsigned contiguous = accepted;
    if (s->owner) {
        if (!s->pending_bytes) {
            unsigned tail = (s->rx_head + s->rx_bytes) % RX_BYTES;
            unsigned first = min(accepted, RX_BYTES - tail);
            memcpy(s->rx + tail, payload, first);
            memcpy(s->rx, payload + first, accepted - first);
        } else {
            for (unsigned i = 0; i < accepted; ++i) {
                if (!pending_byte(s, seq + i)) { s->rx[(s->rx_head + s->rx_bytes + i) % RX_BYTES] = payload[i]; }
            }
            while (contiguous < room && pending_byte(s, seq + contiguous)) { ++contiguous; }
            for (unsigned i = 0; i < contiguous && s->pending_bytes; ++i) {
                unsigned index = (seq + i) % RX_BYTES;
                if (pending_byte(s, seq + i)) {
                    s->pending[index / 8] &= (unsigned char)~(1u << (index % 8));
                    --s->pending_bytes;
                }
            }
        }
        s->rx_bytes += contiguous;
        __atomic_fetch_add(&counters.bytes_rx, contiguous, __ATOMIC_RELAXED);
    }
    s->expect += contiguous;
    if ((flags & TCP_FIN) && contiguous == bytes && rx_room(s) != 0) {
        ++s->expect;
        s->peer_fin = true;
        s->peer_closed_first = !s->fin_sent;
    }
}
static void receive_segment(struct connection *s, const unsigned char *t, unsigned header, unsigned bytes)
{
    unsigned flags = t[13];
    uint32_t seq = net_be32(t + 4), ack = net_be32(t + 8);
    if (s->phase == SYN) {
        if (s->una == s->next || !(flags & TCP_ACK) || ack != s->next) { return; }
        if (flags & TCP_RST) {
            fail(s, UOS_ECONNRESET);
            return;
        }
        struct syn_options options;
        if (!(flags & TCP_SYN) || (flags & TCP_FIN) || bytes || !read_syn(t, header, &options)) { return; }
        setup_congestion(s, &options);
        trace_connection(TCP_TRACE_OPEN, s, UOS_FW_IN, seq, ack, flags);
        s->phase = OPEN;
        s->una = s->high = ack;
        s->next = ack;
        s->expect = seq + 1;
        s->last_ack_sent = s->expect;
        s->tries = 0;
        s->due = 0;
        s->window = (uint16_t)net_be16(t + 14);
        s->window_seq = seq;
        s->window_ack = ack;
        s->ack = true;
        return;
    }
    uint32_t timestamp_value = 0, timestamp_echo = 0;
    uint64_t now = links[s->interface].service_time;
    if (s->timestamp && !(flags & TCP_RST)) {
        if (!read_timestamp(t, header, &timestamp_value, &timestamp_echo)) { return; }
        if (!timestamp_valid(s, timestamp_value, now)) {
            if (s->phase == OPEN || s->phase == TIME_WAIT) { s->ack = true; }
            return;
        }
    }
    if (s->phase == SYN_RCVD) {
        if (flags & TCP_RST) {
            if (seq == s->expect) { clear_slot(s); }
            return;
        }
        if (flags & TCP_SYN) {
            /* A retransmitted SYN means our SYN-ACK was lost: resend now. */
            if (!(flags & TCP_ACK) && seq + 1 == s->expect) { s->due = 0; }
            return;
        }
        if (!(flags & TCP_ACK) || ack != s->next || seq != s->expect || s->una == s->next) { return; }
        trace_connection(TCP_TRACE_OPEN, s, UOS_FW_IN, seq, ack, flags);
        s->phase = OPEN;
        s->una = s->high = ack;
        s->tries = 0;
        s->due = 0;
        s->window = net_be16(t + 14) << s->peer_shift;
        s->window_seq = seq;
        s->window_ack = ack;
        /* The handshake ACK may also carry data; continue below. */
    }
    if (s->phase == TIME_WAIT || (s->fin_acked && s->peer_fin)) {
        if ((flags & (TCP_SYN | TCP_RST | TCP_FIN)) == TCP_FIN && seq + bytes + 1 == s->expect) { s->ack = true; }
        return;
    }
    if (s->phase != OPEN) { return; }
    if (flags & TCP_RST) {
        if (seq == s->expect) {
            fail(s, UOS_ECONNRESET);
        } else if (!before(seq, s->expect) && seq - s->expect < rx_room(s)) {
            s->ack = true;
        }
        return;
    }
    if ((flags & TCP_SYN) || before(s->high, ack) || (before(s->expect, seq) && seq - s->expect >= rx_room(s))) {
        s->ack = true;
        return;
    }
    if (!(flags & TCP_ACK)) { return; }
    uint32_t end = seq + bytes + (unsigned)((flags & TCP_FIN) != 0);
    if (before(end, s->expect) || (end == s->expect && seq != s->expect)) {
        s->ack = true;
        return;
    }
    if (s->timestamp && !before(s->last_ack_sent, seq)) {
        s->ts_recent = timestamp_value;
        s->ts_recent_at = now;
    }
    unsigned window = net_be16(t + 14) << s->peer_shift;
    if (!before(ack, s->una)) { receive_sacks(s, t, header, ack); }
    if (before(s->una, ack)) {
        acknowledge(s, ack, timestamp_echo);
    } else if (ack == s->una && s->high != ack && !s->fin_sent && !bytes && !(flags & TCP_FIN) && seq == s->expect &&
               window == s->window) {
        duplicate_ack(s);
    }
    if (!before(ack, s->una) && (before(s->window_seq, seq) || (s->window_seq == seq && !before(ack, s->window_ack)))) {
        s->window = window;
        s->window_seq = seq;
        s->window_ack = ack;
    }
    if (bytes || (flags & TCP_FIN)) { receive_payload(s, t + header, seq, bytes, flags); }
}
/* A SYN for a listening port with a free slot starts a passive open. */
static void receive_syn(
    enum net_link_id interface, const unsigned char *mac, const unsigned char *from, const unsigned char *to,
    const unsigned char *t, unsigned header, bool v6)
{
    uint16_t peer_port = net_be16(t), port = net_be16(t + 2);
    if (!peer_port) { return; }
    struct listener *l = NULL;
    bool bound_port = false;
    for (unsigned i = 0; i < LISTEN_LIMIT && !l; ++i) {
        struct listener *candidate = &listeners[i];
        if (!candidate->owner || candidate->predecessor || candidate->port != port ||
            (candidate->v6 != v6 && !candidate->dual)) {
            continue;
        }
        const struct tcp_binding *binding = &candidate->binding;
        bound_port |= binding->family != 0;
        if (!binding->family || (binding->interface == interface && net_equal(to, binding->address, v6 ? 16 : 4))) {
            l = candidate;
        }
    }
    const struct tcp_link *net = &links[interface];
    bool local = net->loopback && net_equal(mac, net->mac, 6) && net_equal(from, loop4, 4);
    if ((!l && !bound_port) || (!v6 && !local && (!ip_valid(from) || net_equal(from, net->ip, 4)))) { return; }
    struct connection *slot = NULL;
    unsigned pending = 0, admitted = 0;
    for (unsigned i = 0; i < slot_count; ++i) {
        if (l && sockets[i]->listener == l->handle && sockets[i]->phase != FAILED) {
            ++admitted;
            if (!sockets[i]->accepted) { ++pending; }
        }
        if (!slot && sockets[i]->phase == FREE) {
            slot = sockets[i];
            slot->slot_index = i;
        }
    }
    struct syn_options options;
    bool reject = !l || (l->connections && admitted >= l->connections);
    unsigned pending_limit = slot_limit == BASE_SLOTS ? PENDING_LIMIT : 64;
    uint32_t isn = 0;
    if ((!reject && pending >= pending_limit) || !read_syn(t, header, &options) ||
        (!reject && !initial_sequence(net, to, from, v6 ? 16 : 4, port, peer_port, net->service_time, &isn))) {
        return;
    }
    /* A SYN to a closed or quota-exhausted listener must not allocate memory. */
    if (!slot && !reject) { slot = grow_slot(); }
    if (!slot && !reject) { slot = reuse_time_wait(); }
    if (!slot) { return; }
    clear_slot(slot);
    slot->large = default_large;
    slot->rx_limit = l ? l->rx_limit : 0;
    slot->port = port;
    slot->passive = true;
    slot->interface = interface;
    slot->v6 = v6;
    slot->peer.port = peer_port;
    memcpy(slot->mac, mac, 6);
    if (v6) {
        memcpy(slot->target6, from, 16);
        memcpy(slot->source6, to, 16);
    } else {
        memcpy(slot->peer.ipv4, from, 4);
        memcpy(slot->hop, from, 4);
    }
    slot->una = slot->next = slot->high = isn;
    slot->expect = net_be32(t + 4) + 1;
    index_tuple(slot);
    if (reject) {
        slot->phase = OPEN;
        slot->reset = true;
        slot->close_by = net->service_time + RTO_MS;
        return;
    }
    slot->phase = SYN_RCVD;
    slot->owner = l->owner;
    slot->listener = l->handle;
    setup_congestion(slot, &options);
    slot->window = (uint16_t)net_be16(t + 14);
    slot->window_seq = net_be32(t + 4);
}
static bool valid_frame(enum net_link_id interface, const unsigned char *p, size_t n)
{
    if ((unsigned)interface >= NET_LINK_COUNT) { return false; }
    const struct tcp_link *l = &links[interface];
    return l->online && p && n >= 42 && n <= 1514 && net_equal(p, l->mac, 6) && mac_valid(p + 6) &&
        !net_equal(p + 6, l->mac, 6);
}

static bool receive_header4(enum net_link_id interface, const unsigned char *p, size_t n, struct tcp_rx_work *work)
{
    if (net_be16(p + 12) != 0x800 || n < 54) { return false; }
    const unsigned char *v = p + 14, *t = p + 34;
    unsigned length = net_be16(v + 2), header = (t[12] >> 4) * 4;
    if (v[0] != 0x45 || v[9] != 6 || !v[8] || length > n - 14 || length < 40 || header < 20 || header > length - 20 ||
        (net_be16(v + 6) & ~0x4000u) || !net_equal(v + 16, links[interface].ip, 4) || net_checksum(v, 20, 0)) {
        return false;
    }
    const struct connection *s = find_tuple(interface, net_be16(t + 2), net_be16(t), v + 12, NULL, p + 6);
    *work = (struct tcp_rx_work){
        .segment = t, .slot = s ? s->slot_index : MAX_SLOTS, .header = header, .bytes = length - 20 - header};
    return true;
}

bool tcp_rx_prepare(enum net_link_id interface, const void *frame, size_t n, struct tcp_rx_work *work)
{
    if (trace_port || !work || !valid_frame(interface, frame, n) || !receive_header4(interface, frame, n, work)) {
        return false;
    }
    return work->slot < slot_count && sockets[work->slot]->phase == OPEN &&
        (work->segment[13] & (TCP_SYN | TCP_RST | TCP_FIN | TCP_ACK)) == TCP_ACK;
}

static bool valid_tcp_checksum(const struct tcp_rx_work *work)
{ return !net_transport_checksum(work->segment - 20, work->segment, work->header + work->bytes, 6); }

bool tcp_rx_apply(const struct tcp_rx_work *work)
{
    if (work->slot >= slot_count || !valid_tcp_checksum(work)) { return false; }
    receive_segment(sockets[work->slot], work->segment, work->header, work->bytes);
    return true;
}

void tcp_receive_on(enum net_link_id interface, const void *frame, size_t n)
{
    const unsigned char *p = frame;
    if (!valid_frame(interface, p, n)) { return; }
    if (net_be16(p + 12) == 0x806) {
        receive_arp(interface, p);
        return;
    }
    struct tcp_rx_work work;
    if (!receive_header4(interface, p, n, &work)) { return; }
    if (work.slot < slot_count) {
        (void)tcp_rx_apply(&work);
    } else if ((work.segment[13] & (TCP_SYN | TCP_ACK | TCP_RST | TCP_FIN)) == TCP_SYN && !work.bytes &&
               valid_tcp_checksum(&work)) {
        receive_syn(interface, p + 6, p + 26, p + 30, work.segment, work.header, false);
    }
}

void tcp_receive(const void *frame, size_t bytes) { tcp_receive_on(NET_LINK_PRIMARY, frame, bytes); }

void tcp_receive6(const uint8_t *mac, const uint8_t *from, const uint8_t *to, const void *data, size_t bytes)
{
    const uint8_t *t = data;
    if (!links[NET_LINK_PRIMARY].online || bytes < 20 || !mac_valid(mac)) { return; }
    unsigned header = (t[12] >> 4) * 4;
    if (header < 20 || header > bytes) { return; }
    struct connection *s = find_tuple(NET_LINK_PRIMARY, net_be16(t + 2), net_be16(t), from, to, mac);
    if (s) {
        receive_segment(s, t, header, (unsigned)bytes - header);
        return;
    }
    if ((t[13] & (TCP_SYN | TCP_ACK | TCP_RST | TCP_FIN)) == TCP_SYN && bytes == header) {
        receive_syn(NET_LINK_PRIMARY, mac, from, to, t, header, true);
    }
}
void tcp_neighbor6(const uint8_t *ip, const uint8_t *mac)
{
    if (!mac_valid(mac)) { return; }
    for (unsigned i = 0; i < slot_count; ++i) {
        struct connection *s = sockets[i];
        if (s->v6 && s->phase == ARP && net_equal(s->hop6, ip, 16)) {
            memcpy(s->mac, mac, 6);
            s->phase = SYN;
            s->due = s->tries = 0;
        }
    }
}

static void retry(struct connection *s, uint64_t now)
{
    s->due = now + ((uint64_t)RTO_MS << s->tries);
    ++s->tries;
}

static void advertise_sacks(const struct connection *s, struct tcp_packet *packet)
{
    unsigned limit = packet->timestamp ? 3 : TCP_SACK_MAX;
    unsigned room = rx_room(s), left = 0, remaining = s->pending_bytes;
    while (left < room && remaining) {
        while (left < room && !pending_byte(s, s->expect + left)) { ++left; }
        unsigned right = left;
        while (right < room && pending_byte(s, s->expect + right)) { ++right; }
        if (right == left) { break; }
        struct tcp_sack range = {s->expect + left, s->expect + right};
        bool first = !before(s->newest, range.left) && before(s->newest, range.right);
        unsigned count = packet->sack_count;
        if (first) {
            for (unsigned i = min(count, limit - 1); i > 0; --i) { packet->sack[i] = packet->sack[i - 1]; }
            packet->sack[0] = range;
        } else if (count < limit) {
            packet->sack[count] = range;
        }
        packet->sack_count = (uint8_t)min(count + 1, limit);
        remaining -= right - left;
        left = right;
    }
}
static unsigned advertised_window(const struct connection *s)
{ return (rx_room(s)) >> (s->scaled ? window_shift(s) : 0); }

static bool plan(struct connection *s, struct tcp_packet *packet, uint64_t now)
{
    if (s->phase == FREE || s->phase == FAILED) { return false; }
    if (s->phase == TIME_WAIT || s->close_by) {
        if (now >= s->close_by) {
            clear_slot(s);
            return false;
        }
    }
    const struct tcp_link *l = &links[s->interface];
    const unsigned char *source = s->v6 ? s->source6 : net_equal(s->peer.ipv4, loop4, 4) ? loop4 : l->ip;
    *packet = (struct tcp_packet){
        .local_mac = l->mac,
        .local_ip = source,
        .peer_mac = s->mac,
        .peer_ip = s->v6 ? s->target6 : s->peer.ipv4,
        .seq = s->next,
        .ack = s->expect,
        .local_port = s->port,
        .peer_port = s->peer.port,
        .window = (uint16_t)(rx_room(s)),
        .timestamp = s->timestamp,
        .ts_value = (uint32_t)now,
        .ts_echo = s->ts_recent,
        .flags = TCP_ACK};
    if (s->reset) {
        packet->timestamp = false;
        packet->flags = TCP_RST | TCP_ACK;
        packet->seq = s->high;
        return true;
    }
    if (s->phase == ARP || s->phase == SYN) {
        if (now < s->due) { return false; }
        if (s->tries == (s->phase == ARP ? 3u : 4u)) {
            fail(s, s->phase == ARP ? UOS_EHOSTUNREACH : UOS_ETIMEDOUT);
            return false;
        }
        if (s->phase == ARP) {
            packet->peer_mac = NULL;
            packet->peer_ip = s->v6 ? s->hop6 : s->hop;
        }
        packet->flags = TCP_SYN;
        packet->timestamp = true;
        packet->seq = s->una;
        packet->window_scaled = true;
        packet->window_shift = (uint8_t)window_shift(s);
        packet->sack_permitted = true;
        return true;
    }
    if (s->phase == SYN_RCVD) {
        if (now < s->due) { return false; }
        if (s->tries == RETRY_LIMIT) {
            clear_slot(s);
            return false;
        }
        packet->flags = TCP_SYN | TCP_ACK;
        packet->seq = s->una;
        packet->window_scaled = s->scaled;
        packet->window_shift = (uint8_t)window_shift(s);
        packet->sack_permitted = s->sack_permitted;
        return true;
    }
    if (s->phase == OPEN && !s->owner && s->fin_acked && s->peer_fin && (s->peer_closed_first || !s->ack)) {
        /* LAST-ACK ends once our FIN is acknowledged. An active or
         * simultaneous close still retains the tuple in TIME-WAIT. */
        if (s->peer_closed_first) {
            clear_slot(s);
        } else {
            s->phase = TIME_WAIT;
            s->close_by = now + TIME_WAIT_MS;
        }
        return false;
    }
    packet->window = (uint16_t)advertised_window(s);
    if (s->phase != OPEN) { return s->ack; }
    if (s->pending_bytes) { advertise_sacks(s, packet); }
    unsigned flight = s->fin_sent ? 0 : s->next - s->una;
    /* An ACK clears the timer; restart it while data remains in flight. */
    if (flight && !s->due) { s->due = now + ((uint64_t)RTO_MS << s->tries); }
    if (s->fin_sent && !s->fin_acked && now >= s->due) {
        if (s->tries >= RETRY_LIMIT) {
            fail(s, UOS_ETIMEDOUT);
            return false;
        }
        packet->seq = s->una;
        packet->flags |= TCP_FIN;
        return true;
    }
    if (flight && s->due && now >= s->due) {
        /* Retransmission timeout: rewind and resend from the oldest byte. */
        if (s->tries >= RETRY_LIMIT) {
            fail(s, UOS_ETIMEDOUT);
            return false;
        }
        if (!s->tries) { s->threshold = congestion_loss(s); }
        s->congestion = s->mss;
        s->credit = s->duplicates = s->sack_count = 0;
        s->recovery = s->fast = false;
        s->recover = s->high;
        s->next = s->una;
        flight = 0;
        s->due = 0;
        ++s->tries;
    }
    if (s->fast && !s->fin_sent && s->una != s->high) {
        unsigned length = min(s->mss, s->high - s->una);
        for (unsigned i = 0; i < s->sack_count; ++i) {
            if (before(s->una, s->sacks[i].left)) { length = min(length, s->sacks[i].left - s->una); }
        }
        packet->seq = s->una;
        packet->payload = s->tx;
        packet->bytes = length;
        packet->flags |= TCP_PSH;
        return true;
    }
    if (!s->fin_sent && s->tx_bytes > flight) {
        unsigned budget = min(s->window, s->congestion);
        unsigned room = budget > flight ? budget - flight : 0;
        /* Zero-window probe: one byte when nothing is in flight and the
         * probe timer has expired. */
        if (!room && !flight && now >= s->due) { room = 1; }
        if (room) {
            packet->seq = s->next;
            packet->payload = s->tx + flight;
            packet->bytes = min(s->tx_bytes - flight, min(s->mss, room));
            packet->flags |= TCP_PSH;
            return true;
        }
    }
    if (!flight && !s->tx_bytes && s->cubic) {
        s->cubic_epoch = 0;
        s->cubic_credit = s->cubic_acked = 0;
    }
    if (!s->fin_sent && s->write_closed && !s->tx_bytes && now >= s->due) {
        if (s->window) {
            packet->seq = s->una;
            packet->flags |= TCP_FIN;
            return true;
        }
        retry(s, now);
    }
    return s->ack;
}
static void receive_loop(enum net_link_id interface, const struct tcp_packet *packet, bool v6)
{
    unsigned char segment[TCP_HEADER_MAX + UOS_TCP_MAX_BYTES];
    size_t bytes = tcp_segment_encode(packet, segment, sizeof(segment));
    if (!bytes) { return; }
    if (v6) {
        tcp_receive6(links[interface].mac, loop6, loop6, segment, bytes);
        return;
    }
    unsigned header = (segment[12] >> 4) * 4;
    struct connection *s = find_tuple(interface, packet->peer_port, packet->local_port, loop4, NULL, NULL);
    if (s) {
        receive_segment(s, segment, header, (unsigned)bytes - header);
        return;
    }
    if ((packet->flags & (TCP_SYN | TCP_ACK | TCP_RST | TCP_FIN)) == TCP_SYN) {
        receive_syn(interface, links[interface].mac, loop4, loop4, segment, header, false);
    }
}
static enum block_result
service_family(enum net_link_id interface, tcp_transmit tx, void *context, uint64_t now, bool v6)
{
    if ((unsigned)interface >= NET_LINK_COUNT) { return BLOCK_ARGUMENT; }
    struct tcp_link *l = &links[interface];
    if (!l->online || !tx) { return BLOCK_NOT_READY; }
    l->service_time = now;
    for (unsigned i = 0; i < slot_count; ++i) {
        unsigned index = (l->next + i) % slot_count;
        struct connection *s = sockets[index];
        struct tcp_packet packet;
        if (s->interface != interface || s->v6 != v6 || !plan(s, &packet, now)) { continue; }
        l->next = (index + 1) % slot_count;
        bool local = l->loopback && net_equal(packet.peer_ip, v6 ? loop6 : loop4, v6 ? 16 : 4);
        enum block_result r = local ? BLOCK_OK : tx(context, &packet);
        if (r == BLOCK_NOT_READY) { return BLOCK_OK; }
        if (r != BLOCK_OK) { return r; }
        if (s->reset) {
            if (local) { receive_loop(interface, &packet, v6); }
            ++counters.segments_tx;
            clear_slot(s);
            return BLOCK_OK;
        }
        if (s->phase == ARP) {
            ++counters.arp_requests;
            s->due = now + RTO_MS;
            ++s->tries;
        } else {
            ++counters.segments_tx;
            counters.bytes_tx += packet.bytes;
            if (((packet.flags & TCP_SYN) && s->next != s->una) || ((packet.flags & TCP_FIN) && s->fin_sent) ||
                (packet.bytes && before(packet.seq, s->high))) {
                ++counters.retransmissions;
                trace_connection(TCP_TRACE_RETRY, s, UOS_FW_OUT, packet.seq, packet.ack, packet.flags);
            }
        }
        if (s->phase == SYN || s->phase == SYN_RCVD) {
            s->next = s->una + 1;
            s->high = s->next;
            retry(s, now);
        } else if (s->phase == OPEN && (packet.flags & TCP_FIN)) {
            s->fin_sent = true;
            s->next = packet.seq + 1;
            if (before(s->high, s->next)) { s->high = s->next; }
            retry(s, now);
        } else if (s->phase == OPEN && packet.bytes) {
            uint32_t end = packet.seq + (uint32_t)packet.bytes;
            if (s->cubic) {
                if (before(packet.seq, s->high)) {
                    s->rtt_sample = false;
                } else if (!s->rtt_sample) {
                    s->rtt_sample = true;
                    s->rtt_start = now;
                    s->rtt_end = end;
                }
            }
            if (s->fast) {
                s->fast = false;
                if (before(s->next, end)) { s->next = end; }
            } else {
                s->next = end;
            }
            if (before(s->high, end)) { s->high = end; }
            /* One timer covers the oldest outstanding segment. */
            if (!s->due || packet.seq == s->una) { s->due = now + ((uint64_t)RTO_MS << s->tries); }
        }
        if ((packet.flags & TCP_ACK) && packet.ack == s->expect && packet.window == advertised_window(s)) {
            s->ack = false;
        }
        if (packet.flags & TCP_ACK) { s->last_ack_sent = packet.ack; }
        if (local) { receive_loop(interface, &packet, v6); }
        return BLOCK_OK;
    }
    return BLOCK_OK;
}
enum block_result tcp_service_on(enum net_link_id interface, tcp_transmit tx, void *context, uint64_t now)
{ return service_family(interface, tx, context, now, false); }
enum block_result tcp_service(tcp_transmit tx, void *context, uint64_t now)
{ return tcp_service_on(NET_LINK_PRIMARY, tx, context, now); }
uint64_t tcp_service_deadline(uint64_t now)
{
    uint64_t deadline = UINT64_MAX;
    for (unsigned i = 0; i < slot_count; ++i) {
        const struct connection *s = sockets[i];
        if (s->phase == FREE || s->phase == FAILED) { continue; }
        if (s->close_by && s->close_by < deadline) { deadline = s->close_by; }
        uint64_t due = UINT64_MAX;
        if (s->phase == ARP || s->phase == SYN || s->phase == SYN_RCVD) {
            due = s->due;
        } else if (s->ack || s->reset) {
            return now;
        } else if (s->phase == OPEN) {
            if (!s->owner && s->fin_acked && s->peer_fin) { return now; }
            unsigned flight = s->fin_sent ? 0 : s->next - s->una;
            if (!s->fin_sent && s->fast && s->una != s->high) { return now; }
            if (flight || (s->fin_sent && !s->fin_acked)) { due = s->due; }
            if (!s->fin_sent && s->tx_bytes > flight) {
                if (min(s->window, s->congestion) > flight) { return now; }
                if (!flight) { due = s->due; }
            } else if (!s->fin_sent && s->write_closed && !s->tx_bytes) {
                due = s->due;
            }
        }
        if (due < deadline) { deadline = due; }
    }
    return deadline;
}
enum block_result tcp_service6(tcp_transmit tx, void *context, uint64_t now)
{ return service_family(NET_LINK_PRIMARY, tx, context, now, true); }
