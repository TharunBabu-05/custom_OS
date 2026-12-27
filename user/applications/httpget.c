#include "http_net.h"
#include "http2.h"
#include "text_io.h"
#include "sha256.h"
#include "crypto.h"
#include <string.h>

static unsigned char anchors[TLS13_BUNDLE_MAX], record[TLS13_LARGE_RECORD_BYTES];
/* HTTPGET_CRL=PATH (a DER CRL) and HTTPGET_IDENTITY=PATH (certificate DER
 * then the 32-byte P-256 key, as uhttpd's identity) extend HTTPS (task 590). */
static unsigned char crl_bytes[2 * PINNED_CERT_MAX];
static struct tls13_certificate crl;
static struct tls_net_server client_identity;
/* An environment value: true with value set, true and empty when unset,
 * false when it cannot be read (fail closed). */
static bool option(const char *name, char value[APP_ENV_VALUE_BYTES])
{
    int64_t n = uos_getenv(name, value, APP_ENV_VALUE_BYTES);
    if (n == UOS_ENOENT) { value[0] = 0; }
    return n > 0 || n == UOS_ENOENT;
}
static bool tls_options(struct tls13_roots *roots)
{
    char path[APP_ENV_VALUE_BYTES];
    size_t bytes;
    if (!option("HTTPGET_CRL", path)) { return false; }
    if (path[0]) {
        if (!tls_file(path, crl_bytes, sizeof(crl_bytes), &bytes)) {
            uos_puts("httpget: cannot read HTTPGET_CRL.\n");
            return false;
        }
        crl = (struct tls13_certificate){crl_bytes, bytes};
        roots->crls = &crl;
        roots->crl_count = 1;
    }
    if (!option("HTTPGET_IDENTITY", path)) { return false; }
    if (path[0]) {
        if (!tls_net_identity_bundle(&client_identity, path)) {
            uos_puts("httpget: cannot read HTTPGET_IDENTITY.\n");
            return false;
        }
        roots->identity = &client_identity.identity;
    }
    return true;
}

static struct tls13_session session;
enum { DOWNLOAD_LIMIT = 256 * 1024 };
static unsigned char download_bytes[DOWNLOAD_LIMIT];
struct download_state {
    size_t received, total;
    char etag[128];
};

static bool download_output(void *context, const void *data, size_t bytes)
{
    struct download_state *state = context;
    if (bytes > state->total - state->received) { return false; }
    memcpy(download_bytes + state->received, data, bytes);
    state->received += bytes;
    return true;
}

static bool expected_hash(const char *text, unsigned char digest[32])
{
    if (uos_length(text) != 64) { return false; }
    for (unsigned i = 0; i < 64; ++i) {
        unsigned c = (unsigned char)text[i],
                 v = c >= '0' && c <= '9' ? c - '0'
            : c >= 'a' && c <= 'f'        ? c - 'a' + 10
                                          : 16;
        if (v >= 16) { return false; }
        if (!(i & 1)) {
            digest[i / 2] = (unsigned char)(v << 4);
        } else {
            digest[i / 2] |= (unsigned char)v;
        }
    }
    return true;
}

