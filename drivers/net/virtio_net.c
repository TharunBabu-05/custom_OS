/* Modern virtio-mmio split queues. Polled ownership on the boot CPU. */
#include "virtio_net.h"
#include "virtio_rng.h"
#include "virtio_mmio.h"
#include "app_args.h"
#include "netprobe.h"
#include "network_session.h"
#include "network_worker.h"
#include "smp.h"
#include "firewall.h"
#include "ethernet_ipv4.h"
#include "net_wire.h"
#include "tcp.h"
#include "udp.h"
#include "console.h"
#include "crypto.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "ipv6.h"
#include "irq.h"
#include "dhcp6.h"
#include "mdns.h"
#include "tunnel.h"
#include "ourhv.h"
#include <string.h>

enum { NET_HEADER = 12 };
static struct virtio_mmio nic;
static uint16_t rx_index, tx_index;
static unsigned tx_pending, tx_peak, offered_pairs;
static uint64_t flow_rx_cpu[1 + SMP_WORKER_LIMIT], flow_parallel_batches;
static unsigned next_flow_worker;
static bool ready, sockets;
/* Completions arrive by interrupt (task 530): the handler acknowledges the
 * device and makes the network worker due at once. Active protocol work
 * and `qnet irq off` can still use the 10 ms poll. */
static struct irq_peripheral_route nic_route;
static bool irq_wanted = true;
static uint64_t nic_irqs;
static bool nic_irq_ack(void *context);
static unsigned char mac[6];
static struct dhcp_client dhcp;
static struct dhcp_renewal renewal;
static struct netprobe probe;
static struct dns_query dns;
static struct dns_cache dns_cache[NET_LINK_COUNT];
static struct dns_cache_scope resolver[NET_LINK_COUNT];
static struct uos_udp_peer resolver_override[NET_LINK_COUNT];
static enum net_link_id dns_interface;
static uint64_t dns_scope, dns_route_generation;
static uint64_t dns_socket, dns_retry, dns_deadline;
static uint64_t dns_tcp;
static struct uos_tcp_peer dns_peer;
static uint8_t dns_stream[DNS_TCP_MESSAGE_MAX];
static size_t dns_stream_used, dns_stream_length;
static bool dns_tcp_sent;
static struct ethernet_ipv4 ipv4;
static struct ip_route_table routes;
static struct ipv6_link ipv6;
static struct dhcp6 dhcp6;
static struct mdns mdns;
static uint8_t static_ip[4];
static unsigned static_prefix;
enum { LOCAL_IFACE = 1, VIRTIO_IFACE = 2, DNS_OWNER = 2 };
static enum block_result outcome;
static uint64_t lease_origin, received, sent;
static struct {
    struct virtio_mmio nic;
    struct ethernet_ipv4 ipv4;
    uint8_t mac[6];
    uint16_t rx, tx;
    unsigned tx_pending;
    bool online;
} backup;
static bool primary_paused;
static uint8_t primary_secret[32];

static uint64_t milliseconds(void *ctx);
static enum block_result queue_send(
    struct virtio_mmio *device, uint16_t *index, unsigned *pending, const void *frame, size_t bytes, uint64_t *count,
    bool notify)
{
    if (!device->base || bytes < 14 || bytes > VIRTIO_BUFFER_SIZE - NET_HEADER) { return BLOCK_ARGUMENT; }
    struct virtio_queue *q = &device->queues[1];
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE && *pending; ++i) {
        unsigned length;
        int id = virtio_queue_pop(q, index, &length);
        if (id == -1) { break; }
        if (id < 0 || length || !(*pending & (1u << id))) { return BLOCK_IO; }
        *pending &= ~(1u << id);
    }
    unsigned free = ((1u << VIRTIO_QUEUE_SIZE) - 1) & ~*pending;
    if (!free) { return BLOCK_NOT_READY; }
    unsigned interface = device == &backup.nic ? UOS_FW_QEMU_SECONDARY : UOS_FW_QEMU_PRIMARY;
    if (!firewall_frame_on(interface, UOS_FW_OUT, frame, bytes, milliseconds(NULL))) { return BLOCK_OK; }
    unsigned id = (unsigned)__builtin_ctz(free);
    uint8_t *buffer = q->buffers[id];
    memset(buffer, 0, NET_HEADER);
    memcpy(buffer + NET_HEADER, frame, bytes);
    virtio_mmio_submit(device, 1, id, (unsigned)bytes + NET_HEADER, false);
    if (notify) { virtio_mmio_write(device->base, VMMIO_NOTIFY, 1); }
    *pending |= 1u << id;
    if (count) {
        ++*count;
        unsigned depth = 0;
        for (unsigned bits = *pending; bits; bits &= bits - 1) { ++depth; }
        if (depth > tx_peak) { tx_peak = depth; }
    }
    return BLOCK_OK;
}

static enum block_result frame_send(void *ctx, const void *frame, size_t bytes)
{
    if (ctx == &backup) { return queue_send(&backup.nic, &backup.tx, &backup.tx_pending, frame, bytes, NULL, true); }
    if (!nic.base || bytes < 14 || bytes > VIRTIO_BUFFER_SIZE - NET_HEADER) { return BLOCK_ARGUMENT; }
    const uint8_t *p = frame;
    unsigned type = net_be16(p + 12);
    size_t ip_bytes = type == 0x86dd && bytes >= 54 ? 40 + net_be16(p + 18)
        : type == 0x0800 && bytes >= 34             ? net_be16(p + 16)
                                                    : 0;
    if (ip_bytes && tunnel_route(p + 14, bytes - 14)) {
        if (ip_bytes > bytes - 14 || !firewall_frame_on(UOS_FW_TUNNEL, UOS_FW_OUT, frame, bytes, milliseconds(NULL))) {
            return BLOCK_OK;
        }
        return tunnel_output(p + 14, ip_bytes) == FS_AGAIN ? BLOCK_NOT_READY : BLOCK_OK;
    }
    return queue_send(&nic, &tx_index, &tx_pending, frame, bytes, &sent, ctx != &nic);
}
static uint64_t milliseconds(void *ctx)
{
    (void)ctx;
    uint64_t hz = timer_frequency(), now = timer_ticks();
    return (now / hz) * 1000 + ((now % hz) * 1000) / hz;
}
static void receive_transport6(
    void *ctx, unsigned protocol, const uint8_t *mac_address, const uint8_t *from, const uint8_t *to,
    const void *packet, size_t bytes)
{
    (void)ctx;
    if (!sockets) { return; }
    if (protocol == 6) {
        tcp_receive6(mac_address, from, to, packet, bytes);
    } else if (protocol == 17) {
        udp_receive6(mac_address, from, to, packet, bytes, milliseconds(NULL));
    } else if (protocol == 58 && bytes >= 56) {
        const uint8_t *message = packet;
        udp_packet_too_big6(to, message + 8, bytes - 8, net_be32(message + 4), milliseconds(NULL));
    }
}
static const uint8_t tunnel_mac[6] = {2, 0, 0, 0, 0, 1};
static uint8_t tunnel_mac4[6];
static uint64_t forward_deadline, forward_retry, forwarded_to_tunnel, forwarded_from_tunnel;
static void tunnel_consumed(void)
{
    tunnel_input_done();
    forward_deadline = forward_retry = 0;
}
static void tunnel_ingress(uint64_t now)
{
    size_t bytes;
    const uint8_t *ip = tunnel_input(&bytes);
    if (!ip) { return; }
    uint8_t frame[14 + UOS_TUN_MTU];
    memcpy(frame, mac, 6);
    memcpy(frame + 6, tunnel_mac, 6);
    memcpy(frame + 14, ip, bytes);
    bool v6 = ip[0] != 0x45;
    if (!v6 && tunnel_mac4[0]) { memcpy(frame + 6, tunnel_mac4, 6); }
    net_put16(frame + 12, v6 ? 0x86dd : 0x0800);
    const uint8_t *packet = frame;
    size_t frame_bytes = bytes + 14;
    if (!firewall_ingress(UOS_FW_TUNNEL, &packet, &frame_bytes, now)) {
        tunnel_consumed();
        return;
    }
    ip = packet + 14;
    if (v6) {
        const uint8_t *target = ip + 24;
        if (net_equal(target, ipv6.local.bytes, 16) || net_equal(target, ipv6.global.bytes, 16) ||
            net_equal(target, ipv6.leased.bytes, 16)) {
            ipv6_receive(&ipv6, packet, frame_bytes, now, frame_send, receive_transport6, NULL);
        } else if (packet == frame && tunnel_forwarding() && ip[7] > 1 &&
                   !(target[0] == 0xfe && (target[1] & 0xc0) == 0x80) && !(ip[8] == 0xfe && (ip[9] & 0xc0) == 0x80) &&
                   !tunnel_peer6(target)) {
            struct ip_route_entry route;
            if (ip_route_lookup(&routes, 6, target, now, 0, &route) && route.interface == VIRTIO_IFACE) {
                static const uint8_t zero[16] = {0};
                const uint8_t *next = net_equal(route.gateway, zero, 16) ? target : route.gateway;
                const uint8_t *neighbor = ipv6_neighbor(&ipv6, next, now);
                if (neighbor) {
                    ipv6_neighbor_used(&ipv6, next, now);
                    memcpy(frame, neighbor, 6);
                    memcpy(frame + 6, mac, 6);
                    --frame[21];
                    enum block_result sent = frame_send(NULL, frame, bytes + 14);
                    if (sent == BLOCK_NOT_READY) { return; }
                    if (sent == BLOCK_OK) { ++forwarded_from_tunnel; }
                } else if (ipv6.local.active) {
                    if (!forward_deadline) { forward_deadline = now + 1000; }
                    if (now < forward_deadline) {
                        if (now >= forward_retry &&
                            ipv6_resolve(&ipv6, ipv6.local.bytes, next, now, frame_send, NULL) == BLOCK_OK) {
                            forward_retry = now + 250;
                        }
                        return;
                    }
                }
            }
        }
    } else if (net_equal(ip + 16, ipv4.address, 4)) {
        udp_receive(packet, frame_bytes, now);
        tcp_receive(packet, frame_bytes);
        uint8_t reply[14 + UOS_TUN_MTU];
        size_t n = ethernet_ipv4_reply(&ipv4, mac, packet, frame_bytes, reply, sizeof(reply));
        if (n) { (void)frame_send(NULL, reply, n); }
    }
    tunnel_consumed();
}
static bool virtual_forward(const uint8_t *frame, size_t bytes)
{
    if (!tunnel_forwarding() || bytes < 54 || net_be16(frame + 12) != 0x86dd || !net_equal(frame, mac, 6)) {
        return false;
    }
    const uint8_t *ip = frame + 14;
    size_t length = 40 + net_be16(ip + 4);
    if (!tunnel_route(ip, bytes - 14)) { return false; }
    if (length <= bytes - 14 && length <= UOS_TUN_MTU && ip[7] > 1 && !(ip[8] == 0xfe && (ip[9] & 0xc0) == 0x80) &&
        !(ip[24] == 0xfe && (ip[25] & 0xc0) == 0x80)) {
        uint8_t copy[UOS_TUN_MTU];
        memcpy(copy, ip, length);
        --copy[7];
        if (tunnel_output(copy, length) == FS_OK) { ++forwarded_to_tunnel; }
    }
    return true;
}
struct received_batch {
    struct {
        int id;
        unsigned size;
    } entries[VIRTIO_QUEUE_SIZE];
    unsigned count;
    bool bad;
};

