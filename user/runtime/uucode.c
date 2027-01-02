/* uuencode and uudecode (task 697): POSIX traditional and base64 forms. */
#include "uucode.h"

static const char base64_digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* The traditional form writes "`" for zero, as binascii.b2a_uu(backtick=True). */
static char uu_char(unsigned value) { return value ? (char)(' ' + value) : '`'; }

bool uu_encode_begin(
    struct uu_encoder *encoder, bool base64, unsigned mode, const char *name, uu_write write, void *context)
{
    char line[32 + UU_NAME_MAX];
    size_t n = 0;
    const char *start = base64 ? "begin-base64 " : "begin ";
    while (*start) { line[n++] = *start++; }
    char digits[12];
    size_t count = 0;
    mode &= 07777;
    do {
        digits[count++] = (char)('0' + (mode & 7));
        mode >>= 3;
    } while (mode);
    while (count < 3) { digits[count++] = '0'; }
    while (count) { line[n++] = digits[--count]; }
    line[n++] = ' ';
    size_t name_bytes = 0;
    for (; name[name_bytes]; ++name_bytes) {
        if (name_bytes == UU_NAME_MAX || name[name_bytes] == '\n' || name[name_bytes] == '\r') { return false; }
        line[n++] = name[name_bytes];
    }
    if (!name_bytes) { return false; }
    line[n++] = '\n';
    encoder->base64 = base64;
    encoder->used = 0;
    return write(context, line, n);
}

static bool flush_line(struct uu_encoder *encoder, uu_write write, void *context)
{
    char line[2 + UU_LINE_BYTES / 3 * 4 + 4];
    size_t n = 0, bytes = encoder->used;
    const unsigned char *data = encoder->line;
    if (!encoder->base64) { line[n++] = uu_char((unsigned)bytes); }
    for (size_t at = 0; at < bytes; at += 3) {
        unsigned left = (unsigned)(bytes - at < 3 ? bytes - at : 3);
        unsigned long group = (unsigned long)data[at] << 16;
        if (left > 1) { group |= (unsigned long)data[at + 1] << 8; }
        if (left > 2) { group |= data[at + 2]; }
        for (unsigned i = 0; i < 4; ++i) {
            unsigned value = (unsigned)(group >> (18 - 6 * i)) & 63;
            if (!encoder->base64) {
                line[n++] = uu_char(value);
            } else {
                line[n++] = i <= left ? base64_digits[value] : '=';
            }
        }
    }
    line[n++] = '\n';
    encoder->used = 0;
    return write(context, line, n);
}

bool uu_encode_feed(struct uu_encoder *encoder, const unsigned char *data, size_t bytes, uu_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        encoder->line[encoder->used++] = data[i];
        if (encoder->used == UU_LINE_BYTES && !flush_line(encoder, write, context)) { return false; }
    }
    return true;
}

bool uu_encode_end(struct uu_encoder *encoder, uu_write write, void *context)
{
    if (encoder->used && !flush_line(encoder, write, context)) { return false; }
    return encoder->base64 ? write(context, "====\n", 5) : write(context, "`\nend\n", 6);
}

void uu_decode_init(struct uu_decoder *decoder)
{
    decoder->state = UU_SEARCH;
    decoder->skipping = false;
    decoder->files = decoder->mode = 0;
    decoder->line_number = 0;
    decoder->error = 0;
    decoder->bits = decoder->value = 0;
    decoder->used = 0;
    decoder->name[0] = 0;
}

static bool fail(struct uu_decoder *decoder, const char *error)
{
    decoder->error = error;
    return false;
}
static bool is_text(const char *line, size_t length, const char *text)
{
    while (length && (line[length - 1] == ' ' || line[length - 1] == '\t')) { --length; }
    size_t i = 0;
    for (; i < length && text[i] && text[i] == line[i]; ++i) {}
    return i == length && !text[i];
}
static bool starts_with(const char *line, size_t length, const char *prefix, size_t *at)
{
    size_t i = 0;
    for (; prefix[i]; ++i) {
        if (i == length || line[i] != prefix[i]) { return false; }
    }
    *at = i;
    return true;
}

