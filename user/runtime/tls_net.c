#include "tls_net.h"
#include "tcp_io.h"
#include "udp_io.h"
#include "dns.h"
#include "ipv6.h"
#include "net_wire.h"
#include "ecdsa.h"
#include "crypto.h"
#include <string.h>

static unsigned decimal(const char **at, unsigned limit)
{
    const char *p = *at;
    if (*p < '0' || *p > '9') { return limit + 1; }
    unsigned n = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p++ - '0');
        if (n > (limit - digit) / 10) { return limit + 1; }
        n = 10 * n + digit;
    }
    *at = p;
    return n;
}

bool tls_net_peer(const char *address, const char *port, struct uos_tcp_peer *peer)
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned octet = decimal(&address, 255);
        if (octet > 255 || *address != (i == 3 ? 0 : '.')) { return false; }
        peer->ipv4[i] = (uint8_t)octet;
        ++address;
    }
    unsigned number = decimal(&port, 65535);
    if (!number || number > 65535 || *port) { return false; }
    peer->port = (uint16_t)number;
    peer->reserved = 0;
    return true;
}

static bool read_exact(void *context, void *data, size_t bytes)
{
    struct tls_net *net = context;
    net->error = tcp_read_exact(net->socket, data, bytes, net->deadline);
    return !net->error;
}

static bool write_all(void *context, const void *data, size_t bytes)
{
    struct tls_net *net = context;
    net->error = tcp_write_all(net->socket, data, bytes, net->deadline);
    return !net->error;
}

static bool fresh_random(void *context, void *out, size_t bytes)
{
    (void)context;
    return uos_random(out, bytes) == 0;
}

bool tls_net_check_pin(const struct pinned_cert *cert, void *context)
{
    int64_t *policy = context;
    *policy = uos_trust_check(cert->digest, cert->not_before, cert->not_after);
    return *policy == 0;
}

static bool connect_socket(struct tls_net *net, int64_t socket, int64_t connect_deadline, int64_t deadline)
{
    net->error = socket;
    if (socket <= 0) { return false; }
    net->socket = (uint64_t)socket;
    net->deadline = deadline;
    net->error = tcp_wait_connected(net->socket, connect_deadline);
    if (net->error) { tls_net_close(net); }
    return !net->error;
}

bool tls_net_open(struct tls_net *net, const struct uos_tcp_peer *peer)
{
    int64_t now = uos_time_ms();
    return connect_socket(net, uos_tcp_open(peer), now + 8000, now + 75000);
}

/* A resolver over IPv4 or IPv6 (task 588). */
struct dns_server {
    struct uos_udp_peer v4;
    uint8_t v6[16];
    bool ipv6;
};

static int64_t open_v6(const uint8_t ip[16], unsigned port)
{
    struct uos_ipv6_peer peer = {.port = (uint16_t)port};
    memcpy(peer.address, ip, 16);
    return uos_ipv6_socket(UOS_IPV6_TCP_OPEN, &peer);
}

static bool
dns_stream(struct dns_query *q, const struct dns_server *server, uint8_t *wire, size_t query_bytes, int64_t deadline)
{
    struct tls_net net = {0};
    struct uos_tcp_peer peer = {.port = server->v4.port};
    memcpy(peer.ipv4, server->v4.ipv4, 4);
    int64_t socket = server->ipv6 ? open_v6(server->v6, server->v4.port) : uos_tcp_open(&peer);
    if (!connect_socket(&net, socket, deadline, deadline)) { return false; }
    net_put16(wire, (unsigned)query_bytes);
    bool sent = !tcp_write_all(net.socket, wire, query_bytes + 2, deadline);
    /* Discard mismatched replies under the same deadline and message bound. */
    for (unsigned i = 0; sent && i < 4; ++i) {
        if (tcp_read_exact(net.socket, wire, 2, deadline)) { break; }
        unsigned bytes = net_be16(wire);
        if (bytes < 12 || bytes > DNS_TCP_MESSAGE_MAX || tcp_read_exact(net.socket, wire, bytes, deadline)) { break; }
        dns_receive_tcp(q, wire, bytes);
        if (q->seen) { break; }
    }
    uint8_t trailing;
    if (uos_tcp_read(net.socket, &trailing, 1) == 0) {
        tls_net_close(&net);
    } else {
        (void)uos_call2(UOS_SYS_TCP_CLOSE, net.socket, UOS_TCP_CLOSE_ABORT);
    }
    return q->seen && q->observed_status == DNS_SUCCESS;
}