/* The transport owns the DMA ring; the protocol lanes own independently
 * validated socket slots until the batch joins. No descriptor is returned
 * to the device during this interval. */
struct flow_batch {
    struct tcp_rx_work work[VIRTIO_QUEUE_SIZE];
    unsigned count;
};
struct flow_job {
    const struct flow_batch *batch;
    unsigned entries;
};

static void apply_flow_job(unsigned cpu, const struct flow_job *job)
{
    for (unsigned i = 0; i < job->batch->count; ++i) {
        if ((job->entries & (1u << i)) && tcp_rx_apply(&job->batch->work[i])) { ++flow_rx_cpu[cpu]; }
    }
}

static void flow_worker(unsigned slot, void *context) { apply_flow_job(slot + 1, context); }
static void flow_boot(void *context) { apply_flow_job(0, context); }

static void drain_flows(struct flow_batch *batch, unsigned mask)
{
    if (!batch->count) { return; }
    unsigned groups[VIRTIO_QUEUE_SIZE] = {0}, count = 0;
    for (unsigned i = 0; i < batch->count; ++i) {
        unsigned group = 0;
        for (; group < count; ++group) {
            if (batch->work[__builtin_ctz(groups[group])].slot == batch->work[i].slot) { break; }
        }
        if (group == count) { ++count; }
        groups[group] |= 1u << i;
    }
    unsigned workers = 0;
    for (unsigned bits = mask; bits; bits &= bits - 1) { ++workers; }
    if (workers >= count) { workers = count - 1; }
    struct flow_job jobs[1 + SMP_WORKER_LIMIT] = {0};
    for (unsigned i = 0; i < count; ++i) {
        struct flow_job *job = &jobs[i % (workers + 1)];
        job->batch = batch;
        job->entries |= groups[i];
    }
    if (workers) {
        smp_hv_fn lanes[SMP_WORKER_LIMIT];
        void *contexts[SMP_WORKER_LIMIT];
        unsigned selected[SMP_WORKER_LIMIT] = {0}, used = 0;
        for (unsigned i = 0; i < workers; ++i) {
            while (!(mask & (1u << next_flow_worker))) { next_flow_worker = (next_flow_worker + 1) % SMP_WORKER_LIMIT; }
            unsigned bit = 1u << next_flow_worker;
            selected[next_flow_worker] = i + 1;
            next_flow_worker = (next_flow_worker + 1) % SMP_WORKER_LIMIT;
            mask &= ~bit;
            used |= bit;
        }
        unsigned lane = 0;
        for (unsigned slot = 0; slot < SMP_WORKER_LIMIT; ++slot) {
            if (selected[slot]) {
                lanes[lane] = flow_worker;
                contexts[lane++] = &jobs[selected[slot]];
            }
        }
        smp_hv_round(lanes, contexts, used, flow_boot, &jobs[0]);
        ++flow_parallel_batches;
    } else {
        flow_boot(&jobs[0]);
    }
    batch->count = 0;
}

static void receive_completions(unsigned cpu, void *context)
{
    (void)cpu;
    struct received_batch *batch = context;
    unsigned seen = 0;
    while (batch->count < VIRTIO_QUEUE_SIZE) {
        unsigned size;
        int id = virtio_queue_pop(nic.queues, &rx_index, &size);
        if (id == -1) { return; }
        if (id < 0 || size > VIRTIO_BUFFER_SIZE || (seen & (1u << id))) {
            batch->bad = true;
            return;
        }
        seen |= 1u << id;
        batch->entries[batch->count].id = id;
        batch->entries[batch->count++].size = size;
    }
}

static bool nic_irq_ack(void *context)
{
    (void)context;
    virtio_mmio_ack(nic.base);
    ++nic_irqs;
    network_worker_kick(NETWORK_WORKER_DEFAULT);
    return true;
}

static void nic_irq_close(void)
{
    if (nic_route.ticket && !irq_peripheral_close(&nic_route, true)) { outcome = BLOCK_IO; }
}

