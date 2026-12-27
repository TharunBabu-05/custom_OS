
#include "attest_doc.h"
#include "crypto.h"
#include "native_dev.h"
#include "text_io.h"
#include "tls_net.h"
#include "websocket.h"

struct connection {
    unsigned fd;
    int64_t deadline;
    struct tls13_channel *tls;
};
struct server {
    char cgi[DEV_PATH];
    bool data_root, secure;
    int64_t deadline;
    struct tls_net_server credentials;
};
static struct server server;
/* UHTTPD_CLIENTS=PATH: require client certificates from this CA (task 590). */
static unsigned char client_ca[PINNED_CERT_MAX];
static struct tls13_certificate client_anchor;
static struct tls13_roots clients;

static int64_t request_deadline(unsigned budget_ms)
{
    int64_t deadline = uos_time_ms() + budget_ms;
    return deadline < server.deadline ? deadline : server.deadline;
}

static int64_t until(struct connection *c, unsigned event)
{
    int64_t ms = c->deadline - uos_time_ms();
    return ms > 0 ? uos_socket_wait(UOS_EVENT_FD, c->fd, event, (unsigned)(ms > 1000 ? 1000 : ms)) : UOS_ETIMEDOUT;
}
static int64_t raw_read(void *context, void *out, size_t bytes)
{
    struct connection *c = context;
    if (bytes > 512) { bytes = 512; }
    while (uos_time_ms() < c->deadline) {
        int64_t n = uos_nfd_read(c->fd, out, bytes);
        if (n != UOS_EAGAIN) { return n; }
        int64_t ready = until(c, UOS_EVENT_READ);
        if (ready < 0) { return ready; }
        if (ready & UOS_EVENT_ERROR) { return UOS_ECONNRESET; }
    }
    return UOS_ETIMEDOUT;
}
static bool raw_write(void *context, const void *data, size_t bytes)
{
    struct connection *c = context;
    const uint8_t *p = data;
    while (bytes && uos_time_ms() < c->deadline) {
        int64_t n = uos_nfd_write(c->fd, p, bytes > 512 ? 512 : bytes);
        if (n == UOS_EAGAIN) {
            int64_t ready = until(c, UOS_EVENT_WRITE);
            if (ready < 0 || (ready & (UOS_EVENT_HANGUP | UOS_EVENT_ERROR | UOS_EVENT_WRITE_CLOSED))) { return false; }
        } else if (n <= 0) {
            return false;
        } else {
            p += n;
            bytes -= (size_t)n;
        }
    }
    return !bytes;
}
static bool exact(void *context, void *out, size_t bytes)
{
    uint8_t *p = out;
    while (bytes) {
        int64_t n = raw_read(context, p, bytes);
        if (n <= 0) { return false; }
        p += n;
        bytes -= (size_t)n;
    }
    return true;
}
static bool entropy(void *context, void *out, size_t bytes)
{
    (void)context;
    return bytes <= UOS_RANDOM_MAX && !uos_random(out, bytes);
}
static int64_t read_stream(void *context, void *out, size_t bytes)
{
    struct connection *c = context;
    return c->tls ? tls13_read(c->tls, out, bytes) : raw_read(c, out, bytes);
}
static bool write_stream(void *context, const void *out, size_t bytes)
{
    struct connection *c = context;
    return c->tls ? tls13_write(c->tls, out, bytes) : raw_write(c, out, bytes);
}
static bool header(struct http1_io *io, const char *status, const char *type, size_t bytes, bool close)
{
    char line[244];
    int n = snprintf(
        line, sizeof(line),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\n"
        "X-Content-Type-Options: nosniff\r\nConnection: %s\r\n\r\n",
        status, type, (unsigned long long)bytes, close ? "close" : "keep-alive");
    return n > 0 && (size_t)n < sizeof(line) && io->write(io->context, line, (size_t)n);
}
static const char *mime(const char *path)
{
    const char *extension = strrchr(path, '.');
    if (!extension) { return "application/octet-stream"; }
    if (!strcmp(extension, ".html")) { return "text/html; charset=utf-8"; }
    if (!strcmp(extension, ".txt")) { return "text/plain; charset=utf-8"; }
    if (!strcmp(extension, ".css")) { return "text/css; charset=utf-8"; }
    if (!strcmp(extension, ".png")) { return "image/png"; }
    return "application/octet-stream";
}
/* GET /attest/NONCE: the device's signed attestation document (task 595).
 * NONCE is 64 lowercase hex digits; request paths carry no query strings. */
