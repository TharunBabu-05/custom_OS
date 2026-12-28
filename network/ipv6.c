#include "ipv6.h"
#include "net_wire.h"
#include <string.h>

static const uint8_t unspecified[16] = {0}, all_nodes[16] = {0xff, 2, [15] = 1}, all_routers[16] = {0xff, 2, [15] = 2};
static bool zero_address(const uint8_t *ip) { return net_equal(ip, unspecified, 16); }
static bool link_local(const uint8_t *ip) { return ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80; }
static bool mac_valid(const uint8_t *mac) { return !(mac[0] & 1) && !net_equal(mac, unspecified, 6); }

bool ipv6_parse(const char *str, uint8_t result[16])
{
    if (!str || !result) { return false; }
    unsigned words[8] = {0}, used = 0, split = 9;
    const char *p = str;
    if (*p == ':') {
        if (p[1] != ':') { return false; }
        split = 0;
        p += 2;
    }
    while (*p) {
        if (used == 8) { return false; }
        unsigned value = 0, digits = 0;
        while (*p && *p != ':') {
            unsigned c = (unsigned char)*p++ | 32;
            unsigned n = c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - '0';
            if (n >= 16 || (n >= 10 && c < 'a') || ++digits > 4) { return false; }
            value = (value << 4) | n;
        }
        if (!digits) { return false; }
        words[used++] = value;
        if (!*p) { break; }
        if (*++p == ':') {
            if (split != 9) { return false; }
            split = used;
            ++p;
        } else if (!*p) {
            return false;
        }
    }
    if (split == 9 ? used != 8 : used >= 8) { return false; }
    if (split != 9) {
        for (unsigned i = used; i > split; --i) { words[i - 1 + 8 - used] = words[i - 1]; }
        for (unsigned i = split; i < split + 8 - used; ++i) { words[i] = 0; }
    }
    for (unsigned i = 0; i < 8; ++i) { net_put16(result + 2 * i, words[i]); }
    return true;
}

unsigned ipv6_checksum(const uint8_t *from, const uint8_t *to, unsigned protocol, const void *payload, size_t bytes)
{
    uint32_t sum = (uint32_t)(bytes >> 16) + (uint16_t)bytes + protocol;
    for (unsigned i = 0; i < 16; i += 2) { sum += net_be16(from + i) + net_be16(to + i); }
    return net_checksum(payload, bytes, sum);
}
size_t ipv6_header(
    void *frame, size_t capacity, const uint8_t *from_mac, const uint8_t *to_mac, const uint8_t *from,
    const uint8_t *to, unsigned protocol, unsigned hops, size_t bytes)
{
    if (!frame || !from_mac || !to_mac || !from || !to || capacity < IPV6_ETH_HEADER || bytes > 1460 ||
        bytes > capacity - IPV6_ETH_HEADER || protocol > 255 || !hops || hops > 255) {
        return 0;
    }
    uint8_t *p = frame, *ip = p + 14;
    memcpy(p, to_mac, 6);
    memcpy(p + 6, from_mac, 6);
    net_put16(p + 12, 0x86dd);
    memset(ip, 0, 40);
    ip[0] = 0x60;
    ip[6] = (uint8_t)protocol;
    ip[7] = (uint8_t)hops;
    net_put16(ip + 4, (unsigned)bytes);
    memcpy(ip + 8, from, 16);
    memcpy(ip + 24, to, 16);
    return IPV6_ETH_HEADER + bytes;
}

