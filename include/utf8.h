#ifndef OUROS_UTF8_H
#define OUROS_UTF8_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Zero means that the scalar is incomplete or invalid. */
static inline size_t utf8_decode(const void *text, size_t bytes, uint32_t *scalar)
{
    const unsigned char *p = text;
    if (!bytes) { return 0; }
    unsigned first = p[0];
    size_t n = first < 0x80              ? 1
        : first >= 0xc2 && first <= 0xdf ? 2
        : first >= 0xe0 && first <= 0xef ? 3
        : first >= 0xf0 && first <= 0xf4 ? 4
                                         : 0;
    if (!n || n > bytes) { return 0; }
    uint32_t code = first & (n == 1 ? 127u : 127u >> n);
    for (size_t i = 1; i < n; ++i) {
        if ((p[i] & 0xc0) != 0x80) { return 0; }
        code = (code << 6) | (p[i] & 63u);
    }
    if ((n == 3 && code < 0x800) || (n == 4 && code < 0x10000) || (code >= 0xd800 && code <= 0xdfff) ||
        code > 0x10ffff) {
        return 0;
    }
    *scalar = code;
    return n;
}

static inline bool utf8_mark(uint32_t code)
{
    return (code >= 0x0300 && code <= 0x036f) || (code >= 0x1ab0 && code <= 0x1aff) ||
        (code >= 0x1dc0 && code <= 0x1dff) || (code >= 0x20d0 && code <= 0x20ff) ||
        (code >= 0xfe20 && code <= 0xfe2f) || (code >= 0xfe00 && code <= 0xfe0f);
}

static inline size_t utf8_next(const unsigned char *p, size_t bytes, size_t offset)
{
    uint32_t code = 0;
    if (offset >= bytes) { return bytes; }
    size_t n = utf8_decode(p + offset, bytes - offset, &code);
    if (!n) { return offset + 1; }
    offset += n;
    if (code == '\r' && offset < bytes && p[offset] == '\n') { return offset + 1; }
    if (code == '\n' || code == '\r' || code == '\t') { return offset; }
    while (offset < bytes && (n = utf8_decode(p + offset, bytes - offset, &code)) && utf8_mark(code)) { offset += n; }
    return offset;
}

static inline size_t utf8_previous(const unsigned char *p, size_t offset)
{
    if (!offset) { return 0; }
    if (offset >= 2 && p[offset - 1] == '\n' && p[offset - 2] == '\r') { return offset - 2; }
    size_t end = offset;
    for (;;) {
        size_t start = end - 1;
        while (start && (p[start] & 0xc0) == 0x80 && end - start < 4) { --start; }
        uint32_t code = 0;
        if (utf8_decode(p + start, end - start, &code) != end - start) { return end - 1; }
        if (!utf8_mark(code) || !start || p[start - 1] == '\n' || p[start - 1] == '\r' || p[start - 1] == '\t') {
            return start;
        }
        end = start;
    }
}

static inline bool utf8_text(const void *bytes, size_t length)
{
    const unsigned char *p = bytes;
    for (size_t at = 0; at < length;) {
        uint32_t code = 0;
        size_t n = utf8_decode(p + at, length - at, &code);
        if (!n || (code < 32 && code != '\n' && code != '\r' && code != '\t') || (code >= 127 && code <= 159)) {
            return false;
        }
        at += n;
    }
    return true;
}

static inline size_t utf8_columns(const unsigned char *p, size_t first, size_t end)
{
    size_t columns = 0;
    while (first < end) {
        first = utf8_next(p, end, first);
        ++columns;
    }
    return columns;
}

static inline size_t utf8_column(const unsigned char *p, size_t first, size_t end, size_t columns)
{
    while (columns-- && first < end) { first = utf8_next(p, end, first); }
    return first;
}
#endif
