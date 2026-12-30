/* TCPSRV.ELF [port] [seconds] [CPU mask]: a one-connection TCP echo server.
 * Listens on the port (default 7000), waits up to the given number of
 * seconds (default 30) for a client, echoes every byte until the client
 * closes its side, then closes and reports the byte count. Requires an
 * active TCP session. The http, https and tls modes serve one connection.
 * TLS credentials are a leaf-first concatenated DER chain and a P-256 scalar. */
#include "tcp_io.h"
#include "http_net.h"
#include "text_io.h"
#include "crypto.h"

static void number(uint64_t n)
{
    char text[20];
    unsigned at = 0;
    do {
        text[at++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (at) { (void)uos_write(text + --at, 1); }
}
static unsigned parse(const char *p, unsigned fallback, unsigned limit)
{
    unsigned n = 0;
    if (!*p) { return fallback; }
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || n > limit / 10) { return 0; }
        n = n * 10 + (unsigned)(*p - '0');
    }
    return n <= limit ? n : 0;
}
static int failed(const char *what, int64_t result)
{
    uos_puts("tcpsrv: ");
    uos_puts(what);
    uos_puts(" failed: ");
    uos_puts(
        result == UOS_ENETDOWN         ? "no active TCP network session"
            : result == UOS_EBUSY      ? "port in use"
            : result == UOS_ETIMEDOUT  ? "timed out"
            : result == UOS_ECONNRESET ? "connection reset"
            : result == UOS_EACCES     ? "network permission removed"
                                       : "error");
    uos_puts("\n");
    return 1;
}
static bool copy_file(struct http1_io *io, uint64_t fd, uint64_t bytes)
{
    unsigned char stream[512];
    while (bytes) {
        size_t n = bytes > sizeof(stream) ? sizeof(stream) : (size_t)bytes;
        if (uos_read(fd, stream, n) != (int64_t)n || !http1_chunk(io, stream, n)) { return false; }
        bytes -= n;
    }
    return http1_chunk(io, NULL, 0);
}
static bool write_text(struct http1_io *io, const char *data) { return io->write(io->context, data, uos_length(data)); }
static bool serve_http(struct http_net *net, bool data_root)
{
    struct http1_io io = http_net_io(net);
    for (unsigned i = 0; i < 8; ++i) {
        struct http1_message request;
        int status = http1_headers(&io, &request, true);
        if (status <= 0) { return !status && i > 0; }
        int64_t fd = uos_call(
            UOS_SYS_VFS_CONTROL, UOS_VFS_OPEN_BENEATH, (uintptr_t)request.path, uos_length(request.path), data_root, 0,
            0);
        struct uos_file_info info;
        bool present = fd >= 0 && !uos_fstat((uint64_t)fd, &info) && info.bytes <= HTTP1_BODY_MAX;
        bool close = request.close || i == 7;
        bool ok =
            write_text(
                &io,
                present ? "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n"
                        : "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n") &&
            write_text(&io, close ? "Connection: close\r\n\r\n" : "Connection: keep-alive\r\n\r\n");
        if (present && ok) { ok = copy_file(&io, (uint64_t)fd, info.bytes); }
        if (fd >= 0 && uos_close((uint64_t)fd)) { ok = false; }
        if (!ok || close) { return ok; }
    }
    return true;
}
/* TCPSRV_CLIENTS=PATH: require a client certificate from this CA DER for
 * tls and https (task 590). */
