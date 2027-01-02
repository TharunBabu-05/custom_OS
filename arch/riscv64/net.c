#include "virt.h"
#include "cpu.h"
#include "ethernet_ipv4.h"
#include "crypto.h"
#include "tcp.h"
#include "udp.h"
#include "virtio_mmio.h"
#include "virtio_rng.h"
#ifdef OUROS_RV64_SHARED_CORE
#include "network_worker.h"
#endif
#include <string.h>

enum { NET_HEADER = 12, MAC_FEATURE = 1u << 5 };
static struct virtio_mmio net;
static struct ethernet_ipv4 ipv4;
static unsigned char mac[6];
static uint16_t rx_index, tx_index;
static unsigned irq_source, received_irqs;
static bool ready, tx_pending;

static void transmit(size_t bytes)
{
    memset(net.queues[1].buffers[0], 0, NET_HEADER);
    virtio_mmio_submit(&net, 1, 0, (unsigned)bytes + NET_HEADER, false);
    virtio_mmio_write(net.base, VMMIO_NOTIFY, 1);
    tx_pending = true;
}

static enum block_result transmit_udp(void *context, const struct udp_packet *packet)
{
    (void)context;
    if (tx_pending) { return BLOCK_NOT_READY; }
    size_t bytes;
    if (!udp_encode(packet, net.queues[1].buffers[0] + NET_HEADER, VIRTIO_BUFFER_SIZE - NET_HEADER, &bytes)) {
        return BLOCK_ARGUMENT;
    }
    transmit(bytes);
    return BLOCK_OK;
}

static enum block_result transmit_tcp(void *context, const struct tcp_packet *packet)
{
    (void)context;
    if (tx_pending) { return BLOCK_NOT_READY; }
    size_t bytes;
    if (!tcp_encode(packet, net.queues[1].buffers[0] + NET_HEADER, VIRTIO_BUFFER_SIZE - NET_HEADER, &bytes)) {
        return BLOCK_ARGUMENT;
    }
    transmit(bytes);
    return BLOCK_OK;
}

bool rv_net_irq(unsigned source)
{
    if (!net.base || source != irq_source) { return false; }
    virtio_mmio_ack(net.base);
    __atomic_add_fetch(&received_irqs, 1, __ATOMIC_RELEASE);
#ifdef OUROS_RV64_SHARED_CORE
    network_worker_kick(NETWORK_WORKER_DEFAULT);
#endif
    return true;
}
bool rv_net_start(void)
{
    static const unsigned char addr[] = {192, 0, 2, 2};
    if (!ethernet_ipv4_configure(&ipv4, addr, 24) || !virtio_mmio_attach(&net, 1, 2, MAC_FEATURE, 0, "rv64-net")) {
        return false;
    }
    uint32_t generation = virtio_mmio_read(net.base, VMMIO_CONFIG_GENERATION);
    for (unsigned i = 0; i < 6; ++i) { mac[i] = *(volatile const unsigned char *)(net.base + VMMIO_CONFIG + i); }
    virtio_barrier();
    if (virtio_mmio_read(net.base, VMMIO_CONFIG_GENERATION) != generation || (mac[0] & 1) ||
        !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) {
        goto fail;
    }
    irq_source = (unsigned)((net.base - 0x10001000UL) / 4096) + 1;
    net.queues[0].available.flags = 0;
    net.queues[1].available.flags = 0;
    if (!rv_plic_net_enable(rv_hart(), irq_source)) { goto fail; }
    if (!udp_link_up(mac, ipv4.address, ipv4.mask)) { goto fail; }
    unsigned char secret[32];
    if (virtio_rng_read(secret, sizeof(secret)) == BLOCK_OK && tcp_link_up(mac, ipv4.address, ipv4.mask, secret)) {
        tcp_enable_loopback();
    }
    crypto_wipe(secret, sizeof(secret));
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) { virtio_mmio_submit(&net, 0, i, VIRTIO_BUFFER_SIZE, true); }
    virtio_mmio_write(net.base, VMMIO_NOTIFY, 0);
    ready = true;
    rv_print("RV64 VirtIO-net ready at 192.0.2.2/24\n");
    return true;
fail:
    (void)rv_net_stop();
    return false;
}
void rv_net_poll(void)
{
    if (!ready) { return; }
    uint64_t now = rv_time() / (timer_frequency() / 1000);
    unsigned bytes;
    if (tx_pending) {
        int id = virtio_queue_pop(&net.queues[1], &tx_index, &bytes);
        if (id == -1) { return; }
        if (id || bytes) {
            ready = false;
            return;
        }
        tx_pending = false;
    }
    for (unsigned i = 0; i < VIRTIO_QUEUE_SIZE; ++i) {
        int id = virtio_queue_pop(&net.queues[0], &rx_index, &bytes);
        if (id == -1) { break; }
        if (id < 0 || bytes > VIRTIO_BUFFER_SIZE) {
            ready = false;
            break;
        }
        unsigned char *reply = net.queues[1].buffers[0];
        if (bytes > NET_HEADER) {
            udp_receive(net.queues[0].buffers[id] + NET_HEADER, bytes - NET_HEADER, now);
            tcp_receive(net.queues[0].buffers[id] + NET_HEADER, bytes - NET_HEADER);
        }
        size_t length = bytes > NET_HEADER ? ethernet_ipv4_reply(
                                                 &ipv4, mac, net.queues[0].buffers[id] + NET_HEADER, bytes - NET_HEADER,
                                                 reply + NET_HEADER, VIRTIO_BUFFER_SIZE - NET_HEADER)
                                           : 0;
        virtio_mmio_submit(&net, 0, (unsigned)id, VIRTIO_BUFFER_SIZE, true);
        virtio_mmio_write(net.base, VMMIO_NOTIFY, 0);
        if (length) {
            transmit(length);
            break;
        }
    }
    if (ready) {
        (void)udp_service(transmit_udp, NULL, now);
        (void)tcp_service(transmit_tcp, NULL, now);
    }
}
unsigned rv_net_interrupts(void) { return __atomic_load_n(&received_irqs, __ATOMIC_ACQUIRE); }

uint64_t rv_net_deadline(void)
{
    if (!ready || tx_pending) { return UINT64_MAX; }
    uint64_t per_ms = timer_frequency() / 1000;
    uint64_t ms = tcp_service_deadline(rv_time() / per_ms);
    return ms <= UINT64_MAX / per_ms ? ms * per_ms : UINT64_MAX;
}
bool rv_net_stop(void)
{
    ready = false;
    udp_link_down();
    tcp_link_down();
    if (__atomic_load_n(&received_irqs, __ATOMIC_ACQUIRE)) {
        rv_print("PASS: RV64 VirtIO-net PLIC interrupt acknowledged\n");
    }
    rv_plic_net_disable(rv_hart(), irq_source);
    return virtio_mmio_release(&net);
}
