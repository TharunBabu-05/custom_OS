#include "firewall.h"
#include "fault_inject.h"
#include "net_wire.h"
#include <string.h>
#ifdef OUROS_KERNEL_TRACE
#include "flight.h"
#include "packet_capture.h"
#include "tcp.h"
#include "security_audit.h"
#endif

enum { FLOW_LIMIT = 2048, FIN = 1, SYN = 2, RST = 4, ACK = 16, FLOW_SYN = 1, FLOW_REPLY, FLOW_OPEN };
struct flow {
    uint8_t source[16], target[16];
    uint64_t expires;
    uint16_t source_port, target_port;
    uint8_t family, protocol, stage, direction, interface;
};
static struct flow flows[FLOW_LIMIT];
static unsigned flow_count;
static struct uos_firewall_rule rules[UOS_FW_MAX];
static struct uos_firewall_info counters = {.default_allow = {1, 1}};
static uint64_t clock_ms;
static bool deny_profile;

enum { FRAGMENT_SLOTS = 16, ATOMIC_SEEN_SLOTS = 16, FRAME_LIMIT = 1514, FRAGMENT_TIMEOUT = 15000 };
struct fragments {
    uint64_t expires, touched;
    uint32_t id;
    unsigned interface, family, protocol;
    size_t header, next_field, received, high, total;
    bool first, last, rejected;
    uint8_t addresses[32], frame[FRAME_LIMIT], present[(FRAME_LIMIT + 7) / 8];
};
struct atomic_seen {
    uint64_t expires, touched;
    uint32_t id;
    unsigned interface;
    uint8_t addresses[32];
};
static struct fragments fragment_slots[FRAGMENT_SLOTS];
static struct atomic_seen atomic_records[ATOMIC_SEEN_SLOTS];
static uint8_t atomic_frame[FRAME_LIMIT];

static bool prefix(const uint8_t *a, const uint8_t *b, unsigned bits)
{
    unsigned bytes = bits / 8, extra = bits % 8;
    return net_equal(a, b, bytes) && (!extra || !((a[bytes] ^ b[bytes]) & (0xffu << (8 - extra))));
}

static bool rule_valid(const struct uos_firewall_rule *r)
{
    return r && r->direction >= UOS_FW_IN && r->direction <= UOS_FW_OUT && r->allow <= 1 &&
        (r->family == 4 || r->family == 6) && r->interface <= UOS_FW_QEMU_SECONDARY && r->state <= UOS_FW_ESTABLISHED &&
        r->source_prefix <= (r->family == 4 ? 32 : 128) && r->target_prefix <= (r->family == 4 ? 32 : 128) &&
        ((!r->source_port && !r->target_port) || r->protocol == 6 || r->protocol == 17);
}
static bool interface_matches(unsigned rule, unsigned actual)
{
    return !rule || rule == actual ||
        (rule == UOS_FW_QEMU && (actual == UOS_FW_QEMU_PRIMARY || actual == UOS_FW_QEMU_SECONDARY));
}
bool firewall_add(const struct uos_firewall_rule *r)
{
    if (counters.rules == UOS_FW_MAX || !rule_valid(r)) { return false; }
    rules[counters.rules++] = *r;
    return true;
}
bool firewall_get(unsigned slot, struct uos_firewall_rule *out)
{
    if (!slot || slot > counters.rules || !out) { return false; }
    *out = rules[slot - 1];
    return true;
}
bool firewall_remove(unsigned slot)
{
    if (!slot || slot > counters.rules) { return false; }
    for (unsigned i = slot; i < counters.rules; ++i) { rules[i - 1] = rules[i]; }
    --counters.rules;
    return true;
}
bool firewall_policy(unsigned direction, bool allow)
{
    if (direction < UOS_FW_IN || direction > UOS_FW_OUT) { return false; }
    counters.default_allow[direction - 1] = allow;
    return true;
}
void firewall_profile(bool enabled)
{
    deny_profile = enabled;
    counters.default_allow[0] = counters.default_allow[1] = !enabled;
    memset(flows, 0, sizeof(flows));
    flow_count = 0;
}
void firewall_clear(void)
{
    firewall_profile(false);
    counters = (struct uos_firewall_info){.default_allow = {1, 1}};
    clock_ms = 0;
    memset(fragment_slots, 0, sizeof(fragment_slots));
}
void firewall_info(struct uos_firewall_info *out)
{
    *out = counters;
    for (unsigned i = 0; i < flow_count; ++i) { out->flows += flows[i].expires > clock_ms; }
}
void firewall_export(struct firewall_config *config)
{
    *config = (struct firewall_config){
        .version = 1,
        .count = (uint8_t)counters.rules,
        .allow_in = (uint8_t)counters.default_allow[0],
        .allow_out = (uint8_t)counters.default_allow[1],
        .stateful = deny_profile};
    memcpy(config->rules, rules, counters.rules * sizeof(*rules));
}
bool firewall_import(const struct firewall_config *config)
{
    if (config->version != 1 || config->count > UOS_FW_MAX || config->allow_in > 1 || config->allow_out > 1 ||
        config->stateful > 1 || config->reserved[0] || config->reserved[1] || config->reserved[2]) {
        return false;
    }
    for (unsigned i = 0; i < config->count; ++i) {
        if (!rule_valid(&config->rules[i])) { return false; }
    }
    firewall_clear();
    firewall_profile(config->stateful);
    (void)firewall_policy(UOS_FW_IN, config->allow_in);
    (void)firewall_policy(UOS_FW_OUT, config->allow_out);
    counters.rules = config->count;
    memcpy(rules, config->rules, counters.rules * sizeof(*rules));
    return true;
}

