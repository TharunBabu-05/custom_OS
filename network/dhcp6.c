
#include "dhcp6.h"
#include "net_wire.h"
#include <string.h>

enum { CLIENT = 1, SERVER = 2, IA_NA = 3, IA_ADDRESS = 5, ORO = 6, ELAPSED = 8, STATUS = 13, DNS_SERVERS = 23 };
static const uint8_t servers[16] = {0xff, 2, [13] = 1, [15] = 2};

static void exchange(struct dhcp6 *s, enum dhcp6_state state, uint64_t now)
{
    s->random ^= s->random << 13;
    s->random ^= s->random >> 17;
    s->random ^= s->random << 5;
    s->xid = s->random & 0xffffff;
    s->state = state;
    s->next = now;
    s->attempts = 0;
}
void dhcp6_start(struct dhcp6 *s, const uint8_t mac[6], uint32_t entropy, uint64_t now)
{
    *s = (struct dhcp6){.random = entropy ? entropy : 1, .iaid = net_be32(mac + 2), .client = {0, 3, 0, 1}};
    memcpy(s->client + 4, mac, 6);
    exchange(s, DHCP6_SOLICIT, now);
}
static size_t append(uint8_t *p, unsigned type, const void *data, unsigned bytes)
{
    net_put16(p, type);
    net_put16(p + 2, bytes);
    memcpy(p + 4, data, bytes);
    return 4 + bytes;
}
void dhcp6_service(struct dhcp6 *s, const uint8_t mac[6], const uint8_t *local, uint64_t now, ipv6_tx tx, void *context)
{
    if (!s->state || !local) { return; }
    if (s->expires && now >= s->expires) {
        s->expires = 0;
        s->server_bytes = s->dns_count = 0;
        exchange(s, DHCP6_SOLICIT, now);
    }
    if ((s->state == DHCP6_BOUND || s->state == DHCP6_RENEW) && now >= s->rebind) { exchange(s, DHCP6_REBIND, now); }
    if (s->state == DHCP6_BOUND && now >= s->renew) { exchange(s, DHCP6_RENEW, now); }
    if (s->state == DHCP6_BOUND || now < s->next) { return; }
    if (s->state == DHCP6_REQUEST && s->attempts >= 5) { exchange(s, DHCP6_SOLICIT, now); }
    uint8_t message[240] = {0}, ia[40] = {0}, elapsed[2] = {0};
    message[0] = s->state == DHCP6_SOLICIT ? 1 : s->state == DHCP6_REQUEST ? 3 : s->state == DHCP6_RENEW ? 5 : 6;
    message[1] = (uint8_t)(s->xid >> 16);
    net_put16(message + 2, s->xid);
    size_t n = 4 + append(message + 4, CLIENT, s->client, sizeof(s->client));
    if (s->state == DHCP6_REQUEST || s->state == DHCP6_RENEW) {
        n += append(message + n, SERVER, s->server, s->server_bytes);
    }
    net_put16(elapsed, s->attempts * 100);
    n += append(message + n, ELAPSED, elapsed, sizeof(elapsed));
    const uint8_t requested[] = {0, DNS_SERVERS};
    n += append(message + n, ORO, requested, sizeof(requested));
    net_put32(ia, s->iaid);
    unsigned length = 12;
    if (s->state != DHCP6_SOLICIT) {
        uint8_t hint[24] = {0};
        memcpy(hint, s->address, 16);
        length += (unsigned)append(ia + length, IA_ADDRESS, hint, sizeof(hint));
    }
    n += append(message + n, IA_NA, ia, length);
    const struct link_datagram d = {local, servers, message, 6, 546, 547, 1, n};
    if (link_udp_send(&d, mac, tx, context) == BLOCK_OK) {
        unsigned backoff = 1000u << (s->attempts < 4 ? s->attempts : 4);
        if (s->attempts < 600) { ++s->attempts; }
        s->next = now + backoff + (s->random % 117);
    }
}
static bool lease(const uint8_t *data, size_t n, uint32_t iaid, uint8_t address[16], uint32_t *values)
{
    if (n < 12 || net_be32(data) != iaid) { return false; }
    values[2] = net_be32(data + 4);
    values[3] = net_be32(data + 8);
    bool found = false;
    for (size_t at = 12; at < n;) {
        if (n - at < 4) { return false; }
        unsigned type = net_be16(data + at), bytes = net_be16(data + at + 2);
        at += 4;
        if (bytes > n - at || (type == STATUS && (bytes < 2 || net_be16(data + at)))) { return false; }
        if (!found && type == IA_ADDRESS && bytes >= 24) {
            memcpy(address, data + at, 16);
            values[0] = net_be32(data + at + 16);
            values[1] = net_be32(data + at + 20);
            static const uint8_t zero[16] = {0};
            found = address[0] != 0xff && !net_equal(address, zero, 16) &&
                !(address[0] == 0xfe && (address[1] & 0xc0) == 0x80) && values[1] && values[0] <= values[1];
        }
        at += bytes;
    }
    return found;
}
bool dhcp6_receive(struct dhcp6 *s, const struct link_datagram *d, const uint8_t local[16], uint64_t now)
{
    if (s->state == DHCP6_OFF || s->state == DHCP6_BOUND || d->family != 6 || d->target_port != 546 ||
        d->source_port != 547 || d->bytes < 4 || !net_equal(d->target, local, 16) || d->source[0] == 0xff) {
        return false;
    }
    const uint8_t *p = d->payload, *server = NULL, *ia = NULL, *dns = NULL;
    unsigned id = (unsigned)p[1] << 16 | net_be16(p + 2), server_bytes = 0, ia_bytes = 0, dns_bytes = 0;
    bool solicit = s->state == DHCP6_SOLICIT, client = false;
    if (id != s->xid || p[0] != (solicit ? 2 : 7)) { return false; }
    for (size_t at = 4; at < d->bytes;) {
        if (d->bytes - at < 4) { return false; }
        unsigned type = net_be16(p + at), bytes = net_be16(p + at + 2);
        at += 4;
        if (bytes > d->bytes - at) { return false; }
        if (type == CLIENT) {
            if (client || bytes != sizeof(s->client) || !net_equal(p + at, s->client, bytes)) { return false; }
            client = true;
        }
        if (type == SERVER) {
            if (server || bytes < 2 || bytes > sizeof(s->server)) { return false; }
            server = p + at;
            server_bytes = bytes;
        }
        if (type == IA_NA) {
            if (ia) { return false; }
            ia = p + at;
            ia_bytes = bytes;
        }
        if (type == DNS_SERVERS) {
            if (dns || !bytes || bytes % 16) { return false; }
            dns = p + at;
            dns_bytes = bytes;
        }
        if (type == STATUS && (bytes < 2 || net_be16(p + at))) { return false; }
        at += bytes;
    }
    if (!client || !server || !ia ||
        (!solicit && s->state != DHCP6_REBIND &&
         (server_bytes != s->server_bytes || !net_equal(server, s->server, server_bytes)))) {
        return false;
    }
    uint8_t address[16];
    uint32_t durations[4];
    if (!lease(ia, ia_bytes, s->iaid, address, durations)) { return false; }
    if (durations[2] && durations[3] && durations[2] > durations[3]) { return false; }
    memcpy(s->server, server, server_bytes);
    s->server_bytes = server_bytes;
    memcpy(s->address, address, 16);
    if (solicit) {
        exchange(s, DHCP6_REQUEST, now);
        return false;
    }
    uint32_t preferred = durations[0], valid = durations[1];
    uint32_t t1 = durations[2] ? durations[2] : preferred / 2,
             t2 = durations[3] ? durations[3] : preferred - preferred / 5;
    if (t2 < t1 || t2 >= valid) {
        t1 = valid / 2;
        t2 = valid - valid / 5;
    }
    s->state = DHCP6_BOUND;
    s->preferred = now + preferred * 1000ULL;
    s->expires = now + valid * 1000ULL;
    s->renew = now + t1 * 1000ULL;
    s->rebind = now + t2 * 1000ULL;
    s->dns_count = 0;
    static const uint8_t zero[16] = {0};
    for (unsigned at = 0; at < dns_bytes && s->dns_count < 2; at += 16) {
        if (dns[at] != 0xff && !net_equal(dns + at, zero, 16)) { memcpy(s->dns[s->dns_count++], dns + at, 16); }
    }
    return true;
}

void dhcp6_apply(const struct dhcp6 *s, struct ipv6_link *link, uint64_t now)
{
    if (!s->expires || now >= s->expires) {
        link->leased = (struct ipv6_address){0};
        return;
    }
    if (!net_equal(link->leased.bytes, s->address, 16) || ipv6_address_state(&link->leased, now) == IPV6_EXPIRED) {
        link->leased = (struct ipv6_address){0};
        memcpy(link->leased.bytes, s->address, 16);
    }
    link->leased.valid = s->expires;
    link->leased.preferred = s->preferred;
    link->leased.timed = true;
}
