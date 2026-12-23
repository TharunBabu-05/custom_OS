#include "hv_nat.h"
#include "net_wire.h"
#include <string.h>

enum {
    ETH_HEADER = 14,
    ARP_HEADER = 28,
    IPV4_HEADER = 20,
    UDP_HEADER = 8,
    TCP_MIN_HEADER = 20,
    ICMP_HEADER = 8,
    NEIGHBOR_TTL_MS = 60000,
    ARP_WAIT_MS = 3000,
    ARP_RETRY_MS = 250,
    ICMP_TTL_MS = 30000,
    UDP_TTL_MS = 60000,
    TCP_TTL_MS = 300000,
    TCP_CLOSE_MS = 10000
};

static const uint8_t gw_mac[6] = {0x02, 0x4f, 0x55, 0x52, 0x00, 0x01};
static const uint8_t gw_ip[4] = {10, 77, 0, 1};
static const uint8_t lan_mask[4] = {255, 255, 255, 0};
static const uint8_t broadcast_mac[6] = {255, 255, 255, 255, 255, 255};
static const uint8_t zero_mac[6];
static const uint8_t dhcp_cookie[4] = {99, 130, 83, 99};

static bool unicast_mac(const uint8_t mac[6]) { return mac && !(mac[0] & 1) && !net_equal(mac, zero_mac, 6); }

static bool unicast_ip(const uint8_t ip[4]) { return ip && ip[0] && ip[0] != 127 && ip[0] < 224; }

static bool guest_subnet_ip(const uint8_t ip[4])
{ return ip[0] == gw_ip[0] && ip[1] == gw_ip[1] && ip[2] == gw_ip[2] && ip[3] >= 2 && ip[3] < 255; }

static bool on_subnet(const uint8_t a[4], const uint8_t b[4], const uint8_t mask[4])
{
    uint32_t m = net_be32(mask);
    return !((net_be32(a) ^ net_be32(b)) & m);
}

static bool same_uplink_host(const struct hv_nat *nat, const uint8_t ip[4])
{
    uint32_t m = net_be32(nat->uplink_mask), v = net_be32(ip), host = v & ~m;
    return unicast_ip(ip) && on_subnet(ip, nat->uplink_ip, nat->uplink_mask) && host && host != ~m;
}

static void fix_ipv4_checksum(uint8_t *ip)
{
    net_put16(ip + 10, 0);
    net_put16(ip + 10, net_checksum(ip, IPV4_HEADER, 0));
}

static void fix_l4_checksum(uint8_t *ip, size_t ip_len)
{
    uint8_t proto = ip[9];
    uint8_t *l4 = ip + IPV4_HEADER;
    size_t l4_len = ip_len - IPV4_HEADER;
    if (proto == 1) {
        net_put16(l4 + 2, 0);
        net_put16(l4 + 2, net_checksum(l4, l4_len, 0));
    } else if (proto == 17) {
        net_put16(l4 + 6, 0);
        unsigned sum = net_udp_checksum(ip, l4, l4_len);
        net_put16(l4 + 6, sum ? sum : 65535);
    } else if (proto == 6) {
        net_put16(l4 + 16, 0);
        net_put16(l4 + 16, net_transport_checksum(ip, l4, l4_len, 6));
    }
}

static bool valid_l4(const uint8_t *ip, size_t ip_len, bool from_guest, uint16_t *src_port, uint16_t *dst_port)
{
    uint8_t proto = ip[9];
    const uint8_t *l4 = ip + IPV4_HEADER;
    size_t l4_len = ip_len - IPV4_HEADER;
    *src_port = *dst_port = 0;
    if (proto == 1) {
        if (l4_len < ICMP_HEADER || net_checksum(l4, l4_len, 0)) { return false; }
        uint8_t type = l4[0];
        if (l4[1] != 0 || (from_guest ? type != 8 : type != 0)) { return false; }
        *src_port = *dst_port = (uint16_t)net_be16(l4 + 4);
        return true;
    }
    if (proto == 17) {
        if (l4_len < UDP_HEADER || net_be16(l4 + 4) != l4_len) { return false; }
        if (net_be16(l4 + 6) && net_udp_checksum(ip, l4, l4_len)) { return false; }
        *src_port = (uint16_t)net_be16(l4);
        *dst_port = (uint16_t)net_be16(l4 + 2);
        return *src_port != 0 && *dst_port != 0;
    }
    if (proto == 6) {
        if (l4_len < TCP_MIN_HEADER) { return false; }
        size_t hdr = (size_t)(l4[12] >> 4) * 4u;
        if (hdr < TCP_MIN_HEADER || hdr > l4_len || net_transport_checksum(ip, l4, l4_len, 6)) { return false; }
        *src_port = (uint16_t)net_be16(l4);
        *dst_port = (uint16_t)net_be16(l4 + 2);
        return *src_port != 0 && *dst_port != 0;
    }
    return false;
}