static bool attest_page(struct http1_io *io, const char *query, bool close)
{
    static char document[24576];
    unsigned char nonce[32];
    bool good = strlen(query) == 64;
    for (unsigned i = 0; good && i < 32; ++i) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2 && good; ++j) {
            char c = query[2 * i + j];
            good = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            value = value * 16 + (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        nonce[i] = (unsigned char)value;
    }
    size_t bytes = good ? attest_document(nonce, document, sizeof(document)) : 0;
    if (!bytes) { return header(io, good ? "503 Service Unavailable" : "400 Bad Request", "text/plain", 0, close); }
    return header(io, "200 OK", "text/plain; charset=utf-8", bytes, close) && io->write(io->context, document, bytes);
}

static bool static_file(struct http1_io *io, const char *path, bool close)
{
    if (!strcmp(path, "/")) { path = "/index.html"; }
    int64_t file = uos_call(
        UOS_SYS_VFS_CONTROL, UOS_VFS_OPEN_BENEATH, (uintptr_t)path, strlen(path), server.data_root, UOS_VFS_PUBLIC_PATH,
        0);
    struct uos_file_info info;
    bool present = file >= 0 && !uos_fstat((uint64_t)file, &info) && info.bytes <= HTTP1_BODY_MAX;
    bool ok = header(io, present ? "200 OK" : "404 Not Found", mime(path), present ? (size_t)info.bytes : 0, close);
    struct connection *connection = io->context;
    if (ok && present && !connection->tls) {
        struct uos_ioring ring;
        ok = uos_ioring_setup(&ring) == UOS_IORING_ENTRIES;
        uint64_t offset = 0;
        while (ok && offset < info.bytes) {
            ring.submission[ring.sq_tail++ % UOS_IORING_ENTRIES] = (struct uos_io_submission){
                .operation = UOS_IO_SENDFILE,
                .handle = connection->fd,
                .file = (uint64_t)file,
                .offset = offset,
                .bytes = (uint32_t)(info.bytes - offset)};
            int64_t remaining = connection->deadline - uos_time_ms();
            if (remaining <= 0 || uos_ioring_wait(&ring, 1, (unsigned)remaining) != 1) {
                ok = false;
                break;
            }
            int64_t count = ring.completion[ring.cq_head++ % UOS_IORING_ENTRIES].result;
            if (count <= 0) {
                ok = false;
            } else {
                offset += (uint64_t)count;
            }
        }
    } else if (ok && present) {
        enum { BATCH = 4 };
        uint8_t buffer[BATCH][512];
        struct uos_ioring ring;
        ok = uos_ioring_setup(&ring) == UOS_IORING_ENTRIES;
        for (uint64_t offset = 0; ok && offset < info.bytes;) {
            unsigned count = 0;
            while (count < BATCH && offset < info.bytes) {
                uint32_t bytes = info.bytes - offset < 512 ? (uint32_t)(info.bytes - offset) : 512;
                ring.submission[ring.sq_tail++ % UOS_IORING_ENTRIES] = (struct uos_io_submission){
                    .operation = UOS_IO_PREAD,
                    .handle = (uint64_t)file,
                    .offset = offset,
                    .address = (uintptr_t)buffer[count],
                    .tag = bytes,
                    .bytes = bytes};
                offset += bytes;
                ++count;
            }
            int64_t remaining = connection->deadline - uos_time_ms();
            ok = remaining > 0 && uos_ioring_wait(&ring, count, (unsigned)remaining) == count;
            for (unsigned i = 0; ok && i < count; ++i) {
                struct uos_io_completion done = ring.completion[ring.cq_head++ % UOS_IORING_ENTRIES];
                ok = done.result == (int64_t)done.tag && io->write(io->context, buffer[i], (size_t)done.tag);
            }
        }
    }
    if (file >= 0) { (void)uos_close((uint64_t)file); }
    return ok;
}
static int cgi_exec(int pipe_write)
{
    if (uos_nfd_dup2((unsigned)pipe_write, 1, 0) < 0) { return 125; }
    for (unsigned fd = 0; fd < UOS_NUMBERED_FD_MAX; ++fd) {
        if (fd != 1) { (void)uos_nfd_close(fd); }
    }
    const struct uos_cgroup_limits limits = {.pages = 192, .quota_us = 8000, .period_us = 40000};
    struct app_args args = {0};
    if (!dev_args_add(&args, server.cgi) || uos_cgroup_create(&limits) || uos_policy_restrict(0)) { return 125; }
    struct uos_syscall_filter filter;
    memset(&filter, (uint8_t)-UOS_EACCES, sizeof(filter));
    filter.rule[UOS_SYS_EXIT] = filter.rule[UOS_SYS_WRITE] = filter.rule[UOS_SYS_ARGC] = 0;
    filter.rule[UOS_SYS_ARG] = filter.rule[UOS_SYS_EXEC] = filter.rule[UOS_SYS_TIME_MS] = 0;
    if (!uos_filter_restrict(&filter)) { (void)uos_exec(&args); }
    return 125;
}
static bool cgi(struct http1_io *io, bool close)
{
    int pipe[2];
    if (uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_PIPE, (uintptr_t)pipe, 0, 0)) {
        return header(io, "503 Service Unavailable", "text/plain", 0, close);
    }
    int64_t child = uos_fork();
    if (!child) {
        (void)uos_call2(UOS_SYS_EXIT, (uint64_t)cgi_exec(pipe[1]), 0);
        for (;;) {}
    }
    (void)uos_nfd_close((unsigned)pipe[1]);
    char body[4096];
    size_t used = 0;
    bool ok = child > 0;
    int64_t deadline = request_deadline(1500);
    struct connection *connection = io->context;
    if (connection->deadline < deadline) { deadline = connection->deadline; }
    while (ok) {
        if (used == sizeof(body) || uos_time_ms() >= deadline) {
            ok = false;
            break;
        }
        size_t cap = sizeof(body) - used;
        int64_t n = uos_nfd_read((unsigned)pipe[0], body + used, cap > 512 ? 512 : cap);
        if (!n) { break; }
        if (n > 0) {
            used += (size_t)n;
        } else {
            int64_t remaining = deadline - uos_time_ms();
            if (n != UOS_EAGAIN || remaining <= 0 ||
                uos_socket_wait(UOS_EVENT_FD, (unsigned)pipe[0], UOS_EVENT_READ, (unsigned)remaining) <= 0) {
                ok = false;
            }
        }
    }
    (void)uos_nfd_close((unsigned)pipe[0]);
    if (child > 0) {
        int64_t wait = deadline - uos_time_ms();
        if (ok &&
            (wait <= 0 || uos_socket_wait(UOS_EVENT_CHILD, (uint64_t)child, UOS_EVENT_READ, (unsigned)wait) <= 0)) {
            ok = false;
        }
        if (!ok) { (void)uos_child_cancel((uint64_t)child); }
        ok = uos_wait((uint64_t)child) == 0 && ok;
    }
    return header(io, ok ? "200 OK" : "502 Bad Gateway", "text/plain; charset=utf-8", ok ? used : 0, close) &&
        (!ok || !used || io->write(io->context, body, used));
}
static void serve(unsigned fd)
{
    struct connection c = {.fd = fd, .deadline = request_deadline(4000)};
    struct tls13_channel channel;
    if (server.secure) {
        const struct tls13_io transport = {&c, exact, raw_write, entropy};
        struct uos_utc_time now;
        if (server.credentials.identity.clients) {
            if (uos_utc_time(&now)) { return; }
            clients.now = now.unix_seconds;
        }
        if (tls13_accept_http(&channel, &transport, &server.credentials.identity) != TLS13_CLIENT_OK) { return; }
        c.tls = &channel;
    }
    struct http1_io io = {.context = &c, .read = read_stream, .write = write_stream};
    for (unsigned i = 0; i < 8 && uos_time_ms() < server.deadline; ++i) {
        c.deadline = request_deadline(3000);
        struct http1_message request;
        if (http1_headers(&io, &request, true) != 1) { break; }
        bool close = request.close || i == 7;
        if (request.websocket) {
            if (!strcmp(request.path, "/ws") && websocket_upgrade(&io, &request) &&
                websocket_send(&io, 1, "OurOS", 5)) {
                for (unsigned frames = 0; frames < 16 && websocket_control(&io) > 0; ++frames) {}
            } else if (strcmp(request.path, "/ws")) {
                (void)header(&io, "404 Not Found", "text/plain", 0, true);
            }
            break;
        }
        bool ok = !strncmp(request.path, "/attest/", 8)      ? attest_page(&io, request.path + 8, close)
            : !strcmp(request.path, "/cgi") && server.cgi[0] ? cgi(&io, close)
                                                             : static_file(&io, request.path, close);
        if (!ok || close) { break; }
    }
    if (c.tls) { (void)tls13_close(c.tls); }
}
static int worker(unsigned listener)
{
    while (uos_time_ms() < server.deadline) {
        int64_t ready = uos_socket_wait(UOS_EVENT_FD, listener, UOS_EVENT_READ, 300);
        if (ready < 0 || (ready & (UOS_EVENT_HANGUP | UOS_EVENT_ERROR))) { break; }
        if (!(ready & UOS_EVENT_READ)) { continue; }
        int64_t accepted = uos_nfd_tcp_accept(listener);
        if (accepted < 0) { continue; }
        serve((unsigned)accepted);
        (void)uos_nfd_tcp_shutdown_write((unsigned)accepted);
        int64_t remaining = request_deadline(500) - uos_time_ms();
        if (remaining > 0) {
            (void)uos_socket_wait(UOS_EVENT_FD, (unsigned)accepted, UOS_EVENT_FIN_ACK, (unsigned)remaining);
        }
        (void)uos_nfd_close((unsigned)accepted);
    }
    (void)uos_nfd_close(listener);
    return 0;
}
int app_main(void)
{
    char mode[12], port[12], duration[12], root[12], identity[DEV_PATH] = {0};
    unsigned argc = uos_argc(), number, seconds, connections = 0, receive_bytes = 0;
    bool parsed = argc >= 5 && uos_arg(1, mode, sizeof(mode)) > 0 &&
        (!strcmp(mode, "http") || !strcmp(mode, "https")) && uos_arg(2, port, sizeof(port)) > 0 &&
        text_count(port, 65535, &number) && number >= 1024 && uos_arg(3, root, sizeof(root)) > 0 &&
        (!strcmp(root, "/boot") || !strcmp(root, "/data")) && uos_arg(4, duration, sizeof(duration)) > 0 &&
        text_count(duration, 240, &seconds) && seconds;
    if (!parsed) { goto usage; }
    server.secure = !strcmp(mode, "https");
    server.data_root = !strcmp(root, "/data");
    unsigned expected = server.secure ? 6 : 5;
    if (argc != expected && argc != expected + 1) { goto usage; }
    if (argc == expected + 1) {
        if (uos_arg(expected, server.cgi, sizeof(server.cgi)) <= 0) { goto usage; }
        if (!strncmp(server.cgi, "limits=", 7)) {
            char *split = strchr(server.cgi + 7, ':');
            if (!split) { goto usage; }
            *split = 0;
            if (!text_count(server.cgi + 7, 3, &connections) || !connections ||
                !text_count(split + 1, 393216, &receive_bytes) || !receive_bytes) {
                goto usage;
            }
            server.cgi[0] = 0;
        } else if (strncmp(server.cgi, "/boot/", 6) || !server.cgi[6] || strchr(server.cgi + 6, '/')) {
            goto usage;
        }
    }
    if (server.secure) {
        bool identity_ok = uos_arg(5, identity, sizeof(identity)) > 0;
        char *separator = identity_ok ? strchr(identity, ':') : NULL;
        if (separator && separator[1] == '@') {
            *separator = 0;
            identity_ok = tls_net_identity_load(&server.credentials, identity, separator + 1);
        } else {
            const char *prefix = !strncmp(identity, "/data/.tls/", 11) ? "/data/.tls/"
                : server.data_root                                     ? "/boot/"
                                                                       : "/data/";
            size_t length = strlen(prefix);
            identity_ok = identity_ok && !strncmp(identity, prefix, length) && identity[length] &&
                !strchr(identity + length, '/') && tls_net_identity_bundle(&server.credentials, identity);
        }
        if (!identity_ok) {
            uos_puts("uhttpd: invalid TLS identity or key within document root\n");
            return 1;
        }
        char ca_path[APP_ENV_VALUE_BYTES];
        size_t ca_bytes;
        int64_t found = uos_getenv("UHTTPD_CLIENTS", ca_path, sizeof(ca_path));
        if (found < 0 && found != UOS_ENOENT) {
            uos_puts("uhttpd: cannot read UHTTPD_CLIENTS\n");
            return 1;
        }
        if (found > 0 && ca_path[0]) {
            if (!tls_file(ca_path, client_ca, sizeof(client_ca), &ca_bytes)) {
                uos_puts("uhttpd: cannot read UHTTPD_CLIENTS\n");
                return 1;
            }
            client_anchor = (struct tls13_certificate){client_ca, ca_bytes};
            clients = (struct tls13_roots){.anchors = &client_anchor, .count = 1};
            server.credentials.identity.clients = &clients;
            uos_puts("uhttpd: client certificates required\n");
        }
    }
    int64_t listener = uos_nfd_tcp_listen_config(number, connections, receive_bytes);
    if (listener < 0) {
        uos_puts("uhttpd: cannot listen\n");
        return 1;
    }
    server.deadline = uos_time_ms() + seconds * 1000;
    int64_t pid = uos_fork();
    if (pid == UOS_EACCES) {
        printf("uhttpd: %s port=%u workers=1\n", mode, number);
        int rc = worker((unsigned)listener);
        crypto_wipe(server.credentials.key, sizeof(server.credentials.key));
        return rc;
    }
    if (pid < 0) {
        (void)uos_nfd_close((unsigned)listener);
        return 1;
    }
    if (pid > 0) { printf("uhttpd: %s port=%u workers=2\n", mode, number); }
    int rc = worker((unsigned)listener);
    if (pid > 0 && uos_wait((uint64_t)pid)) { rc = 1; }
    crypto_wipe(server.credentials.key, sizeof(server.credentials.key));
    return rc;
usage:
    uos_puts(
        "Usage: uhttpd http PORT /boot|/data SECONDS [CGI-ELF|limits=CONNECTIONS:BYTES]\n"
        "       uhttpd https PORT /boot|/data SECONDS IDENTITY|CERT:@KEY [CGI-ELF|limits=CONNECTIONS:BYTES]\n");
    return 2;
}
