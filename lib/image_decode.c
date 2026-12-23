#include "image_decode.h"
#include "compress.h"
#include <string.h>

struct png {
    struct image_info info;
    const uint8_t *palette, *alpha;
    size_t palette_bytes, alpha_bytes, idat, raw;
    unsigned depth, color, channels, interlace;
};
static const uint8_t png_magic[] = {137, 80, 78, 71, 13, 10, 26, 10};
static const uint8_t adam7[7][4] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                    {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
static const uint8_t single_pass[] = {0, 0, 1, 1};
static unsigned be16(const uint8_t *p) { return (unsigned)p[0] * 256 + p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)be16(p) * 65536 + be16(p + 2); }
static unsigned le16(const uint8_t *p) { return (unsigned)p[1] * 256 + p[0]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)le16(p + 2) * 65536 + le16(p); }
static bool dimensions(uint32_t w, uint32_t h)
{ return w && h && w <= IMAGE_DIMENSION_MAX && h <= IMAGE_DIMENSION_MAX && w * h <= IMAGE_PIXELS_MAX; }
static bool equal(const uint8_t *p, const uint8_t *q, size_t bytes)
{
    while (bytes--) {
        if (*p++ != *q++) { return false; }
    }
    return true;
}
static bool tag(const uint8_t *p, const char *name) { return equal(p, (const uint8_t *)name, 4); }
static unsigned span(unsigned total, unsigned start, unsigned step)
{ return total > start ? (total - start + step - 1) / step : 0; }
static unsigned row_bytes(const struct png *p, unsigned width) { return (width * p->depth * p->channels + 7) / 8; }

static bool png_header(struct png *p, const uint8_t *data)
{
    unsigned w = be32(data), h = be32(data + 4), depth = data[8], color = data[9];
    if (!dimensions(w, h) || data[10] || data[11] || data[12] > 1) { return false; }
    unsigned channels;
    switch (color) {
        case 0:
            channels = 1;
            if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) { return false; }
            break;
        case 3:
            channels = 1;
            if (depth != 1 && depth != 2 && depth != 4 && depth != 8) { return false; }
            break;
        case 2:
        case 4:
        case 6:
            if (depth != 8 && depth != 16) { return false; }
            channels = color == 2 ? 3 : color == 4 ? 2 : 4;
            break;
        default: return false;
    }
    *p = (struct png){.info = {w, h, 0}, .depth = depth, .color = color, .channels = channels, .interlace = data[12]};
    for (unsigned i = 0; i < (p->interlace ? 7u : 1u); ++i) {
        const uint8_t *pass = p->interlace ? adam7[i] : single_pass;
        unsigned width = span(w, pass[0], pass[2]), height = span(h, pass[1], pass[3]);
        if (width && height) { p->raw += (size_t)height * (1 + row_bytes(p, width)); }
    }
    return true;
}

static bool png_scan(const uint8_t *in, size_t bytes, struct png *p, uint8_t *compressed, size_t capacity)
{
    if (bytes < 45 || !equal(in, png_magic, 8)) { return false; }
    bool ended_idat = false, seen_idat = false;
    for (size_t at = 8; bytes - at >= 12;) {
        size_t n = be32(in + at);
        const uint8_t *type = in + at + 4, *data = type + 4;
        if (n > 0x7fffffffu || n > bytes - at - 12 || compression_crc32(type, n + 4) != be32(data + n)) {
            return false;
        }
        if (at == 8) {
            if (!tag(type, "IHDR") || n != 13 || !png_header(p, data)) { return false; }
        } else if (tag(type, "IDAT")) {
            if (ended_idat || (p->color == 3 && !p->palette)) { return false; }
            if (compressed) {
                if (n > capacity - p->idat) { return false; }
                memcpy(compressed + p->idat, data, n);
            }
            p->idat += n;
            seen_idat = true;
        } else {
            ended_idat |= seen_idat;
            if (tag(type, "IEND")) {
                if (n || !p->idat || at + 12 != bytes || p->raw > SIZE_MAX - p->idat) { return false; }
                p->info.scratch = p->raw + p->idat;
                return true;
            }
            if (tag(type, "PLTE")) {
                if (seen_idat || p->palette || p->alpha || p->color == 0 || p->color == 4 || !n || n > 768 || n % 3 ||
                    (p->color == 3 && n / 3 > (1u << p->depth))) {
                    return false;
                }
                p->palette = data;
                p->palette_bytes = n;
            } else if (tag(type, "tRNS")) {
                if (seen_idat || p->alpha || !n ||
                    (p->color == 0       ? n != 2
                         : p->color == 2 ? n != 6
                         : p->color == 3 ? !p->palette || n > p->palette_bytes / 3
                                         : true)) {
                    return false;
                }
                p->alpha = data;
                p->alpha_bytes = n;
            } else if (!(type[0] & 32)) {
                return false;
            }
        }
        at += n + 12;
    }
    return false;
}

