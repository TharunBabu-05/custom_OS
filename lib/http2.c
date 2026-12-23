#include "http2.h"
#include <string.h>

enum { DATA, HEADERS, PRIORITY, RST, SETTINGS, PUSH, PING, GOAWAY, WINDOW, CONTINUATION };
enum { END_STREAM = 1, END_HEADERS = 4, PADDED = 8, HAS_PRIORITY = 32 };
struct stream {
    size_t bytes, length;
    bool headers, closed, has_length;
};
static const int16_t huffman[][2] = {
#include "hpack_codes.inc"
};

static unsigned read32(const uint8_t *p)
{ return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3]; }

static void write32(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static bool frame(struct http1_io *io, unsigned type, unsigned flags, unsigned id, const void *p, size_t n)
{
    uint8_t h[9] = {0, (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)type, (uint8_t)flags};
    write32(h + 5, id);
    return io->write(io->context, h, sizeof(h)) && (!n || io->write(io->context, p, n));
}

static bool update(struct http1_io *io, unsigned id, unsigned credit)
{
    uint8_t p[4];
    write32(p, credit);
    return frame(io, WINDOW, 0, id, p, sizeof(p));
}

static bool integer(const uint8_t **p, const uint8_t *end, unsigned bits, unsigned *value)
{
    if (*p == end) { return false; }
    unsigned mask = (1u << bits) - 1;
    *value = *(*p)++ & mask;
    if (*value < mask) { return true; }
    for (unsigned shift = 0; shift <= 21 && *p < end; shift += 7) {
        unsigned b = *(*p)++;
        *value += (b & 127) << shift;
        if (!(b & 128)) { return true; }
    }
    return false;
}

static bool string(const uint8_t **p, const uint8_t *end, uint8_t *value, unsigned cap, unsigned *length)
{
    if (*p == end) { return false; }
    bool encoded = (**p & 128) != 0;
    unsigned bytes;
    if (!integer(p, end, 7, &bytes) || bytes > (size_t)(end - *p)) { return false; }
    const uint8_t *input = *p;
    *p += bytes;
    *length = 0;
    if (!encoded) {
        if (bytes > cap) { return false; }
        memcpy(value, input, bytes);
        *length = bytes;
        return true;
    }
    int node = 0;
    unsigned tail = 0, bits = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        for (unsigned shift = 8; shift; --shift) {
            unsigned bit = (input[i] >> (shift - 1)) & 1;
            tail = (tail << 1) | bit;
            ++bits;
            node = huffman[node][bit];
            if (node >= 0) { continue; }
            if (node == -257 || *length == cap) { return false; }
            value[(*length)++] = (uint8_t)(-node - 1);
            node = 0;
            tail = 0;
            bits = 0;
        }
    }
    return bits <= 7 && tail == (1u << bits) - 1;
}

static size_t length(const char *text)
{
    size_t n = 0;
    while (text[n]) { ++n; }
    return n;
}

static bool named(const uint8_t *p, unsigned n, const char *name)
{
    if (n != length(name)) { return false; }
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] != (unsigned char)name[i]) { return false; }
    }
    return true;
}

static bool header_character(unsigned c)
{
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { return true; }
    for (const char *p = "!#$%&'*+-.^_`|~"; *p; ++p) {
        if (c == (unsigned char)*p) { return true; }
    }
    return false;
}

