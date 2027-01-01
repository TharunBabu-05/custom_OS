/* iconv engine (task 665); see charconv.h. Self-contained. */
#include "charconv.h"

void *memcpy(void *, const void *, size_t);

static bool same_name(const char *a, const char *b)
{
    for (; *a && *b; ++a, ++b) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a, y = *b;
        if (x != y) { return false; }
    }
    return !*a && !*b;
}

enum cc_encoding cc_find(const char *name)
{
    static const struct {
        const char *name;
        enum cc_encoding encoding;
    } names[] = {{"UTF-8", CC_UTF8},        {"UTF8", CC_UTF8},        {"UTF-16LE", CC_UTF16LE},
                 {"UTF-16BE", CC_UTF16BE},  {"UTF-32LE", CC_UTF32LE}, {"UTF-32BE", CC_UTF32BE},
                 {"ISO-8859-1", CC_LATIN1}, {"LATIN1", CC_LATIN1},    {"ISO8859-1", CC_LATIN1},
                 {"ASCII", CC_ASCII},       {"US-ASCII", CC_ASCII}};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (same_name(name, names[i].name)) { return names[i].encoding; }
    }
    return CC_NONE;
}

void cc_init(struct cc_state *s, enum cc_encoding from, enum cc_encoding to, bool skip)
{ *s = (struct cc_state){.from = from, .to = to, .skip = skip}; }

static bool scalar(uint32_t c) { return c <= 0x10ffff && (c < 0xd800 || c > 0xdfff); }

/* Decodes one character: 1 with *c and *used, 0 when more bytes are
 * needed, -1 for an invalid sequence of *used bytes. */
static int decode(enum cc_encoding e, const unsigned char *p, size_t n, uint32_t *c, size_t *used)
{
    switch (e) {
        case CC_UTF8: {
            unsigned lead = p[0];
            size_t length = lead < 0x80        ? 1
                : lead >= 0xc2 && lead <= 0xdf ? 2
                : lead >= 0xe0 && lead <= 0xef ? 3
                : lead >= 0xf0 && lead <= 0xf4 ? 4
                                               : 0;
            *used = 1;
            if (!length) { return -1; }
            uint32_t v = length == 1 ? lead : lead & (0x7fu >> length);
            for (size_t i = 1; i < length; ++i) {
                if (i >= n) { return 0; }
                if ((p[i] & 0xc0) != 0x80) {
                    *used = i;
                    return -1;
                }
                v = v << 6 | (p[i] & 0x3f);
            }
            *used = length;
            if ((length == 3 && v < 0x800) || (length == 4 && v < 0x10000) || !scalar(v)) { return -1; }
            *c = v;
            return 1;
        }
        case CC_UTF16LE:
        case CC_UTF16BE: {
            bool le = e == CC_UTF16LE;
            if (n < 2) { return 0; }
            uint32_t u = le ? (uint32_t)p[0] | (uint32_t)p[1] << 8 : (uint32_t)p[0] << 8 | p[1];
            *used = 2;
            if (u >= 0xdc00 && u <= 0xdfff) { return -1; }
            if (u < 0xd800 || u > 0xdbff) {
                *c = u;
                return 1;
            }
            if (n < 4) { return 0; }
            uint32_t low = le ? (uint32_t)p[2] | (uint32_t)p[3] << 8 : (uint32_t)p[2] << 8 | p[3];
            if (low < 0xdc00 || low > 0xdfff) { return -1; }
            *used = 4;
            *c = 0x10000 + ((u - 0xd800) << 10) + (low - 0xdc00);
            return 1;
        }
        case CC_UTF32LE:
        case CC_UTF32BE: {
            if (n < 4) { return 0; }
            *used = 4;
            uint32_t v = e == CC_UTF32LE
                ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24
                : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
            if (!scalar(v)) { return -1; }
            *c = v;
            return 1;
        }
        case CC_ASCII:
            *used = 1;
            if (p[0] > 0x7f) { return -1; }
            *c = p[0];
            return 1;
        default:
            *used = 1;
            *c = p[0];
            return 1;
    }
}