static struct flow *find_flow(const struct firewall_packet *p, unsigned interface, unsigned direction, bool *reverse)
{
    size_t bytes = p->family == 4 ? 4 : 16;
    for (unsigned i = 0; i < flow_count; ++i) {
        struct flow *f = &flows[i];
        if (f->expires <= clock_ms || f->family != p->family || f->protocol != p->protocol ||
            f->interface != interface) {
            continue;
        }
        bool reply = direction != f->direction;
        if (p->source_port == (reply ? f->target_port : f->source_port) &&
            p->target_port == (reply ? f->source_port : f->target_port) &&
            net_equal(p->source, reply ? f->target : f->source, bytes) &&
            net_equal(p->target, reply ? f->source : f->target, bytes)) {
            *reverse = reply;
            return f;
        }
    }
    return NULL;
}

static void track(struct flow *f, const struct firewall_packet *p, unsigned interface, unsigned direction, bool reverse)
{
    if (p->protocol == 6 && (p->flags & RST)) {
        if (f) { f->expires = 0; }
        return;
    }
    if (!f) {
        if (p->protocol == 6 && (p->flags & (SYN | ACK | FIN)) != SYN) { return; }
        for (unsigned i = 0; i < flow_count; ++i) {
            if (flows[i].expires <= clock_ms) {
                f = &flows[i];
                break;
            }
        }
        if (!f && flow_count < FLOW_LIMIT) { f = &flows[flow_count++]; }
        if (!f) { return; }
        *f = (struct flow){
            .family = p->family,
            .protocol = p->protocol,
            .source_port = p->source_port,
            .target_port = p->target_port,
            .direction = (uint8_t)direction,
            .stage = FLOW_SYN,
            .interface = (uint8_t)interface};
        unsigned bytes = p->family == 4 ? 4 : 16;
        memcpy(f->source, p->source, bytes);
        memcpy(f->target, p->target, bytes);
    } else if (p->protocol == 17 && reverse) {
        f->stage = FLOW_OPEN;
    } else if (p->protocol == 6) {
        if (f->stage == FLOW_SYN && reverse && (p->flags & (SYN | ACK)) == (SYN | ACK)) {
            f->stage = FLOW_REPLY;
        } else if (f->stage == FLOW_REPLY && !reverse && (p->flags & (SYN | ACK)) == ACK) {
            f->stage = FLOW_OPEN;
        }
    }
    unsigned lifetime = p->protocol != 6 || f->stage != FLOW_OPEN || (p->flags & FIN) ? 30000 : 300000;
    f->expires = UINT64_MAX - clock_ms < lifetime ? UINT64_MAX : clock_ms + lifetime;
}