static int download(void)
{
    char address[40], port[6], host[254], path[HTTP1_PATH_MAX + 9], root_path[256], target[256], hex[256];
    unsigned peer_port;
    unsigned char wanted[32], actual[32];
    if (uos_argc() != 8 || uos_arg(1, address, sizeof(address)) <= 0 || uos_arg(2, port, sizeof(port)) <= 0 ||
        !text_count(port, 65535, &peer_port) || !peer_port || uos_arg(3, host, sizeof(host)) <= 0 ||
        uos_arg(4, path, sizeof(path)) <= 0 || uos_arg(5, root_path, sizeof(root_path)) <= 0 ||
        uos_arg(6, target, sizeof(target)) <= 0 || uos_arg(7, hex, sizeof(hex)) <= 0) {
        uos_puts("Usage: httpget ADDRESS PORT HOST download:/PATH ROOT TARGET SHA256|@HASHFILE\n");
        return 2;
    }
    char hash_text[65] = {0};
    if (hex[0] == '@') {
        size_t n;
        if (!tls_file(hex + 1, hash_text, 64, &n) || n != 64) { return 2; }
    } else {
        if (uos_length(hex) != 64) { return 2; }
        memcpy(hash_text, hex, 64);
    }
    if (!expected_hash(hash_text, wanted)) { return 2; }
    struct tls13_certificate root[TLS13_CERT_CHAIN_MAX];
    struct tls13_roots roots = {.anchors = root};
    struct uos_utc_time time;
    size_t root_bytes;
    bool system = text_equal(root_path, "system");
    if (uos_utc_time(&time) ||
        !tls_file(
            system ? TLS13_BUNDLE_PATH : root_path, anchors, system ? sizeof(anchors) : PINNED_CERT_MAX, &root_bytes)) {
        return 1;
    }
    roots.now = time.unix_seconds;
    if (system) {
        roots.count = x509_read_bundle(anchors, root_bytes, roots.now, root);
    } else {
        root[0] = (struct tls13_certificate){anchors, root_bytes};
        roots.count = 1;
    }
    if (!roots.count) { return 1; }
    struct download_state state = {0};
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (state.received && !http1_strong_etag(state.etag)) { state = (struct download_state){0}; }
        struct tls_net tcp = {0};
        struct tls13_channel tls;
        int64_t deadline = uos_time_ms() + 15000;
        if (!tls_net_connect(&tcp, address, host, peer_port, deadline)) {
            (void)uos_sleep_ms(500);
            continue;
        }
        tcp.deadline = deadline;
        struct tls13_io transport = tls_net_io(&tcp);
        enum tls13_auth_result auth;
        if (uos_utc_time(&time)) {
            tls_net_close(&tcp);
            break;
        }
        roots.now = time.unix_seconds;
        enum tls13_client_result connected =
            tls13_connect_http_cached(&tls, &transport, host, (uint16_t)peer_port, &roots, &session, &auth);
        if (connected != TLS13_CLIENT_OK) {
            tls_net_close(&tcp);
            if (connected == TLS13_CLIENT_IO) {
                (void)uos_sleep_ms(500);
                continue;
            }
            break;
        }
        tls13_receive_buffer(&tls, record);
        struct http_net net = {&tcp, &tls};
        struct http1_io io = http_net_io(&net);
        struct http1_message reply;
        bool headers =
            http1_get_range(&io, host, path + 9, state.received, state.etag) && http1_headers(&io, &reply, false) == 1;
        bool accept = headers && reply.has_length && !reply.chunked && !reply.content_encoded;
        if (accept && reply.status == 200 && !reply.has_range && reply.length <= DOWNLOAD_LIMIT) {
            state = (struct download_state){.total = reply.length};
            if (http1_strong_etag(reply.etag)) { memcpy(state.etag, reply.etag, sizeof(state.etag)); }
        } else if (accept && http1_resume_reply(&reply, state.received, state.total, state.etag)) {
            uos_puts("HTTPS Range response validated. Resuming download.\n");
        } else {
            accept = false;
            state = (struct download_state){0};
        }
        bool complete = accept && http1_body(&io, &reply, download_output, &state);
        if (complete) { complete = tls13_close(&tls); }
        tls_net_close(&tcp);
        if (complete && state.received == state.total) {
            struct sha256 hash;
            sha256_init(&hash);
            sha256_update(&hash, download_bytes, state.total);
            sha256_final(&hash, actual);
            bool ok = crypto_equal(wanted, actual, sizeof(actual)) &&
                uos_replace(target, download_bytes, state.total) == (int64_t)state.total && !uos_sync();
            uos_puts(
                ok ? "PASS: HTTPS download hash verified and published.\n"
                   : "HTTPS download hash or publication failed.\n");
            return ok ? 0 : 1;
        }
        if (state.received == state.total) { state = (struct download_state){0}; }
        (void)uos_sleep_ms(500);
    }
    uos_puts("HTTPS download incomplete; destination retained.\n");
    return 1;
}

