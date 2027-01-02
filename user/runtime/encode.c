/* base64, base32, od and checksum-line engines (task 626); see encode.h.
 * Self-contained, so it builds for user programs and host tests alike. */
#include "encode.h"

static const char BASE64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char BASE32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

static unsigned bits_of(const struct enc_codec *c) { return c->base32 ? 5 : 6; }
static unsigned group_bytes(const struct enc_codec *c) { return c->base32 ? 5 : 3; }
static unsigned group_chars(const struct enc_codec *c) { return c->base32 ? 8 : 4; }

void enc_init(struct enc_codec *c, bool base32, unsigned wrap)
{ *c = (struct enc_codec){.base32 = base32, .wrap = wrap}; }

static bool put_char(struct enc_codec *c, char ch, enc_write write, void *context)
{
    if (c->wrap && c->column == c->wrap) {
        if (!write(context, "\n", 1)) { return false; }
        c->column = 0;
    }
    ++c->column;
    return write(context, &ch, 1);
}

static bool emit_group(struct enc_codec *c, unsigned data_chars, enc_write write, void *context)
{
    const char *alphabet = c->base32 ? BASE32 : BASE64;
    unsigned bits = bits_of(c), chars = group_chars(c), mask = (1u << bits) - 1;
    for (unsigned i = 0; i < chars; ++i) {
        char ch = i < data_chars ? alphabet[(c->value >> (bits * (chars - 1 - i))) & mask] : '=';
        if (!put_char(c, ch, write, context)) { return false; }
    }
    c->value = 0;
    c->count = 0;
    return true;
}

bool enc_encode(struct enc_codec *c, const unsigned char *data, size_t bytes, enc_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        c->value = c->value << 8 | data[i];
        if (++c->count == group_bytes(c) && !emit_group(c, group_chars(c), write, context)) { return false; }
    }
    return true;
}

bool enc_encode_end(struct enc_codec *c, enc_write write, void *context)
{
    if (c->count) {
        unsigned used = c->count;
        c->value <<= 8 * (group_bytes(c) - used);
        if (!emit_group(c, (used * 8 + bits_of(c) - 1) / bits_of(c), write, context)) { return false; }
    }
    if (c->wrap && c->column) {
        c->column = 0;
        return write(context, "\n", 1);
    }
    return true;
}

static int index_of(const struct enc_codec *c, char ch)
{
    const char *alphabet = c->base32 ? BASE32 : BASE64;
    for (int i = 0; alphabet[i]; ++i) {
        if (alphabet[i] == ch) { return i; }
    }
    return -1;
}

static bool padding_allowed(const struct enc_codec *c, unsigned pad)
{
    if (!c->base32) { return pad <= 2; }
    return pad == 0 || pad == 1 || pad == 3 || pad == 4 || pad == 6;
}

bool enc_decode(struct enc_codec *c, const char *text, size_t bytes, enc_write write, void *context)
{
    unsigned bits = bits_of(c), chars = group_chars(c), gbytes = group_bytes(c);
    for (size_t i = 0; i < bytes && !c->failed; ++i) {
        char ch = text[i];
        if (ch == '\n' || ch == '\r') { continue; }
        if (ch == '=') {
            if (!c->count) {
                c->failed = true;
                break;
            }
            ++c->column; /* the padding count of this group */
            c->value <<= bits;
        } else {
            int v = index_of(c, ch);
            if (v < 0 || c->column || c->padded) {
                c->failed = true;
                break;
            }
            c->value = c->value << bits | (unsigned)v;
        }
        if (++c->count < chars) { continue; }
        unsigned pad = c->column;
        if (!padding_allowed(c, pad)) {
            c->failed = true;
            break;
        }
        unsigned out = (chars - pad) * bits / 8;
        char decoded[5];
        for (unsigned k = 0; k < out; ++k) { decoded[k] = (char)(c->value >> (8 * (gbytes - 1 - k))); }
        if (out && !write(context, decoded, out)) { return false; }
        c->padded = pad != 0;
        c->value = 0;
        c->count = 0;
        c->column = 0;
    }
    return true;
}

bool enc_decode_end(struct enc_codec *c) { return !c->failed && !c->count; }

/* od ---------------------------------------------------------------------- */