static bool check(
    unsigned interface, unsigned direction, const struct firewall_packet *p, uint64_t now, bool record, bool control,
    bool echo)
{
    if (now > clock_ms) { clock_ms = now; }
    if (direction < UOS_FW_IN || direction > UOS_FW_OUT || !p || !p->source || !p->target ||
        (p->family != 4 && p->family != 6)) {
        return false;
    }
    bool reverse = false;
    bool transport = p->protocol == 6 || p->protocol == 17 || echo;
    struct flow *flow = transport ? find_flow(p, interface, direction, &reverse) : NULL;
    bool established = flow &&
        (flow->stage >= FLOW_REPLY || (p->protocol != 6 && reverse) ||
         (reverse && (p->flags & (SYN | ACK)) == (SYN | ACK)));
    bool allow = counters.default_allow[direction - 1] != 0 || (deny_profile && (control || established));
    for (unsigned i = 0; i < counters.rules; ++i) {
        const struct uos_firewall_rule *r = &rules[i];
        if (r->direction == direction && r->family == p->family && interface_matches(r->interface, interface) &&
            (!r->protocol || r->protocol == p->protocol) &&
            (!r->state || r->state == (established ? UOS_FW_ESTABLISHED : UOS_FW_NEW)) &&
            (!r->source_port || r->source_port == p->source_port) &&
            (!r->target_port || r->target_port == p->target_port) && prefix(r->source, p->source, r->source_prefix) &&
            prefix(r->target, p->target, r->target_prefix)) {
            allow = r->allow != 0;
            break;
        }
    }
    if (record) {
        if (allow) {
            ++counters.allowed[direction - 1];
            if (transport) { track(flow, p, interface, direction, reverse); }
        } else {
            ++counters.dropped[direction - 1];
#ifdef OUROS_KERNEL_TRACE
            uint64_t fields = (uint64_t)direction << 48 | (uint64_t)p->family << 40 | (uint64_t)p->protocol << 32 |
                (uint32_t)p->source_port << 16 | p->target_port;
            audit_record(UOS_AUDIT_FIREWALL, 0, 0, fields);
#endif
        }
    }
    return allow;
}

bool firewall_check(unsigned direction, const struct firewall_packet *p, uint64_t now, bool record)
{ return check(UOS_FW_ANY, direction, p, now, record, false, false); }

bool firewall_frame(unsigned direction, const void *frame, size_t bytes, uint64_t now)
{ return firewall_frame_on(UOS_FW_ANY, direction, frame, bytes, now); }

