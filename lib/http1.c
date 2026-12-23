#include "http1.h"
#include <string.h>

static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static unsigned char lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 32) : c; }
static bool same(const char *a, const char *b)
{
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return !*a && !*b;
}
static bool token(const char *s, const char *wanted)
{
    size_t n = length(wanted);
    while (*s) {
        while (*s == ' ' || *s == '\t') { ++s; }
        const char *end = s;
        while (*end && *end != ',') { ++end; }
        const char *trim = end;
        while (trim > s && (trim[-1] == ' ' || trim[-1] == '\t')) { --trim; }
        if ((size_t)(trim - s) == n) {
            size_t i = 0;
            while (i < n && lower((unsigned char)s[i]) == lower((unsigned char)wanted[i])) { ++i; }
            if (i == n) { return true; }
        }
        s = *end ? end + 1 : end;
    }
    return false;
}
static bool starts(const char *a, const char *b)
{
    while (*b) {
        if (*a++ != *b++) { return false; }
    }
    return true;
}
static int fill(struct http1_io *io)
{
    if (io->first < io->last) { return 1; }
    int64_t n = io->read(io->context, io->buffer, sizeof(io->buffer));
    if (n <= 0) { return n < 0 ? -1 : 0; }
    if ((uint64_t)n > sizeof(io->buffer)) { return -1; }
    io->first = 0;
    io->last = (size_t)n;
    return 1;
}
static int next(struct http1_io *io)
{
    int ready = fill(io);
    return ready > 0 ? io->buffer[io->first++] : ready - 1;
}
static int line(struct http1_io *io, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        int c = next(io);
        if (c == '\r' && next(io) == '\n') {
            out[n] = 0;
            return (int)n;
        }
        if (c < 0) { return c == -1 && !n ? -2 : -1; }
        if ((c < 32 && c != '\t') || c >= 127 || n + 1 >= cap) { return -1; }
        out[n++] = (char)c;
    }
}
static bool valid_path(const char *path)
{
    if (*path != '/' || length(path) >= HTTP1_PATH_MAX) { return false; }
    for (const char *p = path; *p; ++p) {
        char c = *p;
        if (!(c == '/' || c == '.' || c == '_' || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return true;
}
static bool valid_target(const char *path)
{
    if (*path != '/' || length(path) >= HTTP1_PATH_MAX) { return false; }
    for (; *path; ++path) {
        unsigned char c = (unsigned char)*path;
        if (c <= 32 || c >= 127 || c == '\\' || c == '#') { return false; }
    }
    return true;
}
static bool digits(const char *s, unsigned radix, size_t *value)
{
    if (!*s) { return false; }
    size_t n = 0;
    for (; *s; ++s) {
        unsigned char c = lower((unsigned char)*s);
        unsigned digit = c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : (unsigned)(c - '0');
        if (digit >= radix || n > (HTTP1_BODY_MAX - digit) / radix) { return false; }
        n = n * radix + digit;
    }
    *value = n;
    return true;
}
static bool split_header(char *line, char **value)
{
    char *p = line;
    for (; *p && *p != ':'; ++p) {
        unsigned char c = lower((unsigned char)*p);
        if (c != '-' && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) { return false; }
    }
    if (p == line || !*p) { return false; }
    *p++ = 0;
    while (*p == ' ' || *p == '\t') { ++p; }
    *value = p;
    char *end = p + length(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) { *--end = 0; }
    return true;
}
static bool valid_host(const char *s)
{
    if (!*s || length(s) > 253) { return false; }
    for (; *s; ++s) {
        unsigned char c = lower((unsigned char)*s);
        if (c != '.' && c != '-' && c != ':' && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) { return false; }
    }
    return true;
}
bool http1_strong_etag(const char *s)
{
    size_t n = length(s);
    if (n < 2 || n >= 128 || s[0] != '"' || s[n - 1] != '"') { return false; }
    for (size_t i = 1; i + 1 < n; ++i) {
        if ((unsigned char)s[i] < 33 || (unsigned char)s[i] >= 127 || s[i] == '"') { return false; }
    }
    return true;
}
bool http1_resume_reply(const struct http1_message *reply, size_t offset, size_t total, const char *etag)
{
    return offset && offset < total && reply->status == 206 && reply->has_range && reply->has_length &&
        !reply->chunked && !reply->content_encoded && reply->range_first == offset && reply->range_total == total &&
        reply->range_last == total - 1 && reply->length == total - offset && http1_strong_etag(etag) &&
        length(reply->etag) == length(etag) && starts(reply->etag, etag);
}

static bool content_range(char *value, struct http1_message *out)
{
    if (!starts(value, "bytes ")) { return false; }
    char *first = value + 6, *last = first, *total;
    while (*last && *last != '-') { ++last; }
    if (!*last) { return false; }
    *last++ = 0;
    total = last;
    while (*total && *total != '/') { ++total; }
    if (!*total) { return false; }
    *total++ = 0;
    return digits(first, 10, &out->range_first) && digits(last, 10, &out->range_last) &&
        digits(total, 10, &out->range_total) && out->range_first <= out->range_last &&
        out->range_last < out->range_total;
}
int http1_headers(struct http1_io *io, struct http1_message *out, bool request)
{
    char text[512];
    *out = (struct http1_message){0};
    int n = line(io, text, sizeof(text));
    if (n < 0) { return n == -2 ? 0 : -1; }
    if (request) {
        if (!starts(text, "GET ")) { return -1; }
        char *path = text + 4, *end = path;
        while (*end && *end != ' ') { ++end; }
        if (!*end || !starts(end + 1, "HTTP/1.1") || end[9]) { return -1; }
        *end = 0;
        if (!valid_path(path)) { return -1; }
        for (size_t i = 0; i <= (size_t)(end - path); ++i) { out->path[i] = path[i]; }
    } else {
        if (n < 13 || !starts(text, "HTTP/1.") || (text[7] != '0' && text[7] != '1') || text[8] != ' ' ||
            text[12] != ' ') {
            return -1;
        }
        out->close = text[7] == '0';
        for (unsigned i = 9; i < 12; ++i) {
            if (text[i] < '0' || text[i] > '9') { return -1; }
            out->status = 10 * out->status + (unsigned)(text[i] - '0');
        }
    }
    bool connection = false, upgrade = false, version = false, wants_upgrade = false, content_type = false, age = false;
    char host[256] = {0}, origin[264] = {0};
    for (unsigned i = 0; i < 32; ++i) {
        n = line(io, text, sizeof(text));
        if (n < 0) { return -1; }
        if (!n) {
            if (out->chunked && out->has_length) { return -1; }
            if (!request && out->status == 101) {
                if (!upgrade || !wants_upgrade || out->close || !out->websocket_key[0] || out->has_length ||
                    out->chunked) {
                    return -1;
                }
                out->websocket = true;
                return 1;
            }
            if (request ? !host[0] || out->chunked || out->length : !out->chunked && !out->has_length) { return -1; }
            if (request && (out->websocket_key[0] || wants_upgrade || upgrade || version)) {
                if (!out->websocket_key[0] || !wants_upgrade || !upgrade || !version || out->close) { return -1; }
                const char *authority = starts(origin, "http://") ? origin + 7
                    : starts(origin, "https://")                  ? origin + 8
                                                                  : "";
                if (origin[0] && !same(authority, host)) { return -1; }
                out->websocket = true;
            }
            return 1;
        }
        char *value;
        if (!split_header(text, &value)) { return -1; }
        if (same(text, "Content-Length")) {
            if (out->has_length || !digits(value, 10, &out->length)) { return -1; }
            out->has_length = true;
        } else if (same(text, "Transfer-Encoding")) {
            if (out->chunked || !same(value, "chunked")) { return -1; }
            out->chunked = true;
        } else if (same(text, "Connection")) {
            if (connection || !*value) { return -1; }
            connection = true;
            out->close |= token(value, "close");
            wants_upgrade = token(value, "upgrade");
        } else if (same(text, "Host")) {
            if (host[0] || !valid_host(value)) { return -1; }
            for (size_t j = 0; value[j]; ++j) { host[j] = value[j]; }
        } else if (same(text, "Content-Type")) {
            if (content_type) { return -1; }
            content_type = true;
            out->dns_message = same(value, "application/dns-message");
        } else if (!request && same(text, "Location")) {
            if (out->location[0] || !*value || length(value) >= sizeof(out->location)) { return -1; }
            memcpy(out->location, value, length(value) + 1);
        } else if (!request && same(text, "Content-Encoding")) {
            out->content_encoded = true;
        } else if (!request && same(text, "ETag")) {
            if (out->etag[0] || !*value || length(value) >= sizeof(out->etag)) { return -1; }
            memcpy(out->etag, value, length(value) + 1);
        } else if (!request && same(text, "Content-Range")) {
            if (out->has_range || !content_range(value, out)) { return -1; }
            out->has_range = true;
        } else if (!request && same(text, "Age")) {
            if (age || !*value) { return -1; }
            age = true;
            for (; *value; ++value) {
                if (*value < '0' || *value > '9') { return -1; }
                unsigned digit = (unsigned)(*value - '0');
                out->age = out->age > (UINT32_MAX - digit) / 10 ? UINT32_MAX : out->age * 10 + digit;
            }
        } else if ((request || out->status == 101) && same(text, "Upgrade")) {
            if (upgrade || !same(value, "websocket")) { return -1; }
            upgrade = true;
        } else if (request && same(text, "Sec-WebSocket-Version")) {
            if (version || !same(value, "13")) { return -1; }
            version = true;
        } else if (request && same(text, "Sec-WebSocket-Key")) {
            if (out->websocket_key[0] || length(value) != 24) { return -1; }
            for (unsigned j = 0; j < 24; ++j) { out->websocket_key[j] = value[j]; }
        } else if (!request && out->status == 101 && same(text, "Sec-WebSocket-Accept")) {
            if (out->websocket_key[0] || length(value) != 28) { return -1; }
            for (unsigned j = 0; j < 28; ++j) { out->websocket_key[j] = value[j]; }
        } else if (request && same(text, "Origin")) {
            if (origin[0] || !*value || length(value) >= sizeof(origin)) { return -1; }
            for (size_t j = 0; value[j]; ++j) { origin[j] = value[j]; }
        }
    }
    return -1;
}

static bool stream_body(struct http1_io *io, size_t bytes, bool (*write)(void *, const void *, size_t), void *context)
{
    while (bytes) {
        if (fill(io) <= 0) { return false; }
        size_t count = io->last - io->first;
        if (count > bytes) { count = bytes; }
        if (!write(context, io->buffer + io->first, count)) { return false; }
        bytes -= count;
        io->first += count;
    }
    return true;
}

bool http1_body(
    struct http1_io *io, const struct http1_message *msg, bool (*emit)(void *, const void *, size_t), void *context)
{
    if (!msg->chunked) { return msg->has_length && stream_body(io, msg->length, emit, context); }
    size_t total = 0;
    for (unsigned chunks = 0; chunks < 8192; ++chunks) {
        char text[128];
        size_t bytes;
        if (line(io, text, sizeof(text)) <= 0 || !digits(text, 16, &bytes) || bytes > HTTP1_BODY_MAX - total) {
            return false;
        }
        if (!bytes) {
            for (unsigned i = 0; i < 16; ++i) {
                char *value;
                int n = line(io, text, sizeof(text));
                if (!n) { return true; }
                if (n < 0 || !split_header(text, &value) || same(text, "Content-Length") ||
                    same(text, "Transfer-Encoding") || same(text, "Connection") || same(text, "Host")) {
                    return false;
                }
            }
            return false;
        }
        if (!stream_body(io, bytes, emit, context) || next(io) != '\r' || next(io) != '\n') { return false; }
        total += bytes;
    }
    return false;
}
static bool write_text(struct http1_io *io, const char *text) { return io->write(io->context, text, length(text)); }
bool http1_read_exact(struct http1_io *io, void *buffer, size_t bytes)
{
    unsigned char *p = buffer;
    while (bytes--) {
        int c = next(io);
        if (c < 0) { return false; }
        *p++ = (unsigned char)c;
    }
    return true;
}
bool http1_chunk(struct http1_io *io, const void *data, size_t bytes)
{
    if (!bytes) { return write_text(io, "0\r\n\r\n"); }
    char hex[2 * sizeof(size_t) + 2];
    size_t pos = sizeof(hex) - 2, n = bytes;
    hex[pos] = '\r';
    hex[pos + 1] = '\n';
    do {
        hex[--pos] = "0123456789abcdef"[n & 15];
        n >>= 4;
    } while (n);
    return io->write(io->context, hex + pos, sizeof(hex) - pos) && io->write(io->context, data, bytes) &&
        write_text(io, "\r\n");
}
bool http1_websocket_request(struct http1_io *io, const char *host, const char *path, const char *key)
{
    if (!valid_host(host) || !valid_path(path) || length(key) != 24) { return false; }
    for (const char *p = key; *p; ++p) {
        if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127) { return false; }
    }
    return write_text(io, "GET ") && write_text(io, path) && write_text(io, " HTTP/1.1\r\nHost: ") &&
        write_text(io, host) &&
        write_text(
               io,
               "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ") &&
        write_text(io, key) && write_text(io, "\r\n\r\n");
}

bool http1_get(struct http1_io *io, const char *host, const char *path, bool close)
{
    return valid_host(host) && valid_target(path) && write_text(io, "GET ") && write_text(io, path) &&
        write_text(io, " HTTP/1.1\r\nHost: ") && write_text(io, host) &&
        write_text(io, close ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");
}
bool http1_get_range(struct http1_io *io, const char *host, const char *path, size_t offset, const char *etag)
{
    if (!offset) { return http1_get(io, host, path, true); }
    if (!valid_host(host) || !valid_target(path) || !http1_strong_etag(etag) || offset > HTTP1_BODY_MAX) {
        return false;
    }
    char decimal[16];
    size_t at = sizeof(decimal);
    decimal[--at] = 0;
    do {
        decimal[--at] = (char)('0' + offset % 10);
        offset /= 10;
    } while (offset);
    return write_text(io, "GET ") && write_text(io, path) && write_text(io, " HTTP/1.1\r\nHost: ") &&
        write_text(io, host) && write_text(io, "\r\nRange: bytes=") && write_text(io, decimal + at) &&
        write_text(io, "-\r\nIf-Range: ") && write_text(io, etag) && write_text(io, "\r\nConnection: close\r\n\r\n");
}

bool http1_redirect(
    const struct http1_message *msg, const char *host, unsigned port, char next_host[254], unsigned *next_port,
    char target[HTTP1_PATH_MAX])
{
    switch (msg->status) {
        case 301:
        case 302:
        case 303:
        case 307:
        case 308: break;
        default: return false;
    }
    const char *path = msg->location;
    if (starts(path, "https://")) {
        const char *authority = path + 8;
        path = authority;
        while (*path && *path != '/' && *path != ':') { ++path; }
        size_t bytes = (size_t)(path - authority);
        if (!bytes || bytes > 253) { return false; }
        memcpy(next_host, authority, bytes);
        next_host[bytes] = 0;
        if (!valid_host(next_host)) { return false; }
        port = 443;
        if (*path == ':') {
            size_t parsed = 0;
            const char *start = ++path;
            while (*path >= '0' && *path <= '9') {
                parsed = parsed * 10 + (unsigned)(*path++ - '0');
                if (parsed > 65535) { return false; }
            }
            if (!parsed || start == path) { return false; }
            port = (unsigned)parsed;
        }
        if (!*path) { path = "/"; }
    } else {
        if (*path != '/' || path[1] == '/') { return false; }
        memcpy(next_host, host, length(host) + 1);
    }
    if (!valid_target(path) || path[1] == '/') { return false; }
    memcpy(target, path, length(path) + 1);
    *next_port = port;
    return true;
}
bool http1_dns_post(struct http1_io *io, const char *host, const char *path, const void *data, size_t bytes, bool close)
{
    if (!valid_host(host) || !valid_path(path) || !data || !bytes || bytes > 65535) { return false; }
    char size[6];
    size_t pos = sizeof(size) - 1;
    size[pos] = 0;
    for (size_t n = bytes; n; n /= 10) { size[--pos] = (char)('0' + n % 10); }
    return write_text(io, "POST ") && write_text(io, path) && write_text(io, " HTTP/1.1\r\nHost: ") &&
        write_text(io, host) &&
        write_text(
               io,
               "\r\nContent-Type: application/dns-message\r\n"
               "Accept: application/dns-message\r\nContent-Length: ") &&
        write_text(io, size + pos) &&
        write_text(io, close ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n") &&
        io->write(io->context, data, bytes);
}