static bool write_number(uint64_t value, unsigned base, unsigned width, char fill, enc_write write, void *context)
{
    char digits[24];
    unsigned n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    while (n < width && n < sizeof(digits)) { digits[n++] = fill; }
    char out[24];
    for (unsigned i = 0; i < n; ++i) { out[i] = digits[n - 1 - i]; }
    return write(context, out, n);
}

bool enc_od_valid_type(const char *t)
{
    if (t[0] == 'c' && !t[1]) { return true; }
    return (t[0] == 'x' || t[0] == 'o' || t[0] == 'd' || t[0] == 'u') && (t[1] == '1' || t[1] == '2' || t[1] == '4') &&
        !t[2];
}

bool enc_od_address(char radix, uint64_t offset, enc_write write, void *context)
{
    if (radix == 'n') { return true; }
    return write_number(offset, radix == 'x' ? 16 : radix == 'd' ? 10 : 8, radix == 'x' ? 6 : 7, '0', write, context);
}

static bool od_char(unsigned char ch, enc_write write, void *context)
{
    static const char names[] = "0\0a\ab\bf\fn\nr\rt\tv\v";
    for (unsigned i = 0; i < sizeof(names) - 1; i += 2) {
        if ((unsigned char)names[i + 1] == ch && (ch || i == 0)) {
            char field[4] = {' ', ' ', '\\', names[i]};
            return write(context, field, 4);
        }
    }
    if (ch >= ' ' && ch < 127) {
        char field[4] = {' ', ' ', ' ', (char)ch};
        return write(context, field, 4);
    }
    return write(context, " ", 1) && write_number(ch, 8, 3, '0', write, context);
}

bool enc_od_line(
    const char *type, char radix, uint64_t offset, const unsigned char *data, size_t bytes, enc_write write,
    void *context)
{
    if (!enc_od_address(radix, offset, write, context)) { return false; }
    if (type[0] == 'c') {
        for (size_t i = 0; i < bytes; ++i) {
            if (!od_char(data[i], write, context)) { return false; }
        }
        return write(context, "\n", 1);
    }
    unsigned size = (unsigned)(type[1] - '0');
    static const unsigned char widths[4][3] = {/* size 1, 2, 4 */ {2, 4, 8}, /* x */ {3, 6, 11}, /* o */ {4, 6, 11},
                                               /* d */ {3, 5, 10} /* u */};
    unsigned kind = type[0] == 'x' ? 0 : type[0] == 'o' ? 1 : type[0] == 'd' ? 2 : 3;
    unsigned width = widths[kind][size == 1 ? 0 : size == 2 ? 1 : 2];
    for (size_t at = 0; at < bytes; at += size) {
        uint64_t value = 0;
        for (unsigned k = 0; k < size; ++k) {
            uint64_t byte = at + k < bytes ? data[at + k] : 0;
            value |= byte << (8 * k);
        }
        if (!write(context, " ", 1)) { return false; }
        if (kind == 2) {
            int64_t v = size == 1 ? (int8_t)value : size == 2 ? (int16_t)value : (int32_t)value;
            uint64_t magnitude = v < 0 ? (uint64_t)-v : (uint64_t)v;
            unsigned digits = 1;
            for (uint64_t m = magnitude; m >= 10; m /= 10) { ++digits; }
            for (unsigned pad = digits + (v < 0); pad < width; ++pad) {
                if (!write(context, " ", 1)) { return false; }
            }
            if ((v < 0 && !write(context, "-", 1)) || !write_number(magnitude, 10, 0, ' ', write, context)) {
                return false;
            }
        } else if (kind == 3) {
            if (!write_number(value, 10, width, ' ', write, context)) { return false; }
        } else if (!write_number(value, kind ? 8 : 16, width, '0', write, context)) {
            return false;
        }
    }
    return write(context, "\n", 1);
}

/* Checksum lines ----------------------------------------------------------- */

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

const char *enc_check_line(const char *line, unsigned char *digest, size_t *digest_bytes)
{
    size_t n = 0;
    while (hex_value(line[n]) >= 0) { ++n; }
    if ((n != 64 && n != 128) || line[n] != ' ' || (line[n + 1] != ' ' && line[n + 1] != '*') || !line[n + 2]) {
        return NULL;
    }
    for (size_t i = 0; i < n / 2; ++i) {
        digest[i] = (unsigned char)(hex_value(line[2 * i]) << 4 | hex_value(line[2 * i + 1]));
    }
    *digest_bytes = n / 2;
    return line + n + 2;
}
