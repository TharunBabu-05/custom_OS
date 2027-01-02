/* BLAKE2b, RFC 7693 (task 677). */
#include "blake2b.h"
#include <stdbool.h>

static const uint64_t IV[8] = {0x6a09e667f3bcc908u, 0xbb67ae8584caa73bu, 0x3c6ef372fe94f82bu, 0xa54ff53a5f1d36f1u,
                               0x510e527fade682d1u, 0x9b05688c2b3e6c1fu, 0x1f83d9abfb41bd6bu, 0x5be0cd19137e2179u};
static const uint8_t SIGMA[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4}, {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13}, {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11}, {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5}, {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3}};

static uint64_t rotr(uint64_t x, int n) { return x >> n | x << (64 - n); }
static uint64_t load64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) { v = v << 8 | p[i]; }
    return v;
}

#define G(a, b, c, d, x, y) \
    do { \
        v[a] = v[a] + v[b] + (x); \
        v[d] = rotr(v[d] ^ v[a], 32); \
        v[c] = v[c] + v[d]; \
        v[b] = rotr(v[b] ^ v[c], 24); \
        v[a] = v[a] + v[b] + (y); \
        v[d] = rotr(v[d] ^ v[a], 16); \
        v[c] = v[c] + v[d]; \
        v[b] = rotr(v[b] ^ v[c], 63); \
    } while (0)

static void compress(struct blake2b *s, const uint8_t *block, bool last)
{
    uint64_t m[16], v[16];
    for (int i = 0; i < 16; ++i) { m[i] = load64(block + 8 * i); }
    for (int i = 0; i < 8; ++i) {
        v[i] = s->h[i];
        v[i + 8] = IV[i];
    }
    v[12] ^= s->t[0];
    v[13] ^= s->t[1];
    if (last) { v[14] = ~v[14]; }
    for (int r = 0; r < 12; ++r) {
        const uint8_t *z = SIGMA[r];
        G(0, 4, 8, 12, m[z[0]], m[z[1]]);
        G(1, 5, 9, 13, m[z[2]], m[z[3]]);
        G(2, 6, 10, 14, m[z[4]], m[z[5]]);
        G(3, 7, 11, 15, m[z[6]], m[z[7]]);
        G(0, 5, 10, 15, m[z[8]], m[z[9]]);
        G(1, 6, 11, 12, m[z[10]], m[z[11]]);
        G(2, 7, 8, 13, m[z[12]], m[z[13]]);
        G(3, 4, 9, 14, m[z[14]], m[z[15]]);
    }
    for (int i = 0; i < 8; ++i) { s->h[i] ^= v[i] ^ v[i + 8]; }
}

static void advance(struct blake2b *s, size_t bytes)
{
    s->t[0] += bytes;
    if (s->t[0] < bytes) { ++s->t[1]; }
}

void blake2b_init(struct blake2b *s, size_t out_bytes, const void *key, size_t key_bytes)
{
    if (!out_bytes || out_bytes > 64) { out_bytes = 64; }
    if (key_bytes > 64) { key_bytes = 64; }
    for (int i = 0; i < 8; ++i) { s->h[i] = IV[i]; }
    s->h[0] ^= 0x01010000u ^ (uint64_t)key_bytes << 8 ^ out_bytes;
    s->t[0] = s->t[1] = 0;
    s->used = 0;
    s->out_bytes = out_bytes;
    if (key_bytes) {
        for (size_t i = 0; i < 128; ++i) { s->buffer[i] = i < key_bytes ? ((const uint8_t *)key)[i] : 0; }
        s->used = 128;
    }
}

void blake2b_update(struct blake2b *s, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    while (bytes) {
        /* The last block is compressed in final, with the finalization flag. */
        if (s->used == 128) {
            advance(s, 128);
            compress(s, s->buffer, false);
            s->used = 0;
        }
        size_t take = 128 - s->used < bytes ? 128 - s->used : bytes;
        for (size_t i = 0; i < take; ++i) { s->buffer[s->used + i] = p[i]; }
        s->used += take;
        p += take;
        bytes -= take;
    }
}

void blake2b_final(struct blake2b *s, uint8_t *out)
{
    advance(s, s->used);
    for (size_t i = s->used; i < 128; ++i) { s->buffer[i] = 0; }
    compress(s, s->buffer, true);
    for (size_t i = 0; i < s->out_bytes; ++i) { out[i] = (uint8_t)(s->h[i / 8] >> (8 * (i % 8))); }
}

void blake2b(uint8_t *out, size_t out_bytes, const void *key, size_t key_bytes, const void *data, size_t bytes)
{
    struct blake2b s;
    blake2b_init(&s, out_bytes, key, key_bytes);
    blake2b_update(&s, data, bytes);
    blake2b_final(&s, out);
}
