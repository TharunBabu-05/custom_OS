
#ifndef OUROS_MDNS_H
#define OUROS_MDNS_H
#include "link_udp.h"
enum { MDNS_NAME = 64, MDNS_PACKET = 512 };
struct mdns {
    char host[MDNS_NAME], service[MDNS_NAME], query[MDNS_NAME], instance[MDNS_NAME], answer_name[MDNS_NAME];
    uint8_t answer4[4], answer6[16];
    unsigned port, answer_port, attempts[2], conflicts;
    uint64_t next[2], expires;
    uint8_t response[2][MDNS_PACKET];
    size_t size[2];
};
bool mdns_configure(struct mdns *, const char *host, unsigned port);
bool mdns_lookup(struct mdns *, const char *query, uint64_t now);
void mdns_receive(struct mdns *, const struct link_datagram *, const uint8_t *, const uint8_t *, uint64_t);
void mdns_service(struct mdns *, const uint8_t *, const uint8_t *, const uint8_t *, uint64_t, ipv6_tx, void *);
#endif