static bool
dns_lookup(const struct dns_server *server, const char *name, unsigned type, uint8_t address[16], int64_t deadline)
{
    uint8_t entropy[32], wire[DNS_TCP_MESSAGE_MAX];
    struct dns_query q = {0};
    size_t query_bytes;
    bool ready = !uos_random(entropy, sizeof(entropy)) && dns_begin_type(&q, name, entropy, type) == BLOCK_OK;
    crypto_wipe(entropy, sizeof(entropy));
    if (!ready || dns_encode(&q, wire + 2, sizeof(wire) - 2, &query_bytes) != BLOCK_OK) { return false; }
    struct uos_udp_peer v4 = server->v4;
    struct uos_ipv6_peer v6 = {.port = server->v4.port, .local_port = (uint16_t)q.port};
    memcpy(v6.address, server->v6, 16);
    v4.local_port = (uint16_t)q.port;
    int64_t socket = server->ipv6 ? uos_ipv6_socket(UOS_IPV6_UDP_OPEN, &v6)
                                  : uos_call2(UOS_SYS_UDP_OPEN, (uintptr_t)&v4, UOS_UDP_DNS);
    if (socket <= 0) { return false; }
    int64_t udp_deadline = uos_time_ms() + 1500;
    if (udp_deadline > deadline) { udp_deadline = deadline; }
    q.issued = udp_send_until((uint64_t)socket, wire + 2, query_bytes, udp_deadline) == (int64_t)query_bytes;
    while (q.issued && !q.seen) {
        int64_t n = udp_recv_until((uint64_t)socket, wire, DNS_MESSAGE_MAX, udp_deadline);
        if (n < 0) { break; }
        dns_receive(&q, wire, (size_t)n);
    }
    (void)uos_udp_close((uint64_t)socket);
    if (q.seen && q.observed_status == DNS_TRUNCATED) {
        q.seen = false;
        if (dns_encode(&q, wire + 2, sizeof(wire) - 2, &query_bytes) != BLOCK_OK ||
            !dns_stream(&q, server, wire, query_bytes, deadline)) {
            return false;
        }
    }
    if (!q.seen || q.observed_status != DNS_SUCCESS) { return false; }
    memcpy(address, q.address, 16);
    return true;
}

/* dns:A.B.C.D[:PORT], dns:[IPV6]:PORT or dns:IPV6 (port 53) */
static bool dns_server_parse(const char *text, struct dns_server *out)
{
    char inner[46];
    const char *port = "53";
    size_t colons = 0, len = 0;
    *out = (struct dns_server){0};
    if (text[0] == '[') {
        const char *end = text + 1;
        while (*end && *end != ']') { ++end; }
        len = (size_t)(end - text - 1);
        if (!*end || !len || len >= sizeof(inner) || (end[1] && end[1] != ':')) { return false; }
        memcpy(inner, text + 1, len);
        inner[len] = 0;
        if (end[1]) { port = end + 2; }
    } else {
        for (const char *c = text; *c; ++c) { colons += *c == ':'; }
        if (colons < 2) {
            const char *sep = text;
            while (*sep && *sep != ':') { ++sep; }
            len = (size_t)(sep - text);
            if (!len || len >= sizeof(inner)) { return false; }
            memcpy(inner, text, len);
            inner[len] = 0;
            struct uos_tcp_peer v4;
            if (!tls_net_peer(inner, *sep ? sep + 1 : "53", &v4)) { return false; }
            memcpy(out->v4.ipv4, v4.ipv4, 4);
            out->v4.port = v4.port;
            return true;
        }
        len = 0;
        while (text[len] && len + 1 < sizeof(inner)) {
            inner[len] = text[len];
            ++len;
        }
        if (text[len]) { return false; }
        inner[len] = 0;
    }
    struct uos_tcp_peer parsed;
    if (!ipv6_parse(inner, out->v6) || !tls_net_peer("0.0.0.0", port, &parsed)) { return false; }
    out->v4.port = parsed.port;
    out->ipv6 = true;
    return true;
}

static int64_t bounded_phase(int64_t limit, unsigned max_ms, unsigned divisor)
{
    int64_t now = uos_time_ms(), span = (limit - now) / divisor;
    return span <= 0 ? now : now + (span < max_ms ? span : max_ms);
}

static void abandon_connect(int64_t socket)
{
    if (socket > 0) { (void)uos_call2(UOS_SYS_TCP_CLOSE, (uint64_t)socket, UOS_TCP_CLOSE_ABORT); }
}