/* Encodes one character; 0 when the target cannot represent it. */
static size_t encode(enum cc_encoding e, uint32_t c, unsigned char *out)
{
    switch (e) {
        case CC_UTF8:
            if (c < 0x80) {
                out[0] = (unsigned char)c;
                return 1;
            }
            if (c < 0x800) {
                out[0] = (unsigned char)(0xc0 | c >> 6);
                out[1] = (unsigned char)(0x80 | (c & 0x3f));
                return 2;
            }
            if (c < 0x10000) {
                out[0] = (unsigned char)(0xe0 | c >> 12);
                out[1] = (unsigned char)(0x80 | (c >> 6 & 0x3f));
                out[2] = (unsigned char)(0x80 | (c & 0x3f));
                return 3;
            }
            out[0] = (unsigned char)(0xf0 | c >> 18);
            out[1] = (unsigned char)(0x80 | (c >> 12 & 0x3f));
            out[2] = (unsigned char)(0x80 | (c >> 6 & 0x3f));
            out[3] = (unsigned char)(0x80 | (c & 0x3f));
            return 4;
        case CC_UTF16LE:
        case CC_UTF16BE: {
            uint32_t units[2] = {c, 0};
            size_t count = 1;
            if (c >= 0x10000) {
                units[0] = 0xd800 + ((c - 0x10000) >> 10);
                units[1] = 0xdc00 + ((c - 0x10000) & 0x3ff);
                count = 2;
            }
            for (size_t i = 0; i < count; ++i) {
                out[2 * i + (e == CC_UTF16LE ? 0 : 1)] = (unsigned char)units[i];
                out[2 * i + (e == CC_UTF16LE ? 1 : 0)] = (unsigned char)(units[i] >> 8);
            }
            return 2 * count;
        }
        case CC_UTF32LE:
        case CC_UTF32BE:
            for (int i = 0; i < 4; ++i) { out[e == CC_UTF32LE ? i : 3 - i] = (unsigned char)(c >> (8 * i)); }
            return 4;
        case CC_LATIN1:
            if (c > 0xff) { return 0; }
            out[0] = (unsigned char)c;
            return 1;
        default:
            if (c > 0x7f) { return 0; }
            out[0] = (unsigned char)c;
            return 1;
    }
}

/* Handles one decoded character or invalid sequence. */
static int emit(struct cc_state *s, int result, uint32_t c, cc_write write, void *context)
{
    if (result < 0) { return s->skip ? CC_OK : CC_INVALID; }
    unsigned char out[8];
    size_t n = encode(s->to, c, out);
    if (!n) { return s->skip ? CC_OK : CC_UNENCODABLE; }
    return write(context, out, n) ? CC_OK : CC_WRITE;
}

int cc_convert(struct cc_state *s, const unsigned char *data, size_t bytes, cc_write write, void *context)
{
    size_t at = 0;
    /* First finish a character split across calls. */
    while (s->pending_bytes) {
        unsigned char window[8];
        size_t take = bytes - at < sizeof(window) - s->pending_bytes ? bytes - at : sizeof(window) - s->pending_bytes;
        memcpy(window, s->pending, s->pending_bytes);
        memcpy(window + s->pending_bytes, data + at, take);
        uint32_t c = 0;
        size_t used = 0;
        int r = decode(s->from, window, s->pending_bytes + take, &c, &used);
        if (!r) {
            memcpy(s->pending + s->pending_bytes, data + at, take);
            s->pending_bytes += take;
            return CC_OK;
        }
        int status = emit(s, r, c, write, context);
        if (status) { return status; }
        s->offset += used;
        if (used >= s->pending_bytes) {
            at += used - s->pending_bytes;
            s->pending_bytes = 0;
        } else {
            /* An invalid byte inside the saved bytes: keep the rest. */
            for (size_t i = used; i < s->pending_bytes; ++i) { s->pending[i - used] = s->pending[i]; }
            s->pending_bytes -= used;
        }
    }
    while (at < bytes) {
        uint32_t c = 0;
        size_t used = 0;
        int r = decode(s->from, data + at, bytes - at, &c, &used);
        if (!r) {
            memcpy(s->pending, data + at, bytes - at);
            s->pending_bytes = bytes - at;
            return CC_OK;
        }
        int status = emit(s, r, c, write, context);
        if (status) { return status; }
        s->offset += used;
        at += used;
    }
    return CC_OK;
}

int cc_finish(struct cc_state *s) { return s->pending_bytes && !s->skip ? CC_INVALID : CC_OK; }
