#include "accounts.h"
#include "dns.h"
#include "firewall.h"
#include "http1.h"
#include "http2.h"
#include "ipv6.h"
#include "net_wire.h"
#include "sntp.h"
#include "tcp.h"
#include "udp.h"
#include "websocket.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#undef interface

struct byte_stream {
    const char *input;
    char output[256];
    size_t used;
};

static int64_t transfer_in(void *ctx, void *out, size_t bytes)
{
    struct byte_stream *s = ctx;
    size_t count = strlen(s->input);
    if (count > bytes) { count = bytes; }
    if (count > 7) { count = 7; }
    memcpy(out, s->input, count);
    s->input += count;
    return (int64_t)count;
}

static bool transfer_out(void *ctx, const void *data, size_t count)
{
    struct byte_stream *s = ctx;
    if (count > sizeof(s->output) - s->used - 1) { return false; }
    memcpy(s->output + s->used, data, count);
    s->used += count;
    s->output[s->used] = 0;
    return true;
}

static void http_tests(void)
{
    struct byte_stream s = {
        .input = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"
                 "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: close\r\n\r\nf"};
    struct http1_io io = {.context = &s, .read = transfer_in, .write = transfer_out};
    struct http1_message message;
    assert(http1_headers(&io, &message, false) == 1 && message.chunked && !message.close);
    assert(http1_body(&io, &message, transfer_out, &s) && !strcmp(s.output, "abcde"));
    assert(http1_headers(&io, &message, false) == 1 && message.has_length && message.close);
    assert(http1_body(&io, &message, transfer_out, &s) && !strcmp(s.output, "abcdef"));
    s.input = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n";
    io.first = io.last = 0;
    assert(http1_headers(&io, &message, false) == -1);
    s.input = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nxy";
    io.first = io.last = 0;
    assert(http1_headers(&io, &message, false) == 1 && !http1_body(&io, &message, transfer_out, &s));
    s.used = 0;
    assert(http1_chunk(&io, "xyz", 3) && http1_chunk(&io, NULL, 0) && !strcmp(s.output, "3\r\nxyz\r\n0\r\n\r\n"));
    s = (struct byte_stream){
        .input = "GET /stats HTTP/1.1\r\nHost: localhost:8080\r\n"
                 "Connection: keep-alive, Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                 "Origin: http://localhost:8080\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"};
    io.first = io.last = 0;
    assert(http1_headers(&io, &message, true) == 1 && message.websocket && websocket_upgrade(&io, &message));
    assert(strstr(s.output, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"));
    char accept[29];
    assert(!websocket_accept_key("dGhlIHNhbXBsZSBub25jZR==", accept));
    s.input = "GET /stats HTTP/1.1\r\nHost: localhost:8080\r\n"
              "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
              "Origin: https://other.test\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    io.first = io.last = 0;
    assert(http1_headers(&io, &message, true) == -1);
    s = (struct byte_stream){.input = "\x89\x81\x12\x34\x56\x78\x53"};
    io.first = io.last = 0;
    assert(
        websocket_control(&io) == 1 && s.used == 3 &&
        !memcmp(
            s.output,
            "\x8a\x01"
            "A",
            3));
    s = (struct byte_stream){
        .input = "HTTP/1.1 206 Partial Content\r\nContent-Length: 3\r\n"
                 "Content-Range: bytes 2-4/5\r\nETag: \"fixture\"\r\n\r\nxyz"};
    io.first = io.last = 0;
    assert(
        http1_headers(&io, &message, false) == 1 && message.has_range && message.range_first == 2 &&
        message.range_last == 4 && message.range_total == 5 && http1_strong_etag(message.etag));
    assert(
        http1_get_range(&io, "fixture.test", "/file", 2, message.etag) &&
        strstr(s.output, "Range: bytes=2-\r\nIf-Range: \"fixture\"\r\n"));
    assert(!http1_get_range(&io, "fixture.test", "/file", 2, "W/\"fixture\""));
}

static void cache_tests(void)
{
    struct dns_cache cache = {0};
    struct dns_query answer = {.status = DNS_SUCCESS, .ttl = 5, .name = "fixture.test", .address = {192, 0, 2, 9}},
                     lookup;
    dns_cache_put(&cache, 5, &answer, 1000);
    assert(dns_cache_get(&cache, 5, "FIXTURE.TEST.", 1000, &lookup) && lookup.ttl == 5 && !lookup.sent);
    assert(!memcmp(lookup.address, answer.address, 4));
    assert(!dns_cache_get(&cache, 6, "fixture.test", 1000, &lookup));
    assert(dns_cache_get(&cache, 5, "fixture.test", 5999, &lookup) && !lookup.ttl);
    assert(!dns_cache_get(&cache, 5, "fixture.test", 6000, &lookup));
    answer.ttl = 5;
    uint64_t start = UINT64_MAX - 1000;
    dns_cache_put(&cache, 5, &answer, start);
    assert(dns_cache_get(&cache, 5, "fixture.test", start + 2000, &lookup) && lookup.ttl == 3);
    assert(!dns_cache_get(&cache, 5, "fixture.test", start + 5000, &lookup));
    dns_cache_put(&cache, 5, &answer, 100);
    struct dns_query six = {
        .status = DNS_SUCCESS,
        .type = DNS_AAAA,
        .ttl = 10,
        .name = "FIXTURE.TEST.",
        .address = {0x20, 1, 0xd, 0xb8, [15] = 9}};
    dns_cache_put(&cache, 5, &six, 100);
    assert(dns_cache_get(&cache, 5, "fixture.test", 101, &lookup) && lookup.type == DNS_A && lookup.address[3] == 9);
    assert(
        dns_cache_get_type(&cache, 5, "fixture.test", DNS_AAAA, 101, &lookup) &&
        !memcmp(lookup.address, six.address, 16));
    six.status = DNS_NODATA;
    six.ttl = 2;
    dns_cache_put(&cache, 5, &six, 102);
    assert(dns_cache_get_type(&cache, 5, "fixture.test", DNS_AAAA, 103, &lookup) && lookup.status == DNS_NODATA);
    assert(dns_cache_get(&cache, 5, "fixture.test", 103, &lookup) && lookup.status == DNS_SUCCESS);
    six.status = DNS_NXDOMAIN;
    dns_cache_put(&cache, 5, &six, 104);
    assert(
        dns_cache_get(&cache, 5, "fixture.test", 105, &lookup) && lookup.status == DNS_NXDOMAIN && lookup.rcode == 3);
    assert(dns_cache_get_type(&cache, 5, "fixture.test", DNS_AAAA, 105, &lookup) && lookup.status == DNS_NXDOMAIN);
    answer.ttl = 0;
    dns_cache_put(&cache, 5, &answer, 106);
    assert(!dns_cache_get(&cache, 5, "fixture.test", 106, &lookup));
    assert(!dns_cache_get_type(&cache, 5, "fixture.test", DNS_AAAA, 106, &lookup));
    answer.ttl = 10;
    dns_cache_put(&cache, 5, &answer, 107);
    answer.ttl = 0;
    dns_cache_put(&cache, 5, &answer, 108);
    assert(!dns_cache_get(&cache, 5, "fixture.test", 108, &lookup));
}

static void firewall_tests(void)
{
    const uint8_t client[16] = {0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t server[16] = {0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
    struct firewall_packet out = {client, server, 6, 6, TCP_SYN, 50000, 443};
    struct firewall_packet in = {server, client, 6, 6, TCP_ACK | TCP_SYN, 443, 50000};
    struct uos_firewall_rule rule = {
        .direction = UOS_FW_IN,
        .allow = 1,
        .family = 6,
        .protocol = 6,
        .source_prefix = 64,
        .source_port = 443,
        .state = UOS_FW_ESTABLISHED};
    firewall_clear();
    assert(firewall_policy(UOS_FW_IN, false));
    memcpy(rule.source, server, sizeof(rule.source));
    assert(firewall_add(&rule));
    assert(!firewall_check(UOS_FW_IN, &in, 1, true));
    assert(firewall_check(UOS_FW_OUT, &out, 2, true));
    in.flags = TCP_ACK;
    assert(!firewall_check(UOS_FW_IN, &in, 3, true));
    in.flags = TCP_SYN | TCP_ACK;
    assert(firewall_check(UOS_FW_IN, &in, 4, true));
    out.flags = TCP_ACK;
    assert(firewall_check(UOS_FW_OUT, &out, 5, true));
    in.flags = TCP_ACK;
    assert(firewall_check(UOS_FW_IN, &in, 6, true));
    assert(!firewall_check(UOS_FW_IN, &in, 300006, true));
    struct uos_firewall_info info;
    firewall_info(&info);
    assert(info.rules == 1 && info.flows == 0 && info.allowed[0] == 2 && info.dropped[0] == 3);
    assert(firewall_remove(1));
    firewall_clear();
    /* The expanded TCP table also needs stateful return traffic beyond 64 flows. */
    firewall_profile(true);
    assert(firewall_policy(UOS_FW_OUT, true));
    for (unsigned i = 0; i < 1024; ++i) {
        out.source_port = in.target_port = (uint16_t)(40000 + i);
        out.flags = TCP_SYN;
        in.flags = TCP_SYN | TCP_ACK;
        assert(firewall_check(UOS_FW_OUT, &out, 1, true));
        assert(firewall_check(UOS_FW_IN, &in, 2, true));
        out.flags = TCP_ACK;
        assert(firewall_check(UOS_FW_OUT, &out, 3, true));
    }
    firewall_info(&info);
    assert(info.flows == 1024);
    for (unsigned i = 0; i < 1024; ++i) {
        in.target_port = (uint16_t)(40000 + i);
        in.flags = TCP_ACK;
        assert(firewall_check(UOS_FW_IN, &in, 4, true));
    }
    assert(!firewall_check(UOS_FW_IN, &in, 300004, true));
    firewall_info(&info);
    assert(info.flows == 0);
    firewall_clear();
}

static size_t udp_fragment(
    uint8_t *frame, unsigned family, unsigned id, unsigned offset, bool more, const uint8_t *data, size_t bytes)
{
    memset(frame, 0, 96);
    frame[0] = 2;
    frame[6] = 4;
    uint8_t *ip = frame + 14;
    size_t start;
    if (family == 4) {
        net_put16(frame + 12, 0x0800);
        ip[0] = 0x45;
        ip[8] = 64;
        ip[9] = 17;
        ip[12] = 192;
        ip[16] = 198;
        net_put16(ip + 4, id);
        net_put16(ip + 2, (unsigned)bytes + 20);
        net_put16(ip + 6, offset / 8 + (more ? 0x2000u : 0));
        net_put16(ip + 10, net_checksum(ip, 20, 0));
        start = 34;
    } else {
        net_put16(frame + 12, 0x86dd);
        ip[0] = 0x60;
        ip[6] = 60;
        ip[7] = 64;
        ip[8] = 0xfd;
        ip[23] = 1;
        ip[24] = 0xfd;
        ip[39] = 2;
        ip[40] = 44;
        ip[48] = 17;
        net_put16(ip + 4, (unsigned)bytes + 16);
        net_put16(ip + 50, offset + (more ? 1u : 0));
        net_put32(ip + 52, id);
        start = 70;
    }
    memcpy(frame + start, data + offset, bytes);
    return start + bytes;
}

static void fragment_tests(unsigned family)
{
    enum { PORT = 5300 };
    uint8_t frame[96], payload[24] = {0};
    net_put16(payload, 50001);
    net_put16(payload + 2, PORT);
    net_put16(payload + 4, sizeof(payload));
    memcpy(payload + 8, "split-datagram!", 16);
    if (family == 6) {
        const uint8_t from[16] = {0xfd, [15] = 1}, to[16] = {0xfd, [15] = 2};
        unsigned sum = ipv6_checksum(from, to, 17, payload, sizeof(payload));
        net_put16(payload + 6, sum ? sum : 65535);
    }
    struct uos_firewall_rule allow = {
        .direction = UOS_FW_IN,
        .allow = 1,
        .interface = UOS_FW_QEMU,
        .family = (uint8_t)family,
        .protocol = 17,
        .target_port = PORT};
    firewall_clear();
    firewall_profile(true);
    const uint8_t *p = frame;
    size_t n = udp_fragment(frame, family, 1, 16, false, payload, 8);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 10));
    n = udp_fragment(frame, family, 1, 0, true, payload, 16);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 11));
    struct uos_firewall_info info;
    firewall_info(&info);
    assert(info.dropped[0] == 1 && !info.allowed[0]);
    assert(firewall_add(&allow));
    allow.interface = UOS_FW_QEMU_SECONDARY + 1;
    assert(!firewall_add(&allow));
    for (unsigned nic = UOS_FW_QEMU; nic <= UOS_FW_ETH; ++nic) {
        p = frame;
        n = udp_fragment(frame, family, 2, 16, false, payload, 8);
        assert(!firewall_ingress(nic, &p, &n, 20));
        n = udp_fragment(frame, family, 2, 0, true, payload, 16);
        assert(firewall_ingress(nic, &p, &n, 21) == (nic == UOS_FW_QEMU));
        assert(n == (family == 4 ? 34u : 62u) + sizeof(payload));
        assert(!memcmp(p + n - sizeof(payload), payload, sizeof(payload)));
        if (family == 6) {
            struct net_ipv6_view view;
            assert(
                net_ipv6_view(p + 14, n - 14, &view) && !view.fragmented && view.protocol == 17 && view.offset == 48);
            memcpy(frame, p, n);
            frame[55] = 10;
            assert(!net_ipv6_view(frame + 14, n - 14, &view) && !firewall_frame_on(nic, UOS_FW_IN, frame, n, 21));
        }
    }
    p = frame;
    n = udp_fragment(frame, family, 3, 0, true, payload, 16);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 30));
    n = udp_fragment(frame, family, 3, 8, false, payload, 16);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 31));
    n = udp_fragment(frame, family, 3, 16, false, payload, 8);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 32));
    if (family == 6) {
        p = frame;
        n = udp_fragment(frame, family, 4, 0, true, payload, 16);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 40));
        n = udp_fragment(frame, family, 4, 0, false, payload, sizeof(payload));
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 41));
        n = udp_fragment(frame, family, 4, 16, false, payload, 8);
        assert(firewall_ingress(UOS_FW_QEMU, &p, &n, 42));
        p = frame;
    }
    firewall_clear();
    assert(firewall_policy(UOS_FW_IN, false));
    allow.interface = UOS_FW_QEMU;
    assert(firewall_add(&allow));
    for (unsigned id = 10; id <= 26; ++id) {
        n = udp_fragment(frame, family, id, 0, true, payload, 16);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 100));
    }
    n = udp_fragment(frame, family, 26, 16, false, payload, 8);
    assert(firewall_ingress(UOS_FW_QEMU, &p, &n, 101));
    p = frame;
    n = udp_fragment(frame, family, 10, 16, false, payload, 8);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 102));
    n = udp_fragment(frame, family, 18, 16, false, payload, 8);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 15100));
    n = udp_fragment(frame, family, 18, 0, true, payload, 16);
    assert(firewall_ingress(UOS_FW_QEMU, &p, &n, 15101));
    firewall_clear();
    firewall_profile(true);
    allow.interface = UOS_FW_QEMU_SECONDARY;
    assert(firewall_add(&allow));
    struct firewall_config config;
    firewall_export(&config);
    firewall_clear();
    assert(firewall_import(&config));
    config.rules[0].interface = UOS_FW_QEMU_SECONDARY + 1;
    assert(!firewall_import(&config));
    for (unsigned nic = UOS_FW_QEMU_PRIMARY; nic <= UOS_FW_QEMU_SECONDARY; ++nic) {
        p = frame;
        n = udp_fragment(frame, family, 19, 0, false, payload, sizeof(payload));
        assert(firewall_ingress(nic, &p, &n, 15200) == (nic == UOS_FW_QEMU_SECONDARY));
    }
    firewall_clear();
    if (family == 6) {
        firewall_profile(true);
        allow.interface = UOS_FW_QEMU;
        assert(firewall_add(&allow));
        p = frame;
        n = udp_fragment(frame, 6, 77, 0, false, payload, sizeof(payload));
        assert(firewall_ingress(UOS_FW_QEMU, &p, &n, 20000));
        p = frame;
        n = udp_fragment(frame, 6, 77, 0, true, payload, 16);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 20001));
        p = frame;
        n = udp_fragment(frame, 6, 77, 16, false, payload, 8);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 20002));
        firewall_info(&info);
        assert(info.dropped[0] == 2);
        firewall_clear();
    }
    /* 16 overlap-rejected fragment IDs must not block legitimate traffic for 15s. */
    firewall_profile(true);
    allow.interface = UOS_FW_QEMU;
    assert(firewall_add(&allow));
    for (unsigned id = 40; id < 56; ++id) {
        p = frame;
        n = udp_fragment(frame, family, id, 0, true, payload, 16);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 30000 + id));
        n = udp_fragment(frame, family, id, 8, false, payload, 16);
        assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 30000 + id));
    }
    firewall_info(&info);
    assert(info.dropped[0] >= 16);
    p = frame;
    n = udp_fragment(frame, family, 99, 0, true, payload, 16);
    assert(!firewall_ingress(UOS_FW_QEMU, &p, &n, 30100));
    n = udp_fragment(frame, family, 99, 16, false, payload, 8);
    assert(firewall_ingress(UOS_FW_QEMU, &p, &n, 30101));
    firewall_clear();
}

