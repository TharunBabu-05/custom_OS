/* Netpbm and BMP readers and writers (task 674); see image_pnm.h. */
#include "image_pnm.h"

enum { MAX_SIDE = 16384 };

struct cursor {
    const unsigned char *p;
    size_t n, at;
};

static void skip_space(struct cursor *c)
{
    while (c->at < c->n) {
        unsigned char ch = c->p[c->at];
        if (ch == '#') {
            while (c->at < c->n && c->p[c->at] != '\n') { ++c->at; }
        } else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f') {
            ++c->at;
        } else {
            return;
        }
    }
}

static bool number(struct cursor *c, uint32_t *value, uint32_t limit)
{
    skip_space(c);
    uint32_t v = 0;
    size_t start = c->at;
    while (c->at < c->n && c->p[c->at] >= '0' && c->p[c->at] <= '9') {
        v = v * 10 + (uint32_t)(c->p[c->at++] - '0');
        if (v > limit) { return false; }
    }
    *value = v;
    return c->at > start;
}

static uint32_t luminance(uint32_t px)
{
    uint32_t r = px >> 16 & 255, g = px >> 8 & 255, b = px & 255;
    return (r * 299 + g * 587 + b * 114 + 500) / 1000;
}
static uint32_t gray(uint32_t v) { return 0xff000000u | v << 16 | v << 8 | v; }
static uint32_t scale(uint32_t v, uint32_t maxval) { return maxval == 255 ? v : (v * 255 + maxval / 2) / maxval; }

bool pnm_read(
    const unsigned char *data, size_t bytes, uint32_t *pixels, size_t capacity, uint32_t *width, uint32_t *height)
{
    struct cursor c = {data, bytes, 2};
    if (bytes < 3 || data[0] != 'P' || data[1] < '1' || data[1] > '6') { return false; }
    char kind = (char)data[1];
    uint32_t w, h, maxval = 1;
    if (!number(&c, &w, MAX_SIDE) || !number(&c, &h, MAX_SIDE) || !w || !h || (uint64_t)w * h > capacity) {
        return false;
    }
    bool bitmap = kind == '1' || kind == '4';
    if (!bitmap && (!number(&c, &maxval, 65535) || !maxval)) { return false; }
    bool plain = kind <= '3', colour = kind == '3' || kind == '6';
    if (!plain) {
        /* Exactly one whitespace byte separates the header from raw samples. */
        if (c.at >= c.n) { return false; }
        ++c.at;
    }
    unsigned sample_bytes = maxval > 255 ? 2 : 1;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v[3] = {0};
            if (bitmap) {
                if (plain) {
                    skip_space(&c);
                    if (c.at >= c.n || (c.p[c.at] != '0' && c.p[c.at] != '1')) { return false; }
                    v[0] = c.p[c.at++] == '0';
                } else {
                    size_t row = ((size_t)w + 7) / 8, at = c.at + y * row + x / 8;
                    if (at >= c.n) { return false; }
                    v[0] = !(c.p[at] >> (7 - x % 8) & 1);
                }
                pixels[(size_t)y * w + x] = v[0] ? 0xffffffffu : 0xff000000u;
                continue;
            }
            unsigned channels = colour ? 3 : 1;
            for (unsigned k = 0; k < channels; ++k) {
                if (plain) {
                    if (!number(&c, &v[k], maxval)) { return false; }
                } else {
                    if (c.at + sample_bytes > c.n) { return false; }
                    v[k] = sample_bytes == 2 ? (uint32_t)c.p[c.at] << 8 | c.p[c.at + 1] : c.p[c.at];
                    c.at += sample_bytes;
                    if (v[k] > maxval) { return false; }
                }
                v[k] = scale(v[k], maxval);
            }
            pixels[(size_t)y * w + x] = colour ? 0xff000000u | v[0] << 16 | v[1] << 8 | v[2] : gray(v[0]);
        }
    }
    *width = w;
    *height = h;
    return true;
}