static bool output(void *context, const void *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static struct http2_workspace h2_workspace;
static bool h2_output(void *context, unsigned stream, const void *data, size_t bytes)
{
    struct sha256 *hashes = context;
    sha256_update(&hashes[stream], data, bytes);
    return true;
}

static int h2_fetch(void)
{
    char address[40], port[6], host[254], first[HTTP1_PATH_MAX + 3], second[HTTP1_PATH_MAX], root_path[256],
        authority[260];
    unsigned peer_port;
    if (uos_argc() != 7 || uos_arg(1, address, sizeof(address)) <= 0 || uos_arg(2, port, sizeof(port)) <= 0 ||
        !text_count(port, 65535, &peer_port) || !peer_port || uos_arg(3, host, sizeof(host)) <= 0 ||
        uos_arg(4, first, sizeof(first)) <= 0 || uos_arg(5, second, sizeof(second)) <= 0 ||
        uos_arg(6, root_path, sizeof(root_path)) <= 0) {
        uos_puts("Usage: httpget ADDRESS PORT HOST h2:/PATH /PATH ROOT.DER|system\n");
        return 2;
    }
    size_t host_len = uos_length(host), port_len = uos_length(port);
    memcpy(authority, host, host_len + 1);
    if (peer_port != 443) {
        authority[host_len] = ':';
        memcpy(authority + host_len + 1, port, port_len + 1);
    }
    struct tls13_certificate root[TLS13_CERT_CHAIN_MAX];
    struct tls13_roots roots = {.anchors = root};
    struct uos_utc_time time;
    size_t bytes;
    bool system = text_equal(root_path, "system");
    if (uos_utc_time(&time) ||
        !tls_file(
            system ? TLS13_BUNDLE_PATH : root_path, anchors, system ? sizeof(anchors) : PINNED_CERT_MAX, &bytes)) {
        return 1;
    }
    roots.now = time.unix_seconds;
    if (system) {
        roots.count = x509_read_bundle(anchors, bytes, roots.now, root);
    } else {
        root[0] = (struct tls13_certificate){anchors, bytes};
        roots.count = 1;
    }
    if (!roots.count) { return 1; }
    struct tls_net tcp = {0};
    int64_t deadline = uos_time_ms() + 75000;
    if (!tls_net_connect(&tcp, address, host, peer_port, deadline)) { return 1; }
    tcp.deadline = deadline;
    struct tls13_channel tls;
    struct tls13_io transport = tls_net_io(&tcp);
    enum tls13_auth_result auth;
    bool ok = tls13_connect_h2(&tls, &transport, host, &roots, &auth) == TLS13_CLIENT_OK;
    struct sha256 hashes[2];
    sha256_init(&hashes[0]);
    sha256_init(&hashes[1]);
    if (ok) {
        tls13_receive_buffer(&tls, record);
        struct http_net net = {&tcp, &tls};
        struct http1_io io = http_net_io(&net);
        const char *paths[] = {first + 3, second};
        ok = http2_get_pair(&io, &h2_workspace, authority, paths, h2_output, hashes);
        (void)tls13_close(&tls);
    }
    tls_net_close(&tcp);
    if (!ok) {
        uos_puts("HTTP/2 response incomplete or rejected.\n");
        return 1;
    }
    const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char digest[32];
        char hex[65];
        sha256_final(&hashes[i], digest);
        for (unsigned j = 0; j < 32; ++j) {
            hex[2 * j] = digits[digest[j] >> 4];
            hex[2 * j + 1] = digits[digest[j] & 15];
        }
        hex[64] = 0;
        uos_puts(i ? "HTTP/2 stream 3 SHA-256 " : "HTTP/2 stream 1 SHA-256 ");
        uos_puts(hex);
        uos_puts("\n");
    }
    return 0;
}