static enum block_result nd_output(void *context, const void *frame, size_t bytes)
{
    (void)frame;
    (void)bytes;
    ++*(unsigned *)context;
    return BLOCK_OK;
}

static void nd_input(
    struct ipv6_link *link, uint64_t now, const uint8_t *from, const uint8_t *to, uint8_t *payload, size_t bytes,
    unsigned *transmits)
{
    const uint8_t mac[] = {2, 0, 0, 0, 0, 99}, multicast[] = {0x33, 0x33, to[12], to[13], to[14], to[15]};
    uint8_t frame[128];
    size_t size =
        ipv6_header(frame, sizeof(frame), mac, to[0] == 0xff ? multicast : link->mac, from, to, 58, 255, bytes);
    assert(size);
    net_put16(payload + 2, 0);
    net_put16(payload + 2, ipv6_checksum(from, to, 58, payload, bytes));
    memcpy(frame + IPV6_ETH_HEADER, payload, bytes);
    ipv6_receive(link, frame, size, now, nd_output, NULL, transmits);
}

static void slaac_tests(void)
{
    struct ip_route_table table = {0};
    struct ipv6_link link;
    const uint8_t mac[] = {2, 0, 0, 0, 0, 1}, router[] = {0xfe, 0x80, [15] = 0x63}, all[] = {0xff, 2, [15] = 1};
    const uint8_t target[] = {0xfd, 1, [15] = 0x10};
    uint8_t ra[48] = {134, 0, [7] = 60, [16] = 3, [17] = 4, [18] = 64, [19] = 0xc0, [32] = 0xfd, [33] = 1};
    unsigned transmits = 0;
    uint8_t source[16], hop[16];
    ipv6_init(&link, &table, 1, mac);
    net_put32(ra + 20, 8);
    net_put32(ra + 24, 3);
    nd_input(&link, 0, router, all, ra, sizeof(ra), &transmits);
    assert(ipv6_address_state(&link.global, 0) == IPV6_TENTATIVE && !ipv6_route(&link, target, 0, source, hop));
    ipv6_service(&link, 0, nd_output, &transmits);
    ipv6_service(&link, 1000, nd_output, &transmits);
    assert(ipv6_address_state(&link.global, 1000) == IPV6_PREFERRED);
    assert(ipv6_route(&link, target, 3000, source, hop) && net_equal(hop, target, 16));
    assert(ipv6_address_state(&link.global, 3000) == IPV6_DEPRECATED);
    link.leased = (struct ipv6_address){
        .bytes = {0xfd, 1, [15] = 0x33}, .active = true, .timed = true, .valid = 5000, .preferred = 4000};
    assert(ipv6_route(&link, target, 3500, source, hop) && source[15] == 0x33);
    net_put32(ra + 20, 0);
    net_put32(ra + 24, 0);
    nd_input(&link, 7200, router, all, ra, sizeof(ra), &transmits);
    assert(link.global.valid == 8000 && ipv6_address_state(&link.global, 8000) == IPV6_EXPIRED);
    assert(!ipv6_route(&link, target, 8000, source, hop));
    net_put32(ra + 20, 8);
    net_put32(ra + 24, 0);
    nd_input(&link, 8001, router, all, ra, sizeof(ra), &transmits);
    assert(ipv6_address_state(&link.global, 8001) == IPV6_TENTATIVE);
    uint8_t na[24] = {136};
    memcpy(na + 8, link.global.bytes, 16);
    nd_input(&link, 8002, router, all, na, sizeof(na), &transmits);
    ipv6_service(&link, 10000, nd_output, &transmits);
    assert(ipv6_address_state(&link.global, 10000) == IPV6_DUPLICATE && !ipv6_route(&link, target, 10000, source, hop));
    struct ip_route_table routers = {0};
    struct ipv6_link multi;
    const uint8_t alternate[] = {0xfe, 0x80, [15] = 0x64}, outside[] = {0x20, 1, [15] = 1};
    uint8_t adv[40] = {134, 0, [5] = 24, [7] = 10, [16] = 25, [17] = 3, [23] = 5, [24] = 0x20, [25] = 1, [39] = 0x11};
    ipv6_init(&multi, &routers, 1, mac);
    nd_input(&multi, 1000, router, all, adv, sizeof(adv), &transmits);
    adv[5] = 8;
    adv[7] = 2;
    adv[39] = 0x22;
    nd_input(&multi, 1000, alternate, all, adv, sizeof(adv), &transmits);
    struct ip_route_entry selected;
    assert(ip_route_lookup(&routers, 6, outside, 2000, 0, &selected) && selected.gateway[15] == 0x64);
    assert(ip_route_lookup(&routers, 6, outside, 3001, 0, &selected) && selected.gateway[15] == 0x63);
    assert(multi.resolvers[0].address[15] == 0x11 && multi.resolvers[1].address[15] == 0x22);
    adv[7] = 0;
    adv[23] = 0;
    nd_input(&multi, 4000, alternate, all, adv, sizeof(adv), &transmits);
    assert(multi.resolvers[1].expires == 4000 && multi.resolvers[0].expires == 6000);
    assert(ip_route_expire(&routers, 12000) && !ip_route_lookup(&routers, 6, outside, 12000, 0, &selected));
    puts("PASS: SLAAC DAD, preferred and deprecated source selection, expiry and duplicate refusal.");
}