static unsigned char client_ca[PINNED_CERT_MAX];
static struct tls13_certificate client_anchor;
static struct tls13_roots clients;
static int client_trust(struct tls13_identity *identity)
{
    char path[APP_ENV_VALUE_BYTES];
    size_t bytes;
    struct uos_utc_time now;
    int64_t found = uos_getenv("TCPSRV_CLIENTS", path, sizeof(path));
    if (found == UOS_ENOENT || (found > 0 && !path[0])) { return 0; }
    if (found <= 0 || !tls_file(path, client_ca, sizeof(client_ca), &bytes) || uos_utc_time(&now)) {
        uos_puts("tcpsrv: cannot read TCPSRV_CLIENTS or UTC is unset\n");
        return -1;
    }
    client_anchor = (struct tls13_certificate){client_ca, bytes};
    clients = (struct tls13_roots){.anchors = &client_anchor, .count = 1, .now = now.unix_seconds};
    identity->clients = &clients;
    identity->verify_client = tls13_authenticate_client;
    return 1;
}
static bool serve(uint64_t client, int64_t limit, bool http, bool secure, bool data_root, unsigned cert_arg)
{
    struct tls_net tcp = {.socket = client, .deadline = limit};
    struct tls13_channel channel;
    struct http_net net = {&tcp, secure ? &channel : NULL};
    if (secure) {
        char cert_path[256], key_path[256];
        struct tls_net_server server;
        bool good = uos_arg(cert_arg, cert_path, sizeof(cert_path)) > 0 &&
            uos_arg(cert_arg + 1, key_path, sizeof(key_path)) > 0 &&
            tls_net_identity_load(&server, cert_path, key_path);
        int mutual = good ? client_trust(&server.identity) : 0;
        good = good && mutual >= 0;
        if (good) {
            struct tls13_io io = tls_net_io(&tcp);
            enum tls13_client_result result = http ? tls13_accept_http(&channel, &io, &server.identity)
                                                   : tls13_accept(&channel, &io, &server.identity);
            good = result == TLS13_CLIENT_OK;
            if (!good) {
                uos_puts("TLS handshake result=");
                number((unsigned)result);
                uos_puts("\n");
            } else if (channel.peer_authenticated) {
                static const char digits[] = "0123456789abcdef";
                char hex[65];
                for (unsigned i = 0; i < 32; ++i) {
                    hex[2 * i] = digits[channel.peer_certificate[i] >> 4];
                    hex[2 * i + 1] = digits[channel.peer_certificate[i] & 15];
                }
                hex[64] = 0;
                uos_puts("tcpsrv: client certificate ");
                uos_puts(hex);
                uos_puts("\n");
            }
        }
        crypto_wipe(server.key, sizeof(server.key));
        if (!good) { return false; }
    }
    bool ok;
    if (http) {
        ok = serve_http(&net, data_root);
    } else {
        unsigned char message[512];
        int64_t n = tls13_read(&channel, message, sizeof(message));
        ok = n > 0 && tls13_write(&channel, message, (size_t)n);
    }
    if (secure && !tls13_close(&channel)) { ok = false; }
    return ok;
}