struct writer {
    unsigned char *out;
    size_t used, capacity;
    bool full;
};
static void put(struct writer *w, const char *s, size_t n)
{
    if (n > w->capacity - w->used) {
        w->full = true;
        return;
    }
    for (size_t i = 0; i < n; ++i) { w->out[w->used + i] = (unsigned char)s[i]; }
    w->used += n;
}
static void put_number(struct writer *w, uint32_t v, char after)
{
    char digits[12];
    size_t n = sizeof(digits);
    digits[--n] = after;
    do {
        digits[--n] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    put(w, digits + n, sizeof(digits) - n);
}

size_t
pnm_write(char kind, const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity)
{
    if (kind < '1' || kind > '6') { return 0; }
    struct writer w = {out, 0, capacity, false};
    char magic[3] = {'P', kind, '\n'};
    put(&w, magic, 3);
    put_number(&w, width, ' ');
    put_number(&w, height, '\n');
    if (kind != '1' && kind != '4') { put(&w, "255\n", 4); }
    for (uint32_t y = 0; y < height && !w.full; ++y) {
        unsigned char bits = 0;
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t px = pixels[(size_t)y * width + x], lum = luminance(px);
            unsigned char rgb[3] = {(unsigned char)(px >> 16), (unsigned char)(px >> 8), (unsigned char)px};
            switch (kind) {
                case '1': put(&w, lum < 128 ? "1" : "0", 1); break;
                case '2': put_number(&w, lum, ' '); break;
                case '3':
                    put_number(&w, rgb[0], ' ');
                    put_number(&w, rgb[1], ' ');
                    put_number(&w, rgb[2], ' ');
                    break;
                case '4':
                    bits = (unsigned char)(bits | (lum < 128) << (7 - x % 8));
                    if (x % 8 == 7 || x + 1 == width) {
                        put(&w, (const char *)&bits, 1);
                        bits = 0;
                    }
                    break;
                case '5': {
                    char g = (char)lum;
                    put(&w, &g, 1);
                    break;
                }
                default: put(&w, (const char *)rgb, 3); break;
            }
        }
        if (kind <= '3') { put(&w, "\n", 1); }
    }
    return w.full ? 0 : w.used;
}

static uint32_t le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p + 2) << 16; }

bool bmp_read(
    const unsigned char *data, size_t bytes, uint32_t *pixels, size_t capacity, uint32_t *width, uint32_t *height)
{
    if (bytes < 54 || data[0] != 'B' || data[1] != 'M') { return false; }
    uint32_t offset = le32(data + 10), header = le32(data + 14), bpp = le16(data + 28), compression = le32(data + 30);
    int32_t w = (int32_t)le32(data + 18), h = (int32_t)le32(data + 22);
    bool top_down = h < 0;
    if (top_down) { h = -h; }
    if (header < 40 || w <= 0 || h <= 0 || w > MAX_SIDE || h > MAX_SIDE || (uint64_t)w * (uint64_t)h > capacity ||
        (bpp != 24 && bpp != 32) || (compression != 0 && !(compression == 3 && bpp == 32))) {
        return false;
    }
    size_t stride = ((size_t)w * (bpp / 8) + 3) & ~(size_t)3;
    if (offset > bytes || stride * (size_t)h > bytes - offset) { return false; }
    for (int32_t y = 0; y < h; ++y) {
        const unsigned char *row = data + offset + stride * (size_t)(top_down ? y : h - 1 - y);
        for (int32_t x = 0; x < w; ++x) {
            const unsigned char *p = row + (size_t)x * (bpp / 8);
            pixels[(size_t)y * (size_t)w + (size_t)x] = 0xff000000u | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        }
    }
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return true;
}

static void put32(unsigned char *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) { p[i] = (unsigned char)(v >> (8 * i)); }
}

size_t bmp_write(const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity)
{
    size_t stride = ((size_t)width * 3 + 3) & ~(size_t)3, size = 54 + stride * height;
    if (!width || !height || size > capacity) { return 0; }
    for (size_t i = 0; i < 54; ++i) { out[i] = 0; }
    out[0] = 'B';
    out[1] = 'M';
    put32(out + 2, (uint32_t)size);
    put32(out + 10, 54);
    put32(out + 14, 40);
    put32(out + 18, width);
    put32(out + 22, height);
    out[26] = 1;
    out[28] = 24;
    put32(out + 34, (uint32_t)(stride * height));
    put32(out + 38, 2835);
    put32(out + 42, 2835);
    for (uint32_t y = 0; y < height; ++y) {
        unsigned char *row = out + 54 + stride * (height - 1 - y);
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t px = pixels[(size_t)y * width + x];
            row[3 * x] = (unsigned char)px;
            row[3 * x + 1] = (unsigned char)(px >> 8);
            row[3 * x + 2] = (unsigned char)(px >> 16);
        }
        for (size_t k = (size_t)width * 3; k < stride; ++k) { row[k] = 0; }
    }
    return size;
}