/* RFC 4861 neighbor unreachability detection (task 588). */
struct nd_capture {
    unsigned frames;
    uint8_t mac[6];
    unsigned type;
};
static enum block_result nd_record(void *context, const void *frame, size_t bytes)
{
    struct nd_capture *c = context;
    const uint8_t *p = frame;
    assert(bytes >= IPV6_ETH_HEADER + 4);
    /* Count neighbor solicitations; router solicitations also pass here. */
    if (p[IPV6_ETH_HEADER] != 135) { return BLOCK_OK; }
    ++c->frames;
    memcpy(c->mac, p, 6);
    c->type = p[IPV6_ETH_HEADER];
    return BLOCK_OK;
}
static void nd_reply(struct ipv6_link *link, uint64_t now, const uint8_t *from, unsigned flags)
{
    uint8_t na[32] = {136, 0, [4] = (uint8_t)flags, [24] = 2, [25] = 1, [26] = 2, [31] = 99};
    unsigned ignored = 0;
    memcpy(na + 8, from, 16);
    nd_input(link, now, from, link->local.bytes, na, sizeof(na), &ignored);
}
static void nud_tests(void)
{
    struct ip_route_table table = {0};
    struct ipv6_link link;
    const uint8_t mac[] = {2, 0, 0, 0, 0, 1}, peer_mac[] = {2, 0, 0, 0, 0, 99};
    const uint8_t peer[] = {0xfe, 0x80, [15] = 0x99}, other[] = {0xfe, 0x80, [15] = 0x77};
    struct nd_capture sent = {0};
    ipv6_init(&link, &table, 1, mac);
    ipv6_service(&link, 0, nd_record, &sent);
    ipv6_service(&link, 1000, nd_record, &sent);
    assert(ipv6_address_state(&link.local, 1000) == IPV6_PREFERRED);
    /* INCOMPLETE: one multicast solicitation per second, three in all. */
    sent.frames = 0;
    assert(ipv6_resolve(&link, link.local.bytes, peer, 2000, nd_record, &sent) == BLOCK_OK);
    assert(sent.frames == 1 && sent.type == 135 && sent.mac[0] == 0x33);
    assert(ipv6_resolve(&link, link.local.bytes, peer, 2100, nd_record, &sent) == BLOCK_OK && sent.frames == 1);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_INCOMPLETE && !ipv6_neighbor(&link, peer, 2100));
    ipv6_service(&link, 3000, nd_record, &sent);
    ipv6_service(&link, 4000, nd_record, &sent);
    assert(sent.frames == 3);
    ipv6_service(&link, 5000, nd_record, &sent);
    assert(sent.frames == 3 && ipv6_neighbor_state(&link, peer) == IPV6_NUD_NONE);
    /* A solicited advertisement makes the neighbor REACHABLE. */
    assert(ipv6_resolve(&link, link.local.bytes, peer, 6000, nd_record, &sent) == BLOCK_OK && sent.frames == 4);
    nd_reply(&link, 6100, peer, 0x60);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_REACHABLE);
    assert(ipv6_neighbor(&link, peer, 6100) && net_equal(ipv6_neighbor(&link, peer, 6100), peer_mac, 6));
    /* REACHABLE ages to STALE, which still resolves. */
    ipv6_service(&link, 6100 + IPV6_REACHABLE_MS, nd_record, &sent);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_STALE && ipv6_neighbor(&link, peer, 40000));
    /* Use moves STALE to DELAY, then PROBE with unicast solicitations. */
    ipv6_neighbor_used(&link, peer, 40000);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_DELAY);
    ipv6_service(&link, 40000 + IPV6_DELAY_MS - 1, nd_record, &sent);
    assert(sent.frames == 4);
    ipv6_service(&link, 40000 + IPV6_DELAY_MS, nd_record, &sent);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_PROBE && sent.frames == 5 && sent.type == 135);
    assert(net_equal(sent.mac, peer_mac, 6));
    /* A solicited answer during PROBE confirms it. */
    nd_reply(&link, 45100, peer, 0x60);
    assert(ipv6_neighbor_state(&link, peer) == IPV6_NUD_REACHABLE);
    /* Unanswered probes delete it. */
    ipv6_service(&link, 45100 + IPV6_REACHABLE_MS, nd_record, &sent);
    ipv6_neighbor_used(&link, peer, 80000);
    for (uint64_t now = 80000 + IPV6_DELAY_MS; now <= 80000 + IPV6_DELAY_MS + 3000; now += 1000) {
        ipv6_service(&link, now, nd_record, &sent);
    }
    assert(sent.frames == 8 && ipv6_neighbor_state(&link, peer) == IPV6_NUD_NONE && !ipv6_neighbor(&link, peer, 90000));
    /* An unsolicited advertisement does not create an entry; a
     * solicitation carrying a link-layer address creates a STALE one. */
    nd_reply(&link, 91000, other, 0x20);
    assert(ipv6_neighbor_state(&link, other) == IPV6_NUD_NONE);
    const uint8_t group[] = {0xff,
                             2,
                             [11] = 1,
                             [12] = 0xff,
                             [13] = link.local.bytes[13],
                             [14] = link.local.bytes[14],
                             [15] = link.local.bytes[15]};
    uint8_t ns[32] = {135, 0, [24] = 1, [25] = 1, [26] = 2, [31] = 99};
    memcpy(ns + 8, link.local.bytes, 16);
    unsigned replies = 0;
    nd_input(&link, 92000, other, group, ns, sizeof(ns), &replies);
    assert(replies == 1 && ipv6_neighbor_state(&link, other) == IPV6_NUD_STALE);
    puts(
        "PASS: IPv6 neighbor cache INCOMPLETE retries, REACHABLE, STALE, DELAY and unicast PROBE, deletion and recovery.");
}