static enum block_result poll(void *ctx)
{
    (void)ctx;
    struct received_batch batch = {0};
    struct flow_batch flows = {0};
    unsigned routed = 0;
    if (nic.queues->used.index != rx_index) {
        if (!smp_io_complete_routed(SMP_IO_NET, receive_completions, &batch, &routed)) {
            receive_completions(0, &batch);
        }
        if (batch.bad) { return BLOCK_IO; }
    }
    for (unsigned i = 0; i < batch.count; ++i) {
        int id = batch.entries[i].id;
        unsigned size = batch.entries[i].size;
        const unsigned char *p = nic.queues->buffers[id] + NET_HEADER;
        const unsigned char *original = p;
        size_t bytes = size >= NET_HEADER ? size - NET_HEADER : 0;
        uint64_t now = milliseconds(NULL);
        if (bytes >= 14 && bytes <= 1514 && !p[-12] && !p[-11] &&
            firewall_ingress(UOS_FW_QEMU_PRIMARY, &p, &bytes, now)) {
            ++received;
            struct link_datagram datagram;
            if (sockets && !net_equal(p + 6, mac, 6) && link_udp_read(p, bytes, &datagram)) {
                if (datagram.family == 4 && tunnel_peer4(datagram.source) && !(p[6] & 1)) {
                    memcpy(tunnel_mac4, p + 6, 6);
                }
                const uint8_t *global = ipv6_global(&ipv6, now);
                mdns_receive(
                    &mdns, &datagram, ipv4.address,
                    global                  ? global
                        : ipv6.local.active ? ipv6.local.bytes
                                            : NULL,
                    now);
                if (ipv6.local.active && dhcp6_receive(&dhcp6, &datagram, ipv6.local.bytes, now)) {
                    dhcp6_apply(&dhcp6, &ipv6, now);
                }
            }
            if (net_be16(p + 12) == 0x86dd) {
                drain_flows(&flows, routed);
                if (p != original || !virtual_forward(p, bytes)) {
                    ipv6_receive(&ipv6, p, bytes, now, frame_send, receive_transport6, NULL);
                }
                continue;
            }
            dhcp_receive(&dhcp, p, bytes);
            if (renewal.exchange.armed) { dhcp_receive(&renewal.exchange, p, bytes); }
            netprobe_receive(&probe, p, bytes);
            if (sockets) {
                if (p == original) { ourhv_nat_observe(p, bytes, now); }
                if (p == original && net_be16(p + 12) == 0x0800 && ourhv_nat_rx(p, bytes, now)) { continue; }
                udp_receive(p, bytes, milliseconds(NULL));
                if (p == original && tcp_rx_prepare(NET_LINK_PRIMARY, p, bytes, &flows.work[flows.count])) {
                    ++flows.count;
                    continue;
                }
                /* SYN/RST/FIN, ARP, reassembly and tracing can change shared
                 * protocol state. Finish queued data before that work. */
                drain_flows(&flows, routed);
                tcp_receive(p, bytes);
                unsigned char reply[VIRTIO_BUFFER_SIZE];
                size_t n = ethernet_ipv4_reply(&ipv4, mac, p, bytes, reply, sizeof(reply));
                if (n && (net_be16(p + 12) != 0x806 || probe.claim_only) && frame_send(NULL, reply, n) == BLOCK_IO) {
                    return BLOCK_IO;
                }
            }
        }
    }
    drain_flows(&flows, routed);
    for (unsigned i = 0; i < batch.count; ++i) {
        virtio_mmio_submit(&nic, 0, (unsigned)batch.entries[i].id, VIRTIO_BUFFER_SIZE, true);
    }
    if (batch.count) { virtio_mmio_write(nic.base, VMMIO_NOTIFY, 0); }
    virtio_mmio_ack(nic.base);
    /* Reposting can complete another receive before the acknowledge. Keep
     * that work due even if the acknowledge also cleared its interrupt. */
    if (nic_route.ticket && nic.queues->used.index != rx_index) { network_worker_kick(NETWORK_WORKER_DEFAULT); }
    return BLOCK_OK;
}
static bool link_ready(void *ctx)
{
    (void)ctx;
    return nic.base && (virtio_mmio_read(nic.base, VMMIO_STATUS) & 0xcf) == 15;
}
static enum block_result pause_us(void *ctx, unsigned delay)
{
    (void)ctx;
    uint64_t start = milliseconds(NULL), ms = (delay + 999) / 1000;
    do {
        if (!network_worker_pause()) { return BLOCK_NOT_READY; }
    } while (milliseconds(NULL) - start < ms);
    return BLOCK_OK;
}
static enum block_result probe_send(void *ctx, enum netprobe_packet kind, unsigned seq, const void *frame, size_t bytes)
{
    if (!netprobe_packet_valid(&probe, kind, seq, frame, bytes)) { return BLOCK_ARGUMENT; }
    return frame_send(ctx, frame, bytes);
}
static enum block_result udp_send_frame(void *ctx, const struct udp_packet *packet)
{
    unsigned char frame[42 + UDP_LARGE_BYTES];
    size_t bytes;
    return udp_encode_large(packet, frame, sizeof(frame), &bytes) ? frame_send(ctx, frame, bytes) : BLOCK_ARGUMENT;
}
static enum block_result tcp_send_frame(void *ctx, const struct tcp_packet *packet)
{
    unsigned char frame[TCP_FRAME_MAX];
    size_t bytes;
    return tcp_encode(packet, frame, sizeof(frame), &bytes) ? frame_send(ctx, frame, bytes) : BLOCK_ARGUMENT;
}

static enum block_result service_primary_tcp(uint64_t now)
{
    enum block_result result = BLOCK_OK;
    uint64_t first = sent;
    /* Each protocol turn sends at most one packet. Give other protocols
     * a turn after at most one ring's worth, even on a fast peer. */
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) {
        uint64_t prior = sent;
        result = tcp_service(tcp_send_frame, &nic, now);
        if (result != BLOCK_OK || sent == prior) { break; }
    }
    if (sent != first) { virtio_mmio_write(nic.base, VMMIO_NOTIFY, 1); }
    return result;
}
static bool backup_stop(void)
{
    tcp_link_down_on(NET_LINK_WIFI);
    udp_link_down_on(NET_LINK_WIFI);
    backup.online = false;
    return !backup.nic.base || virtio_mmio_release(&backup.nic);
}

static bool backup_start(const uint8_t address[4], const uint8_t gateway[4])
{
    if (backup.nic.base || !ethernet_ipv4_configure(&backup.ipv4, address, 24)) { return false; }
    if (!virtio_mmio_attach_after(&backup.nic, 1, 2, 1u << 5, 0, "virtio-net-backup", nic.base)) { return false; }
    uint32_t generation = virtio_mmio_read(backup.nic.base, VMMIO_CONFIG_GENERATION);
    for (unsigned i = 0; i < 6; ++i) { backup.mac[i] = *(volatile uint8_t *)(backup.nic.base + VMMIO_CONFIG + i); }
    uint8_t secret[32];
    bool ok = virtio_mmio_read(backup.nic.base, VMMIO_CONFIG_GENERATION) == generation &&
        virtio_rng_read(secret, sizeof(secret)) == BLOCK_OK &&
        udp_link_up_on(NET_LINK_WIFI, backup.mac, address, backup.ipv4.mask) &&
        tcp_link_up_on(NET_LINK_WIFI, backup.mac, address, backup.ipv4.mask, secret) &&
        udp_set_gateway_on(NET_LINK_WIFI, gateway) && tcp_set_gateway_on(NET_LINK_WIFI, gateway);
    crypto_wipe(secret, sizeof(secret));
    if (!ok) {
        (void)backup_stop();
        return false;
    }
    backup.rx = backup.tx = 0;
    backup.tx_pending = 0;
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) {
        virtio_mmio_submit(&backup.nic, 0, i, VIRTIO_BUFFER_SIZE, true);
    }
    virtio_mmio_write(backup.nic.base, VMMIO_NOTIFY, 0);
    backup.online = true;
    return true;
}

static enum block_result backup_service(uint64_t now)
{
    struct virtio_mmio *device = &backup.nic;
    unsigned seen = 0;
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) {
        unsigned size;
        int id = virtio_queue_pop(device->queues, &backup.rx, &size);
        if (id == -1) { break; }
        if (id < 0 || size > VIRTIO_BUFFER_SIZE || (seen & (1u << id))) { return BLOCK_IO; }
        seen |= 1u << id;
        const uint8_t *p = device->queues->buffers[id] + NET_HEADER;
        size_t bytes = size >= NET_HEADER ? size - NET_HEADER : 0;
        if (bytes >= 14 && !p[-12] && !p[-11] && firewall_ingress(UOS_FW_QEMU_SECONDARY, &p, &bytes, now)) {
            udp_receive_on(NET_LINK_WIFI, p, bytes, now);
            tcp_receive_on(NET_LINK_WIFI, p, bytes);
            uint8_t reply[VIRTIO_BUFFER_SIZE];
            size_t n = ethernet_ipv4_reply(&backup.ipv4, backup.mac, p, bytes, reply, sizeof(reply));
            if (n && frame_send(&backup, reply, n) == BLOCK_IO) { return BLOCK_IO; }
        }
        virtio_mmio_submit(device, 0, (unsigned)id, VIRTIO_BUFFER_SIZE, true);
        virtio_mmio_write(device->base, VMMIO_NOTIFY, 0);
    }
    virtio_mmio_ack(device->base);
    enum block_result r = udp_service_on(NET_LINK_WIFI, udp_send_frame, &backup, now);
    return r != BLOCK_OK && r != BLOCK_NOT_READY ? r : tcp_service_on(NET_LINK_WIFI, tcp_send_frame, &backup, now);
}
static enum block_result udp_send6_frame(void *ctx, const struct udp_packet *p)
{
    const uint8_t *neighbor = p->peer_mac;
    if (!neighbor && tunnel_peer6(p->peer_ip)) { neighbor = tunnel_mac; }
    if (!neighbor) { return ipv6_resolve(&ipv6, p->local_ip, p->peer_ip, milliseconds(NULL), frame_send, ctx); }
    if (neighbor != tunnel_mac) { ipv6_neighbor_used_mac(&ipv6, neighbor, milliseconds(NULL)); }
    unsigned char frame[IPV6_ETH_HEADER + 8 + UDP_IPV6_BYTES];
    size_t size = p->bytes + 8;
    size_t bytes = ipv6_header(frame, sizeof(frame), p->local_mac, neighbor, p->local_ip, p->peer_ip, 17, 64, size);
    if (!bytes || !p->local_port || !p->peer_port) { return BLOCK_ARGUMENT; }
    unsigned char *u = frame + IPV6_ETH_HEADER;
    net_put16(u, p->local_port);
    net_put16(u + 2, p->peer_port);
    net_put16(u + 4, (unsigned)size);
    net_put16(u + 6, 0);
    if (p->bytes) { memcpy(u + 8, p->payload, p->bytes); }
    unsigned sum = ipv6_checksum(p->local_ip, p->peer_ip, 17, u, size);
    net_put16(u + 6, sum ? sum : 65535);
    return frame_send(ctx, frame, bytes);
}
static enum block_result tcp_send6_frame(void *ctx, const struct tcp_packet *p)
{
    const uint8_t *neighbor = p->peer_mac;
    if (!neighbor && tunnel_peer6(p->peer_ip)) { neighbor = tunnel_mac; }
    if (!neighbor) { return ipv6_resolve(&ipv6, p->local_ip, p->peer_ip, milliseconds(NULL), frame_send, ctx); }
    if (neighbor != tunnel_mac) { ipv6_neighbor_used_mac(&ipv6, neighbor, milliseconds(NULL)); }
    unsigned char frame[IPV6_ETH_HEADER + TCP_HEADER_MAX + UOS_TCP_MAX_BYTES], *segment = frame + IPV6_ETH_HEADER;
    size_t size = tcp_segment_encode(p, segment, sizeof(frame) - IPV6_ETH_HEADER);
    if (!size) { return BLOCK_ARGUMENT; }
    size_t bytes = ipv6_header(frame, sizeof(frame), p->local_mac, neighbor, p->local_ip, p->peer_ip, 6, 64, size);
    if (!bytes) { return BLOCK_ARGUMENT; }
    net_put16(segment + 16, ipv6_checksum(p->local_ip, p->peer_ip, 6, segment, size));
    return frame_send(ctx, frame, bytes);
}
bool qemu_ipv6_bindable(const uint8_t *address)
{
    if (!ready || primary_paused) { return false; }
    uint64_t now = milliseconds(NULL);
    const struct ipv6_address *assigned[] = {&ipv6.local, &ipv6.global, &ipv6.leased};
    for (unsigned i = 0; i < sizeof(assigned) / sizeof(assigned[0]); ++i) {
        if (assigned[i]->active && ipv6_address_state(assigned[i], now) != IPV6_EXPIRED &&
            net_equal(address, assigned[i]->bytes, 16)) {
            return true;
        }
    }
    return false;
}