static bool valid_ipv4_packet(const uint8_t *frame, size_t bytes, size_t *ip_len_out)
{
    if (!frame || bytes < ETH_HEADER + IPV4_HEADER + ICMP_HEADER || bytes > HV_NAT_FRAME_MAX) { return false; }
    if (net_be16(frame + 12) != 0x0800) { return false; }
    const uint8_t *ip = frame + ETH_HEADER;
    if (ip[0] != 0x45 || !ip[8] || (net_be16(ip + 6) & 0xbfffu)) { return false; }
    size_t ip_len = net_be16(ip + 2);
    if (ip_len < IPV4_HEADER + ICMP_HEADER || ip_len > bytes - ETH_HEADER || net_checksum(ip, IPV4_HEADER, 0)) {
        return false;
    }
    *ip_len_out = ip_len;
    return true;
}

void hv_nat_reset(struct hv_nat *nat)
{
    if (nat) { memset(nat, 0, sizeof(*nat)); }
}

void hv_nat_set_uplink(
    struct hv_nat *nat, bool active, const uint8_t mac[6], const uint8_t ip[4], const uint8_t mask[4],
    const uint8_t gateway[4], const uint8_t dns[4])
{
    if (!nat) { return; }
    nat->uplink_active = false;
    nat->have_gateway = nat->have_dns = false;
    memset(nat->uplink_mac, 0, sizeof(nat->uplink_mac));
    memset(nat->uplink_ip, 0, sizeof(nat->uplink_ip));
    memset(nat->uplink_mask, 0, sizeof(nat->uplink_mask));
    memset(nat->uplink_gateway, 0, sizeof(nat->uplink_gateway));
    memset(nat->uplink_dns, 0, sizeof(nat->uplink_dns));
    nat->queue_head = nat->queue_count = 0;
    memset(nat->neighbors, 0, sizeof(nat->neighbors));
    if (!active || !unicast_mac(mac) || !unicast_ip(ip) || !mask) { return; }
    uint32_t m = net_be32(mask), inv = ~m;
    if (!m || !inv || (inv & (inv + 1))) { return; }
    memcpy(nat->uplink_mac, mac, 6);
    memcpy(nat->uplink_ip, ip, 4);
    memcpy(nat->uplink_mask, mask, 4);
    if (!same_uplink_host(nat, ip)) { return; }
    if (gateway && same_uplink_host(nat, gateway) && !net_equal(gateway, ip, 4)) {
        memcpy(nat->uplink_gateway, gateway, 4);
        nat->have_gateway = true;
    }
    if (dns && unicast_ip(dns)) {
        memcpy(nat->uplink_dns, dns, 4);
        nat->have_dns = true;
    }
    nat->uplink_active = true;
}

void hv_nat_set_vm_active(struct hv_nat *nat, unsigned vm_index, bool active)
{
    if (!nat || vm_index >= HV_NAT_VMS) { return; }
    if (!active) {
        hv_nat_clear_vm(nat, vm_index);
        return;
    }
    nat->guests[vm_index].active = true;
}

void hv_nat_clear_vm(struct hv_nat *nat, unsigned vm_index)
{
    if (!nat || vm_index >= HV_NAT_VMS) { return; }
    memset(&nat->guests[vm_index], 0, sizeof(nat->guests[vm_index]));
    for (unsigned i = 0; i < HV_NAT_FLOWS; ++i) {
        if (nat->flows[i].active && nat->flows[i].vm_index == vm_index) {
            memset(&nat->flows[i], 0, sizeof(nat->flows[i]));
        }
    }
}