static void route_tests(void)
{
    struct ip_route_table table = {0};
    struct ip_route_entry route = {.interface = 1, .family = IP_ROUTE_V4, .metric = 99};
    const uint8_t address[4] = {192, 0, 2, 15};
    assert(ip_route_set(&table, &route));
    route.prefix = 24;
    route.interface = 2;
    route.metric = 100;
    memcpy(route.network, address, 4);
    assert(ip_route_set(&table, &route));
    route.interface = 3;
    route.metric = 50;
    route.expires = 100;
    assert(ip_route_set(&table, &route));
    struct ip_route_entry result;
    assert(ip_route_lookup(&table, IP_ROUTE_V4, address, 50, 0, &result) && result.interface == 3);
    assert(ip_route_lookup(&table, IP_ROUTE_V4, address, 100, 1, &result) && result.interface == 2);
    assert(ip_route_remove_interface(&table, 2));
    assert(ip_route_lookup(&table, IP_ROUTE_V4, address, 100, 2, &result) && result.interface == 1);
    uint8_t ip[16];
    assert(ipv6_parse("2001:db8::1234", ip) && ip[0] == 0x20 && ip[1] == 1 && ip[14] == 0x12 && ip[15] == 0x34);
    assert(ipv6_parse("::1", ip) && ip[0] == 0 && ip[15] == 1);
    assert(!ipv6_parse("::1::2", ip) && !ipv6_parse("1:2:3:4:5:6:7:8::", ip));
    assert(!ipv6_parse("2001:db8:Q::1", ip) && !ipv6_parse(":1", ip));
}

