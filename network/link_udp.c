
#include "link_udp.h"
#include "net_wire.h"
#include <string.h>

bool link_udp_read(const void *frame, size_t bytes, struct link_datagram *d)
{
    const uint8_t *p = frame, *ip = p + 14, *udp;
    if (bytes < 42 || bytes > 1514) { return false; }
    unsigned length, protocol = net_be16(p + 12);
    *d = (struct link_datagram){0};
    if (protocol == 0x0800) {
        if (ip[0] != 0x45 || ip[9] != 17 || !ip[8] || (net_be16(ip + 6) & 0xbfff) || net_checksum(ip, 20, 0)) {
            return false;
        }
        unsigned total = net_be16(ip + 2);
        if (total < 28 || total > bytes - 14) { return false; }
        d->family = 4;
        d->source = ip + 12;
        d->target = ip + 16;
        d->hops = ip[8];
        length = total - 20;
        udp = ip + 20;
        if (net_be16(udp + 6) && net_udp_checksum(ip, udp, length)) { return false; }
    } else if (protocol == 0x86dd && bytes >= 62) {
        struct net_ipv6_view view;
        if (!net_ipv6_view(ip, bytes - 14, &view) || view.fragmented || view.protocol != 17 || view.bytes < 8) {
            return false;
        }
        length = (unsigned)view.bytes;
        d->family = 6;
        d->source = ip + 8;
        d->target = ip + 24;
        d->hops = ip[7];
        udp = ip + view.offset;
        if (!net_be16(udp + 6) || ipv6_checksum(d->source, d->target, 17, udp, length)) { return false; }
    } else {
        return false;
    }
    if (net_be16(udp + 4) != length || !net_be16(udp) || !net_be16(udp + 2)) { return false; }
    d->source_port = net_be16(udp);
    d->target_port = net_be16(udp + 2);
    d->bytes = length - 8;
    d->payload = udp + 8;
    return true;
}

enum block_result link_udp_send(const struct link_datagram *d, const uint8_t mac[6], ipv6_tx send, void *context)
{
    uint8_t frame[1514] = {0}, *ip = frame + 14, *udp;
    if (d->bytes > 1452 || !d->source_port || !d->target_port || !d->hops || d->hops > 255) { return BLOCK_ARGUMENT; }
    size_t length = d->bytes + 8, total;
    if (d->family == 4 && (d->target[0] & 0xf0) == 0xe0) {
        uint8_t group[6] = {1, 0, 0x5e, (uint8_t)(d->target[1] & 127), d->target[2], d->target[3]};
        memcpy(frame, group, 6);
        memcpy(frame + 6, mac, 6);
        net_put16(frame + 12, 0x0800);
        ip[0] = 0x45;
        net_put16(ip + 2, (unsigned)length + 20);
        net_put16(ip + 6, 0x4000);
        ip[8] = (uint8_t)d->hops;
        ip[9] = 17;
        memcpy(ip + 12, d->source, 4);
        memcpy(ip + 16, d->target, 4);
        net_put16(ip + 10, net_checksum(ip, 20, 0));
        udp = ip + 20;
        total = 14 + 20 + length;
    } else if (d->family == 6 && d->target[0] == 0xff) {
        uint8_t group[6] = {0x33, 0x33};
        memcpy(group + 2, d->target + 12, 4);
        total = ipv6_header(frame, sizeof(frame), mac, group, d->source, d->target, 17, d->hops, length);
        if (!total) { return BLOCK_ARGUMENT; }
        udp = ip + 40;
    } else {
        return BLOCK_ARGUMENT;
    }
    net_put16(udp, d->source_port);
    net_put16(udp + 2, d->target_port);
    net_put16(udp + 4, (unsigned)length);
    memcpy(udp + 8, d->payload, d->bytes);
    unsigned sum =
        d->family == 4 ? net_udp_checksum(ip, udp, length) : ipv6_checksum(d->source, d->target, 17, udp, length);
    net_put16(udp + 6, sum ? sum : 65535);
    return send(context, frame, total >= 60 ? total : 60);
}