static void learn_neighbor(struct hv_nat *nat, const uint8_t ip[4], const uint8_t mac[6], uint64_t now_ms)
{
    if (!nat->uplink_active || !same_uplink_host(nat, ip) || net_equal(ip, nat->uplink_ip, 4) || !unicast_mac(mac) ||
        net_equal(mac, nat->uplink_mac, 6)) {
        return;
    }
    struct hv_nat_neighbor *slot = NULL;
    for (unsigned i = 0; i < HV_NAT_NEIGHBORS; ++i) {
        struct hv_nat_neighbor *n = &nat->neighbors[i];
        if (net_equal(n->ip, ip, 4) && n->expires_ms > 0) {
            slot = n;
            break;
        }
        if (!slot && n->expires_ms <= now_ms) { slot = n; }
    }
    if (!slot) {
        slot = &nat->neighbors[0];
        for (unsigned i = 1; i < HV_NAT_NEIGHBORS; ++i) {
            if (nat->neighbors[i].expires_ms < slot->expires_ms) { slot = &nat->neighbors[i]; }
        }
    }
    memcpy(slot->ip, ip, 4);
    memcpy(slot->mac, mac, 6);
    slot->expires_ms = now_ms + NEIGHBOR_TTL_MS;
}

static const uint8_t *find_neighbor(const struct hv_nat *nat, const uint8_t ip[4], uint64_t now_ms)
{
    for (unsigned i = 0; i < HV_NAT_NEIGHBORS; ++i) {
        const struct hv_nat_neighbor *n = &nat->neighbors[i];
        if (n->expires_ms > now_ms && net_equal(n->ip, ip, 4)) { return n->mac; }
    }
    return NULL;
}

void hv_nat_observe_uplink(struct hv_nat *nat, const uint8_t *frame, size_t bytes, uint64_t now_ms)
{
    if (!nat || !nat->uplink_active || !frame || bytes < ETH_HEADER + ARP_HEADER || bytes > HV_NAT_FRAME_MAX) {
        return;
    }
    if (!unicast_mac(frame + 6) || net_equal(frame + 6, nat->uplink_mac, 6)) { return; }
    unsigned etype = net_be16(frame + 12);
    if (etype == 0x0806) {
        const uint8_t *arp = frame + ETH_HEADER;
        if (net_be32(arp) == 0x00010800 && net_be32(arp + 4) == 0x06040002 && net_equal(arp + 8, frame + 6, 6) &&
            net_equal(arp + 18, nat->uplink_mac, 6) && net_equal(arp + 24, nat->uplink_ip, 4)) {
            learn_neighbor(nat, arp + 14, arp + 8, now_ms);
        }
    } else if (etype == 0x0800 && bytes >= ETH_HEADER + IPV4_HEADER) {
        const uint8_t *ip = frame + ETH_HEADER;
        if (ip[0] == 0x45 && net_equal(frame, nat->uplink_mac, 6) && net_equal(ip + 16, nat->uplink_ip, 4)) {
            learn_neighbor(nat, ip + 12, frame + 6, now_ms);
        }
    }
}

static void build_arp_reply(
    const uint8_t sender_mac[6], const uint8_t sender_ip[4], const uint8_t target_mac[6], const uint8_t target_ip[4],
    uint8_t *out, size_t *out_bytes)
{
    memset(out, 0, 60);
    memcpy(out, target_mac, 6);
    memcpy(out + 6, sender_mac, 6);
    net_put16(out + 12, 0x0806);
    uint8_t *a = out + ETH_HEADER;
    net_put16(a, 1);
    net_put16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    net_put16(a + 6, 2);
    memcpy(a + 8, sender_mac, 6);
    memcpy(a + 14, sender_ip, 4);
    memcpy(a + 18, target_mac, 6);
    memcpy(a + 24, target_ip, 4);
    *out_bytes = 60;
}