int64_t qemu_ipv6_socket(uint64_t owner, unsigned operation, const struct uos_ipv6_peer *peer)
{
    if (!ready || !ipv6.local.active) { return UOS_ENETDOWN; }
    if (operation == UOS_IPV6_TCP_LISTEN) { return tcp_listen6(owner, peer->port); }
    if (operation == UOS_IPV6_TCP_LISTEN_DUAL) { return tcp_listen_dual(owner, peer->port); }
    unsigned char source[16], hop[16];
    uint64_t now = milliseconds(NULL);
    struct ip_route_entry route;
    if (ip_route_lookup(&routes, IP_ROUTE_V6, peer->address, now, 0, &route) && route.interface == LOCAL_IFACE) {
        memcpy(source, peer->address, 16);
        memcpy(hop, peer->address, 16);
    } else if (tunnel_peer6(peer->address)) {
        const uint8_t *local =
            peer->address[0] == 0xfe && (peer->address[1] & 0xc0) == 0x80 ? ipv6.local.bytes : ipv6_global(&ipv6, now);
        if (!local) { return UOS_EHOSTUNREACH; }
        memcpy(source, local, 16);
        memcpy(hop, peer->address, 16);
    } else if (!ipv6_route(&ipv6, peer->address, now, source, hop)) {
        return UOS_EHOSTUNREACH;
    }
    return operation == UOS_IPV6_TCP_OPEN ? tcp_open6(owner, peer, source, hop, now)
                                          : udp_open6(owner, peer, source, hop);
}
bool qemu_loopback_route(unsigned cpu)
{
    const uint8_t address[16] = {[15] = 1};
    struct ip_route_entry route;
    return ip_route_lookup(&routes, IP_ROUTE_V6, address, 0, cpu, &route) && route.interface == LOCAL_IFACE;
}
static void ipv4_routes(const struct dhcp_lease *lease)
{
    struct ip_route_entry route = {.family = IP_ROUTE_V4, .interface = VIRTIO_IFACE, .prefix = ipv4.prefix};
    memcpy(route.network, lease->address, 4);
    (void)ip_route_set(&routes, &route);
    if (!lease->have_router) { return; }
    route.prefix = 0;
    route.metric = 100;
    memcpy(route.gateway, lease->router, 4);
    if (ip_route_set(&routes, &route)) {
        (void)udp_set_gateway(route.gateway);
        (void)tcp_set_gateway(route.gateway);
    }
}
static const struct netprobe_io probe_io = {NULL, probe_send, poll, pause_us, milliseconds, link_ready};
static void finish_dns(enum dns_status status)
{
    if (dns_socket) {
        (void)udp_close(DNS_OWNER, dns_socket);
        dns_socket = 0;
    }
    if (dns_tcp) {
        unsigned char trailing;
        uint64_t now = milliseconds(NULL);
        if (!tcp_read(DNS_OWNER, dns_tcp, &trailing, 1)) {
            (void)tcp_close(DNS_OWNER, dns_tcp, now);
        } else {
            (void)tcp_abort(DNS_OWNER, dns_tcp, now);
        }
        dns_tcp = 0;
    }
    dns.status = status;
    dns_cache_put(&dns_cache[dns_interface], dns_scope, &dns, milliseconds(NULL));
}
static void service_dns_tcp(void)
{
    int64_t result = tcp_status(DNS_OWNER, dns_tcp);
    if (result == UOS_EAGAIN) { return; }
    if (result) {
        finish_dns(DNS_SERVER_ERROR);
        return;
    }
    if (!dns_tcp_sent) {
        uint8_t query[2 + DNS_QUERY_MAX];
        size_t bytes;
        if (dns_encode(&dns, query + 2, sizeof(query) - 2, &bytes) != BLOCK_OK) {
            finish_dns(DNS_UNSUPPORTED);
            return;
        }
        net_put16(query, (unsigned)bytes);
        result = tcp_write(DNS_OWNER, dns_tcp, query, bytes + 2);
        if (result == UOS_EAGAIN) { return; }
        if (result != (int64_t)bytes + 2) {
            finish_dns(DNS_SERVER_ERROR);
            return;
        }
        dns_tcp_sent = true;
        ++dns.sent;
    }
    size_t left = dns_stream_length - dns_stream_used;
    if (left > UOS_TCP_MAX_BYTES) { left = UOS_TCP_MAX_BYTES; }
    result = tcp_read(DNS_OWNER, dns_tcp, dns_stream + dns_stream_used, left);
    if (result == UOS_EAGAIN) { return; }
    if (result <= 0) {
        finish_dns(DNS_SERVER_ERROR);
        return;
    }
    dns_stream_used += (size_t)result;
    if (dns_stream_used < dns_stream_length) { return; }
    if (dns_stream_length == 2) {
        dns_stream_length = net_be16(dns_stream);
        dns_stream_used = 0;
        if (dns_stream_length < 12 || dns_stream_length > sizeof(dns_stream)) { finish_dns(DNS_STREAM_LENGTH); }
    } else {
        dns_receive_tcp(&dns, dns_stream, dns_stream_used);
        if (dns.seen) {
            finish_dns(dns.observed_status);
        } else {
            dns_stream_length = 2;
            dns_stream_used = 0;
        }
    }
}
static void service_dns(uint64_t now)
{
    if (!dns_socket && !dns_tcp) { return; }
    enum net_link_id current;
    if (!tcp_route4(dns_peer.ipv4, &current, NULL, NULL) || current != dns_interface ||
        tcp_route_generation(current) != dns_route_generation) {
        finish_dns(DNS_CANCELLED);
        return;
    }
    if (now >= dns_deadline) {
        finish_dns(DNS_TIMEOUT);
        return;
    }
    if (dns_tcp) {
        service_dns_tcp();
        return;
    }
    unsigned char packet[DNS_MESSAGE_MAX];
    int64_t bytes = udp_recv(DNS_OWNER, dns_socket, packet, sizeof(packet));
    if (bytes >= 0) { dns_receive(&dns, packet, (size_t)bytes); }
    if (dns.seen && dns.observed_status == DNS_TRUNCATED) {
        (void)udp_close(DNS_OWNER, dns_socket);
        dns_socket = 0;
        int64_t handle = tcp_open(DNS_OWNER, &dns_peer, now);
        if (handle <= 0) {
            finish_dns(DNS_SERVER_ERROR);
            return;
        }
        dns_tcp = (uint64_t)handle;
        dns.seen = false;
        dns_tcp_sent = false;
        dns_stream_length = 2;
        dns_stream_used = 0;
        return;
    }
    if (dns.seen) {
        finish_dns(dns.observed_status);
        return;
    }
    if (now < dns_retry) { return; }
    if (dns.sent == 3) {
        finish_dns(DNS_TIMEOUT);
        return;
    }
    size_t length;
    if (dns_encode(&dns, packet, sizeof(packet), &length) != BLOCK_OK) {
        finish_dns(DNS_UNSUPPORTED);
        return;
    }
    int64_t result = udp_send(DNS_OWNER, dns_socket, packet, length, now);
    if (result == (int64_t)length) {
        dns.issued = dns.written = true;
        ++dns.sent;
        dns_retry = now + 2200;
    } else if (result != UOS_EAGAIN && result != UOS_ETIMEDOUT && result != UOS_EHOSTUNREACH) {
        finish_dns(DNS_CANCELLED);
    }
}
static bool start_dns(const char *text, unsigned type)
{
    if (!ready || dns_socket || dns_tcp) { return false; }
    struct app_args args;
    if (!app_args_parse(text, &args) || !args.count || args.count > 3) { return false; }
    unsigned port = 53;
    struct uos_udp_peer peer = {0};
    if (args.count >= 2) {
        if (!network_parse_ipv4(args.bytes + args.offset[1], peer.ipv4)) { return false; }
        if (args.count == 3 && (!app_args_uint(args.bytes + args.offset[2], 65535, &port) || !port)) { return false; }
        peer.port = (uint16_t)port;
    } else {
        for (unsigned candidate = NET_LINK_PRIMARY; candidate < NET_LINK_COUNT; ++candidate) {
            struct tcp_link_info link;
            enum net_link_id routed;
            if (!tcp_link_info((enum net_link_id)candidate, &link) || !link.online) { continue; }
            peer = resolver_override[candidate];
            if (!peer.port) {
                memcpy(peer.ipv4, link.resolver, 4);
                peer.port = 53;
            }
            if (net_link_v4_unicast(peer.ipv4) && tcp_route4(peer.ipv4, &routed, NULL, NULL) && routed == candidate) {
                break;
            }
            peer.port = 0;
        }
        if (!peer.port) { return false; }
    }
    port = peer.port;
    if (!tcp_route4(peer.ipv4, &dns_interface, NULL, NULL)) { return false; }
    dns_route_generation = tcp_route_generation(dns_interface);
    dns_scope = dns_cache_scope_update(
        &resolver[dns_interface], &dns_cache[dns_interface], dns_route_generation, net_be32(peer.ipv4), (uint16_t)port);
    if (dns_cache_get_type(&dns_cache[dns_interface], dns_scope, args.bytes, type, milliseconds(NULL), &dns)) {
        return true;
    }
    unsigned char entropy[32];
    struct dns_query next = {0};
    bool ok = virtio_rng_read(entropy, sizeof(entropy)) == BLOCK_OK &&
        dns_begin_type(&next, args.bytes, entropy, type) == BLOCK_OK;
    crypto_wipe(entropy, sizeof(entropy));
    if (!ok) { return false; }
    peer.local_port = (uint16_t)next.port;
    int64_t socket = udp_open_dns(DNS_OWNER, &peer);
    if (socket <= 0) { return false; }
    dns_peer = (struct uos_tcp_peer){.port = peer.port};
    memcpy(dns_peer.ipv4, peer.ipv4, 4);
    dns = next;
    dns_socket = (uint64_t)socket;
    dns_retry = milliseconds(NULL);
    dns_deadline = dns_retry + 10000;
    return true;
}
static bool renew_random(void *ctx, unsigned char out[32])
{
    (void)ctx;
    return virtio_rng_read(out, 32) == BLOCK_OK;
}

