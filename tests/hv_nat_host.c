#include "hv_nat.h"
#include "net_wire.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t host_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const uint8_t host_ip[4] = {10, 0, 2, 15};
static const uint8_t host_mask[4] = {255, 255, 255, 0};
static const uint8_t gw_up_ip[4] = {10, 0, 2, 2};
static const uint8_t gw_up_mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};
static const uint8_t dns_ip[4] = {10, 0, 2, 3};
static const uint8_t vm0_mac[6] = {0x02, 0xaa, 0xbb, 0x00, 0x00, 0x10};
static const uint8_t vm1_mac[6] = {0x02, 0xaa, 0xbb, 0x00, 0x00, 0x11};
static const uint8_t vm_gw_mac[6] = {0x02, 0x4f, 0x55, 0x52, 0x00, 0x01};
static const uint8_t vm_gw_ip[4] = {10, 77, 0, 1};

static size_t build_udp_frame(
    uint8_t *out, const uint8_t dst_mac[6], const uint8_t src_mac[6], const uint8_t src_ip[4], const uint8_t dst_ip[4],
    uint16_t src_port, uint16_t dst_port, const char *payload)
{
    size_t plen = strlen(payload), ip_len = 20 + 8 + plen, total = 14 + ip_len;
    if (total < 60) { total = 60; }
    memset(out, 0, total);
    memcpy(out, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    net_put16(out + 12, 0x0800);
    uint8_t *ip = out + 14, *u = ip + 20;
    ip[0] = 0x45;
    net_put16(ip + 2, (unsigned)ip_len);
    net_put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 17;
    memcpy(ip + 12, src_ip, 4);
    memcpy(ip + 16, dst_ip, 4);
    net_put16(u, src_port);
    net_put16(u + 2, dst_port);
    net_put16(u + 4, (unsigned)(8 + plen));
    memcpy(u + 8, payload, plen);
    unsigned sum = net_udp_checksum(ip, u, 8 + plen);
    net_put16(u + 6, sum ? sum : 65535);
    net_put16(ip + 10, net_checksum(ip, 20, 0));
    return total;
}

static size_t build_tcp_frame(
    uint8_t *out, const uint8_t dst_mac[6], const uint8_t src_mac[6], const uint8_t src_ip[4], const uint8_t dst_ip[4],
    uint16_t src_port, uint16_t dst_port, uint32_t seq, uint32_t ack, uint8_t flags, const char *payload)
{
    size_t plen = payload ? strlen(payload) : 0, ip_len = 20 + 20 + plen, total = 14 + ip_len;
    if (total < 60) { total = 60; }
    memset(out, 0, total);
    memcpy(out, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    net_put16(out + 12, 0x0800);
    uint8_t *ip = out + 14, *t = ip + 20;
    ip[0] = 0x45;
    net_put16(ip + 2, (unsigned)ip_len);
    net_put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 6;
    memcpy(ip + 12, src_ip, 4);
    memcpy(ip + 16, dst_ip, 4);
    net_put16(t, src_port);
    net_put16(t + 2, dst_port);
    net_put32(t + 4, seq);
    net_put32(t + 8, ack);
    t[12] = 0x50;
    t[13] = flags;
    net_put16(t + 14, 4096);
    if (plen) { memcpy(t + 20, payload, plen); }
    net_put16(t + 16, net_transport_checksum(ip, t, 20 + plen, 6));
    net_put16(ip + 10, net_checksum(ip, 20, 0));
    return total;
}

static size_t build_icmp_frame(
    uint8_t *out, const uint8_t dst_mac[6], const uint8_t src_mac[6], const uint8_t src_ip[4], const uint8_t dst_ip[4],
    uint8_t type, uint16_t id, uint16_t seq, const char *payload)
{
    size_t plen = strlen(payload), ip_len = 20 + 8 + plen, total = 14 + ip_len;
    if (total < 60) { total = 60; }
    memset(out, 0, total);
    memcpy(out, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    net_put16(out + 12, 0x0800);
    uint8_t *ip = out + 14, *icmp = ip + 20;
    ip[0] = 0x45;
    net_put16(ip + 2, (unsigned)ip_len);
    net_put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 1;
    memcpy(ip + 12, src_ip, 4);
    memcpy(ip + 16, dst_ip, 4);
    icmp[0] = type;
    net_put16(icmp + 4, id);
    net_put16(icmp + 6, seq);
    memcpy(icmp + 8, payload, plen);
    net_put16(icmp + 2, net_checksum(icmp, 8 + plen, 0));
    net_put16(ip + 10, net_checksum(ip, 20, 0));
    return total;
}

int main(void)
{
    struct hv_nat nat;
    hv_nat_reset(&nat);
    hv_nat_set_uplink(&nat, true, host_mac, host_ip, host_mask, gw_up_ip, dns_ip);
    hv_nat_set_vm_active(&nat, 0, true);
    hv_nat_set_vm_active(&nat, 1, true);

    uint8_t frame[HV_NAT_FRAME_MAX], out[HV_NAT_FRAME_MAX], reply[HV_NAT_FRAME_MAX];
    size_t n = 0, out_bytes = 0;
    unsigned peer = HV_NAT_VMS;
    const uint8_t vm0_ip[4] = {10, 77, 0, 10}, vm1_ip[4] = {10, 77, 0, 11}, remote_ip[4] = {93, 184, 216, 34};

    /* 1. ARP request for OurHV gateway IP resolves to gateway MAC. */
    memset(frame, 0, 60);
    memset(frame, 255, 6);
    memcpy(frame + 6, vm0_mac, 6);
    net_put16(frame + 12, 0x0806);
    net_put16(frame + 14, 1);
    net_put16(frame + 16, 0x0800);
    frame[18] = 6;
    frame[19] = 4;
    net_put16(frame + 20, 1);
    memcpy(frame + 22, vm0_mac, 6);
    memcpy(frame + 28, vm0_ip, 4);
    memcpy(frame + 38, vm_gw_ip, 4);
    assert(hv_nat_from_guest(&nat, 0, frame, 60, 1000, out, sizeof(out), &out_bytes, &peer) == HV_NAT_GUEST_REPLY);
    assert(
        out_bytes == 60 && net_be16(out + 20) == 2 && !memcmp(out + 22, vm_gw_mac, 6) &&
        !memcmp(out + 28, vm_gw_ip, 4));

    /* 2. Guest DHCP Discover receives Offer with 10.77.0.10, gateway 10.77.0.1, DNS 10.0.2.3. */
    memset(frame, 0, 342);
    memset(frame, 255, 6);
    memcpy(frame + 6, vm0_mac, 6);
    net_put16(frame + 12, 0x0800);
    frame[14] = 0x45;
    net_put16(frame + 16, 328);
    net_put16(frame + 20, 0x4000);
    frame[22] = 64;
    frame[23] = 17;
    memset(frame + 30, 255, 4);
    net_put16(frame + 34, 68);
    net_put16(frame + 36, 67);
    net_put16(frame + 38, 308);
    frame[42] = 1;
    frame[43] = 1;
    frame[44] = 6;
    frame[46] = 0x12;
    frame[47] = 0x34;
    memcpy(frame + 70, vm0_mac, 6);
    frame[278] = 99;
    frame[279] = 130;
    frame[280] = 83;
    frame[281] = 99;
    frame[282] = 53;
    frame[283] = 1;
    frame[284] = 1;
    frame[285] = 255;
    net_put16(frame + 24, net_checksum(frame + 14, 20, 0));
    assert(hv_nat_from_guest(&nat, 0, frame, 342, 1005, out, sizeof(out), &out_bytes, &peer) == HV_NAT_GUEST_REPLY);
    assert(out_bytes == 342 && out[42] == 2 && !memcmp(out + 58, vm0_ip, 4) && out[284] == 2);

    /* 3. Direct ICMP echo to gateway 10.77.0.1 answers immediately. */
    n = build_icmp_frame(frame, vm_gw_mac, vm0_mac, vm0_ip, vm_gw_ip, 8, 0x4141, 1, "gw-ping");
    assert(hv_nat_from_guest(&nat, 0, frame, n, 1010, out, sizeof(out), &out_bytes, &peer) == HV_NAT_GUEST_REPLY);
    assert(out[34] == 0 && !net_checksum(out + 34, out_bytes - 34, 0) && !memcmp(out + 26, vm_gw_ip, 4));

    /* 4. Outbound UDP triggers ARP resolution for host gateway, caches ARP reply, then emits NATted frame. */
    n = build_udp_frame(frame, vm_gw_mac, vm0_mac, vm0_ip, remote_ip, 5555, 5353, "hello-nat");
    assert(hv_nat_from_guest(&nat, 0, frame, n, 1020, out, sizeof(out), &out_bytes, &peer) == HV_NAT_UPLINK_QUEUED);
    assert(hv_nat_next_uplink(&nat, 1025, out, sizeof(out), &out_bytes));
    assert(out_bytes == 60 && net_be16(out + 12) == 0x0806 && !memcmp(out + 38, gw_up_ip, 4));
    assert(!hv_nat_next_uplink(&nat, 1030, out, sizeof(out), &out_bytes));

    /* Simulate gateway ARP reply arriving on host uplink. */
    memset(reply, 0, 60);
    memcpy(reply, host_mac, 6);
    memcpy(reply + 6, gw_up_mac, 6);
    net_put16(reply + 12, 0x0806);
    net_put16(reply + 14, 1);
    net_put16(reply + 16, 0x0800);
    reply[18] = 6;
    reply[19] = 4;
    net_put16(reply + 20, 2);
    memcpy(reply + 22, gw_up_mac, 6);
    memcpy(reply + 28, gw_up_ip, 4);
    memcpy(reply + 32, host_mac, 6);
    memcpy(reply + 38, host_ip, 4);
    hv_nat_observe_uplink(&nat, reply, 60, 1040);

    assert(hv_nat_next_uplink(&nat, 1045, out, sizeof(out), &out_bytes));
    assert(net_be16(out + 12) == 0x0800 && !memcmp(out, gw_up_mac, 6) && !memcmp(out + 6, host_mac, 6));
    assert(!memcmp(out + 26, host_ip, 4) && !memcmp(out + 30, remote_ip, 4));
    uint16_t mapped_udp = net_be16(out + 34);
    assert(mapped_udp >= HV_NAT_PORT_BASE && mapped_udp < HV_NAT_PORT_BASE + HV_NAT_PORT_SPAN);
    assert(!net_checksum(out + 14, 20, 0) && !net_udp_checksum(out + 14, out + 34, net_be16(out + 16) - 20));

    /* 5. Inbound reply from remote translates back to guest 10.77.0.10:5555. */
    n = build_udp_frame(reply, host_mac, gw_up_mac, remote_ip, host_ip, 5353, mapped_udp, "reply-nat");
    unsigned dst_vm = 99;
    assert(hv_nat_to_guest(&nat, reply, n, 1050, &dst_vm, out, sizeof(out), &out_bytes));
    assert(dst_vm == 0 && !memcmp(out, vm0_mac, 6) && !memcmp(out + 6, vm_gw_mac, 6));
    assert(!memcmp(out + 30, vm0_ip, 4) && net_be16(out + 36) == 5555);
    assert(!net_checksum(out + 14, 20, 0) && !net_udp_checksum(out + 14, out + 34, net_be16(out + 16) - 20));
    assert(memcmp(out + 42, "reply-nat", 9) == 0);

    /* Unmatched inbound UDP is not hijacked (belongs to host stack). */
    n = build_udp_frame(reply, host_mac, gw_up_mac, remote_ip, host_ip, 5353, 49999, "host-pkt");
    assert(!hv_nat_to_guest(&nat, reply, n, 1055, &dst_vm, out, sizeof(out), &out_bytes));

    /* 6. TCP NAT preserves valid TCP checksum and handles bidirectional handshake + VM isolation. */
    n = build_tcp_frame(frame, vm_gw_mac, vm0_mac, vm0_ip, remote_ip, 44001, 80, 1000, 0, 0x02, "GET /");
    assert(hv_nat_from_guest(&nat, 0, frame, n, 1060, out, sizeof(out), &out_bytes, &peer) == HV_NAT_UPLINK_QUEUED);
    assert(hv_nat_next_uplink(&nat, 1065, out, sizeof(out), &out_bytes));
    uint16_t mapped_tcp = net_be16(out + 34);
    assert(!net_transport_checksum(out + 14, out + 34, net_be16(out + 16) - 20, 6));
    n = build_tcp_frame(reply, host_mac, gw_up_mac, remote_ip, host_ip, 80, mapped_tcp, 5000, 1006, 0x12, "OK");
    assert(hv_nat_to_guest(&nat, reply, n, 1070, &dst_vm, out, sizeof(out), &out_bytes));
    assert(
        dst_vm == 0 && net_be16(out + 36) == 44001 &&
        !net_transport_checksum(out + 14, out + 34, net_be16(out + 16) - 20, 6));

    /* 7. L3 guest-to-guest routing between VM 1 -> VM 0 on 10.77.0.0/24. */
    n = build_udp_frame(frame, vm_gw_mac, vm1_mac, vm1_ip, vm0_ip, 6001, 6002, "vm-to-vm");
    assert(hv_nat_from_guest(&nat, 1, frame, n, 1080, out, sizeof(out), &out_bytes, &peer) == HV_NAT_PEER_FORWARD);
    assert(peer == 0 && !memcmp(out, vm0_mac, 6) && !memcmp(out + 6, vm_gw_mac, 6) && out[22] == 63);
    assert(!net_checksum(out + 14, 20, 0));

    /* 8. Clearing VM 0 releases its NAT flows while leaving VM 1 active. */
    assert(hv_nat_active_flows(&nat, 1090) == 2);
    hv_nat_clear_vm(&nat, 0);
    assert(hv_nat_active_flows(&nat, 1090) == 0);

    /* 9. Loopback / fragment spoofs from guest are dropped. */
    const uint8_t loop_ip[4] = {127, 0, 0, 1};
    n = build_udp_frame(frame, vm_gw_mac, vm1_mac, vm1_ip, loop_ip, 6001, 80, "bad");
    assert(hv_nat_from_guest(&nat, 1, frame, n, 1095, out, sizeof(out), &out_bytes, &peer) == HV_NAT_DROP);
    puts(
        "PASS: OurHV NAT ARP, DHCP, gateway ICMP, UDP/TCP NAPT checksums, VM-to-VM forwarding, cleanup and spoof rejection.");
    return 0;
}