static bool response(const uint8_t *p, size_t n, struct stream *stream)
{
    const uint8_t *end = p + n;
    bool status = false, regular = false, fields = false;
    size_t budget = HTTP2_HEADERS;
    while (p < end) {
        unsigned lead = *p, index;
        if ((lead & 224) == 32) {
            if (fields || !integer(&p, end, 5, &index) || index) { return false; }
            continue;
        }
        fields = true;
        if (lead & 128) {
            if (!integer(&p, end, 7, &index) || index < 8 || index > 61) { return false; }
            if (budget < 64) { return false; }
            budget -= 64;
            if (index <= 14) {
                if (regular || status || index != 8) { return false; }
                status = true;
            } else {
                if (index == 28 || index == 57) { return false; }
                regular = true;
            }
            continue;
        }
        if (!integer(&p, end, (lead & 64) ? 6 : 4, &index) || index > 61) { return false; }
        uint8_t name[256], value[1024];
        unsigned name_len = 0, value_len;
        if (!index && (!string(&p, end, name, sizeof(name), &name_len) || !name_len)) { return false; }
        if (!string(&p, end, value, sizeof(value), &value_len)) { return false; }
        size_t cost = (index ? 32 : name_len) + value_len + 32;
        if (cost > budget) { return false; }
        budget -= cost;
        if ((index >= 8 && index <= 14) || (!index && named(name, name_len, ":status"))) {
            if (regular || status || !named(value, value_len, "200")) { return false; }
            status = true;
            continue;
        }
        if ((index && index < 8) ||
            (!index &&
             (name[0] == ':' || named(name, name_len, "connection") || named(name, name_len, "proxy-connection") ||
              named(name, name_len, "keep-alive") || named(name, name_len, "upgrade") ||
              named(name, name_len, "transfer-encoding") || named(name, name_len, "te"))) ||
            index == 57) {
            return false;
        }
        for (unsigned i = 0; i < name_len; ++i) {
            if (!header_character(name[i])) { return false; }
        }
        for (unsigned i = 0; i < value_len; ++i) {
            if ((value[i] < 32 && value[i] != 9) || value[i] == 127) { return false; }
        }
        if (index == 28 || (!index && named(name, name_len, "content-length"))) {
            size_t length = 0;
            if (!value_len || stream->has_length) { return false; }
            for (unsigned i = 0; i < value_len; ++i) {
                unsigned digit = (unsigned)value[i] - '0';
                if (digit > 9 || length > (HTTP1_BODY_MAX - digit) / 10) { return false; }
                length = length * 10 + digit;
            }
            stream->has_length = true;
            stream->length = length;
        }
        regular = true;
    }
    return status;
}

static size_t literal(uint8_t *p, unsigned name, const char *value)
{
    size_t n = length(value), at = 0;
    p[at++] = (uint8_t)name;
    p[at++] = (uint8_t)(n < 127 ? n : 127);
    if (n >= 127) { p[at++] = (uint8_t)(n - 127); }
    memcpy(p + at, value, n);
    return at + n;
}

static bool request(struct http1_io *io, unsigned id, const char *authority, const char *path)
{
    uint8_t p[512] = {0x82, 0x87};
    size_t a = length(authority), n = length(path), used = 2;
    if (!a || a > 254 || n >= HTTP1_PATH_MAX || path[0] != '/') { return false; }
    for (size_t i = 0; i < a; ++i) {
        if ((unsigned char)authority[i] <= 32) { return false; }
    }
    for (size_t i = 0; i < n; ++i) {
        if ((unsigned char)path[i] <= 32) { return false; }
    }
    used += literal(p + used, 1, authority);
    used += literal(p + used, 4, path);
    return frame(io, HEADERS, END_HEADERS | END_STREAM, id, p, used);
}

