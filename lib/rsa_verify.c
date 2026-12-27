#include "rsa_verify.h"
#include "crypto.h"
#include <string.h>

enum { LIMBS = RSA_MAX_BYTES / 4 };

static void decode(uint32_t *out, const unsigned char *bytes, size_t length, size_t limbs)
{
    memset(out, 0, limbs * sizeof(*out));
    for (size_t i = 0; i < length; ++i) { out[i / 4] |= (uint32_t)bytes[length - 1 - i] << (8 * (i % 4)); }
}

static bool at_least(const uint32_t *a, const uint32_t *b, size_t limbs)
{
    while (limbs--) {
        if (a[limbs] != b[limbs]) { return a[limbs] > b[limbs]; }
    }
    return true;
}

static void add_mod(uint32_t *a, const uint32_t *b, const uint32_t *modulus, size_t limbs)
{
    uint64_t carry = 0;
    for (size_t i = 0; i < limbs; ++i) {
        carry += (uint64_t)a[i] + b[i];
        a[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry || at_least(a, modulus, limbs)) {
        uint64_t borrow = 0;
        for (size_t i = 0; i < limbs; ++i) {
            uint64_t difference = (uint64_t)a[i] - modulus[i] - borrow;
            a[i] = (uint32_t)difference;
            borrow = difference >> 63;
        }
    }
}

/* Verification handles public values only. The running double and result
 * stay reduced, so each addition requires at most one subtraction. */
static void multiply_mod(uint32_t *a, const uint32_t *b, const uint32_t *modulus, size_t limbs)
{
    uint32_t doubled[LIMBS], result[LIMBS] = {0};
    memcpy(doubled, a, limbs * sizeof(*a));
    for (size_t i = 0; i < limbs; ++i) {
        uint32_t word = b[i];
        for (unsigned bit = 0; bit < 32; ++bit) {
            if (word & 1) { add_mod(result, doubled, modulus, limbs); }
            add_mod(doubled, doubled, modulus, limbs);
            word >>= 1;
        }
    }
    memcpy(a, result, limbs * sizeof(*a));
}

bool rsa_recover(const struct rsa_public *key, const unsigned char *signature, size_t bytes, unsigned char *em)
{
    if (!key || !key->modulus || !signature || key->bytes != bytes || bytes < RSA_MIN_BYTES || bytes > RSA_MAX_BYTES ||
        !(key->modulus[0] & 0x80) || !(key->modulus[bytes - 1] & 1) || key->exponent < 3 || !(key->exponent & 1)) {
        return false;
    }
    size_t limbs = (bytes + 3) / 4;
    uint32_t modulus[LIMBS], value[LIMBS], result[LIMBS] = {1};
    decode(modulus, key->modulus, bytes, limbs);
    decode(value, signature, bytes, limbs);
    if (at_least(value, modulus, limbs)) { return false; }
    for (uint32_t power = key->exponent; power; power >>= 1) {
        if (power & 1) { multiply_mod(result, value, modulus, limbs); }
        if (power > 1) { multiply_mod(value, value, modulus, limbs); }
    }
    for (size_t i = 0; i < bytes; ++i) { em[bytes - 1 - i] = (unsigned char)(result[i / 4] >> (8 * (i % 4))); }
    return true;
}

static bool v15(const unsigned char *encoded, size_t bytes, const unsigned char digest[32])
{
    static const unsigned char sha256_prefix[] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                                  0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
    size_t delimiter = bytes - sizeof(sha256_prefix) - 32 - 1;
    if (encoded[0] || encoded[1] != 1 || encoded[delimiter]) { return false; }
    for (size_t i = 2; i < delimiter; ++i) {
        if (encoded[i] != 0xff) { return false; }
    }
    return crypto_equal(encoded + delimiter + 1, sha256_prefix, sizeof(sha256_prefix)) &&
        crypto_equal(encoded + bytes - 32, digest, 32);
}

static bool pss_sha256(unsigned char *encoded, size_t bytes, const unsigned char digest[32])
{
    size_t db_bytes = bytes - 33, pad = db_bytes - 33;
    const unsigned char *h = encoded + db_bytes;
    if ((encoded[0] & 0x80) || encoded[bytes - 1] != 0xbc) { return false; }
    unsigned char mask[32], input[36] = {0};
    memcpy(input, h, 32);
    for (size_t at = 0; at < db_bytes; at += 32) {
        struct sha256 hash;
        input[35] = (unsigned char)(at / 32);
        sha256_init(&hash);
        sha256_update(&hash, input, sizeof(input));
        sha256_final(&hash, mask);
        size_t count = db_bytes - at < 32 ? db_bytes - at : 32;
        for (size_t i = 0; i < count; ++i) { encoded[at + i] ^= mask[i]; }
    }
    encoded[0] &= 127;
    for (size_t i = 0; i < pad; ++i) {
        if (encoded[i]) { return false; }
    }
    if (encoded[pad] != 1) { return false; }
    const unsigned char zeros[8] = {0};
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, zeros, sizeof(zeros));
    sha256_update(&hash, digest, 32);
    sha256_update(&hash, encoded + pad + 1, 32);
    sha256_final(&hash, mask);
    return crypto_equal(mask, h, 32);
}

bool rsa_sha256_verify(
    const struct rsa_public *key, const unsigned char digest[32], const unsigned char *signature, size_t bytes,
    bool pss)
{
    unsigned char encoded[RSA_MAX_BYTES];
    return digest && rsa_recover(key, signature, bytes, encoded) &&
        (pss ? pss_sha256(encoded, bytes, digest) : v15(encoded, bytes, digest));
}