bool firewall_frame_on(unsigned interface, unsigned direction, const void *frame, size_t bytes, uint64_t now)
{
    const uint8_t *wire = frame;
    if (!wire || bytes < 14 || direction < UOS_FW_IN || direction > UOS_FW_OUT) { return false; }
    if (fault_inject(direction == UOS_FW_IN ? FAULT_NET_RX : FAULT_NET_TX)) { return false; }
    unsigned type = net_be16(wire + 12);
#ifdef OUROS_KERNEL_TRACE
    packet_capture_frame(interface, direction, type, frame, bytes);
    if (direction == UOS_FW_IN) { flight_rx(type, bytes); }
#endif
    if (type != 0x0800 && type != 0x86dd) { return true; }
    /* Leave validation of unrelated traffic to the receiving protocol when
     * the administrator has not enabled filtering for this direction. */
    bool unclassified = counters.default_allow[direction - 1] != 0;
    for (unsigned i = 0; i < counters.rules && unclassified; ++i) {
        if (rules[i].direction == direction && rules[i].family == (type == 0x0800 ? 4 : 6) &&
            interface_matches(rules[i].interface, interface)) {
            unclassified = false;
        }
    }
    const uint8_t *ip = wire + 14;
    bytes -= 14;
    struct firewall_packet parsed = {0};
    unsigned header, payload;
    if (type == 0x0800) {
        if (bytes < 20 || ip[0] >> 4 != 4) { return unclassified; }
        header = (ip[0] & 15u) * 4;
        unsigned length = net_be16(ip + 2);
        if (header < 20 || length < header || length > bytes || (net_be16(ip + 6) & 0xbfffu) ||
            net_checksum(ip, header, 0)) {
            return unclassified;
        }
        payload = length - header;
        parsed.family = 4;
        parsed.protocol = ip[9];
        parsed.source = ip + 12;
        parsed.target = ip + 16;
    } else {
        struct net_ipv6_view view;
        if (!net_ipv6_view(ip, bytes, &view) || view.fragmented) { goto malformed; }
        header = (unsigned)view.offset;
        payload = (unsigned)view.bytes;
        parsed.family = 6;
        parsed.protocol = (uint8_t)view.protocol;
        parsed.source = ip + 8;
        parsed.target = ip + 24;
    }
    const uint8_t *transport = ip + header;
    if (parsed.protocol == 6 || parsed.protocol == 17) {
        bool tcp = parsed.protocol == 6;
        if (payload < (tcp ? 20u : 8u) || (tcp && ((transport[12] >> 4) < 5 || (transport[12] >> 4) * 4u > payload)) ||
            (!tcp && net_be16(transport + 4) != payload)) {
            return unclassified;
        }
        parsed.source_port = (uint16_t)net_be16(transport);
        parsed.target_port = (uint16_t)net_be16(transport + 2);
        if (!parsed.source_port || !parsed.target_port) { return unclassified; }
        if (tcp) { parsed.flags = transport[13]; }
        if (parsed.family == 6 && !tcp && !net_be16(transport + 6)) { goto malformed; }
        if (tcp || parsed.family == 6 || net_be16(transport + 6)) {
            unsigned sum = parsed.protocol + payload;
            unsigned addresses = parsed.family == 4 ? 8 : 32;
            for (unsigned i = 0; i < addresses; i += 2) { sum += net_be16(parsed.source + i); }
            if (net_checksum(transport, payload, sum)) { return unclassified; }
        }
    }
    bool control = false, echo = false;
    if (parsed.protocol == 17) {
        unsigned client = parsed.family == 4 ? 68 : 546, server = parsed.family == 4 ? 67 : 547;
        control = parsed.source_port == (direction == UOS_FW_IN ? server : client) &&
            parsed.target_port == (direction == UOS_FW_IN ? client : server);
    } else if (parsed.protocol == (parsed.family == 6 ? 58 : 1) && payload >= 8 && transport[1] == 0) {
        bool v6 = parsed.protocol == 58;
        unsigned sum = v6 ? 58 + payload : 0;
        if (v6) {
            for (unsigned i = 0; i < 32; i += 2) { sum += net_be16(ip + 8 + i); }
        }
        if (net_checksum(transport, payload, sum)) { goto malformed; }
        unsigned type = transport[0], request = v6 ? 128 : 8, reply = v6 ? 129 : 0;
        control = (v6 && ip[7] == 255 && type >= 133 && type <= 136) || (direction == UOS_FW_OUT && type == request);
        echo = (direction == UOS_FW_OUT && type == request) || (direction == UOS_FW_IN && type == reply);
        if (echo) { parsed.source_port = parsed.target_port = (uint16_t)net_be16(transport + 4); }
    }
    bool allow = check(interface, direction, &parsed, now, true, control, echo);
#ifdef OUROS_KERNEL_TRACE
    if (parsed.protocol == 6) {
        bool incoming = direction == UOS_FW_IN;
        tcp_trace_policy(
            direction, parsed.family, incoming ? parsed.target : parsed.source,
            incoming ? parsed.source : parsed.target, transport, allow, now);
    }
#endif
    return allow;
malformed:
    ++counters.dropped[direction - 1];
    return false;
}

static bool fragment_matches(
    const struct fragments *s, unsigned interface, unsigned family, unsigned protocol, uint32_t id,
    const uint8_t *addresses, uint64_t now)
{
    return s->expires > now && s->interface == interface && s->family == family && s->id == id &&
        (family == 6 || s->protocol == protocol) && net_equal(s->addresses, addresses, family == 4 ? 8 : 32);
}

static bool atomic_collides(unsigned interface, uint32_t id, const uint8_t *addresses, uint64_t now)
{
    for (unsigned i = 0; i < ATOMIC_SEEN_SLOTS; ++i) {
        const struct atomic_seen *a = &atomic_records[i];
        if (a->expires > now && a->interface == interface && a->id == id && net_equal(a->addresses, addresses, 32)) {
            return true;
        }
    }
    return false;
}

