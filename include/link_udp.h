
#ifndef OUROS_LINK_UDP_H
#define OUROS_LINK_UDP_H
#include "ipv6.h"
struct link_datagram {
    const uint8_t *source, *target, *payload;
    unsigned family, source_port, target_port, hops;
    size_t bytes;
};
bool link_udp_read(const void *frame, size_t bytes, struct link_datagram *);
enum block_result link_udp_send(const struct link_datagram *, const uint8_t mac[6], ipv6_tx, void *);
#endif