static void multicast(const uint8_t *address, uint8_t mac[6])
{
    mac[0] = 0x33;
    mac[1] = 0x33;
    memcpy(mac + 2, address + 12, 4);
}
static void solicited(const uint8_t *target, uint8_t address[16])
{
    memset(address, 0, 16);
    address[0] = 0xff;
    address[1] = 2;
    address[11] = 1;
    address[12] = 0xff;
    memcpy(address + 13, target + 13, 3);
}
static enum block_result control(
    const struct ipv6_link *link, const uint8_t *source, const uint8_t *target, const uint8_t *peer,
    const void *message, size_t bytes, ipv6_tx send, void *ctx)
{
    uint8_t frame[1514], destination[6];
    if (peer) {
        memcpy(destination, peer, 6);
    } else {
        multicast(target, destination);
    }
    size_t size = ipv6_header(frame, sizeof(frame), link->mac, destination, source, target, 58, 255, bytes);
    if (!size || bytes < 4) { return BLOCK_ARGUMENT; }
    uint8_t *payload = frame + IPV6_ETH_HEADER;
    memcpy(payload, message, bytes);
    net_put16(payload + 2, 0);
    net_put16(payload + 2, ipv6_checksum(source, target, 58, payload, bytes));
    return send(ctx, frame, size);
}
enum block_result
ipv6_discover(const struct ipv6_link *link, const uint8_t *source, const uint8_t *target, ipv6_tx send, void *ctx)
{
    uint8_t address[16], message[32] = {135, 0};
    solicited(target, address);
    memcpy(message + 8, target, 16);
    size_t bytes = 24;
    if (!zero_address(source)) {
        message[24] = 1;
        message[25] = 1;
        memcpy(message + 26, link->mac, 6);
        bytes = 32;
    }
    return control(link, source, address, NULL, message, bytes, send, ctx);
}
enum ipv6_address_state ipv6_address_state(const struct ipv6_address *a, uint64_t now)
{
    if (zero_address(a->bytes)) { return IPV6_ABSENT; }
    if (a->timed && now >= a->valid) { return IPV6_EXPIRED; }
    if (a->duplicate) { return IPV6_DUPLICATE; }
    if (!a->active) { return IPV6_TENTATIVE; }
    return a->timed && now >= a->preferred ? IPV6_DEPRECATED : IPV6_PREFERRED;
}
static bool own(const struct ipv6_address *a, uint64_t now)
{
    enum ipv6_address_state state = ipv6_address_state(a, now);
    return state == IPV6_PREFERRED || state == IPV6_DEPRECATED;
}
const uint8_t *ipv6_global(const struct ipv6_link *link, uint64_t now)
{
    const struct ipv6_address *first = &link->leased, *second = &link->global;
    if (link->source_policy == IPV6_SLAAC_FIRST) {
        first = &link->global;
        second = &link->leased;
    }
    enum ipv6_address_state a = ipv6_address_state(first, now), b = ipv6_address_state(second, now);
    if (a == IPV6_PREFERRED) { return first->bytes; }
    if (b == IPV6_PREFERRED) { return second->bytes; }
    if (a == IPV6_DEPRECATED) { return first->bytes; }
    return b == IPV6_DEPRECATED ? second->bytes : NULL;
}
bool ipv6_router(struct ipv6_link *link, const uint8_t prefix[16], uint64_t now)
{
    if (!prefix || (prefix[0] & 0xfe) != 0xfc || !net_equal(prefix + 8, unspecified, 8)) { return false; }
    struct ip_route_entry route = {.family = 6, .prefix = 64, .interface = (uint16_t)link->interface};
    memcpy(route.network, prefix, 16);
    if (!ip_route_set(link->routes, &route)) { return false; }
    memcpy(link->prefix, prefix, 16);
    link->global = (struct ipv6_address){0};
    memcpy(link->global.bytes, prefix, 8);
    link->global.bytes[15] = 1;
    link->router = true;
    link->advertise_at = now;
    return true;
}
static void service_address(struct ipv6_link *link, struct ipv6_address *a, uint64_t now, ipv6_tx send, void *ctx)
{
    if (ipv6_address_state(a, now) != IPV6_TENTATIVE) { return; }
    if (a->dad) {
        if (now >= a->dad) { a->active = true; }
    } else if (ipv6_discover(link, unspecified, a->bytes, send, ctx) == BLOCK_OK) {
        a->dad = now + 1000;
    }
}
void ipv6_init(struct ipv6_link *link, struct ip_route_table *routes, unsigned index, const uint8_t mac[6])
{
    *link = (struct ipv6_link){.routes = routes, .interface = index};
    memcpy(link->mac, mac, 6);
    uint8_t address[] = {0xfe,   0x80,   0,    0,    0,      0,      0,     0, (uint8_t)(mac[0] ^ 2),
                         mac[1], mac[2], 0xff, 0xfe, mac[3], mac[4], mac[5]};
    memcpy(link->local.bytes, address, 16);
    const struct ip_route_entry local = {
        .family = IP_ROUTE_V6, .network = {0xfe, 0x80}, .prefix = 64, .interface = (uint16_t)index};
    (void)ip_route_set(routes, &local);
}
static void service_neighbors(struct ipv6_link *, uint64_t, ipv6_tx, void *);
void ipv6_service(struct ipv6_link *link, uint64_t now, ipv6_tx send, void *ctx)
{
    if (link->routes) { (void)ip_route_expire(link->routes, now); }
    service_neighbors(link, now, send, ctx);
    service_address(link, &link->local, now, send, ctx);
    service_address(link, &link->global, now, send, ctx);
    service_address(link, &link->leased, now, send, ctx);
    if (link->router && own(&link->local, now) && own(&link->global, now) && now >= link->advertise_at) {
        uint8_t ra[56] = {134, 0, [4] = 64, [16] = 1, [17] = 1, [24] = 3, [25] = 4, [26] = 64, [27] = 0xc0};
        net_put16(ra + 6, 180);
        memcpy(ra + 18, link->mac, 6);
        net_put32(ra + 28, 3600);
        net_put32(ra + 32, 1800);
        memcpy(ra + 40, link->prefix, 16);
        if (control(link, link->local.bytes, all_nodes, NULL, ra, sizeof(ra), send, ctx) == BLOCK_OK) {
            link->advertise_at = now + 30000;
        }
    }
    if (!link->router && own(&link->local, now) && link->solicitations < 3 && now >= link->solicit_at) {
        uint8_t request[16] = {133, 0, [8] = 1, [9] = 1};
        memcpy(request + 10, link->mac, 6);
        if (control(link, link->local.bytes, all_routers, NULL, request, sizeof(request), send, ctx) == BLOCK_OK) {
            ++link->solicitations;
            link->solicit_at = now + 4000;
        }
    }
}
static struct ipv6_neighbor *find_neighbor(const struct ipv6_link *link, const uint8_t *ip)
{
    for (unsigned i = 0; i < IPV6_NEIGHBORS; ++i) {
        const struct ipv6_neighbor *n = &link->neighbors[i];
        if (n->state != IPV6_NUD_NONE && net_equal(ip, n->address, 16)) { return (struct ipv6_neighbor *)n; }
    }
    return NULL;
}
static bool known(const struct ipv6_neighbor *n) { return n->state >= IPV6_NUD_REACHABLE; }
const uint8_t *ipv6_neighbor(const struct ipv6_link *link, const uint8_t *ip, uint64_t now)
{
    (void)now;
    const struct ipv6_neighbor *n = find_neighbor(link, ip);
    return n && known(n) ? n->mac : NULL;
}
enum ipv6_nud ipv6_neighbor_state(const struct ipv6_link *link, const uint8_t *ip)
{
    const struct ipv6_neighbor *n = find_neighbor(link, ip);
    return n ? (enum ipv6_nud)n->state : IPV6_NUD_NONE;
}
/* The entry for ip, or a free or least recently used one for it. */
static struct ipv6_neighbor *claim_neighbor(struct ipv6_link *link, const uint8_t *ip)
{
    struct ipv6_neighbor *n = find_neighbor(link, ip), *victim = &link->neighbors[0];
    if (n) { return n; }
    for (unsigned i = 0; i < IPV6_NEIGHBORS; ++i) {
        struct ipv6_neighbor *candidate = &link->neighbors[i];
        if (candidate->state == IPV6_NUD_NONE) {
            victim = candidate;
            break;
        }
        if (candidate->touched < victim->touched) { victim = candidate; }
    }
    *victim = (struct ipv6_neighbor){0};
    memcpy(victim->address, ip, 16);
    return victim;
}
/* RFC 4861 7.2.3 and 7.2.5: a solicitation or router advertisement with a
 * link-layer address creates or refreshes a STALE entry; an advertisement
 * only updates an existing one, REACHABLE when solicited. */