static const uint8_t rcu_address[] = {127, 0, 0, 7};
static struct ip_route_table concurrent_routes;
static unsigned rcu_started, rcu_stop;

static DWORD WINAPI route_reader(void *context)
{
    unsigned cpu = (unsigned)(uintptr_t)context;
    __atomic_add_fetch(&rcu_started, 1, __ATOMIC_RELEASE);
    unsigned observations = 0;
    do {
        struct ip_route_entry entry;
        if (!ip_route_lookup(&concurrent_routes, IP_ROUTE_V4, rcu_address, 0, cpu, &entry) || entry.prefix != 8 ||
            entry.interface != 1 || entry.gateway[0] != (uint8_t)entry.metric ||
            entry.gateway[1] != (uint8_t)(entry.metric >> 8)) {
            return 1;
        }
        ++observations;
    } while (!__atomic_load_n(&rcu_stop, __ATOMIC_ACQUIRE));
    return observations ? 0 : 1;
}

static void route_rcu_tests(void)
{
    struct ip_route_entry route = {.family = IP_ROUTE_V4, .network = {127}, .prefix = 8, .interface = 1};
    assert(ip_route_set(&concurrent_routes, &route));
    unsigned held = rcu_read_lock(&concurrent_routes.rcu, 0);
    route.metric = 1;
    route.gateway[0] = 1;
    assert(ip_route_set(&concurrent_routes, &route));
    assert(ip_route_set(&concurrent_routes, &route));
    assert(!ip_route_set(&concurrent_routes, &route));
    assert(concurrent_routes.entries[held][0].metric == 0);
    rcu_read_unlock(&concurrent_routes.rcu, 0);
    assert(ip_route_set(&concurrent_routes, &route));

    HANDLE readers[RCU_CPUS];
    for (unsigned cpu = 0; cpu < RCU_CPUS; ++cpu) {
        readers[cpu] = CreateThread(NULL, 0, route_reader, (void *)(uintptr_t)cpu, 0, NULL);
        assert(readers[cpu]);
    }
    while (__atomic_load_n(&rcu_started, __ATOMIC_ACQUIRE) != RCU_CPUS) { SwitchToThread(); }
    for (unsigned i = 2; i < 15000; ++i) {
        route.metric = (uint16_t)i;
        route.gateway[0] = (uint8_t)i;
        route.gateway[1] = (uint8_t)(i >> 8);
        while (!ip_route_set(&concurrent_routes, &route)) { SwitchToThread(); }
    }
    __atomic_store_n(&rcu_stop, 1, __ATOMIC_RELEASE);
    assert(WaitForMultipleObjects(RCU_CPUS, readers, TRUE, 10000) == WAIT_OBJECT_0);
    for (unsigned cpu = 0; cpu < RCU_CPUS; ++cpu) {
        DWORD status;
        assert(GetExitCodeThread(readers[cpu], &status) && status == 0);
        assert(CloseHandle(readers[cpu]));
    }
    printf(
        "PASS: retired routes survive a held grace period and %u concurrent readers see complete publications.\n",
        (unsigned)RCU_CPUS);
}

