/* PBKDF2-HMAC-SHA-256 (RFC 8018 section 5.2) and scrypt (RFC 7914) (task 678).
 * HMAC keeps its keyed inner and outer SHA-256 states, so each PBKDF2
 * iteration costs two compressions instead of four. */
#include "kdf.h"
#include "sha256.h"

struct hmac_key {
    struct sha256 inner, outer;
};

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) { *v++ = 0; }
}

static void hmac_key(struct hmac_key *k, const void *key, size_t bytes)
{
    uint8_t pad[64] = {0};
    if (bytes > 64) {
        struct sha256 s;
        sha256_init(&s);
        sha256_update(&s, key, bytes);
        sha256_final(&s, pad);
        wipe(&s, sizeof(s));
    } else {
        for (size_t i = 0; i < bytes; ++i) { pad[i] = ((const uint8_t *)key)[i]; }
    }
    for (unsigned i = 0; i < 64; ++i) { pad[i] ^= 0x36; }
    sha256_init(&k->inner);
    sha256_update(&k->inner, pad, 64);
    for (unsigned i = 0; i < 64; ++i) { pad[i] ^= 0x36 ^ 0x5c; }
    sha256_init(&k->outer);
    sha256_update(&k->outer, pad, 64);
    wipe(pad, sizeof(pad));
}

/* inner is a copy of k->inner with the message added; it is consumed. */
static void hmac_finish(const struct hmac_key *k, struct sha256 *inner, uint8_t out[32])
{
    uint8_t digest[32];
    sha256_final(inner, digest);
    struct sha256 outer = k->outer;
    sha256_update(&outer, digest, 32);
    sha256_final(&outer, out);
    wipe(digest, sizeof(digest));
    wipe(&outer, sizeof(outer));
}

bool pbkdf2_sha256(
    const void *password, size_t password_bytes, const void *salt, size_t salt_bytes, uint32_t iterations, uint8_t *out,
    size_t bytes)
{
    if (!iterations || !bytes || !out || (!password && password_bytes) || (!salt && salt_bytes) ||
        (bytes - 1) / 32 >= 0xffffffffu) {
        return false;
    }
    struct hmac_key key;
    hmac_key(&key, password, password_bytes);
    /* The salt is hashed once; each block appends only its counter. */
    struct sha256 salted = key.inner, s;
    sha256_update(&salted, salt, salt_bytes);
    uint8_t u[32], t[32];
    for (uint32_t block = 1; bytes; ++block) {
        const uint8_t counter[4] = {
            (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8), (uint8_t)block};
        s = salted;
        sha256_update(&s, counter, 4);
        hmac_finish(&key, &s, u);
        for (unsigned i = 0; i < 32; ++i) { t[i] = u[i]; }
        for (uint32_t round = 1; round < iterations; ++round) {
            s = key.inner;
            sha256_update(&s, u, 32);
            hmac_finish(&key, &s, u);
            for (unsigned i = 0; i < 32; ++i) { t[i] ^= u[i]; }
        }
        size_t take = bytes < 32 ? bytes : 32;
        for (size_t i = 0; i < take; ++i) { out[i] = t[i]; }
        out += take;
        bytes -= take;
    }
    wipe(&key, sizeof(key));
    wipe(&salted, sizeof(salted));
    wipe(&s, sizeof(s));
    wipe(u, sizeof(u));
    wipe(t, sizeof(t));
    return true;
}

size_t scrypt_work_bytes(uint64_t n, uint32_t r, uint32_t p)
{
    if (n < 2 || (n & (n - 1)) || !r || !p || (uint64_t)r * p >= (uint64_t)1 << 30) { return 0; }
    /* RFC 7914: N < 2^(128 * r / 8). */
    if (r < 4 && n >> (16 * r)) { return 0; }
    uint64_t block = 128 * (uint64_t)r, limit = (size_t)-1, extra = (uint64_t)p + 2;
    if (block > limit || n > limit / block || extra > limit / block - n) { return 0; }
    return (size_t)(block * (n + extra));
}

static uint32_t rotl(uint32_t x, unsigned n) { return x << n | x >> (32 - n); }