static void neighbor_update(
    struct ipv6_link *link, const uint8_t *ip, const uint8_t *mac, bool solicited, bool override, bool create,
    uint64_t now)
{
    if (zero_address(ip) || ip[0] == 0xff || !mac_valid(mac)) { return; }
    struct ipv6_neighbor *n = find_neighbor(link, ip);
    if (!n) {
        if (!create) { return; }
        n = claim_neighbor(link, ip);
    }
    bool changed = !net_equal(n->mac, mac, 6);
    if (n->state == IPV6_NUD_NONE || n->state == IPV6_NUD_INCOMPLETE) {
        memcpy(n->mac, mac, 6);
        n->state = solicited ? IPV6_NUD_REACHABLE : IPV6_NUD_STALE;
    } else if (solicited) {
        if (changed && !override) {
            if (n->state == IPV6_NUD_REACHABLE) { n->state = IPV6_NUD_STALE; }
            return;
        }
        memcpy(n->mac, mac, 6);
        n->state = IPV6_NUD_REACHABLE;
    } else if (changed && (override || create)) {
        memcpy(n->mac, mac, 6);
        n->state = IPV6_NUD_STALE;
    } else {
        return;
    }
    n->expires = n->state == IPV6_NUD_REACHABLE ? now + IPV6_REACHABLE_MS : 0;
    n->probes = 0;
    n->touched = now;
}
static void learn(struct ipv6_link *link, const uint8_t *ip, const uint8_t *mac, uint64_t now)
{ neighbor_update(link, ip, mac, false, false, true, now); }
enum block_result ipv6_resolve(
    struct ipv6_link *link, const uint8_t *source, const uint8_t *target, uint64_t now, ipv6_tx send, void *ctx)
{
    if (!link || !source || !target || zero_address(target) || target[0] == 0xff) { return BLOCK_ARGUMENT; }
    struct ipv6_neighbor *n = find_neighbor(link, target);
    if (n) { return BLOCK_OK; }
    n = claim_neighbor(link, target);
    n->state = IPV6_NUD_INCOMPLETE;
    n->probes = 1;
    n->expires = now + IPV6_RETRANS_MS;
    n->touched = now;
    memcpy(n->source, source, 16);
    return ipv6_discover(link, source, target, send, ctx);
}
void ipv6_neighbor_used(struct ipv6_link *link, const uint8_t *ip, uint64_t now)
{
    struct ipv6_neighbor *n = link ? find_neighbor(link, ip) : NULL;
    if (!n || !known(n)) { return; }
    n->touched = now;
    if (n->state == IPV6_NUD_STALE) {
        n->state = IPV6_NUD_DELAY;
        n->expires = now + IPV6_DELAY_MS;
    }
}
void ipv6_neighbor_used_mac(struct ipv6_link *link, const uint8_t mac[6], uint64_t now)
{
    for (unsigned i = 0; link && mac && i < IPV6_NEIGHBORS; ++i) {
        struct ipv6_neighbor *n = &link->neighbors[i];
        if (known(n) && net_equal(n->mac, mac, 6)) { ipv6_neighbor_used(link, n->address, now); }
    }
}
/* A unicast solicitation to the cached address (PROBE). */
static enum block_result probe(const struct ipv6_link *link, const struct ipv6_neighbor *n, ipv6_tx send, void *ctx)
{
    uint8_t message[32] = {135, 0, [24] = 1, [25] = 1};
    memcpy(message + 8, n->address, 16);
    memcpy(message + 26, link->mac, 6);
    return control(link, link->local.bytes, n->address, n->mac, message, sizeof(message), send, ctx);
}
static void service_neighbors(struct ipv6_link *link, uint64_t now, ipv6_tx send, void *ctx)
{
    for (unsigned i = 0; i < IPV6_NEIGHBORS; ++i) {
        struct ipv6_neighbor *n = &link->neighbors[i];
        if (n->state == IPV6_NUD_NONE || n->state == IPV6_NUD_STALE || now < n->expires) { continue; }
        if (n->state == IPV6_NUD_REACHABLE) {
            n->state = IPV6_NUD_STALE;
            n->expires = 0;
            continue;
        }
        if (n->state == IPV6_NUD_DELAY) {
            n->state = IPV6_NUD_PROBE;
            n->probes = 0;
        }
        if (n->probes >= IPV6_SOLICITS) {
            *n = (struct ipv6_neighbor){0};
            continue;
        }
        ++n->probes;
        n->expires = now + IPV6_RETRANS_MS;
        (void)(n->state == IPV6_NUD_INCOMPLETE ? ipv6_discover(link, n->source, n->address, send, ctx)
                                               : probe(link, n, send, ctx));
    }
}
bool ipv6_route(const struct ipv6_link *link, const uint8_t *target, uint64_t now, uint8_t source[16], uint8_t hop[16])
{
    struct ip_route_entry route;
    if (!ip_route_lookup(link->routes, IP_ROUTE_V6, target, now, 0, &route) || route.interface != link->interface ||
        zero_address(target) || target[0] == 0xff) {
        return false;
    }
    const uint8_t *from =
        link_local(target) ? (own(&link->local, now) ? link->local.bytes : NULL) : ipv6_global(link, now);
    if (!from || net_equal(from, target, 16)) { return false; }
    memcpy(source, from, 16);
    memcpy(hop, zero_address(route.gateway) ? target : route.gateway, 16);
    return true;
}
static bool options_valid(const uint8_t *option, size_t bytes)
{
    while (bytes) {
        if (bytes < 2 || !option[1] || 8u * option[1] > bytes) { return false; }
        size_t size = 8u * option[1];
        option += size;
        bytes -= size;
    }
    return true;
}
static uint64_t lifetime_end(uint64_t now, uint64_t seconds)
{
    uint64_t span = seconds * 1000;
    return now > UINT64_MAX - span ? UINT64_MAX : now + span;
}