static bool handle_dhcp(
    const struct hv_nat *nat, unsigned vm_index, const uint8_t *frame, size_t bytes, uint8_t *out, size_t capacity,
    size_t *out_bytes)
{
    const uint8_t *ip = frame + ETH_HEADER, *udp = ip + IPV4_HEADER, *bootp = udp + UDP_HEADER;
    size_t ip_len = net_be16(ip + 2);
    if (ip[9] != 17 || ip_len < IPV4_HEADER + UDP_HEADER + 244 || ip_len > bytes - ETH_HEADER) { return false; }
    if (net_be16(udp) != 68 || net_be16(udp + 2) != 67 || net_be16(udp + 4) != ip_len - IPV4_HEADER) { return false; }
    if (bootp[0] != 1 || bootp[1] != 1 || bootp[2] != 6 || !net_equal(bootp + 236, dhcp_cookie, 4)) { return false; }
    uint8_t msg_type = 0;
    for (size_t at = 240; at < ip_len - IPV4_HEADER - UDP_HEADER;) {
        uint8_t opt = bootp[at++];
        if (!opt) { continue; }
        if (opt == 255) { break; }
        if (at >= ip_len - IPV4_HEADER - UDP_HEADER) { return false; }
        uint8_t len = bootp[at++];
        if (len > ip_len - IPV4_HEADER - UDP_HEADER - at) { return false; }
        if (opt == 53 && len == 1) {
            msg_type = bootp[at];
            break;
        }
        at += len;
    }
    if (msg_type != 1 && msg_type != 3) { return false; }
    uint8_t guest_ip[4] = {gw_ip[0], gw_ip[1], gw_ip[2], (uint8_t)(10 + vm_index)};
    uint8_t reply_type = msg_type == 1 ? 2 : 5;
    size_t dhcp_len = 300;
    size_t frame_len = ETH_HEADER + IPV4_HEADER + UDP_HEADER + dhcp_len;
    if (capacity < frame_len) { return false; }
    memset(out, 0, frame_len);
    bool bcast = (net_be16(bootp + 10) & 0x8000u) != 0 || net_equal(ip + 12, (const uint8_t[4]){0, 0, 0, 0}, 4);
    memcpy(out, bcast ? broadcast_mac : frame + 6, 6);
    memcpy(out + 6, gw_mac, 6);
    net_put16(out + 12, 0x0800);
    uint8_t *rip = out + ETH_HEADER, *rudp = rip + IPV4_HEADER, *rbp = rudp + UDP_HEADER;
    rip[0] = 0x45;
    net_put16(rip + 2, (unsigned)(IPV4_HEADER + UDP_HEADER + dhcp_len));
    net_put16(rip + 6, 0x4000);
    rip[8] = 64;
    rip[9] = 17;
    memcpy(rip + 12, gw_ip, 4);
    memcpy(rip + 16, bcast ? broadcast_mac : guest_ip, 4);
    net_put16(rudp, 67);
    net_put16(rudp + 2, 68);
    net_put16(rudp + 4, (unsigned)(UDP_HEADER + dhcp_len));
    rbp[0] = 2;
    rbp[1] = 1;
    rbp[2] = 6;
    memcpy(rbp + 4, bootp + 4, 4);
    memcpy(rbp + 10, bootp + 10, 2);
    memcpy(rbp + 16, guest_ip, 4);
    memcpy(rbp + 20, gw_ip, 4);
    memcpy(rbp + 28, bootp + 28, 16);
    memcpy(rbp + 236, dhcp_cookie, 4);
    uint8_t *opt = rbp + 240;
    *opt++ = 53;
    *opt++ = 1;
    *opt++ = reply_type;
    *opt++ = 54;
    *opt++ = 4;
    memcpy(opt, gw_ip, 4);
    opt += 4;
    *opt++ = 51;
    *opt++ = 4;
    net_put32(opt, 3600);
    opt += 4;
    *opt++ = 1;
    *opt++ = 4;
    memcpy(opt, lan_mask, 4);
    opt += 4;
    *opt++ = 3;
    *opt++ = 4;
    memcpy(opt, gw_ip, 4);
    opt += 4;
    *opt++ = 6;
    *opt++ = 4;
    memcpy(opt, nat->have_dns ? nat->uplink_dns : gw_ip, 4);
    opt += 4;
    *opt++ = 255;
    fix_ipv4_checksum(rip);
    fix_l4_checksum(rip, IPV4_HEADER + UDP_HEADER + dhcp_len);
    *out_bytes = frame_len;
    return true;
}

