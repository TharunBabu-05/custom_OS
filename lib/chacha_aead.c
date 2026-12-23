
#include "chacha_aead.h"
#include "crypto.h"
#include <string.h>

static uint32_t load32(const uint8_t *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void store32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (uint8_t)(v >> (8 * i)); }
}
static uint32_t rotate(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
static void quarter(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a += *b;
    *d = rotate(*d ^ *a, 16);
    *c += *d;
    *b = rotate(*b ^ *c, 12);
    *a += *b;
    *d = rotate(*d ^ *a, 8);
    *c += *d;
    *b = rotate(*b ^ *c, 7);
}
static void block(const uint8_t key[32], const uint8_t nonce[12], uint32_t count, uint8_t out[64])
{
    uint32_t initial[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574}, x[16];
    for (unsigned i = 0; i < 8; ++i) { initial[4 + i] = load32(key + 4 * i); }
    initial[12] = count;
    for (unsigned i = 0; i < 3; ++i) { initial[13 + i] = load32(nonce + 4 * i); }
    memcpy(x, initial, sizeof(x));
    for (unsigned i = 0; i < 10; ++i) {
        for (unsigned j = 0; j < 4; ++j) { quarter(x + j, x + 4 + j, x + 8 + j, x + 12 + j); }
        for (unsigned j = 0; j < 4; ++j) {
            quarter(x + j, x + 4 + (j + 1) % 4, x + 8 + (j + 2) % 4, x + 12 + (j + 3) % 4);
        }
    }
    for (unsigned i = 0; i < 16; ++i) { store32(out + 4 * i, x[i] + initial[i]); }
    crypto_wipe(x, sizeof(x));
    crypto_wipe(initial, sizeof(initial));
}
struct poly {
    uint32_t r[5], h[5], pad[4];
};
static void multiply(struct poly *p, const uint8_t text[16])
{
    const uint32_t mask = 0x3ffffff;
    p->h[0] += load32(text) & mask;
    p->h[1] += (load32(text + 3) >> 2) & mask;
    p->h[2] += (load32(text + 6) >> 4) & mask;
    p->h[3] += (load32(text + 9) >> 6) & mask;
    p->h[4] += (load32(text + 12) >> 8) | (1u << 24);
    uint64_t sum[5] = {0};
    for (unsigned i = 0; i < 5; ++i) {
        for (unsigned j = 0; j < 5; ++j) {
            unsigned power = i + j;
            sum[power % 5] += (uint64_t)p->h[i] * p->r[j] * (power >= 5 ? 5u : 1u);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        sum[i + 1] += sum[i] >> 26;
        p->h[i] = (uint32_t)sum[i] & mask;
    }
    p->h[4] = (uint32_t)sum[4] & mask;
    p->h[0] += (uint32_t)(sum[4] >> 26) * 5;
    p->h[1] += p->h[0] >> 26;
    p->h[0] &= mask;
}
static void padded(struct poly *p, const uint8_t *data, size_t length)
{
    while (length >= 16) {
        multiply(p, data);
        data += 16;
        length -= 16;
    }
    if (length) {
        uint8_t tail[16] = {0};
        memcpy(tail, data, length);
        multiply(p, tail);
    }
}
static void
mac(const uint8_t key[32], const uint8_t nonce[12], const void *aad, size_t aad_bytes, const void *text, size_t bytes,
    uint8_t tag[16])
{
    uint8_t derived[64], length[16];
    block(key, nonce, 0, derived);
    struct poly p = {
        .r = {
            load32(derived) & 0x3ffffff, (load32(derived + 3) >> 2) & 0x3ffff03, (load32(derived + 6) >> 4) & 0x3ffc0ff,
            (load32(derived + 9) >> 6) & 0x3f03fff, (load32(derived + 12) >> 8) & 0x00fffff}};
    for (unsigned i = 0; i < 4; ++i) { p.pad[i] = load32(derived + 16 + 4 * i); }
    padded(&p, aad, aad_bytes);
    padded(&p, text, bytes);
    for (unsigned i = 0; i < 8; ++i) {
        length[i] = (uint8_t)((uint64_t)aad_bytes >> (8 * i));
        length[8 + i] = (uint8_t)((uint64_t)bytes >> (8 * i));
    }
    multiply(&p, length);
    const uint32_t mask = 0x3ffffff;
    for (unsigned i = 1; i < 4; ++i) {
        p.h[i + 1] += p.h[i] >> 26;
        p.h[i] &= mask;
    }
    p.h[0] += (p.h[4] >> 26) * 5;
    p.h[4] &= mask;
    for (unsigned i = 0; i < 4; ++i) {
        p.h[i + 1] += p.h[i] >> 26;
        p.h[i] &= mask;
    }
    uint32_t g[5] = {p.h[0] + 5};
    for (unsigned i = 0; i < 4; ++i) {
        g[i + 1] = p.h[i + 1] + (g[i] >> 26);
        g[i] &= mask;
    }
    g[4] -= 1u << 26;
    uint32_t use_g = (g[4] >> 31) - 1;
    for (unsigned i = 0; i < 5; ++i) { p.h[i] = (p.h[i] & ~use_g) | (g[i] & use_g); }
    uint32_t compact[] = {
        p.h[0] | p.h[1] << 26, p.h[1] >> 6 | p.h[2] << 20, p.h[2] >> 12 | p.h[3] << 14, p.h[3] >> 18 | p.h[4] << 8};
    uint64_t sum = 0;
    for (unsigned i = 0; i < 4; ++i) {
        sum = (sum >> 32) + compact[i] + p.pad[i];
        store32(tag + 4 * i, (uint32_t)sum);
    }
    crypto_wipe(derived, sizeof(derived));
    crypto_wipe(&p, sizeof(p));
}
static void crypt(const uint8_t key[32], const uint8_t nonce[12], uint8_t *data, size_t bytes)
{
    uint8_t mask[64];
    uint32_t counter = 1;
    while (bytes) {
        block(key, nonce, counter++, mask);
        size_t n = bytes < sizeof(mask) ? bytes : sizeof(mask);
        for (size_t i = 0; i < n; ++i) { data[i] ^= mask[i]; }
        data += n;
        bytes -= n;
    }
    crypto_wipe(mask, sizeof(mask));
}
void chacha_seal(
    const uint8_t key[32], const uint8_t nonce[12], const void *aad, size_t aad_bytes, void *text, size_t bytes,
    uint8_t tag[16])
{
    crypt(key, nonce, text, bytes);
    mac(key, nonce, aad, aad_bytes, text, bytes, tag);
}
bool chacha_open(
    const uint8_t key[32], const uint8_t nonce[12], const void *aad, size_t aad_bytes, void *text, size_t bytes,
    const uint8_t tag[16])
{
    uint8_t expected[16];
    mac(key, nonce, aad, aad_bytes, text, bytes, expected);
    bool valid = crypto_equal(expected, tag, sizeof(expected));
    crypto_wipe(expected, sizeof(expected));
    if (valid) { crypt(key, nonce, text, bytes); }
    return valid;
}
