#include "compress.h"
#include <stdint.h>
#include <string.h>

/* Raw LZ4 blocks and the RFC 1951/1952 DEFLATE/gzip formats. */
static uint32_t get32(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(unsigned char *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(n >> (8 * i)); }
}
uint32_t compression_crc32(const void *data, size_t n)
{
    const unsigned char *p = data;
    uint32_t crc = UINT32_MAX;
    while (n--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i) { crc = (crc >> 1) ^ (0xedb88320u & (0 - (crc & 1))); }
    }
    return ~crc;
}
static bool valid(const void *input, size_t bytes, void *output, size_t capacity, size_t *size)
{
    if (!size) { return false; }
    *size = 0;
    return (input || !bytes) && output && bytes <= UINT32_MAX && capacity <= UINT32_MAX;
}
struct bytes {
    unsigned char *out;
    size_t size, capacity;
};
static bool append(struct bytes *w, unsigned n)
{
    if (w->size == w->capacity) { return false; }
    w->out[w->size++] = (unsigned char)n;
    return true;
}
static bool append_data(struct bytes *w, const unsigned char *p, size_t n)
{
    if (n > w->capacity - w->size) { return false; }
    if (n) {
        memcpy(w->out + w->size, p, n);
        w->size += n;
    }
    return true;
}
static bool backref(struct bytes *out, size_t distance, size_t length, size_t member)
{
    if (!distance || distance > out->size - member || length > out->capacity - out->size) { return false; }
    for (size_t i = 0; i < length; ++i) {
        size_t at = out->size;
        out->out[at] = out->out[at - distance];
        ++out->size;
    }
    return true;
}
enum { WINDOW_HASH = 512 };
static size_t
match(const unsigned char *input, size_t at, size_t room, uint32_t *history, size_t window, size_t *distance)
{
    unsigned bucket = (get32(input + at) * 0x9e3779b1u) >> (32 - 9);
    uint32_t previous = history[bucket];
    history[bucket] = (uint32_t)at + 1;
    if (!previous) { return 0; }
    size_t index = previous - 1, delta = at - index;
    if (!delta || delta > window || get32(input + index) != get32(input + at)) { return 0; }
    size_t n = 4;
    while (n < room && input[index + n] == input[at + n]) { ++n; }
    *distance = delta;
    return n;
}
static bool lz4_length(struct bytes *out, size_t length)
{
    if (length < 15) { return true; }
    length -= 15;
    while (length >= 255) {
        if (!append(out, 255)) { return false; }
        length -= 255;
    }
    return append(out, (unsigned)length);
}
static bool lz4_sequence(struct bytes *out, const unsigned char *literal, size_t length, size_t count, size_t distance)
{
    size_t extra = count ? count - 4 : 0;
    unsigned code = (unsigned)(length < 15 ? length : 15) * 16 + (unsigned)(extra < 15 ? extra : 15);
    if (!append(out, code) || !lz4_length(out, length) || !append_data(out, literal, length)) { return false; }
    return !count ||
        (append(out, (unsigned)distance) && append(out, (unsigned)(distance >> 8)) && lz4_length(out, extra));
}
bool lz4_pack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    if (!valid(input, size, output, cap, actual)) { return false; }
    const unsigned char *in = input;
    struct bytes out = {output, 0, cap};
    uint32_t history[WINDOW_HASH] = {0};
    size_t literal = 0;
    for (size_t at = 0; size - at >= 12;) {
        size_t distance, length = match(in, at, size - at - 5, history, 65535, &distance);
        if (!length) {
            ++at;
            continue;
        }
        if (!lz4_sequence(&out, in + literal, at - literal, length, distance)) { return false; }
        at += length;
        literal = at;
    }
    if (!lz4_sequence(&out, size ? in + literal : in, size - literal, 0, 0)) { return false; }
    *actual = out.size;
    return true;
}
static bool lz4_size(const unsigned char *in, size_t size, size_t *at, size_t *result)
{
    if (*result < 15) { return true; }
    unsigned n;
    do {
        if (*at == size) { return false; }
        n = in[(*at)++];
        if (n > SIZE_MAX - *result) { return false; }
        *result += n;
    } while (n == 255);
    return true;
}
bool lz4_unpack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    if (!valid(input, size, output, cap, actual)) { return false; }
    const unsigned char *in = input;
    struct bytes out = {output, 0, cap};
    size_t at = 0, last_match = 0;
    bool matched = false;
    while (at < size) {
        unsigned code = in[at++];
        size_t literal = code >> 4, length = code & 15;
        if (!lz4_size(in, size, &at, &literal) || literal > size - at || !append_data(&out, in + at, literal)) {
            return false;
        }
        at += literal;
        if (at == size) {
            if (matched && (literal < 5 || out.size - last_match < 12)) { return false; }
            *actual = out.size;
            return true;
        }
        if (size - at < 2) { return false; }
        unsigned distance = in[at] | (unsigned)in[at + 1] << 8;
        at += 2;
        last_match = out.size;
        matched = true;
        if (!lz4_size(in, size, &at, &length) || length > SIZE_MAX - 4 || !backref(&out, distance, length + 4, 0)) {
            return false;
        }
    }
    return false;
}

