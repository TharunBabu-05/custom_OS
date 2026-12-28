#ifndef OS_IPV6_H
#define OS_IPV6_H
#include "block.h"
#include "ip_route.h"
enum { IPV6_NEIGHBORS = 16, IPV6_ETH_HEADER = 54 };
enum { IPV6_MIN_MTU = 1280, IPV6_LINK_MTU = 1500 };
/* RFC 4861 neighbor unreachability detection (task 588): REACHABLE_TIME,
 * DELAY_FIRST_PROBE_TIME, RETRANS_TIMER and MAX_*_SOLICIT. */
enum { IPV6_REACHABLE_MS = 30000, IPV6_DELAY_MS = 5000, IPV6_RETRANS_MS = 1000, IPV6_SOLICITS = 3 };
enum ipv6_nud {
    IPV6_NUD_NONE,
    IPV6_NUD_INCOMPLETE,
    IPV6_NUD_REACHABLE,
    IPV6_NUD_STALE,
    IPV6_NUD_DELAY,
    IPV6_NUD_PROBE
};
struct ipv6_neighbor {
    uint8_t address[16], mac[6], source[16];
    /* expires is the state's timer; STALE has none. */
    uint64_t expires, touched;
    uint8_t state, probes;
};
struct ipv6_resolver {
    uint8_t address[16];
    uint64_t expires;
};
struct ipv6_address {
    uint8_t bytes[16];
    uint64_t dad, valid, preferred;
    bool active, duplicate, timed;
};
enum ipv6_address_state { IPV6_ABSENT, IPV6_TENTATIVE, IPV6_PREFERRED, IPV6_DEPRECATED, IPV6_EXPIRED, IPV6_DUPLICATE };
enum ipv6_source_policy { IPV6_DHCP_FIRST, IPV6_SLAAC_FIRST };
enum ipv6_address_state ipv6_address_state(const struct ipv6_address *, uint64_t);
struct ipv6_link {
    uint8_t mac[6];
    unsigned interface, solicitations;
    uint64_t solicit_at;
    struct ipv6_address local, global, leased;
    struct ipv6_neighbor neighbors[IPV6_NEIGHBORS];
    struct ipv6_resolver resolvers[4];
    struct ip_route_table *routes;
    uint64_t advertisements, echos;
    uint64_t advertise_at;
    uint8_t prefix[16];
    bool router, managed;
    enum ipv6_source_policy source_policy;
};
typedef enum block_result (*ipv6_tx)(void *, const void *, size_t);
typedef void (*ipv6_rx)(void *, unsigned, const uint8_t *, const uint8_t *, const uint8_t *, const void *, size_t);
void ipv6_init(struct ipv6_link *, struct ip_route_table *, unsigned, const uint8_t mac[6]);
void ipv6_service(struct ipv6_link *, uint64_t, ipv6_tx, void *);
void ipv6_receive(struct ipv6_link *, const void *, size_t, uint64_t, ipv6_tx, ipv6_rx, void *);
unsigned ipv6_checksum(const uint8_t *, const uint8_t *, unsigned, const void *, size_t);
size_t ipv6_header(
    void *, size_t, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, unsigned, unsigned, size_t);
bool ipv6_parse(const char *, uint8_t[16]);
bool ipv6_route(const struct ipv6_link *, const uint8_t *, uint64_t, uint8_t[16], uint8_t[16]);
/* The link-layer address of a neighbor in REACHABLE, STALE, DELAY or PROBE. */
const uint8_t *ipv6_neighbor(const struct ipv6_link *, const uint8_t *, uint64_t);
enum ipv6_nud ipv6_neighbor_state(const struct ipv6_link *, const uint8_t *);
/* A sender found no address: start resolution (one multicast solicitation,
 * then ipv6_service retries) unless it is already under way. */
enum block_result
ipv6_resolve(struct ipv6_link *, const uint8_t *source, const uint8_t *target, uint64_t, ipv6_tx, void *);
/* A sender used the address: a STALE entry moves to DELAY. */
void ipv6_neighbor_used(struct ipv6_link *, const uint8_t *, uint64_t);
/* The same, for a sender that cached the link-layer address itself. */
void ipv6_neighbor_used_mac(struct ipv6_link *, const uint8_t mac[6], uint64_t);
const uint8_t *ipv6_global(const struct ipv6_link *, uint64_t);
bool ipv6_router(struct ipv6_link *, const uint8_t prefix[16], uint64_t);
enum block_result ipv6_discover(const struct ipv6_link *, const uint8_t *, const uint8_t *, ipv6_tx, void *);
#endif