static unsigned paeth(unsigned a, unsigned b, unsigned c)
{
    int p = (int)a + (int)b - (int)c;
    int da = p - (int)a, db = p - (int)b, dc = p - (int)c;
    if (da < 0) { da = -da; }
    if (db < 0) { db = -db; }
    if (dc < 0) { dc = -dc; }
    return da <= db && da <= dc ? a : db <= dc ? b : c;
}
static bool unfilter(uint8_t *line, const uint8_t *previous, unsigned bytes, unsigned step, unsigned filter)
{
    if (filter > 4) { return false; }
    for (unsigned i = 0; filter && i < bytes; ++i) {
        unsigned a = i >= step ? line[i - step] : 0, b = previous ? previous[i] : 0;
        unsigned c = previous && i >= step ? previous[i - step] : 0;
        unsigned predictor = filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : paeth(a, b, c);
        line[i] = (uint8_t)(line[i] + predictor);
    }
    return true;
}
static unsigned sample(const uint8_t *line, unsigned index, unsigned depth)
{
    if (depth == 16) { return be16(line + 2 * index); }
    if (depth == 8) { return line[index]; }
    unsigned shift = index * depth;
    return (line[shift / 8] >> (8 - depth - (shift & 7))) & ((1u << depth) - 1);
}
static bool png_pixel(const struct png *p, const uint8_t *line, unsigned x, uint32_t *pixel)
{
    unsigned at = x * p->channels, d = p->depth, limit = (1u << d) - 1, r = sample(line, at, d), g = r, b = r,
             a = limit;
    if (p->color == 3) {
        if (r >= p->palette_bytes / 3) { return false; }
        const uint8_t *entry = p->palette + 3 * r;
        *pixel = (uint32_t)(r < p->alpha_bytes ? p->alpha[r] : 255) << 24 | (uint32_t)entry[0] << 16 |
            (uint32_t)entry[1] << 8 | entry[2];
        return true;
    }
    if (p->color == 2 || p->color == 6) {
        g = sample(line, at + 1, d);
        b = sample(line, at + 2, d);
    }
    if (p->color == 4 || p->color == 6) {
        a = sample(line, at + p->channels - 1, d);
    } else if (p->alpha && r == be16(p->alpha) &&
               (p->color == 0 || (g == be16(p->alpha + 2) && b == be16(p->alpha + 4)))) {
        a = 0;
    }
    *pixel = (a * 255 / limit) << 24 | (r * 255 / limit) << 16 | (g * 255 / limit) << 8 | b * 255 / limit;
    return true;
}
static bool png_pixels(const struct png *p, uint8_t *raw, uint32_t *pixels)
{
    unsigned step = (p->depth * p->channels + 7) / 8;
    for (unsigned i = 0; i < (p->interlace ? 7u : 1u); ++i) {
        const uint8_t *pass = p->interlace ? adam7[i] : single_pass;
        unsigned w = span(p->info.width, pass[0], pass[2]), h = span(p->info.height, pass[1], pass[3]);
        if (!w || !h) { continue; }
        unsigned bytes = row_bytes(p, w);
        uint8_t *previous = NULL;
        for (unsigned y = 0; y < h; ++y) {
            unsigned filter = *raw++;
            if (!unfilter(raw, previous, bytes, step, filter)) { return false; }
            uint32_t *row = pixels + (size_t)(pass[1] + y * pass[3]) * p->info.width + pass[0];
            for (unsigned x = 0; x < w; ++x) {
                if (!png_pixel(p, raw, x, row + x * pass[2])) { return false; }
            }
            previous = raw;
            raw += bytes;
        }
    }
    return true;
}
static bool bmp(const uint8_t *p, size_t bytes, struct image_info *info, uint32_t *pixels, size_t capacity)
{
    if (bytes < 54 || p[0] != 'B' || p[1] != 'M' || le32(p + 14) < 40 || le16(p + 26) != 1 || le32(p + 30)) {
        return false;
    }
    uint32_t w = le32(p + 18), h = le32(p + 22), offset = le32(p + 10), header = le32(p + 14);
    bool top = (h >> 31) != 0;
    if (top) { h = 0 - h; }
    unsigned bits = le16(p + 28);
    if ((bits != 24 && bits != 32) || header > bytes - 14 || (size_t)offset < 14u + (size_t)header || offset > bytes ||
        !dimensions(w, h)) {
        return false;
    }
    unsigned stride = (w * (bits / 8) + 3) & ~3u;
    if ((size_t)h * stride > bytes - offset || (pixels && capacity < (size_t)w * h)) { return false; }
    *info = (struct image_info){w, h, 0};
    if (!pixels) { return true; }
    for (unsigned y = 0; y < h; ++y) {
        const uint8_t *row = p + offset + (size_t)(top ? y : h - 1 - y) * stride;
        for (unsigned x = 0; x < w; ++x, row += bits / 8) {
            pixels[(size_t)y * w + x] = 0xff000000u | (uint32_t)row[2] << 16 | (uint32_t)row[1] << 8 | row[0];
        }
    }
    return true;
}
bool image_probe(const void *in, size_t bytes, struct image_info *info)
{
    if (!in || !info) { return false; }
    struct png p;
    if (!png_scan(in, bytes, &p, NULL, 0)) { return bmp(in, bytes, info, NULL, 0); }
    *info = p.info;
    return true;
}
bool image_decode(const void *in, size_t bytes, uint32_t *pixels, size_t count, void *work, size_t capacity)
{
    if (!in || !pixels) { return false; }
    struct png p;
    if (!png_scan(in, bytes, &p, NULL, 0)) {
        struct image_info info;
        return bmp(in, bytes, &info, pixels, count);
    }
    if (!work || p.info.scratch > capacity || (size_t)p.info.width * p.info.height > count) { return false; }
    if (!png_scan(in, bytes, &p, work, p.idat)) { return false; }
    uint8_t *raw = (uint8_t *)work + p.idat;
    size_t actual;
    return zlib_unpack(work, p.idat, raw, p.raw, &actual) && actual == p.raw && png_pixels(&p, raw, pixels);
}