static bool finish_hostname(struct tls_net *net, int64_t sockets[2], int64_t limit, int64_t deadline)
{
    net->error = UOS_ENOENT;
    for (;;) {
        struct uos_event events[2];
        unsigned count = 0;
        int64_t now = uos_time_ms();
        if (now < 0 || now >= limit) {
            net->error = now < 0 ? now : UOS_ETIMEDOUT;
            break;
        }
        for (unsigned i = 0; i < 2; ++i) {
            if (sockets[i] <= 0) {
                if (sockets[i] < 0) {
                    net->error = sockets[i];
                    sockets[i] = 0;
                }
                continue;
            }
            int64_t status = uos_tcp_status((uint64_t)sockets[i]);
            if (!status) {
                net->socket = (uint64_t)sockets[i];
                net->deadline = deadline;
                net->error = 0;
                abandon_connect(sockets[1 - i]);
                return true;
            }
            if (status != UOS_EAGAIN) {
                net->error = status;
                abandon_connect(sockets[i]);
                sockets[i] = 0;
            } else {
                events[count++] = (struct uos_event){
                    .object = (uint64_t)sockets[i], .source = UOS_EVENT_TCP, .events = UOS_EVENT_WRITE};
            }
        }
        if (!count) { break; }
        int64_t result = uos_event_wait(events, count, (unsigned)(limit - now));
        if (result < 0) {
            net->error = result;
            break;
        }
    }
    abandon_connect(sockets[0]);
    abandon_connect(sockets[1]);
    return false;
}

bool tls_net_connect(struct tls_net *net, const char *address, const char *host, unsigned port, int64_t deadline)
{
    int64_t now = uos_time_ms(), limit = now + 8000;
    if (limit > deadline) { limit = deadline; }
    if (now < 0 || now >= limit || !port || port > 65535) { return false; }
    uint8_t ip[16];
    if (ipv6_parse(address, ip)) { return connect_socket(net, open_v6(ip, port), limit, deadline); }
    struct uos_tcp_peer peer = {.port = (uint16_t)port};
    char number[6];
    size_t at = sizeof(number) - 1;
    number[at] = 0;
    for (unsigned n = port; n; n /= 10) { number[--at] = (char)('0' + n % 10); }
    if (tls_net_peer(address, number + at, &peer)) { return connect_socket(net, uos_tcp_open(&peer), limit, deadline); }
    static const char prefix[] = "dns:";
    for (unsigned i = 0; i < sizeof(prefix) - 1; ++i) {
        if (address[i] != prefix[i]) { return false; }
    }
    struct dns_server dns;
    if (!dns_server_parse(address + 4, &dns)) { return false; }
    int64_t sockets[2] = {0};
    if (dns_lookup(&dns, host, DNS_AAAA, ip, bounded_phase(limit, 1500, 3))) {
        sockets[0] = open_v6(ip, port);
        if (sockets[0] > 0 && tcp_wait_connected((uint64_t)sockets[0], bounded_phase(limit, 250, 4)) == 0) {
            net->socket = (uint64_t)sockets[0];
            net->deadline = deadline;
            net->error = 0;
            return true;
        }
    }
    if (dns_lookup(&dns, host, DNS_A, ip, bounded_phase(limit, 2500, 2))) {
        memcpy(peer.ipv4, ip, 4);
        sockets[1] = uos_tcp_open(&peer);
    }
    return finish_hostname(net, sockets, limit, deadline);
}

struct tls13_io tls_net_io(struct tls_net *net) { return (struct tls13_io){net, read_exact, write_all, fresh_random}; }

void tls_net_close(struct tls_net *net)
{
    if (net->socket) {
        (void)uos_tcp_close(net->socket);
        net->socket = 0;
    }
}

bool tls_file(const char *path, void *out, size_t capacity, size_t *bytes)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    struct uos_file_info info;
    bool ok = !uos_fstat((uint64_t)fd, &info) && info.bytes && info.bytes <= capacity;
    size_t at = 0;
    while (ok && at < info.bytes) {
        size_t count = info.bytes - at;
        if (count > 512) { count = 512; }
        if (uos_read((uint64_t)fd, (unsigned char *)out + at, count) != (int64_t)count) { ok = false; }
        at += count;
    }
    if (uos_close((uint64_t)fd)) { ok = false; }
    if (ok) { *bytes = at; }
    return ok;
}

