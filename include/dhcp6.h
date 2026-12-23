
#ifndef OUROS_DHCP6_H
#define OUROS_DHCP6_H
#include "link_udp.h"

enum dhcp6_state { DHCP6_OFF, DHCP6_SOLICIT, DHCP6_REQUEST, DHCP6_BOUND, DHCP6_RENEW, DHCP6_REBIND };
struct dhcp6 {
    enum dhcp6_state state;
    uint32_t xid, random, iaid;
    uint8_t client[10], server[128], address[16];
    uint8_t dns[2][16];
    unsigned server_bytes, attempts, dns_count;
    uint64_t next, renew, rebind, preferred, expires;
};
void dhcp6_start(struct dhcp6 *, const uint8_t mac[6], uint32_t entropy, uint64_t now);
void dhcp6_service(struct dhcp6 *, const uint8_t mac[6], const uint8_t *local, uint64_t now, ipv6_tx, void *);
bool dhcp6_receive(struct dhcp6 *, const struct link_datagram *, const uint8_t local[16], uint64_t now);
void dhcp6_apply(const struct dhcp6 *, struct ipv6_link *, uint64_t now);
#endif