static uint64_t idle_deadline(void)
{
#ifdef OUROS_TICKLESS
    /* Only park a stable, interrupt-driven link. Keep polling while
     * servicing a transport or control path that still depends on it. */
    if (!nic_route.bound || !irq_console_interrupts() || primary_paused || backup.online || probe.phase != NP_READY ||
        probe.reply_pending || dns_socket || dns_tcp || udp_open_count() || renewal.exchange.armed || renewal.queued ||
        tunnel_forwarding() || ourhv_nat_poll_needed()) {
        return 0;
    }
    uint64_t now = milliseconds(NULL), wake = now + 1000, tcp = tcp_service_deadline(now);
    if (tcp < wake) { wake = tcp; }
    if (!static_prefix && dhcp.lease.seconds != UINT32_MAX) {
        uint64_t t1 = (uint64_t)dhcp.lease.seconds * 500;
        uint64_t advertised = (uint64_t)dhcp.lease.t1_seconds * 1000;
        if (advertised && advertised < t1) { t1 = advertised; }
        if (lease_origin + t1 < wake) { wake = lease_origin + t1; }
    }
    if (dhcp6.state != DHCP6_OFF) {
        uint64_t next = dhcp6.state == DHCP6_BOUND ? dhcp6.renew : dhcp6.next;
        if (next < wake) { wake = next; }
    }
    if (ipv6.local.active && (ipv6.router || ipv6.solicitations < 3)) {
        uint64_t next = ipv6.router ? ipv6.advertise_at : ipv6.solicit_at;
        if (next < wake) { wake = next; }
    }
    const struct ipv6_address *addresses[] = {&ipv6.local, &ipv6.global, &ipv6.leased};
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); ++i) {
        const struct ipv6_address *address = addresses[i];
        if (ipv6_address_state(address, now) == IPV6_TENTATIVE && address->dad < wake) { wake = address->dad; }
    }
    for (unsigned i = 0; i < IPV6_NEIGHBORS; ++i) {
        const struct ipv6_neighbor *neighbor = &ipv6.neighbors[i];
        if (neighbor->state != IPV6_NUD_NONE && neighbor->state != IPV6_NUD_STALE && neighbor->expires < wake) {
            wake = neighbor->expires;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (mdns.size[i]) { return 0; }
        if (mdns.query[0] && mdns.attempts[i] < 3 && (!i || ipv6.local.active) && mdns.next[i] < wake) {
            wake = mdns.next[i];
        }
    }
    if (wake > now + 10) {
        uint64_t hz = timer_frequency();
        return wake / 1000 * hz + (wake % 1000 * hz + 999) / 1000;
    }
#endif
    return 0;
}