struct reader {
    const unsigned char *in;
    size_t size, at;
    unsigned bits, count;
    bool bad;
};
static unsigned pull(struct reader *r, unsigned n)
{
    while (r->count < n) {
        if (r->at == r->size) {
            r->bad = true;
            return 0;
        }
        r->bits |= (unsigned)r->in[r->at++] << r->count;
        r->count += 8;
    }
    unsigned value = r->bits & ((1u << n) - 1);
    r->bits >>= n;
    r->count -= n;
    return value;
}
struct writer {
    struct bytes bytes;
    unsigned bits, count;
    bool bad;
};
static void push(struct writer *w, unsigned value, unsigned n)
{
    w->bits |= value << w->count;
    w->count += n;
    while (w->count >= 8) {
        if (!append(&w->bytes, w->bits & 255)) { w->bad = true; }
        w->bits >>= 8;
        w->count -= 8;
    }
}
static unsigned reversed(unsigned code, unsigned length)
{
    unsigned result = 0;
    while (length--) {
        result = (result << 1) | (code & 1);
        code >>= 1;
    }
    return result;
}
static const uint16_t length_base[] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const unsigned char length_bits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                            2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static unsigned distance_bits(unsigned sym) { return sym < 4 ? 0 : sym / 2 - 1; }
static unsigned distance_base(unsigned sym) { return sym < 4 ? sym + 1 : ((2 + (sym & 1)) << distance_bits(sym)) + 1; }
static void fixed_symbol(struct writer *w, unsigned sym)
{
    unsigned code, length;
    if (sym < 144) {
        code = 48 + sym;
        length = 8;
    } else if (sym < 256) {
        code = 400 + sym - 144;
        length = 9;
    } else if (sym < 280) {
        code = sym - 256;
        length = 7;
    } else {
        code = 192 + sym - 280;
        length = 8;
    }
    push(w, reversed(code, length), length);
}
static bool deflate(struct writer *w, const unsigned char *in, size_t size)
{
    uint32_t history[WINDOW_HASH] = {0};
    push(w, 3, 3);
    for (size_t at = 0; at < size;) {
        size_t room = size - at, distance = 0,
               length = room >= 4 ? match(in, at, room < 258 ? room : 258, history, 32768, &distance) : 0;
        if (!length) {
            fixed_symbol(w, in[at++]);
            continue;
        }
        unsigned sym = 28;
        while (length_base[sym] > length) { --sym; }
        fixed_symbol(w, 257 + sym);
        push(w, (unsigned)length - length_base[sym], length_bits[sym]);
        sym = 29;
        while (distance_base(sym) > distance) { --sym; }
        push(w, reversed(sym, 5), 5);
        push(w, (unsigned)distance - distance_base(sym), distance_bits(sym));
        at += length;
    }
    fixed_symbol(w, 256);
    if (w->count) { push(w, 0, 8 - w->count); }
    return !w->bad;
}
struct tree {
    uint16_t count[16], ordered[288];
};
static bool tree_build(struct tree *tree, const unsigned char *lengths, unsigned size, bool single)
{
    memset(tree->count, 0, sizeof(tree->count));
    for (unsigned i = 0; i < size; ++i) { ++tree->count[lengths[i]]; }
    int space = 1;
    for (unsigned length = 1; length <= 15; ++length) {
        space = space * 2 - tree->count[length];
        if (space < 0) { return false; }
    }
    if (space && !(single && (tree->count[0] == size || (tree->count[1] == 1 && tree->count[0] + 1u == size)))) {
        return false;
    }
    unsigned pos = 0;
    for (unsigned length = 1; length <= 15; ++length) {
        for (unsigned i = 0; i < size; ++i) {
            if (lengths[i] == length) { tree->ordered[pos++] = (uint16_t)i; }
        }
    }
    return true;
}
static int symbol(struct reader *r, const struct tree *tree)
{
    unsigned first = 0, code = 0, pos = 0;
    for (unsigned length = 1; length <= 15; ++length) {
        code = (code << 1) | pull(r, 1);
        if (r->bad) { break; }
        unsigned count = tree->count[length];
        if (code >= first && code - first < count) { return tree->ordered[pos + code - first]; }
        pos += count;
        first = (first + count) * 2;
    }
    return -1;
}
static bool dynamic_trees(struct reader *r, struct tree *literal, struct tree *distance)
{
    unsigned hlit = pull(r, 5) + 257, hdist = pull(r, 5) + 1, hclen = pull(r, 4) + 4;
    if (hlit > 286 || r->bad) { return false; }
    static const unsigned char order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned char lens[19] = {0}, alphabet[318];
    for (unsigned i = 0; i < hclen; ++i) { lens[order[i]] = (unsigned char)pull(r, 3); }
    struct tree codes;
    if (r->bad || !tree_build(&codes, lens, 19, false)) { return false; }
    unsigned count = hlit + hdist;
    for (unsigned i = 0; i < count;) {
        int sym = symbol(r, &codes);
        if (sym < 0) { return false; }
        if (sym < 16) {
            alphabet[i++] = (unsigned char)sym;
            continue;
        }
        if (sym == 16 && !i) { return false; }
        unsigned repeat = sym == 16 ? pull(r, 2) + 3 : sym == 17 ? pull(r, 3) + 3 : pull(r, 7) + 11;
        if (r->bad || repeat > count - i) { return false; }
        unsigned char value = sym == 16 ? alphabet[i - 1] : 0;
        while (repeat--) { alphabet[i++] = value; }
    }
    return alphabet[256] && tree_build(literal, alphabet, hlit, true) &&
        tree_build(distance, alphabet + hlit, hdist, true);
}
static bool fixed_trees(struct tree *literal, struct tree *distance)
{
    unsigned char lens[288], dist[32];
    for (unsigned i = 0; i < 288; ++i) { lens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8; }
    memset(dist, 5, sizeof(dist));
    return tree_build(literal, lens, 288, false) && tree_build(distance, dist, 32, false);
}
static bool inflate(struct reader *r, struct bytes *out)
{
    size_t member = out->size;
    bool final;
    do {
        final = pull(r, 1) != 0;
        unsigned type = pull(r, 2);
        if (r->bad || type == 3) { return false; }
        if (!type) {
            r->bits = r->count = 0;
            unsigned length = pull(r, 16), inverse = pull(r, 16);
            if (r->bad || (length ^ inverse) != 65535 || length > r->size - r->at ||
                !append_data(out, r->in + r->at, length)) {
                return false;
            }
            r->at += length;
            continue;
        }
        struct tree literal, distance;
        if (!(type == 1 ? fixed_trees(&literal, &distance) : dynamic_trees(r, &literal, &distance))) { return false; }
        for (;;) {
            int sym = symbol(r, &literal);
            if (sym == 256) { break; }
            if (sym < 0 || sym > 285) { return false; }
            if (sym < 256) {
                if (!append(out, (unsigned)sym)) { return false; }
                continue;
            }
            unsigned i = (unsigned)sym - 257;
            size_t length = length_base[i] + pull(r, length_bits[i]);
            sym = symbol(r, &distance);
            if (sym < 0 || sym > 29) { return false; }
            size_t displacement = distance_base((unsigned)sym) + pull(r, distance_bits((unsigned)sym));
            if (r->bad || !backref(out, displacement, length, member)) { return false; }
        }
    } while (!final);
    return true;
}
bool gzip_pack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    static const unsigned char header[] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 255};
    if (!valid(input, size, output, cap, actual) || cap < sizeof(header) + 8) { return false; }
    struct writer w = {.bytes = {output, 0, cap - 8}};
    if (!append_data(&w.bytes, header, sizeof(header)) || !deflate(&w, input, size)) { return false; }
    put32(w.bytes.out + w.bytes.size, compression_crc32(input, size));
    put32(w.bytes.out + w.bytes.size + 4, (uint32_t)size);
    *actual = w.bytes.size + 8;
    return true;
}
static bool gzip_header(const unsigned char *in, size_t size, size_t *at)
{
    if (size < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8 || (in[3] & 224)) { return false; }
    unsigned flags = in[3];
    size_t i = 10;
    if (flags & 4) {
        unsigned extra = in[i] | (unsigned)in[i + 1] << 8;
        i += 2;
        if (extra > size - i) { return false; }
        i += extra;
    }
    for (unsigned mask = 8; mask <= 16; mask *= 2) {
        if (!(flags & mask)) { continue; }
        while (i < size && in[i]) { ++i; }
        if (i == size) { return false; }
        ++i;
    }
    if (flags & 2) {
        if (size - i < 2 || (compression_crc32(in, i) & 65535) != (in[i] | (unsigned)in[i + 1] << 8)) { return false; }
        i += 2;
    }
    *at = i;
    return true;
}
bool gzip_unpack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    if (!valid(input, size, output, cap, actual) || !size) { return false; }
    const unsigned char *in = input;
    struct bytes out = {output, 0, cap};
    while (size) {
        size_t at, start = out.size;
        if (!gzip_header(in, size, &at)) { return false; }
        struct reader r = {.in = in, .size = size - 8, .at = at};
        if (at > r.size || !inflate(&r, &out) ||
            get32(in + r.at) != compression_crc32(out.out + start, out.size - start) ||
            get32(in + r.at + 4) != out.size - start) {
            return false;
        }
        size -= r.at + 8;
        in += r.at + 8;
    }
    *actual = out.size;
    return true;
}