int app_main(void)
{
    char operation[HTTP1_PATH_MAX + 9] = {0};
    if (uos_arg(4, operation, sizeof(operation)) > 0 && crypto_equal(operation, "download:", 9)) { return download(); }
    if (crypto_equal(operation, "h2:", 3)) { return h2_fetch(); }
    char address[40], port[6], host[254], path[HTTP1_PATH_MAX], count_arg[4], root_path[256];
    char alternate_host[294] = {0};
    const char *alternate_address = NULL;
    int64_t argc = uos_argc();
    unsigned count = 1, peer_port;
    if (argc < 5 || argc > 8 || uos_arg(1, address, sizeof(address)) <= 0 || uos_arg(2, port, sizeof(port)) <= 0 ||
        !text_count(port, 65535, &peer_port) || !peer_port || uos_arg(3, host, sizeof(host)) <= 0 ||
        uos_arg(4, path, sizeof(path)) <= 0 ||
        (argc >= 6 && (uos_arg(5, count_arg, sizeof(count_arg)) <= 0 || !text_count(count_arg, 8, &count) || !count))) {
        uos_puts(
            "Usage: httpget ADDRESS|dns:SERVER[:PORT] PORT HOST PATH [COUNT [ROOT.DER|system [REDIRECT_HOST=ADDRESS]]]\n");
        return 2;
    }
    const char *destination = address;
    bool secure = argc >= 7;
    if (argc == 8) {
        if (uos_arg(7, alternate_host, sizeof(alternate_host)) <= 0) { return 2; }
        char *separator = alternate_host;
        while (*separator && *separator != '=') { ++separator; }
        if (separator == alternate_host || !*separator || !separator[1]) { return 2; }
        *separator = 0;
        alternate_address = separator + 1;
    }
    struct tls13_certificate root[TLS13_CERT_CHAIN_MAX];
    struct tls13_roots roots = {.anchors = root};
    struct uos_utc_time time;
    if (secure) {
        if (uos_arg(6, root_path, sizeof(root_path)) <= 0 || uos_utc_time(&time)) {
            uos_puts("HTTPS requires a readable root certificate and kernel UTC.\n");
            return 1;
        }
        roots.now = time.unix_seconds;
        size_t bytes;
        bool system = text_equal(root_path, "system");
        if (tls_file(
                system ? TLS13_BUNDLE_PATH : root_path, anchors, system ? sizeof(anchors) : PINNED_CERT_MAX, &bytes)) {
            if (system) {
                roots.count = x509_read_bundle(anchors, bytes, roots.now, root);
            } else {
                root[0] = (struct tls13_certificate){anchors, bytes};
                roots.count = 1;
            }
        }
        if (!roots.count) {
            uos_puts("HTTPS root trust unavailable.\n");
            return 1;
        }
        if (!tls_options(&roots)) { return 1; }
    }
    char origin[254];
    memcpy(origin, host, uos_length(host) + 1);
    struct tls_net tcp = {0};
    struct tls13_channel tls;
    struct http_net net = {&tcp, secure ? &tls : NULL};
    struct http1_io io;
    unsigned redirects = 0, done = 0;
    bool good = true;
    int64_t deadline = uos_time_ms() + 75000;
connect:
    if (uos_time_ms() >= deadline) {
        uos_puts("httpget: request deadline reached.\n");
        return 1;
    }
    if (!tls_net_connect(&tcp, destination, host, peer_port, deadline)) {
        uos_puts(tcp.error == UOS_ENOENT ? "httpget: DNS lookup failed.\n" : "httpget: TCP connect failed.\n");
        return 1;
    }
    tcp.deadline = deadline;
    if (secure) {
        enum tls13_auth_result auth = TLS13_AUTH_FORMAT;
        struct tls13_io transport = tls_net_io(&tcp);
        if (uos_utc_time(&time)) {
            tls_net_close(&tcp);
            return 1;
        }
        roots.now = time.unix_seconds;
        if (tls13_connect_http_cached(&tls, &transport, host, (uint16_t)peer_port, &roots, &session, &auth) !=
            TLS13_CLIENT_OK) {
            tls_net_close(&tcp);
            uos_puts(
                auth == TLS13_AUTH_NAME              ? "HTTPS certificate hostname rejected.\n"
                    : auth == TLS13_AUTH_CERTIFICATE ? "HTTPS handshake failed: certificate path refused.\n"
                                                     : "HTTPS handshake failed.\n");
            return 1;
        }
        tls13_receive_buffer(&tls, record);
    }
    io = http_net_io(&net);
    while (done < count && good) {
        struct http1_message reply;
        good = http1_get(&io, host, path, done + 1 == count) && http1_headers(&io, &reply, false) == 1;
        if (!good) { break; }
        if (reply.status != 200) {
            char next_host[254], target[HTTP1_PATH_MAX];
            unsigned next_port;
            good = secure && redirects < HTTP1_REDIRECT_MAX &&
                http1_redirect(&reply, host, peer_port, next_host, &next_port, target);
            if (!good) { break; }
            destination = text_equal(next_host, origin) ? address
                : text_equal(next_host, alternate_host) ? alternate_address
                                                        : NULL;
            if (!destination) {
                good = false;
                break;
            }
            peer_port = next_port;
            ++redirects;
            memcpy(host, next_host, uos_length(next_host) + 1);
            memcpy(path, target, uos_length(target) + 1);
            (void)tls13_close(&tls);
            tls_net_close(&tcp);
            goto connect;
        }
        ++done;
        good = http1_body(&io, &reply, output, NULL);
        if (good && reply.close && done < count) {
            if (secure && !tls13_close(&tls)) {
                good = false;
                break;
            }
            tls_net_close(&tcp);
            goto connect;
        }
    }
    if (secure && !tls13_close(&tls)) { good = false; }
    tls_net_close(&tcp);
    if (!good) { uos_puts("httpget: response incomplete or rejected.\n"); }
    return good ? 0 : 1;
}