static void time_tests(void)
{
    const uint8_t nonce[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t packet[SNTP_PACKET_BYTES];
    assert(sntp_request(packet, nonce) && packet[0] == 0x23 && !memcmp(packet + 40, nonce, 8));
    packet[0] = 0x24;
    packet[1] = 2;
    memcpy(packet + 24, nonce, 8);
    const uint64_t unix_seconds = 2208988800ULL;
    const uint32_t wire = (uint32_t)(unix_seconds + 2208988800ULL);
    net_put32(packet + 32, wire);
    net_put32(packet + 40, wire);
    uint64_t time = 0;
    assert(sntp_reply(packet, sizeof(packet), nonce, &time) && time == unix_seconds);
    packet[24] ^= 1;
    assert(!sntp_reply(packet, sizeof(packet), nonce, &time));
    packet[24] ^= 1;
    packet[0] = 0xe4;
    assert(!sntp_reply(packet, sizeof(packet), nonce, &time));

    /* Full NTP stamps (task 591): 1970, nanoseconds and the 2036 era change. */
    assert(ntp_stamp_from_ns(0) == 2208988800ULL << 32);
    const int64_t s = 1000000000;
    for (int64_t ns = 0; ns < 4 * s; ns += 333333333) {
        int64_t at = 1798761600LL * s + ns, back = ntp_stamp_to_ns(ntp_stamp_from_ns(at));
        assert(back <= at && at - back <= 1);
    }
    int64_t after_2036 = 2240611200LL * s + 500000000; /* 2041-01-01T00:00:00.5Z */
    assert((ntp_stamp_from_ns(after_2036) >> 32) < 3155673600ULL);
    assert(after_2036 - ntp_stamp_to_ns(ntp_stamp_from_ns(after_2036)) <= 1);
    /* A request carries its origin; the reply must echo it exactly. */
    uint64_t origin = ntp_stamp_from_ns(1798761600LL * s + 123456789);
    ntp_request(packet, origin);
    assert(
        packet[0] == 0x23 && net_be32(packet + 40) == (uint32_t)(origin >> 32) &&
        net_be32(packet + 44) == (uint32_t)origin);
    packet[0] = 0x24;
    packet[1] = 1;
    memcpy(packet + 24, packet + 40, 8);
    ntp_put_stamp(packet + 32, ntp_stamp_from_ns(1798761600LL * s + 200000000));
    ntp_put_stamp(packet + 40, ntp_stamp_from_ns(1798761600LL * s + 200500000));
    int64_t rx, tx;
    assert(ntp_reply_times(packet, sizeof(packet), origin, &rx, &tx));
    assert(1798761600LL * s + 200000000 - rx <= 1 && 1798761600LL * s + 200500000 - tx <= 1);
    assert(!ntp_reply_times(packet, sizeof(packet), origin + 1, &rx, &tx));
    assert(!ntp_reply_times(packet, sizeof(packet) - 1, origin, &rx, &tx));
    /* Transmit before receive, unsynchronized and a root delay over 2 s are refused. */
    ntp_put_stamp(packet + 40, ntp_stamp_from_ns(1798761600LL * s + 100000000));
    assert(!ntp_reply_times(packet, sizeof(packet), origin, &rx, &tx));
    ntp_put_stamp(packet + 40, ntp_stamp_from_ns(1798761600LL * s + 200500000));
    packet[0] = 0xe4;
    assert(!ntp_reply_times(packet, sizeof(packet), origin, &rx, &tx));
    packet[0] = 0x24;
    net_put32(packet + 8, 3 * 65536);
    assert(!ntp_reply_times(packet, sizeof(packet), origin, &rx, &tx));
    net_put32(packet + 8, 0);
    assert(ntp_reply_times(packet, sizeof(packet), origin, &rx, &tx));
}

static enum block_result no_tcp_wire(void *unused, const struct tcp_packet *packet)
{
    (void)unused;
    (void)packet;
    assert(!"loopback TCP transmitted to the wire");
    return BLOCK_IO;
}
static enum block_result no_udp_wire(void *unused, const struct udp_packet *packet)
{
    (void)unused;
    (void)packet;
    assert(!"loopback UDP transmitted to the wire");
    return BLOCK_IO;
}

static void loopback_tests(bool v6)
{
    static const unsigned char mac[6] = {2, 0, 0, 0, 0, 1}, ip[4] = {192, 0, 2, 2}, mask[4] = {255, 255, 255, 0},
                               secret[32] = {1};
    const struct uos_tcp_peer tcp4 = {{127, 0, 0, 1}, 4000, 0};
    const struct uos_ipv6_peer tcp6 = {{[15] = 1}, 4000, 0};
    assert(tcp_link_up(mac, ip, mask, secret));
    assert(udp_link_up(mac, ip, mask));
    tcp_enable_loopback();
    udp_enable_loopback();
    int64_t listener = v6 ? tcp_listen6(2, 4000) : tcp_listen(2, 4000);
    int64_t client = v6 ? tcp_open6(3, &tcp6, tcp6.address, tcp6.address, 0) : tcp_open(3, &tcp4, 0);
    assert(listener > 0 && client > 0);
    enum block_result (*step_tcp)(tcp_transmit, void *, uint64_t) = v6 ? tcp_service6 : tcp_service;
    for (unsigned i = 0; i < 4; ++i) { assert(step_tcp(no_tcp_wire, NULL, i) == BLOCK_OK); }
    int64_t peer = tcp_accept(2, (uint64_t)listener);
    assert(peer > 0 && !tcp_status(3, (uint64_t)client));
    assert(tcp_write(3, (uint64_t)client, "yes", 3) == 3 && step_tcp(no_tcp_wire, NULL, 5) == BLOCK_OK);
    char reply[4];
    assert(tcp_read(2, (uint64_t)peer, reply, sizeof(reply)) == 3 && !memcmp(reply, "yes", 3));
    assert(!tcp_abort(3, (uint64_t)client, 6));
    assert(tcp_status(3, (uint64_t)client) == UOS_EBADF);
    for (unsigned tick = 6; tick < 10; ++tick) { assert(step_tcp(no_tcp_wire, NULL, tick) == BLOCK_OK); }
    assert(tcp_status(2, (uint64_t)peer) == UOS_ECONNRESET && !tcp_close(2, (uint64_t)peer, 6));
    assert(!tcp_close(2, (uint64_t)listener, 6) && !tcp_open_count());
    const struct uos_udp_peer udp4a = {{127, 0, 0, 1}, 5051, 5050}, udp4b = {{127, 0, 0, 1}, 5050, 5051};
    const struct uos_ipv6_peer udp6a = {{[15] = 1}, 5051, 5050}, udp6b = {{[15] = 1}, 5050, 5051};
    int64_t a = v6 ? udp_open6(4, &udp6a, udp6a.address, udp6a.address) : udp_open(4, &udp4a);
    int64_t b = v6 ? udp_open6(5, &udp6b, udp6b.address, udp6b.address) : udp_open(5, &udp4b);
    assert(a > 0 && b > 0 && udp_send(4, (uint64_t)a, "udp", 3, 0) == 3);
    enum block_result result = v6 ? udp_service6(no_udp_wire, NULL, 1) : udp_service(no_udp_wire, NULL, 1);
    assert(result == BLOCK_OK && udp_recv(5, (uint64_t)b, reply, sizeof(reply)) == 3 && !memcmp(reply, "udp", 3));
    udp_link_down();
    tcp_link_down();
}

static void dual_stack_tests(void)
{
    static const unsigned char mac[6] = {2, 0, 0, 0, 0, 1}, ip[4] = {192, 0, 2, 2}, mask[4] = {255, 255, 255, 0},
                               secret[32] = {1};
    const struct uos_tcp_peer tcp4 = {{127, 0, 0, 1}, 4100, 0};
    const struct uos_ipv6_peer tcp6 = {{[15] = 1}, 4100, 0};
    assert(tcp_link_up(mac, ip, mask, secret));
    tcp_enable_loopback();
    int64_t listener = tcp_listen_dual(2, 4100);
    assert(listener > 0 && tcp_listen(5, 4100) == UOS_EBUSY && tcp_listen6(5, 4100) == UOS_EBUSY);
    int64_t v4 = tcp_open(3, &tcp4, 0), v6 = tcp_open6(4, &tcp6, tcp6.address, tcp6.address, 0);
    assert(v4 > 0 && v6 > 0);
    for (unsigned i = 0; i < 4; ++i) {
        assert(tcp_service(no_tcp_wire, NULL, i) == BLOCK_OK && tcp_service6(no_tcp_wire, NULL, i) == BLOCK_OK);
    }
    int64_t first = tcp_accept(2, (uint64_t)listener), second = tcp_accept(2, (uint64_t)listener);
    assert(first > 0 && second > 0 && first != second && !tcp_status(3, (uint64_t)v4) && !tcp_status(4, (uint64_t)v6));
    assert(!tcp_abort(3, (uint64_t)v4, 5) && !tcp_abort(4, (uint64_t)v6, 5));
    for (unsigned tick = 5; tick < 9; ++tick) {
        assert(tcp_service(no_tcp_wire, NULL, tick) == BLOCK_OK && tcp_service6(no_tcp_wire, NULL, tick) == BLOCK_OK);
    }
    assert(!tcp_close(2, (uint64_t)first, 9) && !tcp_close(2, (uint64_t)second, 9));
    assert(!tcp_close(2, (uint64_t)listener, 9) && !tcp_open_count());
    tcp_link_down();
    puts("PASS: one dual-stack TCP listener accepts IPv4 and IPv6 connections and holds the port for both.");
}

static enum block_result capture_udp6(void *context, const struct udp_packet *packet)
{
    uint8_t *quote = context;
    uint8_t wire[8 + UDP_IPV6_BYTES] = {0};
    net_put16(wire, packet->local_port);
    net_put16(wire + 2, packet->peer_port);
    net_put16(wire + 4, (unsigned)packet->bytes + 8);
    memcpy(wire + 8, packet->payload, packet->bytes);
    unsigned checksum = ipv6_checksum(packet->local_ip, packet->peer_ip, 17, wire, packet->bytes + 8);
    net_put16(wire + 6, checksum ? checksum : 0xffff);
    net_put16(quote + 4, (unsigned)packet->bytes + 8);
    memcpy(quote + 8, packet->local_ip, 16);
    memcpy(quote + 24, packet->peer_ip, 16);
    memcpy(quote + 40, wire, 8);
    return BLOCK_OK;
}

static void pmtu_tests(void)
{
    const uint8_t mac[] = {2, 0, 0, 0, 0, 1}, neighbor[] = {2, 0, 0, 0, 0, 2}, ip[] = {192, 0, 2, 10},
                  mask[] = {255, 255, 255, 0};
    const uint8_t source[16] = {0xfd, 1, [15] = 1};
    const struct uos_ipv6_peer target = {{0xfd, 1, [15] = 2}, 5051, 5050};
    uint8_t payload[1400] = {0}, quote[48] = {0x60, [6] = 17, [7] = 64};
    assert(udp_link_up(mac, ip, mask));
    int64_t fd = udp_open6(1, &target, source, target.address);
    assert(fd > 0);
    udp_neighbor6(target.address, neighbor, 100);
    assert(udp_send(1, (uint64_t)fd, payload, sizeof(payload), 100) == sizeof(payload));
    assert(udp_service6(capture_udp6, quote, 101) == BLOCK_OK);
    quote[43] ^= 1;
    udp_packet_too_big6(source, quote, sizeof(quote), 1280, 102);
    assert(udp_recv(1, (uint64_t)fd, payload, sizeof(payload)) == UOS_EAGAIN);
    quote[43] ^= 1;
    quote[47] ^= 1;
    udp_packet_too_big6(source, quote, sizeof(quote), 1280, 103);
    assert(udp_recv(1, (uint64_t)fd, payload, sizeof(payload)) == UOS_EAGAIN);
    quote[47] ^= 1;
    udp_packet_too_big6(source, quote, sizeof(quote), 1200, 104);
    assert(udp_recv(1, (uint64_t)fd, payload, sizeof(payload)) == UOS_EMSGSIZE);
    assert(udp_send(1, (uint64_t)fd, payload, 1233, 105) == UOS_EMSGSIZE);
    assert(udp_send(1, (uint64_t)fd, payload, 1232, 105) == 1232);
    assert(!udp_close(1, (uint64_t)fd));
    udp_link_down();
    puts("PASS: IPv6 UDP PTB matches sent datagram, clamps to minimum MTU and rejects oversize.");
}

struct h2_fixture {
    uint8_t input[128];
    size_t length, offset, received[2];
};
static void h2_frame(struct h2_fixture *f, unsigned type, unsigned flags, unsigned id, const void *data, size_t n)
{
    uint8_t *p = f->input + f->length;
    assert(f->length + 9 + n <= sizeof(f->input));
    memset(p, 0, 9);
    p[2] = (uint8_t)n;
    p[3] = (uint8_t)type;
    p[4] = (uint8_t)flags;
    p[8] = (uint8_t)id;
    if (n) { memcpy(p + 9, data, n); }
    f->length += 9 + n;
}
static int64_t h2_read(void *ctx, void *data, size_t n)
{
    struct h2_fixture *f = ctx;
    if (n > f->length - f->offset) { n = f->length - f->offset; }
    if (n > 3) { n = 3; }
    memcpy(data, f->input + f->offset, n);
    f->offset += n;
    return (int64_t)n;
}
static bool h2_write(void *ctx, const void *data, size_t n)
{
    (void)ctx;
    (void)data;
    (void)n;
    return true;
}
static bool h2_body(void *ctx, unsigned stream, const void *data, size_t n)
{
    struct h2_fixture *f = ctx;
    (void)data;
    assert(stream < 2);
    f->received[stream] += n;
    return true;
}
static void h2_tests(void)
{
    static struct http2_workspace workspace;
    const char *paths[] = {"/one", "/two"};
    for (unsigned mode = 0; mode < 5; ++mode) {
        struct h2_fixture f = {0};
        const uint8_t header[] = {0x88};
        const uint8_t invalid[] = {0xbe};
        const uint8_t length[] = {0x88, 0x0f, 13, 1, '2'};
        h2_frame(&f, 4, 0, 0, NULL, 0);
        if (mode == 1) {
            h2_frame(&f, 0, 1, 1, "x", 1);
        } else if (mode == 2) {
            h2_frame(&f, 1, 5, 1, invalid, sizeof(invalid));
        } else if (mode == 3) {
            h2_frame(&f, 1, 4, 1, length, sizeof(length));
            h2_frame(&f, 0, 1, 1, "x", 1);
        } else {
            h2_frame(&f, 1, 0, 1, header, sizeof(header));
            h2_frame(&f, 9, 4, mode == 4 ? 3 : 1, NULL, 0);
            h2_frame(&f, 1, 4, 3, header, sizeof(header));
            h2_frame(&f, 0, 1, 3, "two", 3);
            h2_frame(&f, 0, 1, 1, "one", 3);
        }
        struct http1_io io = {.context = &f, .read = h2_read, .write = h2_write};
        assert(http2_get_pair(&io, &workspace, "fixture.test", paths, h2_body, &f) == (mode == 0));
        if (!mode) { assert(f.received[0] == 3 && f.received[1] == 3); }
    }
    puts(
        "PASS: HTTP/2 multiplexed DATA, fragmented headers, and rejected DATA before headers, dynamic index, body length and continuation mismatch.");
}

int main(void)
{
    h2_tests();
    http_tests();
    cache_tests();
    firewall_tests();
    fragment_tests(4);
    fragment_tests(6);
    route_tests();
    route_rcu_tests();
    slaac_tests();
    nud_tests();
    pmtu_tests();
    time_tests();
    loopback_tests(false);
    loopback_tests(true);
    dual_stack_tests();
    static const unsigned char salt[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const unsigned char expected[32] = {0x67, 0x68, 0xe2, 0x24, 0x04, 0x0c, 0x6e, 0xf0, 0x1f, 0x03, 0x9f,
                                               0xa9, 0x07, 0xee, 0x74, 0x95, 0x6f, 0xfe, 0x12, 0xc3, 0xc3, 0xd0,
                                               0x50, 0xcd, 0x57, 0x47, 0x9a, 0xc5, 0xb1, 0x77, 0x7c, 0x89};
    unsigned char digest[32];
    assert(account_password_hash("fixture password", 16, salt, digest) && !memcmp(digest, expected, sizeof(digest)));
    assert(account_password_hash("wrong password", 14, salt, digest) && memcmp(digest, expected, sizeof(digest)));
    puts(
        "PASS: route preference and expiry, dual-stack TCP/UDP loopback, HTTP framing, SNTP checks and PBKDF2-SHA256.");
    puts(
        "PASS: TTL expiry and resolver isolation, IPv6 firewall state and timeout, and WebSocket upgrade, origin and ping.");
    puts(
        "PASS: IPv4/IPv6 reassembly, extension-header validation, overlap rejection, expiry, table exhaustion and per-interface port policy.");
    return 0;
}