int app_main(void)
{
    char text[16] = {0};
    if (uos_argc() > 1 && uos_arg(1, text, sizeof(text)) < 0) { return 2; }
    bool http = text_equal(text, "http") || text_equal(text, "https");
    bool secure = text_equal(text, "tls") || text_equal(text, "https");
    /* echo46: one dual-stack listener for IPv4 and IPv6 clients (task 588). */
    bool dual = text_equal(text, "echo46"), ipv6 = dual || text_equal(text, "echo6");
    bool data_root = false;
    unsigned cert_arg = http ? 4 : 3;
    unsigned seconds = 30;
    if (http || secure) {
        unsigned expected = secure ? cert_arg + 2 : 4;
        char root[8];
        if (uos_argc() != expected || uos_arg(2, text, sizeof(text)) <= 0 ||
            (http &&
             (uos_arg(3, root, sizeof(root)) <= 0 || (!text_equal(root, "/boot") && !text_equal(root, "/data"))))) {
            uos_puts("Usage: tcpsrv tls PORT CERT.DER KEY.BIN | http PORT ROOT | https PORT ROOT CERT.DER KEY.BIN\n");
            return 2;
        }
        data_root = http && text_equal(root, "/data");
        seconds = 75;
    }
    if (ipv6 && (uos_argc() != 4 || uos_arg(2, text, sizeof(text)) <= 0)) { return 2; }
    unsigned port = parse(text, 7000, 65535);
    if (!http && !secure) {
        text[0] = 0;
        if (uos_argc() > 2 && uos_arg(ipv6 ? 3 : 2, text, sizeof(text)) < 0) { return 2; }
        seconds = parse(text, 30, 300);
    }
    if (!port || !seconds) {
        uos_puts("Usage: tcpsrv [port 1..65535] [seconds 1..300] [CPU mask 1..255]\n");
        return 2;
    }
    if (!http && !secure && !ipv6 && uos_argc() == 4) {
        if (uos_arg(3, text, sizeof(text)) <= 0) { return 2; }
        unsigned mask = parse(text, 0, 255);
        if (!mask || uos_sched_control(UOS_SCHED_AFFINITY, 0, mask)) { return 2; }
    }
    struct uos_ipv6_peer endpoint = {.port = (uint16_t)port};
    int64_t listener = ipv6 ? uos_ipv6_socket(dual ? UOS_IPV6_TCP_LISTEN_DUAL : UOS_IPV6_TCP_LISTEN, &endpoint)
                            : uos_tcp_listen((uint16_t)port);
    if (listener < 0) { return failed("listen", listener); }
    uos_puts("tcpsrv: listening on port ");
    number(port);
    uos_puts("\n");
    int64_t limit = uos_time_ms() + (int64_t)seconds * 1000;
    int64_t client = UOS_EAGAIN;
    while (client == UOS_EAGAIN) {
        int64_t wait = limit - uos_time_ms();
        if (wait <= 0) {
            (void)uos_tcp_close((uint64_t)listener);
            return failed("accept", UOS_ETIMEDOUT);
        }
        int64_t ready = uos_socket_wait(
            UOS_EVENT_TCP, (uint64_t)listener, UOS_EVENT_READ,
            (unsigned)(wait > UOS_WAIT_MAX_MS ? UOS_WAIT_MAX_MS : wait));
        if (ready < 0) {
            (void)uos_tcp_close((uint64_t)listener);
            return failed("wait", ready);
        }
        client = uos_tcp_accept((uint64_t)listener);
    }
    /* One client per run: stop listening so later connections are refused. */
    (void)uos_tcp_close((uint64_t)listener);
    if (client < 0) { return failed("accept", client); }
    uos_puts("tcpsrv: client connected\n");
    if (http || secure) {
        bool ok = serve((uint64_t)client, limit, http, secure, data_root, cert_arg);
        (void)uos_tcp_shutdown_write((uint64_t)client);
        (void)uos_socket_wait(UOS_EVENT_TCP, (uint64_t)client, UOS_EVENT_FIN_ACK, 2000);
        (void)uos_tcp_close((uint64_t)client);
        uos_puts(ok ? "PASS: tcpsrv served the connection.\n" : "tcpsrv: connection rejected.\n");
        return ok ? 0 : 1;
    }
    unsigned char buffer[UOS_TCP_MAX_BYTES];
    uint64_t total = 0;
    for (;;) {
        int64_t n = tcp_read_until((uint64_t)client, buffer, sizeof(buffer), limit);
        if (n == 0) { break; }
        if (n < 0) {
            (void)uos_tcp_close((uint64_t)client);
            return failed("read", n);
        }
        int64_t w = tcp_write_all((uint64_t)client, buffer, (size_t)n, limit);
        if (w) {
            (void)uos_tcp_close((uint64_t)client);
            return failed("write", w);
        }
        total += (uint64_t)n;
    }
    (void)uos_tcp_shutdown_write((uint64_t)client);
    (void)uos_socket_wait(UOS_EVENT_TCP, (uint64_t)client, UOS_EVENT_FIN_ACK, 2000);
    (void)uos_tcp_close((uint64_t)client);
    uos_puts("PASS: tcpsrv echoed ");
    number(total);
    uos_puts(" bytes and closed.\n");
    return 0;
}
