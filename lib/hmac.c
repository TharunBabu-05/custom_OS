/* HMAC (RFC 2104) over SHA-256, SHA-384 and SHA-512, and HKDF (RFC 5869)
 * (task 679). SHA-384 and SHA-512 share one state type and update. */
#include "hmac.h"

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) { *v++ = 0; }
}

size_t hmac_size(enum hmac_hash hash)
{
    switch (hash) {
        case HMAC_SHA256: return 32;
        case HMAC_SHA384: return 48;
        case HMAC_SHA512: return 64;
    }
    return 0;
}

static size_t block_size(unsigned hash) { return hash == HMAC_SHA256 ? 64 : 128; }

static void start(unsigned hash, struct hmac *s, bool outer)
{
    if (hash == HMAC_SHA256) {
        sha256_init(outer ? &s->outer.s256 : &s->inner.s256);
    } else if (hash == HMAC_SHA384) {
        sha384_init(outer ? &s->outer.s512 : &s->inner.s512);
    } else {
        sha512_init(outer ? &s->outer.s512 : &s->inner.s512);
    }
}

static void add(unsigned hash, struct hmac *s, bool outer, const void *data, size_t bytes)
{
    if (hash == HMAC_SHA256) {
        sha256_update(outer ? &s->outer.s256 : &s->inner.s256, data, bytes);
    } else {
        sha384_update(outer ? &s->outer.s512 : &s->inner.s512, data, bytes);
    }
}

static void finish(unsigned hash, struct hmac *s, bool outer, uint8_t *out)
{
    if (hash == HMAC_SHA256) {
        sha256_final(outer ? &s->outer.s256 : &s->inner.s256, out);
    } else if (hash == HMAC_SHA384) {
        sha384_final(outer ? &s->outer.s512 : &s->inner.s512, out);
    } else {
        sha512_final(outer ? &s->outer.s512 : &s->inner.s512, out);
    }
}

bool hmac_init(struct hmac *s, enum hmac_hash hash, const void *key, size_t key_bytes)
{
    if (!s || !hmac_size(hash) || (!key && key_bytes)) { return false; }
    size_t block = block_size(hash);
    uint8_t pad[128] = {0};
    s->hash = hash;
    if (key_bytes > block) {
        /* A long key is replaced by its digest; the inner state hashes it. */
        start(hash, s, false);
        add(hash, s, false, key, key_bytes);
        finish(hash, s, false, pad);
    } else {
        for (size_t i = 0; i < key_bytes; ++i) { pad[i] = ((const uint8_t *)key)[i]; }
    }
    for (size_t i = 0; i < block; ++i) { pad[i] ^= 0x36; }
    start(hash, s, false);
    add(hash, s, false, pad, block);
    for (size_t i = 0; i < block; ++i) { pad[i] ^= 0x36 ^ 0x5c; }
    start(hash, s, true);
    add(hash, s, true, pad, block);
    wipe(pad, sizeof(pad));
    return true;
}

void hmac_update(struct hmac *s, const void *data, size_t bytes)
{
    if (bytes) { add(s->hash, s, false, data, bytes); }
}

void hmac_final(struct hmac *s, uint8_t *out)
{
    uint8_t digest[HMAC_MAX_BYTES];
    size_t n = hmac_size(s->hash);
    finish(s->hash, s, false, digest);
    add(s->hash, s, true, digest, n);
    finish(s->hash, s, true, out);
    wipe(digest, sizeof(digest));
    wipe(s, sizeof(*s));
}

bool hmac(enum hmac_hash hash, const void *key, size_t key_bytes, const void *data, size_t bytes, uint8_t *out)
{
    struct hmac s;
    if (!out || (!data && bytes) || !hmac_init(&s, hash, key, key_bytes)) { return false; }
    hmac_update(&s, data, bytes);
    hmac_final(&s, out);
    return true;
}

bool hkdf_extract(
    enum hmac_hash hash, const void *salt, size_t salt_bytes, const void *ikm, size_t ikm_bytes, uint8_t *prk)
{
    static const uint8_t zeros[HMAC_MAX_BYTES];
    if (!prk || (!salt && salt_bytes)) { return false; }
    return salt_bytes ? hmac(hash, salt, salt_bytes, ikm, ikm_bytes, prk)
                      : hmac(hash, zeros, hmac_size(hash), ikm, ikm_bytes, prk);
}

bool hkdf_expand(
    enum hmac_hash hash, const void *prk, size_t prk_bytes, const void *info, size_t info_bytes, uint8_t *out,
    size_t bytes)
{
    size_t n = hmac_size(hash);
    if (!n || !prk || prk_bytes < n || (!info && info_bytes) || !out || !bytes || bytes > 255 * n) { return false; }
    struct hmac key, s;
    uint8_t t[HMAC_MAX_BYTES];
    hmac_init(&key, hash, prk, prk_bytes);
    for (uint8_t counter = 1; bytes; ++counter) {
        /* T(i) = HMAC(PRK, T(i-1) | info | i), with T(0) empty. */
        s = key;
        if (counter > 1) { hmac_update(&s, t, n); }
        hmac_update(&s, info, info_bytes);
        hmac_update(&s, &counter, 1);
        hmac_final(&s, t);
        size_t take = bytes < n ? bytes : n;
        for (size_t i = 0; i < take; ++i) { out[i] = t[i]; }
        out += take;
        bytes -= take;
    }
    wipe(&key, sizeof(key));
    wipe(t, sizeof(t));
    return true;
}

bool hkdf(
    enum hmac_hash hash, const void *salt, size_t salt_bytes, const void *ikm, size_t ikm_bytes, const void *info,
    size_t info_bytes, uint8_t *out, size_t bytes)
{
    uint8_t prk[HMAC_MAX_BYTES];
    bool ok = hmac_size(hash) && bytes && bytes <= 255 * hmac_size(hash) &&
        hkdf_extract(hash, salt, salt_bytes, ikm, ikm_bytes, prk) &&
        hkdf_expand(hash, prk, hmac_size(hash), info, info_bytes, out, bytes);
    wipe(prk, sizeof(prk));
    return ok;
}