static void run(void *ctx)
{
    (void)ctx;
    unsigned char entropy[64];
    outcome = BLOCK_NOT_READY;
    if (virtio_rng_read(entropy, sizeof(entropy)) != BLOCK_OK) { goto done; }
    const struct dhcp_io io = {NULL, frame_send, poll, pause_us, milliseconds, link_ready};
    if (static_prefix) {
        memcpy(dhcp.lease.address, static_ip, 4);
        net_put32(dhcp.lease.mask, UINT32_MAX << (32 - static_prefix));
        dhcp.lease.have_mask = true;
        dhcp.lease.seconds = UINT32_MAX;
        outcome = BLOCK_OK;
    } else {
        outcome = dhcp_probe_run(&io, mac, entropy, &dhcp);
    }
    if (outcome != BLOCK_OK) { goto done; }
    lease_origin = static_prefix ? milliseconds(NULL) : dhcp.request_origin;
    const struct dhcp_lease *lease = &dhcp.lease;
    uint32_t mask = net_be32(lease->mask);
    if (!lease->have_mask || !mask || mask == UINT32_MAX ||
        !ethernet_ipv4_configure(&ipv4, lease->address, net_ipv4_prefix(mask)) || net_be32(ipv4.mask) != mask) {
        outcome = BLOCK_UNSUPPORTED;
        goto done;
    }
    outcome = lease->have_router ? netprobe_gateway(&probe_io, mac, lease, entropy + 10, lease_origin, &probe)
                                 : netprobe_claim(&probe_io, mac, lease, entropy + 10, lease_origin, &probe);
    if (outcome != BLOCK_OK) { goto done; }
    if (!udp_link_up(mac, lease->address, lease->mask) ||
        !tcp_link_up(mac, lease->address, lease->mask, entropy + 32)) {
        udp_link_down();
        outcome = BLOCK_IO;
        goto done;
    }
    sockets = ready = true;
    tcp_link_resolver(NET_LINK_PRIMARY, lease->have_dns ? lease->dns : NULL);
    memcpy(primary_secret, entropy + 32, sizeof(primary_secret));
    ourhv_nat_uplink(
        true, mac, lease->address, lease->mask, lease->have_router ? lease->router : NULL,
        lease->have_dns ? lease->dns : NULL);
    const struct ip_route_entry loop4 = {
        .family = IP_ROUTE_V4, .prefix = 8, .interface = LOCAL_IFACE, .network = {127}};
    const struct ip_route_entry loop6 = {
        .family = IP_ROUTE_V6, .prefix = 128, .interface = LOCAL_IFACE, .network = {[15] = 1}};
    (void)ip_route_set(&routes, &loop4);
    (void)ip_route_set(&routes, &loop6);
    tcp_enable_loopback();
    udp_enable_loopback();
    ipv4_routes(lease);
    if (!mdns.query[0]) { (void)mdns_lookup(&mdns, "_ouros._tcp.local", milliseconds(NULL)); }
    uint32_t dhcp6_seed = net_be32(entropy + 6);
    while (network_worker_pause_until(idle_deadline)) {
        uint64_t now = milliseconds(NULL);
        if (!link_ready(NULL)) {
            outcome = BLOCK_NOT_READY;
            break;
        }
        if (!static_prefix && !primary_paused) {
            struct dhcp_lease prior = *lease;
            const struct dhcp_renew_io renew_io = {NULL, frame_send, renew_random, milliseconds};
            enum block_result renewed = dhcp_renew_service(&renew_io, &renewal, mac, &dhcp.lease, &lease_origin);
            if (renewed != BLOCK_OK) {
                outcome = renewed;
                break;
            }
            if (!net_equal(prior.address, lease->address, 4) || !net_equal(prior.mask, lease->mask, 4)) {
                outcome = BLOCK_NOT_READY;
                break;
            }
            if (prior.have_dns != lease->have_dns || !net_equal(prior.dns, lease->dns, 4) ||
                prior.have_router != lease->have_router || !net_equal(prior.router, lease->router, 4)) {
                tcp_link_resolver(NET_LINK_PRIMARY, lease->have_dns ? lease->dns : NULL);
                ipv4_routes(lease);
                ourhv_nat_uplink(
                    true, mac, lease->address, lease->mask, lease->have_router ? lease->router : NULL,
                    lease->have_dns ? lease->dns : NULL);
            }
        }
        if (!dhcp_lease_remaining(lease, now, lease_origin)) {
            outcome = BLOCK_NOT_READY;
            break;
        }
        if (backup.online) {
            enum block_result backup_result = backup_service(now);
            if (backup_result != BLOCK_OK && backup_result != BLOCK_NOT_READY) { (void)backup_stop(); }
        }
        service_dns(now);
        if (primary_paused) { continue; }
        outcome = netprobe_service(&probe_io, &probe);
        if (outcome != BLOCK_OK) { break; }
        tunnel_ingress(now);
        outcome = udp_service(udp_send_frame, NULL, now);
        if (outcome != BLOCK_OK && outcome != BLOCK_NOT_READY) { break; }
        outcome = service_primary_tcp(now);
        if (outcome != BLOCK_OK && outcome != BLOCK_NOT_READY) { break; }
        uint8_t nat_frame[VIRTIO_BUFFER_SIZE - NET_HEADER];
        size_t nat_bytes = 0;
        while (ourhv_nat_tx_next(now, nat_frame, sizeof(nat_frame), &nat_bytes)) {
            if (frame_send(NULL, nat_frame, nat_bytes) == BLOCK_IO) {
                outcome = BLOCK_IO;
                break;
            }
        }
        if (outcome != BLOCK_OK && outcome != BLOCK_NOT_READY) { break; }
        ipv6_service(&ipv6, now, frame_send, NULL);
        if (ipv6.managed && !dhcp6.state) { dhcp6_start(&dhcp6, mac, dhcp6_seed, now); }
        dhcp6_service(&dhcp6, mac, ipv6.local.active ? ipv6.local.bytes : NULL, now, frame_send, NULL);
        if (!dhcp6.expires) { dhcp6_apply(&dhcp6, &ipv6, now); }
        mdns_service(&mdns, mac, ipv4.address, ipv6.local.active ? ipv6.local.bytes : NULL, now, frame_send, NULL);
        for (unsigned i = 0; i < IPV6_NEIGHBORS; ++i) {
            const struct ipv6_neighbor *n = &ipv6.neighbors[i];
            if (ipv6_neighbor(&ipv6, n->address, now)) {
                tcp_neighbor6(n->address, n->mac);
                udp_neighbor6(n->address, n->mac, now);
            }
        }
        uint8_t peer[16];
        if (tunnel_get_peer6(peer) && !net_equal(peer, ipv6.local.bytes, 16)) {
            tcp_neighbor6(peer, tunnel_mac);
            udp_neighbor6(peer, tunnel_mac, now);
        }
        outcome = udp_service6(udp_send6_frame, NULL, now);
        if (outcome != BLOCK_OK && outcome != BLOCK_NOT_READY) { break; }
        outcome = tcp_service6(tcp_send6_frame, NULL, now);
        if (outcome != BLOCK_OK && outcome != BLOCK_NOT_READY) { break; }
    }
done:
    ourhv_nat_uplink(false, NULL, NULL, NULL, NULL, NULL);
    crypto_wipe(entropy, sizeof(entropy));
    ready = false;
    if (dns_socket || dns_tcp) { finish_dns(DNS_CANCELLED); }
    if (sockets) {
        udp_link_down();
        tcp_link_down();
        sockets = false;
    }
    if (!backup_stop()) { outcome = BLOCK_IO; }
    primary_paused = false;
    crypto_wipe(primary_secret, sizeof(primary_secret));
    netprobe_close(&probe);
    ip_route_remove_interface(&routes, LOCAL_IFACE);
    ip_route_remove_interface(&routes, VIRTIO_IFACE);
    nic_irq_close();
    if (!virtio_mmio_release(&nic)) { outcome = BLOCK_IO; }
}
static bool start(void)
{
    if (network_worker_active() || !virtio_rng_ready() || !virtio_mmio_attach(&nic, 1, 2, 1u << 5, 0, "virtio-net")) {
        return false;
    }
    uint32_t generation = virtio_mmio_read(nic.base, VMMIO_CONFIG_GENERATION);
    for (unsigned i = 0; i < 6; ++i) { mac[i] = *(volatile uint8_t *)(nic.base + VMMIO_CONFIG + i); }
    /* Read the device's offered MQ capacity. The control queue would be
     * needed to activate extra pairs; the current backend uses pair zero. */
    virtio_mmio_write(nic.base, VMMIO_FEATURE_SEL, 0);
    offered_pairs = 1;
    if (virtio_mmio_read(nic.base, VMMIO_FEATURES) & (1u << 22)) {
        volatile const uint8_t *config = (const void *)(nic.base + VMMIO_CONFIG);
        offered_pairs = (unsigned)config[8] | (unsigned)config[9] << 8;
    }
    if (virtio_mmio_read(nic.base, VMMIO_CONFIG_GENERATION) != generation || (mac[0] & 1)) {
        (void)virtio_mmio_release(&nic);
        return false;
    }
    rx_index = 0;
    tx_index = 0;
    received = sent = 0;
    tx_pending = tx_peak = 0;
    memset(flow_rx_cpu, 0, sizeof(flow_rx_cpu));
    flow_parallel_batches = 0;
    next_flow_worker = 0;
    dhcp = (struct dhcp_client){0};
    renewal = (struct dhcp_renewal){0};
    probe = (struct netprobe){0};
    dns = (struct dns_query){0};
    memset(dns_cache, 0, sizeof(dns_cache));
    dhcp6 = (struct dhcp6){0};
    mdns = (struct mdns){0};
    (void)mdns_configure(&mdns, "ouros.local", 0);
    memset(tunnel_mac4, 0, sizeof(tunnel_mac4));
    forward_deadline = forward_retry = forwarded_to_tunnel = forwarded_from_tunnel = 0;
    ipv6_init(&ipv6, &routes, VIRTIO_IFACE, mac);
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) { virtio_mmio_submit(&nic, 0, i, VIRTIO_BUFFER_SIZE, true); }
    virtio_mmio_write(nic.base, VMMIO_NOTIFY, 0);
    nic_irqs = 0;
    unsigned intid = irq_wanted ? virtio_mmio_intid(&nic) : 0;
    if (intid && !irq_peripheral_open(&nic_route, "virtio-net", intid, true, nic_irq_ack, NULL, NULL)) {
        console_write("virtio-net IRQ route unavailable; using the 10 ms poll.\n");
    }
    /* Receive completions interrupt; transmit completions are reaped when
     * the worker sends, as before. */
    if (nic_route.ticket) { virtio_mmio_interrupts(&nic, 0, true); }
    if (network_worker_start(run, NULL)) { return true; }
    nic_irq_close();
    (void)virtio_mmio_release(&nic);
    return false;
}
static void print_ip(const unsigned char ip[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        if (i) { console_putc('.'); }
        console_u64(ip[i]);
    }
}
static void print_ip6(const unsigned char ip[16])
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) {
        if (i && !(i & 1)) { console_putc(':'); }
        console_putc(hex[ip[i] >> 4]);
        console_putc(hex[ip[i] & 15]);
    }
}
static bool command(const char *s, const char *word)
{
    while (*word && *s == *word) {
        ++s;
        ++word;
    }
    return !*word && (!*s || *s == ' ');
}
static bool resolver_command(const char *text)
{
    struct app_args args;
    unsigned port = 53;
    struct uos_udp_peer peer = {0};
    if (!app_args_parse(text, &args) || args.count < 2 || args.count > 3) { return false; }
    const char *role = args.bytes;
    enum net_link_id id;
    if (command(role, "primary") && !role[7]) {
        id = NET_LINK_PRIMARY;
    } else if (command(role, "secondary") && !role[9]) {
        id = NET_LINK_WIFI;
    } else {
        return false;
    }
    const char *address = args.bytes + args.offset[1];
    if (!(args.count == 2 && command(address, "auto") && !address[4])) {
        if (!network_parse_ipv4(address, peer.ipv4) || !net_link_v4_unicast(peer.ipv4) ||
            (args.count == 3 && (!app_args_uint(args.bytes + args.offset[2], 65535, &port) || !port))) {
            return false;
        }
        peer.port = (uint16_t)port;
    }
    if (dns_socket || dns_tcp) { finish_dns(DNS_CANCELLED); }
    resolver_override[id] = peer;
    return true;
}
bool qemu_network_command(const char *line)
{
    if (!command(line, "qnet")) { return false; }
    if ((command(line, "qnet irq on") && !line[11]) || (command(line, "qnet irq off") && !line[12])) {
        bool on = !line[11];
        if (network_worker_active()) {
            console_write("virtio-net IRQ mode changes only while the link is down.\n");
        } else {
            irq_wanted = on;
            console_write(on ? "virtio-net completions by IRQ.\n" : "virtio-net completions by 10 ms poll.\n");
        }
    } else if (command(line, "qnet up") && !line[7]) {
        if (!network_worker_active()) { static_prefix = 0; }
        console_write(
            start() ? "virtio-net DHCP started.\n" : "virtio-net unavailable. Check timer, device and virtio-rng.\n");
    } else if (command(line, "qnet static") && line[11] == ' ') {
        bool ok = !network_worker_active() && network_parse_ipv4(line + 12, static_ip);
        if (ok) {
            static_prefix = 24;
            ok = start();
        }
        console_write(ok ? "virtio-net static /24 started.\n" : "virtio-net static address unavailable.\n");
    } else if (command(line, "qnet linklocal") && !line[14]) {
        /* RFC 3927 IPv4 link-local for networks without DHCPv4, such as an
         * IPv6-only one (task 588): 169.254.1.0-169.254.254.255 from the
         * MAC, claimed with ARP probes. SLAAC runs as with any address. */
        bool ok = !network_worker_active();
        if (ok) {
            static_ip[0] = 169;
            static_ip[1] = 254;
            static_ip[2] = (uint8_t)(1 + (mac[2] ^ mac[4]) % 254);
            static_ip[3] = mac[5];
            static_prefix = 16;
            ok = start();
        }
        console_write(ok ? "virtio-net IPv4 link-local /16 started.\n" : "virtio-net link-local unavailable.\n");
    } else if (command(line, "qnet backup") && line[11] == ' ') {
        struct app_args args;
        uint8_t address[4], gateway[4];
        bool ok = ready && static_prefix && app_args_parse(line + 12, &args) && args.count == 2 &&
            network_parse_ipv4(args.bytes + args.offset[0], address) &&
            network_parse_ipv4(args.bytes + args.offset[1], gateway) && !net_equal(address, ipv4.address, 4) &&
            backup_start(address, gateway);
        console_write(ok ? "virtio-net backup ready.\n" : "virtio-net backup unavailable.\n");
    } else if (command(line, "qnet primary off") && !line[16]) {
        if (!ready || !backup.online || !static_prefix || primary_paused) {
            console_write("virtio-net primary transition unavailable.\n");
        } else {
            if (dns_socket || dns_tcp) { finish_dns(DNS_CANCELLED); }
            primary_paused = true;
            tcp_link_down();
            udp_link_down();
            ip_route_remove_interface(&routes, VIRTIO_IFACE);
            ourhv_nat_uplink(false, NULL, NULL, NULL, NULL, NULL);
            console_write("virtio-net primary paused.\n");
        }
    } else if (command(line, "qnet primary on") && !line[15]) {
        if (ready && primary_paused && udp_link_up(mac, ipv4.address, ipv4.mask) &&
            tcp_link_up(mac, ipv4.address, ipv4.mask, primary_secret)) {
            tcp_enable_loopback();
            udp_enable_loopback();
            ipv4_routes(&dhcp.lease);
            tcp_link_resolver(NET_LINK_PRIMARY, dhcp.lease.have_dns ? dhcp.lease.dns : NULL);
            ourhv_nat_uplink(
                true, mac, dhcp.lease.address, dhcp.lease.mask, dhcp.lease.have_router ? dhcp.lease.router : NULL,
                dhcp.lease.have_dns ? dhcp.lease.dns : NULL);
            primary_paused = false;
            console_write("virtio-net primary restored.\n");
        } else {
            if (primary_paused) {
                tcp_link_down();
                udp_link_down();
            }
            console_write("virtio-net primary transition unavailable.\n");
        }
    } else if (command(line, "qnet route") && line[10] == ' ') {
        enum net_link_id interface;
        uint8_t target[4], source[4], hop[4];
        if (network_parse_ipv4(line + 11, target) && tcp_route4(target, &interface, source, hop)) {
            console_write(
                interface == NET_LINK_PRIMARY ? "IPv4 route interface=primary source="
                                              : "IPv4 route interface=backup source=");
            print_ip(source);
            console_write(" next_hop=");
            print_ip(hop);
            console_write(" generation=");
            console_u64(tcp_route_generation(interface));
            console_write("\n");
        } else {
            console_write("IPv4 route unavailable.\n");
        }
    } else if (command(line, "qnet route6") && line[11] == ' ') {
        uint8_t target[16], source[16], hop[16];
        if (ready && !primary_paused && ipv6_parse(line + 12, target) &&
            ipv6_route(&ipv6, target, milliseconds(NULL), source, hop)) {
            console_write("IPv6 route source=");
            print_ip6(source);
            console_write(" next_hop=");
            print_ip6(hop);
            console_write("\n");
        } else {
            console_write("IPv6 route unavailable.\n");
        }
    } else if (command(line, "qnet ipv6") && !line[9]) {
        if (ready) {
            uint64_t now = milliseconds(NULL);
            const struct ipv6_address *addresses[] = {&ipv6.local, &ipv6.global, &ipv6.leased};
            const char *names[] = {"local", "SLAAC", "DHCPv6"};
            for (unsigned i = 0; i < 3; ++i) {
                const struct ipv6_address *a = addresses[i];
                console_write(names[i]);
                console_write(" address=");
                print_ip6(a->bytes);
                console_write(" state=");
                console_u64(ipv6_address_state(a, now));
                console_write(" preferred_ms=");
                console_u64(a->preferred > now ? a->preferred - now : 0);
                console_write(" valid_ms=");
                console_u64(a->valid > now ? a->valid - now : 0);
                console_write("\n");
            }
            for (unsigned i = 0; i < 4; ++i) {
                const struct ipv6_resolver *r = &ipv6.resolvers[i];
                if (r->expires > now) {
                    console_write("RA DNS=");
                    print_ip6(r->address);
                    console_write(" remaining_ms=");
                    console_u64(r->expires - now);
                    console_write("\n");
                }
            }
            console_write("Router advertisements=");
            console_u64(ipv6.advertisements);
            console_write("\n");
        } else {
            console_write("IPv6 interface unavailable.\n");
        }
    } else if (command(line, "qnet down") && !line[9]) {
        bool stopped = !nic.base || network_worker_stop();
        if (stopped && nic.base) { stopped = virtio_mmio_release(&nic); }
        console_write(stopped ? "virtio-net stopped.\n" : "virtio-net teardown failed.\n");
    } else if (command(line, "qnet ping") && line[9] == ' ') {
        unsigned char ip[4], entropy[32];
        bool ok = ready && !primary_paused && network_parse_ipv4(line + 10, ip) &&
            virtio_rng_read(entropy, sizeof(entropy)) == BLOCK_OK &&
            netprobe_ping_start(&probe, ip, entropy, milliseconds(NULL)) == BLOCK_OK;
        crypto_wipe(entropy, sizeof(entropy));
        console_write(ok ? "virtio-net ping queued.\n" : "virtio-net ping unavailable.\n");
    } else if (command(line, "qnet trace on") && line[13] == ' ') {
        unsigned port;
        if (app_args_uint(line + 14, 65535, &port) && port) {
            tcp_trace_start((uint16_t)port);
            console_write("TCP trace enabled.\n");
        } else {
            console_write("Usage: qnet trace on PORT\n");
        }
    } else if (command(line, "qnet trace show") && !line[15]) {
        static const char *const events[] = {"allow", "drop", "open", "retry", "link-lost"};
        unsigned overwritten;
        unsigned rows = tcp_trace_count(&overwritten);
        for (unsigned i = 0; i < rows; ++i) {
            struct tcp_trace_row row;
            if (!tcp_trace_read(i, &row)) { break; }
            console_write("TCP trace ");
            console_write(events[row.event]);
            console_write(" ms=");
            console_u64(row.time);
            console_write(" interface=");
            console_write(row.interface == NET_LINK_PRIMARY ? "primary" : "secondary");
            console_write(" generation=");
            console_u64(row.route_generation);
            console_write(" direction=");
            console_u64(row.direction);
            console_write(" local=");
            if (row.family == 4) {
                print_ip(row.local);
            } else {
                print_ip6(row.local);
            }
            console_write(" peer=");
            if (row.family == 4) {
                print_ip(row.peer);
            } else {
                print_ip6(row.peer);
            }
            console_write(" ports=");
            console_u64(row.local_port);
            console_putc('/');
            console_u64(row.peer_port);
            console_write(" seq=");
            console_u64(row.seq);
            console_write(" ack=");
            console_u64(row.ack);
            console_write(" flags=");
            console_u64(row.flags);
            console_write("\n");
        }
        console_write("TCP trace rows=");
        console_u64(rows);
        console_write(" overwritten=");
        console_u64(overwritten);
        console_write("\n");
    } else if (command(line, "qnet trace off") && !line[14]) {
        tcp_trace_stop();
        console_write("TCP trace stopped.\n");
    } else if (command(line, "qnet resolver") && line[13] == ' ') {
        console_write(
            resolver_command(line + 14) ? "Interface resolver configured.\n"
                                        : "Usage: qnet resolver primary|secondary IPv4 [PORT]|auto\n");
    } else if (command(line, "qnet dnsinfo") && !line[12]) {
        console_write("DNS interface=");
        console_write(dns_interface == NET_LINK_PRIMARY ? "primary" : "secondary");
        console_write(" generation=");
        console_u64(dns_route_generation);
        console_write(" status=");
        console_write(dns_status_text(dns.status));
        console_write(" sent=");
        console_u64(dns.sent);
        console_write(" ttl=");
        console_u64(dns.ttl);
        if (dns.status == DNS_SUCCESS) {
            console_write(" address=");
            if (dns.type == DNS_AAAA) {
                print_ip6(dns.address);
            } else {
                print_ip(dns.address);
            }
        }
        console_write("\n");
    } else if (command(line, "qnet dns6") && line[9] == ' ') {
        console_write(start_dns(line + 10, DNS_AAAA) ? "virtio-net DNS queued.\n" : "virtio-net DNS unavailable.\n");
    } else if (command(line, "qnet dns") && line[8] == ' ') {
        if (ready && mdns_lookup(&mdns, line + 9, milliseconds(NULL))) {
            console_write("mDNS query queued. Use qnet mdns.\n");
        } else {
            console_write(start_dns(line + 9, DNS_A) ? "virtio-net DNS queued.\n" : "virtio-net DNS unavailable.\n");
        }
    } else if (command(line, "qnet mdns host") && line[14] == ' ') {
        struct app_args args;
        const char *name = 0, *port = 0;
        unsigned number = 0;
        if (app_args_parse(line + 15, &args) && args.count == 2) {
            name = args.bytes + args.offset[0];
            port = args.bytes + args.offset[1];
            for (; *port && number <= 65535; ++port) {
                if (*port < '0' || *port > '9') {
                    number = 65536;
                    break;
                }
                number = 10 * number + (unsigned)(*port - '0');
            }
        }
        console_write(
            ready && name && mdns_configure(&mdns, name, number) ? "mDNS host configured.\n" : "mDNS host rejected.\n");
    } else if (command(line, "qnet mdns resolve") && line[17] == ' ') {
        console_write(
            ready && mdns_lookup(&mdns, line + 18, milliseconds(NULL)) ? "mDNS query queued.\n"
                                                                       : "mDNS query rejected.\n");
    } else if (command(line, "qnet mdns browse") && !line[16]) {
        console_write(
            ready && mdns_lookup(&mdns, "_ouros._tcp.local", milliseconds(NULL)) ? "mDNS browse queued.\n"
                                                                                 : "mDNS unavailable.\n");
    } else if (command(line, "qnet mdns") && !line[9]) {
        console_write("mDNS host=");
        console_write(mdns.host);
        console_write(" query=");
        console_write(mdns.query);
        bool valid = mdns.expires > milliseconds(NULL);
        console_write(" status=");
        console_write(valid ? "resolved" : "pending");
        if (valid) {
            console_write(" instance=");
            console_write(mdns.instance);
            console_write(" address=");
            print_ip(mdns.answer4);
            console_write(" ipv6=");
            print_ip6(mdns.answer6);
            console_write(" port=");
            console_u64(mdns.answer_port);
        }
        console_write(" conflicts=");
        console_u64(mdns.conflicts);
        console_write("\n");
    } else if (command(line, "qnet radvd") && line[10] == ' ') {
        uint8_t prefix[16];
        console_write(
            ready && ipv6_parse(line + 11, prefix) && ipv6_router(&ipv6, prefix, milliseconds(NULL))
                ? "IPv6 router advertisements enabled.\n"
                : "IPv6 router prefix rejected.\n");
    } else if (command(line, "qnet ipv6 prefer")) {
        const char *policy = line[16] ? line + 17 : "";
        if ((!command(policy, "slaac") || policy[5]) && (!command(policy, "dhcp") || policy[4])) {
            console_write("Use qnet ipv6 prefer slaac|dhcp\n");
        } else {
            ipv6.source_policy = policy[0] == 's' ? IPV6_SLAAC_FIRST : IPV6_DHCP_FIRST;
            console_write("IPv6 source preference=");
            console_write(policy);
            console_write("\n");
        }
    } else if (command(line, "qnet dhcp6 up") && !line[13]) {
        uint32_t entropy;
        bool ok = ready && virtio_rng_read(&entropy, sizeof(entropy)) == BLOCK_OK;
        if (ok) { dhcp6_start(&dhcp6, mac, entropy, milliseconds(NULL)); }
        console_write(ok ? "DHCPv6 solicitation queued.\n" : "DHCPv6 unavailable.\n");
    } else if (command(line, "qnet dhcp6") && !line[10]) {
        console_write("DHCPv6 state=");
        console_u64(dhcp6.state);
        console_write(" address=");
        print_ip6(ipv6.leased.bytes);
        console_write(ipv6.leased.active ? " active=yes\n" : " active=no\n");
        uint64_t now = milliseconds(NULL);
        console_write("DHCPv6 renew_ms=");
        console_u64(dhcp6.renew > now ? dhcp6.renew - now : 0);
        console_write(" rebind_ms=");
        console_u64(dhcp6.rebind > now ? dhcp6.rebind - now : 0);
        console_write(" expiry_ms=");
        console_u64(dhcp6.expires > now ? dhcp6.expires - now : 0);
        console_write("\n");
        for (unsigned i = 0; i < dhcp6.dns_count && dhcp6.expires > now; ++i) {
            console_write("DHCPv6 DNS=");
            print_ip6(dhcp6.dns[i]);
            console_write("\n");
        }
    } else if (!line[4]) {
        console_write(ready ? "virtio-net ready address=" : "virtio-net down address=");
        print_ip(dhcp.lease.address);
        console_write(" gateway=");
        print_ip(dhcp.lease.router);
        console_write(" result=");
        console_write(block_error(outcome));
        console_write(" rx=");
        console_u64(received);
        console_write(" tx=");
        console_u64(sent);
        console_write(nic_route.ticket ? " irq=on irqs=" : " irq=off irqs=");
        console_u64(nic_irqs);
        console_write(" echoes=");
        console_u64(probe.received_mask);
        console_write(" tcp_handles=");
        console_u64(tcp_open_count());
        console_write(" udp_handles=");
        console_u64(udp_open_count());
        console_write(" dns=");
        console_write(dns_status_text(dns.status));
        console_write(" answer=");
        if (dns.type == DNS_AAAA) {
            print_ip6(dns.address);
        } else {
            print_ip(dns.address);
        }
        console_write(" dns_sent=");
        console_u64(dns.sent);
        console_write(" ttl=");
        console_u64(dns.ttl);
        console_write(" CNAME_hops=");
        console_u64(dns.cnames);
        console_write(" queue_pairs=1 offered_pairs=");
        console_u64(offered_pairs);
        console_write(" tx_peak=");
        console_u64(tx_peak);
        console_write("\n");
        console_write("VirtIO TCP receive parallel_batches=");
        console_u64(flow_parallel_batches);
        for (unsigned cpu = 0; cpu <= SMP_WORKER_LIMIT; ++cpu) {
            console_write(" cpu");
            console_u64(cpu);
            console_write("=");
            console_u64(flow_rx_cpu[cpu]);
        }
        console_write("\n");
        if (ready) {
            console_write("IPv6 link-local=");
            print_ip6(ipv6.local.bytes);
            console_write(" global=");
            print_ip6(ipv6.global.bytes);
            console_write(" global_active=");
            console_write(ipv6.global.active ? "yes" : "no");
            console_write(" router_advertisements=");
            console_u64(ipv6.advertisements);
            console_write("\n");
            console_write("IPv6 forwarding to_tun=");
            console_u64(forwarded_to_tunnel);
            console_write(" from_tun=");
            console_u64(forwarded_from_tunnel);
            console_write(" echoes=");
            console_u64(ipv6.echos);
            console_write("\n");
        }
    } else {
        console_write(
            "Usage: qnet up|static ADDRESS|down|irq on|irq off|ping ADDRESS|dns NAME [SERVER [PORT]]|mdns|radvd PREFIX|dhcp6\n");
        console_write("qnet dns6 NAME [SERVER [PORT]] | qnet ipv6 prefer slaac|dhcp\n");
        console_write("Static QEMU failover: qnet backup ADDRESS GATEWAY | qnet primary on/off | qnet route ADDRESS\n");
    }
    return true;
}
