/* xxd engine (task 676); see xxd_engine.h. Self-contained. */
#include "xxd_engine.h"

static char digit(unsigned v, bool upper) { return (char)(v < 10 ? '0' + v : (upper ? 'A' : 'a') + v - 10); }

void xx_dump_init(
    struct xx_dump *d, enum xx_style style, unsigned columns, unsigned group, bool upper, uint64_t offset,
    const char *file_name)
{
    d->style = style;
    d->columns = columns ? columns : style == XX_PLAIN ? 30 : style == XX_INCLUDE ? 12 : 16;
    if (d->columns > 256) { d->columns = 256; }
    d->group = group;
    d->upper = upper;
    d->offset = offset;
    d->used = 0;
    d->total = 0;
    size_t n = 0;
    for (const char *p = file_name; p && *p && n + 1 < sizeof(d->name); ++p) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        d->name[n++] = ok ? c : '_';
    }
    if (n && d->name[0] >= '0' && d->name[0] <= '9') { d->name[0] = '_'; }
    d->name[n] = 0;
}

static bool emit_line(struct xx_dump *d, xx_write write, void *context)
{
    char out[4 * 256 + 64];
    size_t n = 0;
    if (d->style == XX_PLAIN) {
        for (size_t i = 0; i < d->used; ++i) {
            out[n++] = digit(d->line[i] >> 4, d->upper);
            out[n++] = digit(d->line[i] & 15, d->upper);
        }
    } else if (d->style == XX_INCLUDE) {
        out[n++] = ' ';
        for (size_t i = 0; i < d->used; ++i) {
            bool last = d->total == 0 && i + 1 == d->used;
            out[n++] = ' ';
            out[n++] = '0';
            out[n++] = 'x';
            out[n++] = digit(d->line[i] >> 4, d->upper);
            out[n++] = digit(d->line[i] & 15, d->upper);
            if (!last) { out[n++] = ','; }
        }
    } else {
        uint64_t offset = d->offset;
        for (int shift = 28; shift >= 0; shift -= 4) { out[n++] = digit((unsigned)(offset >> shift) & 15, d->upper); }
        out[n++] = ':';
        out[n++] = ' ';
        unsigned g = d->group ? d->group : d->columns;
        for (size_t i = 0; i < d->columns; ++i) {
            if (i < d->used) {
                out[n++] = digit(d->line[i] >> 4, d->upper);
                out[n++] = digit(d->line[i] & 15, d->upper);
            } else {
                out[n++] = ' ';
                out[n++] = ' ';
            }
            if ((i + 1) % g == 0 && i + 1 < d->columns) { out[n++] = ' '; }
        }
        out[n++] = ' ';
        out[n++] = ' ';
        for (size_t i = 0; i < d->used; ++i) {
            unsigned char c = d->line[i];
            out[n++] = c >= 0x20 && c < 0x7f ? (char)c : '.';
        }
    }
    out[n++] = '\n';
    d->offset += d->used;
    d->used = 0;
    return write(context, out, n);
}

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static bool include_header(const struct xx_dump *d, xx_write write, void *context)
{
    return !d->name[0] ||
        (write(context, "unsigned char ", 14) && write(context, d->name, length_of(d->name)) &&
         write(context, "[] = {\n", 7));
}

bool xx_dump_feed(struct xx_dump *d, const unsigned char *data, size_t bytes, xx_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (d->style == XX_INCLUDE) {
            if (!d->total && !include_header(d, write, context)) { return false; }
            /* A full line is written once more input shows it is not the last (it keeps its comma). */
            if (d->used == d->columns) {
                uint64_t total = d->total;
                d->total = 1;
                bool ok = emit_line(d, write, context);
                d->total = total;
                if (!ok) { return false; }
            }
        }
        d->line[d->used++] = data[i];
        ++d->total;
        if (d->style != XX_INCLUDE && d->used == d->columns && !emit_line(d, write, context)) { return false; }
    }
    return true;
}

bool xx_dump_end(struct xx_dump *d, xx_write write, void *context)
{
    if (d->style != XX_INCLUDE) { return !d->used || emit_line(d, write, context); }
    uint64_t total = d->total;
    if (!total && !include_header(d, write, context)) { return false; }
    if (d->used) {
        d->total = 0; /* the last line: no trailing comma */
        bool ok = emit_line(d, write, context);
        d->total = total;
        if (!ok) { return false; }
    }
    if (!d->name[0]) { return true; }
    char tail[128];
    size_t n = 0;
    for (const char *a = "};\nunsigned int "; *a; ++a) { tail[n++] = *a; }
    for (const char *p = d->name; *p; ++p) { tail[n++] = *p; }
    for (const char *a = "_len = "; *a; ++a) { tail[n++] = *a; }
    char digits[24];
    size_t k = 0;
    do {
        digits[k++] = (char)('0' + total % 10);
        total /= 10;
    } while (total);
    while (k) { tail[n++] = digits[--k]; }
    tail[n++] = ';';
    tail[n++] = '\n';
    return write(context, tail, n);
}

/* Reverse --------------------------------------------------------------------- */

void xx_reverse_init(struct xx_reverse *r, bool plain) { *r = (struct xx_reverse){.plain = plain}; }

static int hex(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

static bool put_byte(struct xx_reverse *r, unsigned char b, xx_write write, void *context)
{
    ++r->position;
    return write(context, &b, 1);
}

/* One dump line: the offset, then hex pairs up to the two spaces before the text column. */
static bool reverse_line(struct xx_reverse *r, xx_write write, void *context)
{
    const char *s = r->line;
    size_t n = r->used, i = 0;
    uint64_t offset = 0;
    bool digits = false;
    while (i < n && hex(s[i]) >= 0) {
        offset = offset << 4 | (uint64_t)hex(s[i++]);
        digits = true;
    }
    if (!digits || i >= n || s[i] != ':') { return true; } /* not a dump line */
    ++i;
    /* Output is a stream: an offset behind it or far ahead cannot be honoured. */
    if (offset < r->position || offset - r->position > XX_GAP_MAX || i > 17) {
        r->too_far = true;
        return true;
    }
    static const unsigned char zero = 0;
    while (r->position < offset) {
        if (!write(context, &zero, 1)) { return false; }
        ++r->position;
    }
    for (;;) {
        while (i < n && s[i] == ' ' && !(i + 1 < n && s[i + 1] == ' ')) { ++i; }
        if (i + 1 >= n || hex(s[i]) < 0 || hex(s[i + 1]) < 0) { break; }
        if (!put_byte(r, (unsigned char)(hex(s[i]) << 4 | hex(s[i + 1])), write, context)) { return false; }
        i += 2;
    }
    return true;
}

bool xx_reverse_feed(struct xx_reverse *r, const char *text, size_t bytes, xx_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        char c = text[i];
        if (r->plain) {
            int v = hex(c);
            if (v < 0) { continue; }
            if (!r->half) {
                r->nibble = (unsigned char)v;
                r->half = true;
            } else {
                r->half = false;
                if (!put_byte(r, (unsigned char)(r->nibble << 4 | v), write, context)) { return false; }
            }
            continue;
        }
        if (c == '\n') {
            if (!reverse_line(r, write, context)) { return false; }
            r->used = 0;
        } else if (r->used < sizeof(r->line)) {
            r->line[r->used++] = c;
        }
    }
    return true;
}

bool xx_reverse_end(struct xx_reverse *r, xx_write write, void *context)
{
    if (!r->plain && r->used && !reverse_line(r, write, context)) { return false; }
    r->used = 0;
    return true;
}