static void atomic_record(unsigned interface, uint32_t id, const uint8_t *addresses, uint64_t now)
{
    struct atomic_seen *slot = NULL, *oldest = NULL;
    for (unsigned i = 0; i < ATOMIC_SEEN_SLOTS; ++i) {
        struct atomic_seen *a = &atomic_records[i];
        if (a->expires <= now) {
            if (!slot) { slot = a; }
            continue;
        }
        if (a->interface == interface && a->id == id && net_equal(a->addresses, addresses, 32)) {
            a->touched = now;
            a->expires = now > UINT64_MAX - FRAGMENT_TIMEOUT ? UINT64_MAX : now + FRAGMENT_TIMEOUT;
            return;
        }
        if (!oldest || a->touched < oldest->touched) { oldest = a; }
    }
    if (!slot) { slot = oldest; }
    if (!slot) { return; }
    slot->expires = now > UINT64_MAX - FRAGMENT_TIMEOUT ? UINT64_MAX : now + FRAGMENT_TIMEOUT;
    slot->touched = now;
    slot->id = id;
    slot->interface = interface;
    memcpy(slot->addresses, addresses, 32);
}

static struct fragments *fragment_slot(
    unsigned interface, unsigned family, unsigned protocol, uint32_t id, const uint8_t *addresses, uint64_t now)
{
    struct fragments *free_slot = NULL, *oldest = NULL, *oldest_rejected = NULL;
    size_t bytes = family == 4 ? 8 : 32;
    for (unsigned i = 0; i < FRAGMENT_SLOTS; ++i) {
        struct fragments *s = &fragment_slots[i];
        if (s->expires <= now) {
            if (!free_slot) { free_slot = s; }
            continue;
        }
        if (fragment_matches(s, interface, family, protocol, id, addresses, now)) {
            s->touched = now;
            return s;
        }
        /* Prefer evicting active slots over overlap rejection records, but
         * allow evicting the oldest rejected slot so 16 bad packets cannot
         * block all fragment reassembly for FRAGMENT_TIMEOUT. */
        if (s->rejected) {
            if (!oldest_rejected || s->touched < oldest_rejected->touched) { oldest_rejected = s; }
        } else if (!oldest || s->touched < oldest->touched) {
            oldest = s;
        }
    }
    if (!free_slot) { free_slot = oldest ? oldest : oldest_rejected; }
    if (!free_slot) { return NULL; }
    uint64_t expires = now > UINT64_MAX - FRAGMENT_TIMEOUT ? UINT64_MAX : now + FRAGMENT_TIMEOUT;
    *free_slot = (struct fragments){
        .expires = expires, .touched = now, .family = family, .interface = interface, .id = id, .protocol = protocol};
    memcpy(free_slot->addresses, addresses, bytes);
    return free_slot;
}

static bool reassemble(
    unsigned interface, const uint8_t **frame, size_t *bytes, uint64_t now, unsigned family,
    const struct net_ipv6_view *v)
{
    const uint8_t *p = *frame, *ip = p + 14, *payload = ip + v->offset;
    size_t header = 14 + v->offset - (family == 6 ? 8u : 0u), offset = v->fragment_offset, end = offset + v->bytes;
    if ((p[0] & 1) || !v->bytes || (v->more && (v->bytes & 7)) || end > FRAME_LIMIT - header) {
        ++counters.dropped[0];
        return false;
    }
    if (family == 6 && atomic_collides(interface, v->fragment_id, ip + 8, now)) {
        ++counters.dropped[0];
        return false;
    }
    struct fragments *s =
        fragment_slot(interface, family, v->protocol, v->fragment_id, ip + (family == 4 ? 12 : 8), now);
    if (!s || s->rejected) {
        ++counters.dropped[0];
        return false;
    }
    if ((s->header &&
         (s->protocol != v->protocol || s->header != header || s->next_field != v->next_field ||
          !net_equal(s->frame, p, 12) ||
          (family == 6 && (s->frame[20] != p[20] || !net_equal(s->frame + 54, p + 54, header - 54))))) ||
        (s->last && (end > s->total || (v->more && end >= s->total))) || (!v->more && (s->last || s->high >= end))) {
        goto discard;
    }
    if (!offset) {
        /* First fragment must contain the complete transport header. NDP
         * cannot use the Fragment header, including atomic fragments. */
        if (v->protocol == 6 && (v->bytes < 20 || payload[12] >> 4 < 5 || (payload[12] >> 4) * 4u > v->bytes)) {
            goto discard;
        }
        if (v->protocol == 17 && v->bytes < 8) { goto discard; }
        if (v->protocol == 58 && (v->bytes < 8 || (payload[0] >= 133 && payload[0] <= 137))) { goto discard; }
    }
    for (size_t i = offset; i < end; ++i) {
        if (s->present[i / 8] & (1u << (i % 8))) { goto discard; }
        s->present[i / 8] |= (uint8_t)(1u << (i % 8));
    }
    if (!s->header || !offset) {
        memcpy(s->frame, p, header);
        s->header = header;
        s->next_field = v->next_field;
    }
    memcpy(s->frame + header + offset, payload, v->bytes);
    s->received += v->bytes;
    if (end > s->high) { s->high = end; }
    if (!offset) { s->first = true; }
    if (!v->more) {
        s->last = true;
        s->total = end;
    }
    if (!s->first || !s->last || s->received != s->total) { return false; }
    uint8_t *assembled = s->frame + 14;
    if (family == 4) {
        net_put16(assembled + 2, (unsigned)(s->total + 20));
        net_put16(assembled + 6, 0);
        net_put16(assembled + 10, 0);
        net_put16(assembled + 10, net_checksum(assembled, 20, 0));
    } else {
        assembled[s->next_field] = (uint8_t)v->protocol;
        net_put16(assembled + 4, (unsigned)(s->total + header - 54));
    }
    *frame = s->frame;
    *bytes = header + s->total;
    s->expires = 0;
    return firewall_frame_on(interface, UOS_FW_IN, *frame, *bytes, now);
discard:
    s->rejected = true;
    ++counters.dropped[0];
    return false;
}

