/* BLAKE2s (RFC 7693). */
#include "blake2s.h"
#include <stdbool.h>

static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
static const uint8_t sigma[10][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4}, {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13}, {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11}, {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5}, {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0}};

static uint32_t rotr(uint32_t x, unsigned n) { return x >> n | x << (32 - n); }
static uint32_t load32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void compress(struct blake2s *s, bool last)
{
    uint32_t m[16], v[16];
    for (unsigned i = 0; i < 16; ++i) { m[i] = load32(s->buffer + 4 * i); }
    for (unsigned i = 0; i < 8; ++i) {
        v[i] = s->h[i];
        v[i + 8] = iv[i];
    }
    v[12] ^= s->t[0];
    v[13] ^= s->t[1];
    if (last) { v[14] = ~v[14]; }
#define G(a, b, c, d, x, y) \
    do { \
        v[a] = v[a] + v[b] + (x); \
        v[d] = rotr(v[d] ^ v[a], 16); \
        v[c] = v[c] + v[d]; \
        v[b] = rotr(v[b] ^ v[c], 12); \
        v[a] = v[a] + v[b] + (y); \
        v[d] = rotr(v[d] ^ v[a], 8); \
        v[c] = v[c] + v[d]; \
        v[b] = rotr(v[b] ^ v[c], 7); \
    } while (0)
    for (unsigned r = 0; r < 10; ++r) {
        const uint8_t *z = sigma[r];
        G(0, 4, 8, 12, m[z[0]], m[z[1]]);
        G(1, 5, 9, 13, m[z[2]], m[z[3]]);
        G(2, 6, 10, 14, m[z[4]], m[z[5]]);
        G(3, 7, 11, 15, m[z[6]], m[z[7]]);
        G(0, 5, 10, 15, m[z[8]], m[z[9]]);
        G(1, 6, 11, 12, m[z[10]], m[z[11]]);
        G(2, 7, 8, 13, m[z[12]], m[z[13]]);
        G(3, 4, 9, 14, m[z[14]], m[z[15]]);
    }
#undef G
    for (unsigned i = 0; i < 8; ++i) { s->h[i] ^= v[i] ^ v[i + 8]; }
}

void blake2s_init(struct blake2s *s, size_t out_bytes, const void *key, size_t key_bytes)
{
    if (!out_bytes || out_bytes > 32) { out_bytes = 32; }
    if (key_bytes > 32) { key_bytes = 32; }
    for (unsigned i = 0; i < 8; ++i) { s->h[i] = iv[i]; }
    s->h[0] ^= 0x01010000u ^ (uint32_t)key_bytes << 8 ^ (uint32_t)out_bytes;
    s->t[0] = s->t[1] = 0;
    s->used = 0;
    s->out_bytes = out_bytes;
    for (unsigned i = 0; i < 64; ++i) { s->buffer[i] = 0; }
    if (key_bytes) {
        const uint8_t *k = key;
        for (size_t i = 0; i < key_bytes; ++i) { s->buffer[i] = k[i]; }
        s->used = 64;
    }
}

void blake2s_update(struct blake2s *s, const void *data, size_t bytes)
{
    const uint8_t *in = data;
    while (bytes) {
        if (s->used == 64) { /* only compress a full block once more input follows */
            s->t[0] += 64;
            if (s->t[0] < 64) { ++s->t[1]; }
            compress(s, false);
            s->used = 0;
        }
        size_t take = 64 - s->used;
        if (take > bytes) { take = bytes; }
        for (size_t i = 0; i < take; ++i) { s->buffer[s->used + i] = in[i]; }
        s->used += take;
        in += take;
        bytes -= take;
    }
}

void blake2s_final(struct blake2s *s, uint8_t *out)
{
    s->t[0] += (uint32_t)s->used;
    if (s->t[0] < s->used) { ++s->t[1]; }
    for (size_t i = s->used; i < 64; ++i) { s->buffer[i] = 0; }
    compress(s, true);
    for (size_t i = 0; i < s->out_bytes; ++i) { out[i] = (uint8_t)(s->h[i / 4] >> (8 * (i % 4))); }
    for (unsigned i = 0; i < 8; ++i) { s->h[i] = 0; }
}

void blake2s(uint8_t *out, size_t out_bytes, const void *key, size_t key_bytes, const void *data, size_t bytes)
{
    struct blake2s s;
    blake2s_init(&s, out_bytes, key, key_bytes);
    blake2s_update(&s, data, bytes);
    blake2s_final(&s, out);
}
