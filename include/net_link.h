#ifndef OS_NET_LINK_H
#define OS_NET_LINK_H
#include "net_wire.h"

/* A single-interface board uses the primary slot. On Pi 5 it is wired. */
enum net_link_id { NET_LINK_PRIMARY, NET_LINK_WIFI, NET_LINK_COUNT };

static inline bool net_link_v4_unicast(const uint8_t *ip) { return ip[0] && ip[0] != 127 && ip[0] < 224; }
static inline bool net_link_v4_subnet(const uint8_t *ip, const uint8_t *local, uint32_t mask)
{
    uint32_t value = net_be32(ip), host = value & ~mask;
    return net_link_v4_unicast(ip) && host && host != ~mask && (value & mask) == (net_be32(local) & mask);
}

/* Direct routes are ranked by prefix length. Equal ranks prefer the first
 * slot, including the wired default over the wireless default. */
static inline unsigned
net_link_v4_rank(const uint8_t *ip, const uint8_t *local, uint32_t mask, bool gateway, bool loopback)
{
    static const uint8_t loop[4] = {127, 0, 0, 1};
    if (loopback && net_equal(ip, loop, 4)) { return 34; }
    if (!net_link_v4_unicast(ip) || net_equal(ip, local, 4)) { return 0; }
    if (net_link_v4_subnet(ip, local, mask)) { return 1 + net_ipv4_prefix(mask); }
    return gateway;
}

#endif
