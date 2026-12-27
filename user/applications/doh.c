#include "dns.h"
#include "http_net.h"
#include "stdio.h"
#include "text_io.h"
#include "crypto.h"
#include <string.h>

struct response {
    size_t used;
    unsigned char bytes[DNS_MESSAGE_MAX];
};

static bool receive_dns(void *context, const void *data, size_t bytes)
{
    struct response *response = context;
    if (bytes > sizeof(response->bytes) - response->used) { return false; }
    memcpy(response->bytes + response->used, data, bytes);
    response->used += bytes;
    return true;
}

static bool lookup(struct http1_io *http, const char *host, const char *name, bool close, struct dns_query *query)
{
    unsigned char entropy[32] = {0}, packet[DNS_QUERY_MAX];
    size_t bytes;
    if (uos_random(entropy, sizeof(entropy))) { return false; }
    enum block_result begun = dns_begin(query, name, entropy);
    crypto_wipe(entropy, sizeof(entropy));
    if (begun != BLOCK_OK) { return false; }
    query->id = 0;
    struct http1_message message;
    struct response response = {0};
    if (dns_encode(query, packet, sizeof(packet), &bytes) != BLOCK_OK ||
        !http1_dns_post(http, host, "/dns-query", packet, bytes, close) || http1_headers(http, &message, false) != 1 ||
        message.status != 200 || !message.dns_message || !http1_body(http, &message, receive_dns, &response)) {
        return false;
    }
    query->issued = query->written = true;
    dns_receive(query, response.bytes, response.used);
    if (!query->seen) { return false; }
    query->status = query->observed_status;
    query->ttl = query->ttl > message.age ? query->ttl - message.age : 0;
    return true;
}

int app_main(void)
{
    char address[16], port[6], host[254], name[254], path[256], count_arg[4];
    int64_t argc = uos_argc();
    unsigned count = 1;
    if (argc < 6 || argc > 7 || uos_arg(1, address, sizeof(address)) <= 0 || uos_arg(2, port, sizeof(port)) <= 0 ||
        uos_arg(3, host, sizeof(host)) <= 0 || uos_arg(4, name, sizeof(name)) <= 0 ||
        uos_arg(5, path, sizeof(path)) <= 0 ||
        (argc == 7 && (uos_arg(6, count_arg, sizeof(count_arg)) <= 0 || !text_count(count_arg, 8, &count) || !count))) {
        uos_puts("Usage: doh ADDRESS PORT RESOLVER_HOST NAME ROOT.DER [COUNT]\n");
        return 2;
    }
    struct uos_tcp_peer peer;
    struct uos_utc_time utc;
    unsigned char anchor[PINNED_CERT_MAX];
    struct tls13_certificate root = {.der = anchor};
    if (!tls_net_peer(address, port, &peer) || !tls_file(path, anchor, sizeof(anchor), &root.bytes) ||
        uos_utc_time(&utc)) {
        uos_puts("doh: a resolver address, trust anchor and kernel UTC are required\n");
        return 1;
    }
    struct tls_net tcp = {0};
    if (!tls_net_open(&tcp, &peer)) {
        uos_puts("doh: resolver connection failed\n");
        return 1;
    }
    struct tls13_channel tls;
    struct tls13_roots roots = {.anchors = &root, .count = 1, .now = utc.unix_seconds};
    struct tls13_io io = tls_net_io(&tcp);
    enum tls13_auth_result auth;
    bool ok = tls13_connect_http(&tls, &io, host, NULL, NULL, &roots, &auth) == TLS13_CLIENT_OK;
    if (ok) {
        struct http_net net = {&tcp, &tls};
        struct http1_io http = http_net_io(&net);
        struct dns_cache cache = {0};
        for (unsigned i = 0; i < count && ok; ++i) {
            struct dns_query result = {0};
            uint64_t now = (uint64_t)uos_time_ms();
            bool hit = dns_cache_get(&cache, 0, name, now, &result);
            ok = hit || lookup(&http, host, name, i + 1 == count, &result);
            if (!ok) { break; }
            if (result.status != DNS_SUCCESS) {
                printf("doh: %s\n", dns_status_text(result.status));
                ok = false;
                break;
            }
            if (!hit) { dns_cache_put(&cache, 0, &result, (uint64_t)uos_time_ms()); }
            printf(
                "%s %u.%u.%u.%u ttl=%u source=%s\n", result.name, result.address[0], result.address[1],
                result.address[2], result.address[3], result.ttl, hit ? "cache" : "https");
        }
        if (!tls13_close(&tls)) { ok = false; }
    }
    tls_net_close(&tcp);
    if (!ok) { uos_puts("doh: lookup failed\n"); }
    return ok ? 0 : 1;
}