static void salsa20_8(uint32_t b[16])
{
    uint32_t x[16];
    for (unsigned i = 0; i < 16; ++i) { x[i] = b[i]; }
    for (unsigned i = 0; i < 8; i += 2) {
        x[4] ^= rotl(x[0] + x[12], 7);
        x[8] ^= rotl(x[4] + x[0], 9);
        x[12] ^= rotl(x[8] + x[4], 13);
        x[0] ^= rotl(x[12] + x[8], 18);
        x[9] ^= rotl(x[5] + x[1], 7);
        x[13] ^= rotl(x[9] + x[5], 9);
        x[1] ^= rotl(x[13] + x[9], 13);
        x[5] ^= rotl(x[1] + x[13], 18);
        x[14] ^= rotl(x[10] + x[6], 7);
        x[2] ^= rotl(x[14] + x[10], 9);
        x[6] ^= rotl(x[2] + x[14], 13);
        x[10] ^= rotl(x[6] + x[2], 18);
        x[3] ^= rotl(x[15] + x[11], 7);
        x[7] ^= rotl(x[3] + x[15], 9);
        x[11] ^= rotl(x[7] + x[3], 13);
        x[15] ^= rotl(x[11] + x[7], 18);
        x[1] ^= rotl(x[0] + x[3], 7);
        x[2] ^= rotl(x[1] + x[0], 9);
        x[3] ^= rotl(x[2] + x[1], 13);
        x[0] ^= rotl(x[3] + x[2], 18);
        x[6] ^= rotl(x[5] + x[4], 7);
        x[7] ^= rotl(x[6] + x[5], 9);
        x[4] ^= rotl(x[7] + x[6], 13);
        x[5] ^= rotl(x[4] + x[7], 18);
        x[11] ^= rotl(x[10] + x[9], 7);
        x[8] ^= rotl(x[11] + x[10], 9);
        x[9] ^= rotl(x[8] + x[11], 13);
        x[10] ^= rotl(x[9] + x[8], 18);
        x[12] ^= rotl(x[15] + x[14], 7);
        x[13] ^= rotl(x[12] + x[15], 9);
        x[14] ^= rotl(x[13] + x[12], 13);
        x[15] ^= rotl(x[14] + x[13], 18);
    }
    for (unsigned i = 0; i < 16; ++i) { b[i] += x[i]; }
}

/* scryptBlockMix: b holds 2r 64-byte blocks; y is scratch of the same size. */
static void block_mix(uint32_t *b, uint32_t *y, uint32_t r)
{
    uint32_t t[16];
    for (unsigned k = 0; k < 16; ++k) { t[k] = b[(2 * (size_t)r - 1) * 16 + k]; }
    for (size_t i = 0; i < 2 * (size_t)r; ++i) {
        for (unsigned k = 0; k < 16; ++k) { t[k] ^= b[i * 16 + k]; }
        salsa20_8(t);
        /* Even blocks go to the first half, odd blocks to the second. */
        uint32_t *to = y + ((i & 1) ? r + i / 2 : i / 2) * 16;
        for (unsigned k = 0; k < 16; ++k) { to[k] = t[k]; }
    }
    for (size_t k = 0; k < 32 * (size_t)r; ++k) { b[k] = y[k]; }
}

static void ro_mix(uint8_t *b, uint64_t n, uint32_t r, uint32_t *v, uint32_t *x, uint32_t *y)
{
    size_t words = 32 * (size_t)r;
    for (size_t k = 0; k < words; ++k) {
        const uint8_t *p = b + 4 * k;
        x[k] = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    }
    for (uint64_t i = 0; i < n; ++i) {
        uint32_t *to = v + (size_t)i * words;
        for (size_t k = 0; k < words; ++k) { to[k] = x[k]; }
        block_mix(x, y, r);
    }
    for (uint64_t i = 0; i < n; ++i) {
        /* Integerify: the first 64 bits of the last 64-byte block, little-endian. */
        const uint32_t *last = x + (2 * (size_t)r - 1) * 16;
        uint64_t j = ((uint64_t)last[1] << 32 | last[0]) & (n - 1);
        const uint32_t *from = v + (size_t)j * words;
        for (size_t k = 0; k < words; ++k) { x[k] ^= from[k]; }
        block_mix(x, y, r);
    }
    for (size_t k = 0; k < words; ++k) {
        uint8_t *p = b + 4 * k;
        for (unsigned e = 0; e < 4; ++e) { p[e] = (uint8_t)(x[k] >> 8 * e); }
    }
}

bool scrypt(
    const void *password, size_t password_bytes, const void *salt, size_t salt_bytes, uint64_t n, uint32_t r,
    uint32_t p, void *work, size_t work_bytes, uint8_t *out, size_t bytes)
{
    size_t need = scrypt_work_bytes(n, r, p);
    if (!need || !work || work_bytes < need || (uintptr_t)work % 4 || !out || !bytes) { return false; }
    size_t words = 32 * (size_t)r, block = 128 * (size_t)r;
    uint32_t *v = work, *x = v + words * (size_t)n, *y = x + words;
    uint8_t *b = (uint8_t *)(y + words);
    bool ok = pbkdf2_sha256(password, password_bytes, salt, salt_bytes, 1, b, block * p);
    for (uint32_t i = 0; ok && i < p; ++i) { ro_mix(b + block * i, n, r, v, x, y); }
    ok = ok && pbkdf2_sha256(password, password_bytes, b, block * p, 1, out, bytes);
    wipe(work, need);
    return ok;
}