static bool port_in_use(const struct hv_nat *nat, uint8_t protocol, uint16_t host_port, uint64_t now_ms)
{
    for (unsigned i = 0; i < HV_NAT_FLOWS; ++i) {
        const struct hv_nat_flow *f = &nat->flows[i];
        if (f->active && f->expires_ms > now_ms && f->protocol == protocol && f->host_port == host_port) {
            return true;
        }
    }
    return false;
}

static uint64_t flow_ttl(uint8_t protocol, const uint8_t *l4)
{
    if (protocol == 1) { return ICMP_TTL_MS; }
    if (protocol == 17) { return UDP_TTL_MS; }
    return (l4[13] & 5u) ? TCP_CLOSE_MS : TCP_TTL_MS;
}

static struct hv_nat_flow *find_or_alloc_flow(
    struct hv_nat *nat, unsigned vm_index, uint8_t protocol, const uint8_t guest_mac[6], const uint8_t guest_ip[4],
    uint16_t guest_port, const uint8_t remote_ip[4], uint16_t remote_port, uint64_t now_ms)
{
    struct hv_nat_flow *free_slot = NULL, *oldest = NULL;
    for (unsigned i = 0; i < HV_NAT_FLOWS; ++i) {
        struct hv_nat_flow *f = &nat->flows[i];
        if (f->active && f->expires_ms <= now_ms) { memset(f, 0, sizeof(*f)); }
        if (!f->active) {
            if (!free_slot) { free_slot = f; }
            continue;
        }
        if (f->vm_index == vm_index && f->protocol == protocol && f->guest_port == guest_port &&
            f->remote_port == remote_port && net_equal(f->guest_ip, guest_ip, 4) &&
            net_equal(f->remote_ip, remote_ip, 4)) {
            memcpy(f->guest_mac, guest_mac, 6);
            f->last_used_ms = now_ms;
            return f;
        }
        if (!oldest || f->last_used_ms < oldest->last_used_ms) { oldest = f; }
    }
    if (!free_slot) { free_slot = oldest; }
    uint16_t chosen = 0;
    for (unsigned attempt = 0; attempt < HV_NAT_PORT_SPAN; ++attempt) {
        uint16_t candidate = (uint16_t)(HV_NAT_PORT_BASE + (nat->next_port_offset + attempt) % HV_NAT_PORT_SPAN);
        if (!port_in_use(nat, protocol, candidate, now_ms)) {
            chosen = candidate;
            nat->next_port_offset = (uint16_t)((nat->next_port_offset + attempt + 1) % HV_NAT_PORT_SPAN);
            break;
        }
    }
    if (!chosen) { return NULL; }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->active = true;
    free_slot->protocol = protocol;
    free_slot->vm_index = (uint8_t)vm_index;
    free_slot->guest_port = guest_port;
    free_slot->remote_port = remote_port;
    free_slot->host_port = chosen;
    memcpy(free_slot->guest_mac, guest_mac, 6);
    memcpy(free_slot->guest_ip, guest_ip, 4);
    memcpy(free_slot->remote_ip, remote_ip, 4);
    free_slot->last_used_ms = now_ms;
    return free_slot;
}

static bool
enqueue_uplink(struct hv_nat *nat, const uint8_t next_hop[4], const uint8_t *ip_packet, size_t ip_len, uint64_t now_ms)
{
    if (nat->queue_count == HV_NAT_QUEUE || ip_len > sizeof(nat->queue[0].packet)) { return false; }
    unsigned at = (nat->queue_head + nat->queue_count++) % HV_NAT_QUEUE;
    struct hv_nat_pending *item = &nat->queue[at];
    memcpy(item->next_hop, next_hop, 4);
    item->bytes = (uint16_t)ip_len;
    item->expires_ms = now_ms + ARP_WAIT_MS;
    memcpy(item->packet, ip_packet, ip_len);
    return true;
}