int tls_net_failure(enum tls13_client_result result, enum tls13_auth_result auth, int64_t policy, int64_t network)
{
    if (result == TLS13_CLIENT_RANDOM) {
        uos_puts("TLS needs hardware randomness. Run rngtest in the monitor.\n");
    } else if (result == TLS13_CLIENT_AUTH) {
        if (auth == TLS13_AUTH_NAME) {
            uos_puts("TLS peer DNS name rejected.\n");
        } else if (policy == UOS_ENOENT) {
            uos_puts("TLS peer certificate fingerprint is not enrolled.\n");
        } else if (policy == UOS_ECERTTIME) {
            uos_puts("TLS peer certificate is outside its UTC validity window.\n");
        } else if (policy == UOS_ENOTIME) {
            uos_puts("TLS certificate trust requires UTC.\n");
        } else {
            uos_puts("TLS server authentication rejected.\n");
        }
    } else if (result == TLS13_CLIENT_HELLO || result == TLS13_CLIENT_RECORD) {
        uos_puts("TLS record or negotiation rejected.\n");
    } else if (result == TLS13_CLIENT_ECHO) {
        uos_puts("TLS encrypted echo did not match.\n");
    } else if (result == TLS13_CLIENT_RESPONSE) {
        uos_puts("HTTPS response format, size, or completeness rejected.\n");
    } else if (result == TLS13_CLIENT_ARGUMENT) {
        uos_puts("TLS DNS name rejected.\n");
    } else if (network == UOS_ENETDOWN) {
        uos_puts("TLS needs an active TCP network session.\n");
    } else if (network == UOS_EHOSTUNREACH) {
        uos_puts("TLS peer did not answer ARP or is off-subnet.\n");
    } else if (network == UOS_ECONNRESET) {
        uos_puts("TLS TCP connection was refused or reset.\n");
    } else if (network == UOS_ETIMEDOUT) {
        uos_puts("TLS TCP exchange timed out.\n");
    } else if (network == UOS_EINTR) {
        uos_puts("TLS TCP exchange interrupted.\n");
    } else {
        uos_puts("TLS TCP exchange ended early.\n");
    }
    return 1;
}

static bool server_sign(void *key, const unsigned char hash[32], unsigned char der[72], size_t *n)
{
    unsigned char nonce[32];
    size_t bytes = 0;
    for (unsigned i = 0; i < 4 && !bytes; ++i) {
        if (uos_random(nonce, sizeof(nonce))) { break; }
        bytes = ecdsa_p256_sign(key, nonce, hash, der);
    }
    crypto_wipe(nonce, sizeof(nonce));
    *n = bytes;
    return bytes != 0;
}
static bool keyring_sign_tls(void *handle, const unsigned char hash[32], unsigned char der[72], size_t *n)
{
    int64_t result = uos_key_sign(*(const uint64_t *)handle, hash, der);
    *n = result > 0 ? (size_t)result : 0;
    return *n != 0;
}
static size_t certificate_chain(const unsigned char *data, size_t bytes, struct tls13_certificate *chain)
{
    size_t count = 0;
    while (bytes) {
        if (bytes < 2 || data[0] != 0x30 || count == TLS13_CERT_CHAIN_MAX) { return 0; }
        size_t header = 2, body = data[1];
        if (body >= 128) {
            size_t length_bytes = body & 127;
            if (!length_bytes || length_bytes > 2 || length_bytes > bytes - header || !data[2]) { return 0; }
            body = 0;
            for (size_t i = 0; i < length_bytes; ++i) { body = (body << 8) | data[header++]; }
            if (body < 128) { return 0; }
        }
        if (body > bytes - header || header + body > PINNED_CERT_MAX) { return 0; }
        size_t size = header + body;
        chain[count++] = (struct tls13_certificate){data, size};
        data += size;
        bytes -= size;
    }
    return count;
}
bool tls_net_identity_load(struct tls_net_server *server, const char *certificate, const char *private_key)
{
    size_t chain_bytes, key_bytes, count;
    if (!tls_file(certificate, server->der, sizeof(server->der), &chain_bytes) ||
        !(count = certificate_chain(server->der, chain_bytes, server->chain))) {
        return false;
    }
    if (*private_key == '@') {
        unsigned char public[64];
        int64_t key = uos_key_find(private_key + 1);
        if (key <= 0 || uos_key_public((uint64_t)key, public)) { return false; }
        server->key_handle = (uint64_t)key;
        server->identity = (struct tls13_identity){
            .chain = server->chain, .count = count, .sign = keyring_sign_tls, .context = &server->key_handle};
        return true;
    }
    if (!tls_file(private_key, server->key, sizeof(server->key), &key_bytes) || key_bytes != sizeof(server->key)) {
        crypto_wipe(server->key, sizeof(server->key));
        return false;
    }
    server->identity =
        (struct tls13_identity){.chain = server->chain, .count = count, .sign = server_sign, .context = server->key};
    return true;
}
bool tls_net_identity_bundle(struct tls_net_server *server, const char *file)
{
    uint8_t material[TLS13_TRANSCRIPT_MAX + 32];
    size_t length = 0, count = 0;
    if (tls_file(file, material, sizeof(material), &length) && length > sizeof(server->key)) {
        length -= sizeof(server->key);
        memcpy(server->der, material, length);
        count = certificate_chain(server->der, length, server->chain);
        if (count) { memcpy(server->key, material + length, sizeof(server->key)); }
    }
    crypto_wipe(material, sizeof(material));
    if (!count) { return false; }
    server->identity =
        (struct tls13_identity){.chain = server->chain, .count = count, .sign = server_sign, .context = server->key};
    return true;
}
