#include "tls13_keys.h"
#include "crypto.h"
#include "sha384.h"
#include <string.h>

void tls13_hash(const void *data, size_t bytes, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, bytes);
    sha256_final(&hash, digest);
}

size_t tls13_hash_size(unsigned suite)
{
    switch (suite) {
        case TLS13_AES_128_GCM_SHA256:
        case TLS13_CHACHA20_POLY1305_SHA256: return 32;
        case TLS13_AES_256_GCM_SHA384: return 48;
        default: return 0;
    }
}

void tls13_suite_hash(unsigned suite, const void *data, size_t bytes, unsigned char *out)
{
    if (suite == TLS13_AES_256_GCM_SHA384) {
        struct sha384 hash;
        sha384_init(&hash);
        sha384_update(&hash, data, bytes);
        sha384_final(&hash, out);
    } else if (suite == TLS13_AES_128_GCM_SHA256 || suite == TLS13_CHACHA20_POLY1305_SHA256) {
        tls13_hash(data, bytes, out);
    }
}

/* The TLS schedule always uses a digest-length HMAC key. */
static bool
mac(unsigned suite, const unsigned char *key, const struct crypto_span *spans, size_t count, unsigned char *out)
{
    if (suite == TLS13_AES_128_GCM_SHA256 || suite == TLS13_CHACHA20_POLY1305_SHA256) {
        return hmac_sha256(key, 32, spans, count, out);
    }
    unsigned char pad[128], inner[48];
    struct sha384 hash;
    memset(pad, 0x36, sizeof(pad));
    for (unsigned i = 0; i < 48; ++i) { pad[i] ^= key[i]; }
    sha384_init(&hash);
    sha384_update(&hash, pad, sizeof(pad));
    for (size_t i = 0; i < count; ++i) { sha384_update(&hash, spans[i].data, spans[i].length); }
    sha384_final(&hash, inner);
    for (unsigned i = 0; i < sizeof(pad); ++i) { pad[i] ^= 0x36 ^ 0x5c; }
    sha384_init(&hash);
    sha384_update(&hash, pad, sizeof(pad));
    sha384_update(&hash, inner, sizeof(inner));
    sha384_final(&hash, out);
    crypto_wipe(inner, sizeof(inner));
    crypto_wipe(pad, sizeof(pad));
    return true;
}

bool tls13_suite_expand(
    unsigned suite, const unsigned char *secret, const char *label, const void *context, size_t context_bytes,
    void *out, size_t bytes)
{
    unsigned char info[3 + 6 + 16 + 1 + TLS13_HASH_MAX] = {0, 0, 0, 't', 'l', 's', '1', '3', ' '};
    size_t hash_bytes = tls13_hash_size(suite);
    if (!hash_bytes || !secret || !label || context_bytes > hash_bytes || (!context && context_bytes) || !out ||
        bytes > hash_bytes) {
        return false;
    }
    size_t label_bytes = 0;
    while (label[label_bytes]) {
        if (label_bytes == 16) { return false; }
        info[9 + label_bytes] = (unsigned char)label[label_bytes];
        ++label_bytes;
    }
    if (!label_bytes) { return false; }
    info[1] = (unsigned char)bytes;
    info[2] = (unsigned char)(6 + label_bytes);
    size_t at = 9 + label_bytes;
    info[at++] = (unsigned char)context_bytes;
    for (size_t i = 0; i < context_bytes; ++i) { info[at++] = ((const unsigned char *)context)[i]; }
    /* All labels in this profile fit in one HKDF-Expand block. */
    const unsigned char counter = 1;
    const struct crypto_span spans[] = {{info, at}, {&counter, 1}};
    unsigned char block[TLS13_HASH_MAX];
    bool valid = mac(suite, secret, spans, 2, block);
    if (valid) { memcpy(out, block, bytes); }
    crypto_wipe(block, sizeof(block));
    return valid;
}

bool tls13_suite_finished(unsigned suite, const unsigned char *secret, const unsigned char *digest, unsigned char *out)
{
    unsigned char key[TLS13_HASH_MAX];
    size_t bytes = tls13_hash_size(suite);
    const struct crypto_span message = {digest, bytes};
    bool valid =
        tls13_suite_expand(suite, secret, "finished", NULL, 0, key, bytes) && mac(suite, key, &message, 1, out);
    crypto_wipe(key, sizeof(key));
    return valid;
}

bool tls13_psk_binder(unsigned suite, const unsigned char *psk, const void *hello, size_t length, unsigned char *out)
{
    unsigned char zero[TLS13_HASH_MAX] = {0}, hash[TLS13_HASH_MAX], early[TLS13_HASH_MAX], key[TLS13_HASH_MAX];
    size_t bytes = tls13_hash_size(suite);
    if (!bytes || !psk) { return false; }
    const struct crypto_span secret = {psk, bytes};
    tls13_suite_hash(suite, "", 0, hash);
    bool ok =
        mac(suite, zero, &secret, 1, early) && tls13_suite_expand(suite, early, "res binder", hash, bytes, key, bytes);
    tls13_suite_hash(suite, hello, length, hash);
    ok = ok && tls13_suite_finished(suite, key, hash, out);
    crypto_wipe(early, sizeof(early));
    crypto_wipe(key, sizeof(key));
    return ok;
}

bool tls13_handshake_psk(
    unsigned suite, const unsigned char shared[32], const unsigned char *hello_hash, const unsigned char *psk,
    struct tls13_key_schedule *out)
{
    unsigned char zero[TLS13_HASH_MAX] = {0}, empty[TLS13_HASH_MAX], early[TLS13_HASH_MAX], derived[TLS13_HASH_MAX],
                  handshake[TLS13_HASH_MAX];
    size_t bytes = tls13_hash_size(suite);
    if (!bytes) { return false; }
    const struct crypto_span missing = {zero, bytes}, ecdh = {shared, 32}, secret = {psk ? psk : zero, bytes};
    tls13_suite_hash(suite, "", 0, empty);
    out->suite = suite;
    bool valid = mac(suite, zero, &secret, 1, early) &&
        tls13_suite_expand(suite, early, "derived", empty, bytes, derived, bytes) &&
        mac(suite, derived, &ecdh, 1, handshake) &&
        tls13_suite_expand(suite, handshake, "c hs traffic", hello_hash, bytes, out->client, bytes) &&
        tls13_suite_expand(suite, handshake, "s hs traffic", hello_hash, bytes, out->server, bytes) &&
        tls13_suite_expand(suite, handshake, "derived", empty, bytes, derived, bytes) &&
        mac(suite, derived, &missing, 1, out->master);
    crypto_wipe(early, sizeof(early));
    crypto_wipe(derived, sizeof(derived));
    crypto_wipe(handshake, sizeof(handshake));
    if (!valid) { crypto_wipe(out, sizeof(*out)); }
    return valid;
}

bool tls13_handshake_keys(
    unsigned suite, const unsigned char shared[32], const unsigned char *hello_hash, struct tls13_key_schedule *out)
{ return tls13_handshake_psk(suite, shared, hello_hash, NULL, out); }