bool http2_get_pair(
    struct http1_io *io, struct http2_workspace *w, const char *authority, const char *const paths[2],
    bool (*output)(void *, unsigned, const void *, size_t), void *context)
{
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    const uint8_t settings[] = {0, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 6, 0, 0, 16, 0};
    struct stream streams[2] = {0};
    unsigned remaining = 2, pending = 0, frames = 0;
    size_t header_bytes = 0;
    bool end_headers_stream = false;
    if (!io->write(io->context, preface, sizeof(preface) - 1) ||
        !frame(io, SETTINGS, 0, 0, settings, sizeof(settings))) {
        return false;
    }
    while (remaining && ++frames <= 65536) {
        uint8_t h[9], *p = w->frame;
        if (!http1_read_exact(io, h, sizeof(h))) { return false; }
        size_t n = (unsigned)h[0] << 16 | (unsigned)h[1] << 8 | h[2];
        unsigned type = h[3], flags = h[4], id = read32(h + 5) & 0x7fffffffu;
        if (n > sizeof(w->frame) || (pending && (type != CONTINUATION || id != pending)) ||
            (frames == 1 && (type != SETTINGS || (flags & 1))) || !http1_read_exact(io, p, n)) {
            return false;
        }
        if (type == SETTINGS) {
            if (id || ((flags & 1) ? n != 0 : n % 6 != 0)) { return false; }
            if (flags & 1) { continue; }
            unsigned concurrent = 2;
            for (size_t i = 0; i < n; i += 6) {
                unsigned kind = (unsigned)p[i] << 8 | p[i + 1], v = read32(p + i + 2);
                if (kind == 2 || (kind == 4 && v > 0x7fffffffu) || (kind == 5 && (v < 16384 || v > 16777215))) {
                    return false;
                }
                if (kind == 3) { concurrent = v; }
            }
            if (!frame(io, SETTINGS, 1, 0, NULL, 0)) { return false; }
            if (frames == 1 &&
                (concurrent < 2 || !request(io, 1, authority, paths[0]) || !request(io, 3, authority, paths[1]))) {
                return false;
            }
            continue;
        }
        if (type == PING) {
            if (id || n != 8 || (!(flags & 1) && !frame(io, PING, 1, 0, p, n))) { return false; }
            continue;
        }
        if (type == WINDOW) {
            if (n != 4 || !(read32(p) & 0x7fffffffu) || (id && id != 1 && id != 3)) { return false; }
            continue;
        }
        if (type == GOAWAY || type == PUSH || type == RST) { return false; }
        if (type == PRIORITY) {
            if (!id || n != 5 || (read32(p) & 0x7fffffffu) == id) { return false; }
            continue;
        }
        if (type != DATA && type != HEADERS && type != CONTINUATION) { continue; }
        if (id != 1 && id != 3) { return false; }
        struct stream *s = &streams[id / 2];
        if (s->closed) { return false; }
        size_t flow = n;
        if (type != CONTINUATION && (flags & PADDED)) {
            if (!n || *p >= n) { return false; }
            n -= 1 + *p++;
        }
        bool end_stream = (flags & END_STREAM) != 0;
        if (type == DATA) {
            size_t limit = s->has_length ? s->length : HTTP1_BODY_MAX;
            if (!s->headers || n > limit - s->bytes || (n && !output(context, id / 2, p, n))) { return false; }
            s->bytes += n;
            /* Each frame is smaller than the initial window. Restore consumed credit before reading another. */
            if (flow && (!update(io, 0, (unsigned)flow) || (!end_stream && !update(io, id, (unsigned)flow)))) {
                return false;
            }
        } else {
            if (type == HEADERS) {
                if (s->headers) { return false; }
                if (flags & HAS_PRIORITY) {
                    if (n < 5 || (read32(p) & 0x7fffffffu) == id) { return false; }
                    p += 5;
                    n -= 5;
                }
                header_bytes = 0;
                pending = id;
                end_headers_stream = end_stream;
            } else if (!pending) {
                return false;
            }
            if (n > sizeof(w->headers) - header_bytes) { return false; }
            memcpy(w->headers + header_bytes, p, n);
            header_bytes += n;
            if (!(flags & END_HEADERS)) { continue; }
            if (!response(w->headers, header_bytes, s)) { return false; }
            pending = 0;
            s->headers = true;
            end_stream = end_headers_stream;
        }
        if (end_stream) {
            if (s->has_length && s->length != s->bytes) { return false; }
            s->closed = true;
            --remaining;
        }
    }
    return remaining == 0;
}
