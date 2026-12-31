#ifndef OS_TCP_H
#define OS_TCP_H
#include "block.h"
#include "net_link.h"
#include "user_abi.h"

enum {
    TCP_FIN = 1,
    TCP_SYN = 2,
    TCP_RST = 4,
    TCP_PSH = 8,
    TCP_ACK = 16,
    TCP_HEADER_MAX = 60,
    TCP_SACK_MAX = 4,
    TCP_FRAME_MAX = 34 + TCP_HEADER_MAX + UOS_TCP_MAX_BYTES
};
struct tcp_binding {
    uint8_t family, interface, address[16];
};
int64_t tcp_listen_bound(
    uint64_t owner, uint16_t port, bool v6, unsigned connections, unsigned bytes, uint64_t predecessor,
    const struct tcp_binding *);
struct tcp_sack {
    uint32_t left, right;
};
struct tcp_packet {
    const unsigned char *local_mac, *local_ip, *peer_mac, *peer_ip;
    uint32_t seq, ack;
    uint16_t local_port, peer_port, window;
    unsigned flags;
    const void *payload;
    size_t bytes;
    bool sack_permitted, window_scaled, timestamp;
    uint32_t ts_value, ts_echo;
    uint8_t window_shift, sack_count;
    struct tcp_sack sack[TCP_SACK_MAX];
};
bool tcp_encode(const struct tcp_packet *, void *, size_t, size_t *);
bool tcp_packet_pending(const struct tcp_packet *);
typedef enum block_result (*tcp_transmit)(void *, const struct tcp_packet *);

/* Link service and table changes need exclusive access. Socket data calls
 * can overlap on distinct slots with caller-managed lifetime guards.
 * A null peer MAC in a transmit packet requests ARP. */
/* Select the table ceiling before bringing any interface online. The first
 * four slots are static; additional slots are allocated only on demand and
 * released when the last interface goes offline. */
bool tcp_configure_slots(unsigned limit, void *(*allocate)(size_t), void (*release)(void *));
unsigned tcp_slot_capacity(void);
unsigned tcp_slot_allocated(void);
bool tcp_link_up(
    const unsigned char mac[6], const unsigned char ip[4], const unsigned char mask[4], const unsigned char secret[32]);
void tcp_link_down(void);
bool tcp_link_up_on(enum net_link_id, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);
void tcp_link_down_on(enum net_link_id);
bool tcp_set_gateway_on(enum net_link_id, const uint8_t *);
void tcp_receive_on(enum net_link_id, const void *, size_t);
/* Classify an established IPv4 data/ACK segment while the socket table is
 * quiescent. The frame must remain live until the receiving CPU checks its
 * transport checksum and applies it. Distinct slots may run concurrently.
 * Control, trace and unmatched packets use tcp_receive_on instead. */
struct tcp_rx_work {
    const uint8_t *segment;
    unsigned slot, header, bytes;
};
bool tcp_rx_prepare(enum net_link_id, const void *, size_t, struct tcp_rx_work *);
bool tcp_rx_apply(const struct tcp_rx_work *);
enum block_result tcp_service_on(enum net_link_id, tcp_transmit, void *, uint64_t);
bool tcp_route4(const uint8_t *peer, enum net_link_id *, uint8_t source[4], uint8_t hop[4]);
void tcp_enable_loopback(void);
uint64_t tcp_route_generation(enum net_link_id);
struct tcp_link_info {
    uint8_t address[4], gateway[4], resolver[4];
    unsigned prefix;
    bool online, routed;
    uint64_t generation;
    int64_t last_error;
};
bool tcp_link_info(enum net_link_id, struct tcp_link_info *);
void tcp_link_resolver(enum net_link_id, const uint8_t *);
bool tcp_cubic_default(void);
bool tcp_large_default(void);
void tcp_set_large_default(bool enabled);
void tcp_set_cubic_default(bool);
void tcp_receive(const void *, size_t);
enum block_result tcp_service(tcp_transmit, void *, uint64_t now);
/* Earliest IPv4 protocol work after a service pass, in the same millisecond clock. */
uint64_t tcp_service_deadline(uint64_t now);
int64_t tcp_open(uint64_t owner, const struct uos_tcp_peer *, uint64_t now);
int64_t tcp_open6(uint64_t, const struct uos_ipv6_peer *, const uint8_t *, const uint8_t *, uint64_t);
int64_t tcp_listen6(uint64_t, uint16_t);
/* An IPv6 listener that also accepts IPv4 connections (task 588). */
int64_t tcp_listen_dual(uint64_t owner, uint16_t port);
void tcp_receive6(const uint8_t *mac, const uint8_t *source, const uint8_t *target, const void *, size_t);
void tcp_neighbor6(const uint8_t *ip, const uint8_t *mac);
enum block_result tcp_service6(tcp_transmit, void *, uint64_t);
size_t tcp_segment_encode(const struct tcp_packet *, void *, size_t);
/* Off-link peers go through this on-link IPv4 router; NULL removes it. */
bool tcp_set_gateway(const unsigned char gateway[4]);
/* Passive open: a listening port and accepted connections. */
int64_t tcp_listen(uint64_t owner, uint16_t port);
int64_t tcp_listen_config(uint64_t owner, uint16_t port, unsigned connections, unsigned bytes, uint64_t predecessor);
bool tcp_publish_listener(uint64_t owner, uint64_t predecessor, uint16_t port, uint64_t now);
int64_t tcp_accept(uint64_t owner, uint64_t listener);
int64_t tcp_status(uint64_t owner, uint64_t handle);
int64_t tcp_write(uint64_t owner, uint64_t handle, const void *, size_t);
/* Fill the queue directly. A failed source read leaves the queue unchanged. */
typedef int64_t (*tcp_fill)(void *context, void *output, size_t bytes);
int64_t tcp_write_from(uint64_t owner, uint64_t handle, size_t bytes, tcp_fill, void *context);
int64_t tcp_read(uint64_t owner, uint64_t handle, void *, size_t);
int64_t tcp_shutdown_write(uint64_t owner, uint64_t handle);
unsigned tcp_ready(uint64_t owner, uint64_t handle);
int64_t tcp_close(uint64_t owner, uint64_t handle, uint64_t now);
int64_t tcp_abort(uint64_t owner, uint64_t handle, uint64_t now);
void tcp_close_owner(uint64_t owner, uint64_t now);
unsigned tcp_open_count(void);
typedef void (*tcp_emit_socket)(
    const unsigned char local[4], uint16_t local_port, const unsigned char peer[4], uint16_t peer_port, unsigned state,
    void *);
void tcp_visit(tcp_emit_socket, void *);
void tcp_stats(struct uos_tcp_stats *);
enum tcp_trace_kind { TCP_TRACE_ALLOW, TCP_TRACE_DROP, TCP_TRACE_OPEN, TCP_TRACE_RETRY, TCP_TRACE_LOST };
struct tcp_trace_row {
    uint64_t time, route_generation;
    uint32_t seq, ack;
    uint16_t local_port, peer_port;
    uint8_t event, interface, direction, flags, family;
    uint8_t local[16], peer[16];
};
void tcp_trace_start(uint16_t port);
void tcp_trace_stop(void);
unsigned tcp_trace_count(unsigned *overwritten);
bool tcp_trace_read(unsigned index, struct tcp_trace_row *);
void tcp_trace_policy(
    unsigned direction, unsigned family, const uint8_t *local, const uint8_t *peer, const uint8_t *segment,
    bool allowed, uint64_t now);
int64_t tcp_socket_info(uint64_t owner, uint64_t handle, struct uos_socket_info *);
#endif