bool firewall_ingress(unsigned interface, const uint8_t **frame, size_t *bytes, uint64_t now)
{
    if (!frame || !*frame || !bytes || *bytes < 14 || interface > UOS_FW_QEMU_SECONDARY) { return false; }
    const uint8_t *p = *frame, *ip = p + 14;
    if (*bytes >= 34 && net_be16(p + 12) == 0x0800 && (net_be16(ip + 6) & 0x3fff)) {
        unsigned total = net_be16(ip + 2), bits = net_be16(ip + 6);
        if (ip[0] != 0x45 || !ip[8] || total < 20 || total > *bytes - 14 || (bits & 0xc000) ||
            net_checksum(ip, 20, 0)) {
            ++counters.dropped[0];
            return false;
        }
        struct net_ipv6_view v = {
            .offset = 20,
            .bytes = total - 20,
            .protocol = ip[9],
            .fragment_id = net_be16(ip + 4),
            .fragment_offset = (bits & 0x1fff) * 8,
            .more = (bits & 0x2000) != 0};
        return reassemble(interface, frame, bytes, now, 4, &v);
    }
    if (*bytes >= 54 && net_be16(p + 12) == 0x86dd) {
        struct net_ipv6_view v;
        if (net_ipv6_view(ip, *bytes - 14, &v) && v.fragmented) {
            if (v.fragment_offset || v.more) { return reassemble(interface, frame, bytes, now, 6, &v); }
            /* IPv6 atomic fragments must never collide with a queued ID. */
            for (unsigned i = 0; i < FRAGMENT_SLOTS; ++i) {
                if (fragment_matches(&fragment_slots[i], interface, 6, v.protocol, v.fragment_id, ip + 8, now)) {
                    ++counters.dropped[0];
                    return false;
                }
            }
            size_t header = 14 + v.offset - 8;
            if (header + v.bytes > FRAME_LIMIT ||
                (v.protocol == 58 && (v.bytes < 8 || (ip[v.offset] >= 133 && ip[v.offset] <= 137)))) {
                ++counters.dropped[0];
                return false;
            }
            atomic_record(interface, v.fragment_id, ip + 8, now);
            memcpy(atomic_frame, p, header);
            memcpy(atomic_frame + header, ip + v.offset, v.bytes);
            atomic_frame[14 + v.next_field] = (uint8_t)v.protocol;
            net_put16(atomic_frame + 18, (unsigned)(v.bytes + header - 54));
            *frame = atomic_frame;
            *bytes = header + v.bytes;
            return firewall_frame_on(interface, UOS_FW_IN, *frame, *bytes, now);
        }
    }
    return firewall_frame_on(interface, UOS_FW_IN, p, *bytes, now);
}