bool deflate_unpack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    if (!valid(input, size, output, cap, actual) || !size) { return false; }
    struct reader r = {.in = input, .size = size};
    struct bytes out = {output, 0, cap};
    if (!inflate(&r, &out) || r.at != r.size) { return false; }
    *actual = out.size;
    return true;
}

bool zlib_unpack(const void *input, size_t size, void *output, size_t cap, size_t *actual)
{
    if (!valid(input, size, output, cap, actual) || size < 8) { return false; }
    const unsigned char *in = input;
    if ((in[0] & 15) != 8 || (in[0] >> 4) > 7 || ((unsigned)in[0] * 256 + in[1]) % 31 || (in[1] & 32)) { return false; }
    struct reader r = {.in = in, .size = size - 4, .at = 2};
    struct bytes out = {output, 0, cap};
    if (!inflate(&r, &out) || r.at != r.size) { return false; }
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < out.size; ++i) {
        a = (a + out.out[i]) % 65521;
        b = (b + a) % 65521;
    }
    const unsigned char *tail = in + size - 4;
    if ((b << 16 | a) != ((uint32_t)tail[0] << 24 | (uint32_t)tail[1] << 16 | (uint32_t)tail[2] << 8 | tail[3])) {
        return false;
    }
    *actual = out.size;
    return true;
}