/* "begin MODE NAME" or "begin-base64 MODE NAME"; anything else is skipped. */
static bool header(struct uu_decoder *decoder, const char *line, size_t length, uu_begin begin, void *context)
{
    size_t at;
    bool base64 = starts_with(line, length, "begin-base64 ", &at);
    if (!base64 && !starts_with(line, length, "begin ", &at)) { return true; }
    unsigned mode = 0, digits = 0;
    for (; at < length && line[at] >= '0' && line[at] <= '7' && digits < 6; ++at, ++digits) {
        mode = mode << 3 | (unsigned)(line[at] - '0');
    }
    if (!digits || at + 1 >= length || line[at] != ' ' || length - at - 1 > UU_NAME_MAX) { return true; }
    size_t n = 0;
    for (++at; at < length; ++at) { decoder->name[n++] = line[at]; }
    decoder->name[n] = 0;
    decoder->mode = mode;
    decoder->state = base64 ? UU_BASE64 : UU_BODY;
    decoder->bits = decoder->value = 0;
    ++decoder->files;
    return begin(context, decoder->name, mode) || fail(decoder, "output failed");
}

static bool body_line(struct uu_decoder *decoder, const char *line, size_t length, uu_write write, void *context)
{
    if (is_text(line, length, "end")) {
        decoder->state = UU_SEARCH;
        return true;
    }
    if (!length) { return true; }
    if (line[0] < ' ' || line[0] > '`') { return fail(decoder, "bad character"); }
    unsigned bytes = (unsigned)(line[0] - ' ') & 63, characters = (bytes + 2) / 3 * 4;
    char out[66];
    unsigned long group = 0;
    size_t n = 0;
    for (unsigned i = 0; i < characters; ++i) {
        /* Characters lost with trailing spaces count as zero. */
        char c = i + 1 < length ? line[i + 1] : ' ';
        if (c < ' ' || c > '`') { return fail(decoder, "bad character"); }
        group = group << 6 | ((unsigned)(c - ' ') & 63);
        if (i % 4 == 3) {
            out[n++] = (char)(group >> 16);
            out[n++] = (char)(group >> 8);
            out[n++] = (char)group;
            group = 0;
        }
    }
    return write(context, out, bytes) || fail(decoder, "output failed");
}

static bool base64_line(struct uu_decoder *decoder, const char *line, size_t length, uu_write write, void *context)
{
    if (is_text(line, length, "====")) {
        decoder->state = UU_SEARCH;
        return true;
    }
    char out[UU_TEXT_MAX];
    size_t n = 0;
    for (size_t i = 0; i < length; ++i) {
        char c = line[i];
        if (c == ' ' || c == '\t') { continue; }
        if (c == '=') {
            /* Padding ends a group: its leftover bits are dropped. */
            decoder->bits = decoder->value = 0;
            continue;
        }
        unsigned value = 0;
        while (value < 64 && base64_digits[value] != c) { ++value; }
        if (value == 64) { return fail(decoder, "bad character"); }
        decoder->value = (decoder->value << 6 | value) & 0xfff;
        decoder->bits += 6;
        if (decoder->bits >= 8) {
            decoder->bits -= 8;
            out[n++] = (char)(decoder->value >> decoder->bits);
        }
    }
    return !n || write(context, out, n) || fail(decoder, "output failed");
}

static bool decode_line(struct uu_decoder *decoder, uu_begin begin, uu_write write, void *context)
{
    size_t length = decoder->used;
    decoder->used = 0;
    ++decoder->line_number;
    if (decoder->skipping) {
        decoder->skipping = false;
        return true;
    }
    if (length && decoder->line[length - 1] == '\r') { --length; }
    if (decoder->state == UU_SEARCH) { return header(decoder, decoder->line, length, begin, context); }
    if (decoder->state == UU_BODY) { return body_line(decoder, decoder->line, length, write, context); }
    return base64_line(decoder, decoder->line, length, write, context);
}

bool uu_decode_feed(
    struct uu_decoder *decoder, const char *text, size_t bytes, uu_begin begin, uu_write write, void *context)
{
    if (decoder->error) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        if (text[i] == '\n') {
            if (!decode_line(decoder, begin, write, context)) { return false; }
        } else if (decoder->used < UU_TEXT_MAX) {
            decoder->line[decoder->used++] = text[i];
        } else if (decoder->state == UU_SEARCH) {
            decoder->skipping = true; /* a long line of text around the file */
        } else {
            return fail(decoder, "line too long");
        }
    }
    return true;
}

bool uu_decode_end(struct uu_decoder *decoder, uu_begin begin, uu_write write, void *context)
{
    if (decoder->error) { return false; }
    if ((decoder->used || decoder->skipping) && !decode_line(decoder, begin, write, context)) { return false; }
    if (decoder->state != UU_SEARCH) { return fail(decoder, "no end line"); }
    return decoder->files || fail(decoder, "no begin line");
}
