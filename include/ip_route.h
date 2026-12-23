#ifndef OS_IP_ROUTE_H
#define OS_IP_ROUTE_H
#include <stdbool.h>
#include <stdint.h>
#include "rcu.h"

enum { IP_ROUTE_V4 = 4, IP_ROUTE_V6 = 6, IP_ROUTE_LIMIT = 24 };
struct ip_route_entry {
    uint8_t network[16], gateway[16], family, prefix;
    uint16_t interface, metric;
    uint64_t expires;
};
struct ip_route_table {
    struct rcu_domain rcu;
    struct ip_route_entry entries[RCU_SLOTS][IP_ROUTE_LIMIT];
};
bool ip_route_set(struct ip_route_table *, const struct ip_route_entry *);
bool ip_route_expire(struct ip_route_table *, uint64_t now);
bool ip_route_remove_interface(struct ip_route_table *, unsigned);
bool ip_route_lookup(
    struct ip_route_table *, unsigned, const uint8_t *, uint64_t, unsigned cpu, struct ip_route_entry *);
#endif
