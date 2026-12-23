#ifndef OS_NET_WIRE_H
#define OS_NET_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline unsigned net_be16(const unsigned char *p) { return (unsigned)p[0] << 8 | p[1]; }
static inline uint32_t net_be32(const unsigned char *p) { return (uint32_t)net_be16(p) << 16 | net_be16(p + 2); }
/* Convert an already validated contiguous IPv4 mask. */
static inline uint8_t net_ipv4_prefix(uint32_t mask)
{
    uint8_t prefix = 0;
    while (mask) {
        ++prefix;
        mask <<= 1;
    }
    return prefix;
}
static inline void net_put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}
static inline void net_put32(unsigned char *p, uint32_t v)
{
    net_put16(p, v >> 16);
    net_put16(p + 2, v);
}
static inline bool net_equal(const unsigned char *a, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}
static inline unsigned net_checksum(const unsigned char *p, size_t n, uint32_t sum)
{
    for (size_t i = 0; i < n; i += 2) { sum += (unsigned)p[i] << 8 | (i + 1 < n ? p[i + 1] : 0); }
    while (sum >> 16) { sum = (sum & 65535) + (sum >> 16); }
    return (~sum) & 65535;
}
static inline unsigned
net_transport_checksum(const unsigned char *v, const unsigned char *u, size_t n, unsigned protocol)
{
    uint32_t sum = protocol + (unsigned)n;
    for (unsigned i = 12; i < 20; i += 2) { sum += net_be16(v + i); }
    return net_checksum(u, n, sum);
}
static inline unsigned net_udp_checksum(const unsigned char *v, const unsigned char *u, size_t n)
{ return net_transport_checksum(v, u, n, 17); }

struct net_ipv6_view {
    size_t offset, bytes, next_field;
    unsigned protocol, fragment_offset;
    uint32_t fragment_id;
    bool fragmented, more;
};

/* Allow bounded Hop-by-Hop and Destination Options with safe-to-skip options.
 * Routing, AH, ESP, jumbograms and unsupported final protocols are rejected. */
static inline bool net_ipv6_view(const uint8_t *ip, size_t size, struct net_ipv6_view *out)
{
    if (size < 40 || ip[0] >> 4 != 6 || !ip[7]) { return false; }
    size_t bytes = net_be16(ip + 4), at = 40, next = 6;
    if (!bytes || bytes > size - 40) { return false; }
    unsigned kind = ip[next];
    bool destination = false;
    for (; kind == 0 || kind == 60; kind = ip[next]) {
        if (bytes < 8 || (kind == 0 && at != 40) || (kind == 60 && destination)) { return false; }
        destination |= kind == 60;
        size_t length = 8u * (1u + ip[at + 1]);
        if (length > bytes || at + length > 296) { return false; }
        for (size_t i = at + 2; i < at + length;) {
            unsigned option = ip[i++];
            if (!option) { continue; }
            if ((option & 0xc0) || i == at + length || ip[i] >= at + length - i) { return false; }
            i += 1u + ip[i];
        }
        next = at;
        at += length;
        bytes -= length;
    }
    *out = (struct net_ipv6_view){.offset = at, .bytes = bytes, .next_field = next, .protocol = kind};
    if (kind == 44) {
        if (bytes < 8 || ip[at + 1] || (ip[at + 3] & 6)) { return false; }
        unsigned frag = net_be16(ip + at + 2);
        out->fragmented = true;
        out->fragment_offset = frag & 0xfff8;
        out->more = (frag & 1) != 0;
        out->fragment_id = net_be32(ip + at + 4);
        out->protocol = ip[at];
        out->offset += 8;
        out->bytes -= 8;
    }
    return out->protocol == 6 || out->protocol == 17 || out->protocol == 58;
}
#endif