static void announce_prefix(struct ipv6_link *link, const uint8_t *option, uint64_t now)
{
    const uint8_t *prefix = option + 16;
    uint64_t valid = net_be32(option + 4), preferred = net_be32(option + 8);
    if (prefix[0] == 0xff || link_local(prefix) || zero_address(prefix) || preferred > valid || option[2] > 128) {
        return;
    }
    if (option[3] & 0x80) {
        struct ip_route_entry route = {
            .family = IP_ROUTE_V6,
            .prefix = option[2],
            .interface = (uint16_t)link->interface,
            .expires = lifetime_end(now, valid)};
        if (!route.expires && !valid) { route.expires = 1; }
        memcpy(route.network, prefix, 16);
        (void)ip_route_set(link->routes, &route);
    }
    if (option[2] != 64 || !(option[3] & 0x40) || (!valid && !net_equal(link->global.bytes, prefix, 8))) { return; }
    struct ipv6_address *a = &link->global;
    if (!net_equal(a->bytes, prefix, 8) || ipv6_address_state(a, now) == IPV6_EXPIRED) {
        if (!valid) { return; }
        *a = (struct ipv6_address){0};
        memcpy(a->bytes, prefix, 8);
        memcpy(a->bytes + 8, link->local.bytes + 8, 8);
    } else if (a->timed && a->valid > now && valid <= 7200 && valid * 1000 <= a->valid - now) {
        /* Ignore a short unauthenticated reduction once below two hours.
         * Preserve the exact deadline so repeated advertisements cannot extend it. */
        if (a->valid - now <= 7200000) {
            a->preferred = lifetime_end(now, preferred);
            return;
        }
        valid = 7200;
    }
    a->timed = true;
    a->valid = lifetime_end(now, valid);
    a->preferred = lifetime_end(now, preferred);
}
static void router_advertisement(
    struct ipv6_link *link, const uint8_t *ip, const uint8_t *mac, const uint8_t *message, size_t bytes, uint64_t now)
{
    if (bytes < 16 || !link_local(ip) || !options_valid(message + 16, bytes - 16)) { return; }
    for (size_t at = 16; at < bytes; at += 8u * message[at + 1]) {
        if (message[at] == 1 && (message[at + 1] != 1 || !net_equal(message + at + 2, mac, 6))) { return; }
    }
    link->managed = (message[5] & 0x80) != 0;
    (void)ip_route_expire(link->routes, now);
    struct ip_route_entry router = {
        .family = IP_ROUTE_V6,
        .interface = (uint16_t)link->interface,
        .metric = (message[5] & 0x18) == 8 ? 50
            : (message[5] & 0x18) == 24    ? 150
                                           : 100,
        .expires = lifetime_end(now, net_be16(message + 6))};
    if (!router.expires) { router.expires = 1; }
    memcpy(router.gateway, ip, 16);
    (void)ip_route_set(link->routes, &router);
    learn(link, ip, mac, now);
    for (size_t at = 16; at < bytes; at += 8u * message[at + 1]) {
        if (message[at] == 3 && message[at + 1] == 4) { announce_prefix(link, message + at, now); }
        if (message[at] == 25 && message[at + 1] >= 3 && (message[at + 1] & 1)) {
            uint64_t expires = lifetime_end(now, net_be32(message + at + 4));
            for (size_t pos = at + 8; pos < at + 8u * message[at + 1]; pos += 16) {
                const uint8_t *address = message + pos;
                if (zero_address(address) || address[0] == 0xff) { continue; }
                struct ipv6_resolver *entry = NULL;
                for (unsigned i = 0; i < 4; ++i) {
                    struct ipv6_resolver *r = &link->resolvers[i];
                    if (net_equal(r->address, address, 16)) {
                        entry = r;
                        break;
                    }
                    if (!entry && r->expires <= now) { entry = r; }
                }
                if (entry && (expires > now || net_equal(entry->address, address, 16))) {
                    memcpy(entry->address, address, 16);
                    entry->expires = expires;
                }
            }
        }
    }
    ++link->advertisements;
}
static struct ipv6_address *local_target(struct ipv6_link *link, const uint8_t *target)
{
    if (net_equal(target, link->local.bytes, 16)) { return &link->local; }
    if (!zero_address(target) && net_equal(target, link->leased.bytes, 16)) { return &link->leased; }
    return !zero_address(target) && net_equal(target, link->global.bytes, 16) ? &link->global : NULL;
}
static bool accepted(const struct ipv6_link *link, const uint8_t *to)
{
    if (net_equal(to, all_nodes, 16) || (link->router && net_equal(to, all_routers, 16)) ||
        net_equal(to, link->local.bytes, 16) ||
        (!zero_address(to) && (net_equal(to, link->global.bytes, 16) || net_equal(to, link->leased.bytes, 16)))) {
        return true;
    }
    uint8_t group[16];
    solicited(link->local.bytes, group);
    if (net_equal(to, group, 16)) { return true; }
    solicited(link->global.bytes, group);
    if (!zero_address(link->global.bytes) && net_equal(to, group, 16)) { return true; }
    solicited(link->leased.bytes, group);
    return !zero_address(link->leased.bytes) && net_equal(to, group, 16);
}
void ipv6_receive(
    struct ipv6_link *link, const void *frame, size_t length, uint64_t now, ipv6_tx send, ipv6_rx receive, void *ctx)
{
    const uint8_t *p = frame;
    if (!link || !p || !send || length < IPV6_ETH_HEADER || length > 1514 || net_be16(p + 12) != 0x86dd ||
        !mac_valid(p + 6) || net_equal(p + 6, link->mac, 6)) {
        return;
    }
    const uint8_t *ip = p + 14, *from = ip + 8, *to = ip + 24;
    struct net_ipv6_view view;
    if (!net_ipv6_view(ip, length - 14, &view) || view.fragmented || from[0] == 0xff || !accepted(link, to)) { return; }
    const uint8_t *message = ip + view.offset;
    unsigned bytes = (unsigned)view.bytes, protocol = view.protocol;
    if (to[0] == 0xff) {
        uint8_t address[6];
        multicast(to, address);
        if (!net_equal(p, address, 6)) { return; }
    } else if (!net_equal(p, link->mac, 6)) {
        return;
    }
    struct ipv6_address *dest = local_target(link, to);
    if (protocol != 58) {
        if (receive && dest && own(dest, now) && !zero_address(from) && (protocol == 6 || protocol == 17) &&
            !ipv6_checksum(from, to, protocol, message, bytes)) {
            receive(ctx, protocol, p + 6, from, to, message, bytes);
        }
        return;
    }
    if (bytes < 4 || message[1] || ipv6_checksum(from, to, 58, message, bytes)) { return; }
    unsigned type = message[0];
    if (type == 2 && bytes >= 56 && dest && own(dest, now) && !zero_address(from)) {
        if (receive) { receive(ctx, 58, p + 6, from, to, message, bytes); }
        return;
    }
    if (type == 128 && bytes >= 8 && dest && own(dest, now) && !zero_address(from)) {
        uint8_t reply[1460];
        memcpy(reply, message, bytes);
        reply[0] = 129;
        if (control(link, to, from, p + 6, reply, bytes, send, ctx) == BLOCK_OK) { ++link->echos; }
        return;
    }
    if (ip[7] != 255) { return; }
    if (type == 134) {
        if (!link->router) { router_advertisement(link, from, p + 6, message, bytes, now); }
        return;
    }
    if (type == 133 && link->router && bytes >= 8 && (zero_address(from) || link_local(from)) &&
        options_valid(message + 8, bytes - 8) && link->advertise_at > now + 29000) {
        return;
    }
    if (type == 133 && link->router && bytes >= 8 && (zero_address(from) || link_local(from)) &&
        options_valid(message + 8, bytes - 8)) {
        link->advertise_at = now;
        return;
    }
    if ((type != 135 && type != 136) || bytes < 24 || message[8] == 0xff || zero_address(message + 8) ||
        !options_valid(message + 24, bytes - 24)) {
        return;
    }
    struct ipv6_address *a = local_target(link, message + 8);
    bool dad = zero_address(from);
    if (dad) {
        uint8_t group[16];
        solicited(message + 8, group);
        if (type != 135 || bytes != 24 || !net_equal(to, group, 16)) { return; }
    }
    if (type == 136 && (message[4] & 0x40) && to[0] == 0xff) { return; }
    uint8_t option_type = type == 135 ? 1 : 2;
    bool have_mac = false;
    for (size_t at = 24; at < bytes; at += 8u * message[at + 1]) {
        if (message[at] == option_type) {
            if (have_mac || message[at + 1] != 1 || !net_equal(message + at + 2, p + 6, 6)) { return; }
            have_mac = true;
        }
    }
    if (a && ipv6_address_state(a, now) == IPV6_TENTATIVE) {
        a->duplicate = true;
        return;
    }
    if (type == 135 && have_mac) { learn(link, from, p + 6, now); }
    if (type == 136) {
        bool solicited = (message[4] & 0x40) != 0, override = (message[4] & 0x20) != 0;
        struct ipv6_neighbor *n = find_neighbor(link, message + 8);
        if (have_mac) {
            neighbor_update(link, message + 8, p + 6, solicited, override, false, now);
        } else if (solicited && n && known(n)) {
            /* An advertisement without its address confirms the cached one. */
            neighbor_update(link, message + 8, n->mac, true, false, false, now);
        }
    }
    if (type == 135 && a && own(a, now)) {
        uint8_t reply[32] = {136, 0, [4] = dad ? 0x20 : 0x60, [24] = 2, [25] = 1};
        memcpy(reply + 8, a->bytes, 16);
        memcpy(reply + 26, link->mac, 6);
        (void)control(link, a->bytes, dad ? all_nodes : from, dad ? NULL : p + 6, reply, sizeof(reply), send, ctx);
    }
}
