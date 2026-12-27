#ifndef OS_UDP_H
#define OS_UDP_H
#include "block.h"
#include "net_link.h"
#include "user_abi.h"

enum {
    UDP_SOCKET_LIMIT = 4,
    UDP_OWNER_LIMIT = 2,
    UDP_FRAME_MAX = 42 + UOS_UDP_MAX_BYTES,
    UDP_DNS_BYTES = UOS_UDP_DNS_BYTES
};
enum { UDP_IPV6_BYTES = 1452, UDP_LARGE_BYTES = UOS_UDP_LARGE_BYTES };
_Static_assert(UDP_LARGE_BYTES <= UDP_IPV6_BYTES, "socket buffers hold UDP_IPV6_BYTES");
/* Internal transmit request. A null peer MAC selects a directed ARP query.
 * This view is borrowed only for the synchronous transmit callback. */
struct udp_packet {
    const unsigned char *local_mac, *local_ip, *peer_mac, *peer_ip;
    uint16_t local_port, peer_port;
    const void *payload;
    size_t bytes;
};
bool udp_encode(const struct udp_packet *, void *, size_t, size_t *);
bool udp_encode_extended(const struct udp_packet *, void *, size_t, size_t *);
/* Up to UDP_LARGE_BYTES, for drivers whose frames hold 42 + UDP_LARGE_BYTES. */
bool udp_encode_large(const struct udp_packet *, void *, size_t, size_t *);
typedef enum block_result (*udp_transmit)(void *, const struct udp_packet *);

/* The cooperative worker owns the link. EL0 syscalls only operate on the
 * queues under the kernel root. No path yields or calls a driver in an IRQ. */
bool udp_link_up(const unsigned char mac[6], const unsigned char ip[4], const unsigned char mask[4]);
void udp_link_down(void);
bool udp_link_up_on(enum net_link_id, const uint8_t *, const uint8_t *, const uint8_t *);
void udp_link_down_on(enum net_link_id);
bool udp_set_gateway_on(enum net_link_id, const uint8_t *);
void udp_receive_on(enum net_link_id, const void *, size_t, uint64_t);
enum block_result udp_service_on(enum net_link_id, udp_transmit, void *, uint64_t);
void udp_enable_loopback(void);
void udp_receive(const void *, size_t, uint64_t now_ms);
enum block_result udp_service(udp_transmit, void *, uint64_t now_ms);
int64_t udp_open(uint64_t owner, const struct uos_udp_peer *);
int64_t udp_open_dns(uint64_t owner, const struct uos_udp_peer *);
int64_t udp_open_large(uint64_t owner, const struct uos_udp_peer *);
size_t udp_capacity(uint64_t owner, uint64_t handle);
int64_t udp_open6(uint64_t, const struct uos_ipv6_peer *, const uint8_t *, const uint8_t *);
void udp_receive6(const uint8_t *mac, const uint8_t *source, const uint8_t *target, const void *, size_t, uint64_t);
void udp_neighbor6(const uint8_t *ip, const uint8_t *mac, uint64_t);
void udp_packet_too_big6(const uint8_t *local, const uint8_t *quote, size_t bytes, unsigned mtu, uint64_t now);
enum block_result udp_service6(udp_transmit, void *, uint64_t);
/* Off-link peers go through this on-link IPv4 router; NULL removes it. */
bool udp_set_gateway(const unsigned char gateway[4]);
int64_t udp_send(uint64_t owner, uint64_t handle, const void *, size_t, uint64_t now_ms);
int64_t udp_recv(uint64_t owner, uint64_t handle, void *, size_t);
unsigned udp_ready(uint64_t owner, uint64_t handle);
int64_t udp_close(uint64_t owner, uint64_t handle);
void udp_close_owner(uint64_t owner);
unsigned udp_open_count(void);
void udp_stats(struct uos_udp_stats *);
int64_t udp_socket_info(uint64_t owner, uint64_t handle, struct uos_socket_info *);
#endif