enum hv_nat_result hv_nat_from_guest(
    struct hv_nat *nat, unsigned vm_index, const uint8_t *frame, size_t bytes, uint64_t now_ms, uint8_t *out_frame,
    size_t out_capacity, size_t *out_bytes, unsigned *peer_vm)
{
    if (out_bytes) { *out_bytes = 0; }
    if (peer_vm) { *peer_vm = HV_NAT_VMS; }
    if (!nat || vm_index >= HV_NAT_VMS || !nat->guests[vm_index].active || !frame || !out_frame || !out_bytes ||
        out_capacity < 60 || bytes < ETH_HEADER + ARP_HEADER || bytes > HV_NAT_FRAME_MAX || !unicast_mac(frame + 6)) {
        if (nat) { ++nat->dropped; }
        return HV_NAT_DROP;
    }
    struct hv_nat_guest *g = &nat->guests[vm_index];
    memcpy(g->mac, frame + 6, 6);
    g->have_mac = true;
    unsigned etype = net_be16(frame + 12);
    if (etype == 0x0806) {
        const uint8_t *arp = frame + ETH_HEADER;
        if (net_be32(arp) != 0x00010800 || net_be32(arp + 4) != 0x06040001 || !net_equal(arp + 8, frame + 6, 6)) {
            ++nat->dropped;
            return HV_NAT_DROP;
        }
        if (guest_subnet_ip(arp + 14)) {
            memcpy(g->ip, arp + 14, 4);
            g->have_ip = true;
        }
        if (net_equal(arp + 24, gw_ip, 4)) {
            build_arp_reply(gw_mac, gw_ip, frame + 6, arp + 14, out_frame, out_bytes);
            return HV_NAT_GUEST_REPLY;
        }
        for (unsigned i = 0; i < HV_NAT_VMS; ++i) {
            const struct hv_nat_guest *other = &nat->guests[i];
            if (i != vm_index && other->active && other->have_mac && other->have_ip &&
                net_equal(arp + 24, other->ip, 4)) {
                build_arp_reply(gw_mac, other->ip, frame + 6, arp + 14, out_frame, out_bytes);
                return HV_NAT_GUEST_REPLY;
            }
        }
        return HV_NAT_DROP;
    }
    size_t ip_len = 0;
    if (!valid_ipv4_packet(frame, bytes, &ip_len)) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    if (handle_dhcp(nat, vm_index, frame, bytes, out_frame, out_capacity, out_bytes)) {
        g->ip[0] = gw_ip[0];
        g->ip[1] = gw_ip[1];
        g->ip[2] = gw_ip[2];
        g->ip[3] = (uint8_t)(10 + vm_index);
        g->have_ip = true;
        return HV_NAT_GUEST_REPLY;
    }
    const uint8_t *ip = frame + ETH_HEADER;
    if (!guest_subnet_ip(ip + 12) || net_equal(ip + 12, gw_ip, 4)) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    memcpy(g->ip, ip + 12, 4);
    g->have_ip = true;
    uint16_t src_port = 0, dst_port = 0;
    if (!valid_l4(ip, ip_len, true, &src_port, &dst_port)) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    if (net_equal(ip + 16, gw_ip, 4)) {
        if (ip[9] != 1 || !net_equal(frame, gw_mac, 6)) {
            ++nat->dropped;
            return HV_NAT_DROP;
        }
        size_t reply_bytes = ETH_HEADER + ip_len;
        if (reply_bytes < 60) { reply_bytes = 60; }
        if (out_capacity < reply_bytes) {
            ++nat->dropped;
            return HV_NAT_DROP;
        }
        memset(out_frame, 0, reply_bytes);
        memcpy(out_frame, frame + 6, 6);
        memcpy(out_frame + 6, gw_mac, 6);
        net_put16(out_frame + 12, 0x0800);
        uint8_t *rip = out_frame + ETH_HEADER;
        memcpy(rip, ip, ip_len);
        rip[8] = 64;
        memcpy(rip + 12, gw_ip, 4);
        memcpy(rip + 16, ip + 12, 4);
        rip[IPV4_HEADER] = 0;
        fix_ipv4_checksum(rip);
        fix_l4_checksum(rip, ip_len);
        *out_bytes = reply_bytes;
        return HV_NAT_GUEST_REPLY;
    }
    if (ip[8] <= 1) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    if (guest_subnet_ip(ip + 16)) {
        for (unsigned i = 0; i < HV_NAT_VMS; ++i) {
            const struct hv_nat_guest *other = &nat->guests[i];
            if (i == vm_index || !other->active || !other->have_mac || !other->have_ip ||
                !net_equal(ip + 16, other->ip, 4)) {
                continue;
            }
            size_t fwd_bytes = ETH_HEADER + ip_len;
            if (fwd_bytes < 60) { fwd_bytes = 60; }
            if (out_capacity < fwd_bytes) { break; }
            memset(out_frame, 0, fwd_bytes);
            memcpy(out_frame, other->mac, 6);
            memcpy(out_frame + 6, gw_mac, 6);
            net_put16(out_frame + 12, 0x0800);
            memcpy(out_frame + ETH_HEADER, ip, ip_len);
            --out_frame[ETH_HEADER + 8];
            fix_ipv4_checksum(out_frame + ETH_HEADER);
            *out_bytes = fwd_bytes;
            if (peer_vm) { *peer_vm = i; }
            return HV_NAT_PEER_FORWARD;
        }
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    if (!nat->uplink_active || !net_equal(frame, gw_mac, 6) || !unicast_ip(ip + 16)) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    const uint8_t *next_hop = NULL;
    if (same_uplink_host(nat, ip + 16)) {
        next_hop = ip + 16;
    } else if (nat->have_gateway) {
        next_hop = nat->uplink_gateway;
    } else {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    struct hv_nat_flow *flow =
        find_or_alloc_flow(nat, vm_index, ip[9], frame + 6, ip + 12, src_port, ip + 16, dst_port, now_ms);
    if (!flow) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    uint8_t translated[HV_NAT_FRAME_MAX - ETH_HEADER];
    memcpy(translated, ip, ip_len);
    --translated[8];
    memcpy(translated + 12, nat->uplink_ip, 4);
    uint8_t *l4 = translated + IPV4_HEADER;
    if (ip[9] == 1) {
        net_put16(l4 + 4, flow->host_port);
    } else {
        net_put16(l4, flow->host_port);
    }
    fix_ipv4_checksum(translated);
    fix_l4_checksum(translated, ip_len);
    flow->expires_ms = now_ms + flow_ttl(ip[9], l4);
    if (!enqueue_uplink(nat, next_hop, translated, ip_len, now_ms)) {
        ++nat->dropped;
        return HV_NAT_DROP;
    }
    ++nat->tx_translated;
    return HV_NAT_UPLINK_QUEUED;
}

bool hv_nat_next_uplink(struct hv_nat *nat, uint64_t now_ms, uint8_t *out_frame, size_t out_capacity, size_t *out_bytes)
{
    if (out_bytes) { *out_bytes = 0; }
    if (!nat || !nat->uplink_active || !out_frame || !out_bytes || out_capacity < 60) { return false; }
    while (nat->queue_count) {
        const struct hv_nat_pending *head = &nat->queue[nat->queue_head];
        if (now_ms >= head->expires_ms) {
            nat->queue_head = (nat->queue_head + 1) % HV_NAT_QUEUE;
            --nat->queue_count;
            ++nat->dropped;
            continue;
        }
        const uint8_t *mac = find_neighbor(nat, head->next_hop, now_ms);
        if (!mac) {
            if (!net_equal(nat->last_arp_ip, head->next_hop, 4) || now_ms - nat->last_arp_ms >= ARP_RETRY_MS) {
                memcpy(nat->last_arp_ip, head->next_hop, 4);
                nat->last_arp_ms = now_ms;
                memset(out_frame, 0, 60);
                memcpy(out_frame, broadcast_mac, 6);
                memcpy(out_frame + 6, nat->uplink_mac, 6);
                net_put16(out_frame + 12, 0x0806);
                uint8_t *a = out_frame + ETH_HEADER;
                net_put16(a, 1);
                net_put16(a + 2, 0x0800);
                a[4] = 6;
                a[5] = 4;
                net_put16(a + 6, 1);
                memcpy(a + 8, nat->uplink_mac, 6);
                memcpy(a + 14, nat->uplink_ip, 4);
                memcpy(a + 24, head->next_hop, 4);
                *out_bytes = 60;
                return true;
            }
            return false;
        }
        size_t total = ETH_HEADER + head->bytes;
        if (total < 60) { total = 60; }
        if (out_capacity < total) { return false; }
        memset(out_frame, 0, total);
        memcpy(out_frame, mac, 6);
        memcpy(out_frame + 6, nat->uplink_mac, 6);
        net_put16(out_frame + 12, 0x0800);
        memcpy(out_frame + ETH_HEADER, head->packet, head->bytes);
        nat->queue_head = (nat->queue_head + 1) % HV_NAT_QUEUE;
        --nat->queue_count;
        *out_bytes = total;
        return true;
    }
    return false;
}

bool hv_nat_to_guest(
    struct hv_nat *nat, const uint8_t *frame, size_t bytes, uint64_t now_ms, unsigned *dst_vm_index, uint8_t *out_frame,
    size_t out_capacity, size_t *out_bytes)
{
    if (out_bytes) { *out_bytes = 0; }
    if (!nat || !nat->uplink_active || !frame || !dst_vm_index || !out_frame || !out_bytes) { return false; }
    if (!net_equal(frame, nat->uplink_mac, 6)) { return false; }
    size_t ip_len = 0;
    if (!valid_ipv4_packet(frame, bytes, &ip_len)) { return false; }
    const uint8_t *ip = frame + ETH_HEADER;
    if (ip[8] <= 1 || !net_equal(ip + 16, nat->uplink_ip, 4)) { return false; }
    uint16_t src_port = 0, dst_port = 0;
    if (!valid_l4(ip, ip_len, false, &src_port, &dst_port)) { return false; }
    uint16_t match_remote_port = ip[9] == 1 ? 0 : src_port;
    struct hv_nat_flow *flow = NULL;
    for (unsigned i = 0; i < HV_NAT_FLOWS; ++i) {
        struct hv_nat_flow *f = &nat->flows[i];
        if (!f->active || f->expires_ms <= now_ms) { continue; }
        uint16_t f_remote = f->protocol == 1 ? 0 : f->remote_port;
        if (f->protocol == ip[9] && f->host_port == dst_port && f_remote == match_remote_port &&
            net_equal(f->remote_ip, ip + 12, 4)) {
            flow = f;
            break;
        }
    }
    if (!flow || !nat->guests[flow->vm_index].active) { return false; }
    size_t total = ETH_HEADER + ip_len;
    if (total < 60) { total = 60; }
    if (out_capacity < total) { return false; }
    memset(out_frame, 0, total);
    memcpy(out_frame, flow->guest_mac, 6);
    memcpy(out_frame + 6, gw_mac, 6);
    net_put16(out_frame + 12, 0x0800);
    uint8_t *gip = out_frame + ETH_HEADER, *l4 = gip + IPV4_HEADER;
    memcpy(gip, ip, ip_len);
    --gip[8];
    memcpy(gip + 16, flow->guest_ip, 4);
    if (ip[9] == 1) {
        net_put16(l4 + 4, flow->guest_port);
    } else {
        net_put16(l4 + 2, flow->guest_port);
    }
    fix_ipv4_checksum(gip);
    fix_l4_checksum(gip, ip_len);
    flow->last_used_ms = now_ms;
    flow->expires_ms = now_ms + flow_ttl(ip[9], l4);
    *dst_vm_index = flow->vm_index;
    *out_bytes = total;
    ++nat->rx_translated;
    return true;
}

unsigned hv_nat_active_flows(const struct hv_nat *nat, uint64_t now_ms)
{
    if (!nat) { return 0; }
    unsigned count = 0;
    for (unsigned i = 0; i < HV_NAT_FLOWS; ++i) {
        if (nat->flows[i].active && nat->flows[i].expires_ms > now_ms) { ++count; }
    }
    return count;
}
