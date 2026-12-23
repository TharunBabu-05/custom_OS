#include "aes_gcm.h"
#include "aes.h"
#include "crypto.h"
#include <stdint.h>
#include <string.h>
#ifdef OUROS_CRYPTO_ACCEL
#include "crypto_ce.h"
#include "user_abi.h"

static uint64_t byte_reverse_bits(uint64_t value)
{
    __asm__ volatile("rbit %0, %0; rev %0, %0" : "+r"(value));
    return value;
}

static void multiply_ce(unsigned char block[16], const unsigned char h[16])
{
    uint64_t p[4];
    crypto_pmull_ce(block, h, p);
    uint64_t low = p[2], high = p[3], carry = (high >> 63) ^ (high >> 62) ^ (high >> 57);
    p[0] ^= low ^ (low << 1) ^ (low << 2) ^ (low << 7) ^ carry ^ (carry << 1) ^ (carry << 2) ^ (carry << 7);
    p[1] ^= high ^ (high << 1) ^ (high << 2) ^ (high << 7) ^ (low >> 63) ^ (low >> 62) ^ (low >> 57);
    p[0] = byte_reverse_bits(p[0]);
    p[1] = byte_reverse_bits(p[1]);
    memcpy(block, p, 16);
    crypto_wipe(p, sizeof(p));
}
#endif

static void multiply(unsigned char block[16], const unsigned char h[16], unsigned features)
{
#ifdef OUROS_CRYPTO_ACCEL
    if (features & UOS_SYSTEM_PMULL) {
        multiply_ce(block, h);
        return;
    }
#else
    (void)features;
#endif
    unsigned char z[16] = {0}, v[16];
    for (unsigned i = 0; i < 16; ++i) { v[i] = h[i]; }
    for (unsigned bit = 0; bit < 128; ++bit) {
        unsigned char mask = (unsigned char)(0u - ((block[bit / 8] >> (7 - bit % 8)) & 1u));
        unsigned char reduce = (unsigned char)(0u - (v[15] & 1u));
        for (unsigned i = 0; i < 16; ++i) { z[i] ^= v[i] & mask; }
        for (unsigned i = 15; i > 0; --i) { v[i] = (unsigned char)((v[i] >> 1) | (v[i - 1] << 7)); }
        v[0] = (unsigned char)((v[0] >> 1) ^ (0xe1 & reduce));
    }
    for (unsigned i = 0; i < 16; ++i) { block[i] = z[i]; }
    crypto_wipe(v, sizeof(v));
    crypto_wipe(z, sizeof(z));
}

static void
ghash(unsigned char sum[16], const unsigned char h[16], const unsigned char *data, size_t bytes, unsigned features)
{
    while (bytes) {
        size_t n = bytes < 16 ? bytes : 16;
        for (size_t i = 0; i < n; ++i) { sum[i] ^= data[i]; }
        multiply(sum, h, features);
        data += n;
        bytes -= n;
    }
}

static void counter(unsigned char block[16], const unsigned char nonce[12], uint32_t index)
{
    for (unsigned i = 0; i < 12; ++i) { block[i] = nonce[i]; }
    for (unsigned i = 0; i < 4; ++i) { block[12 + i] = (unsigned char)(index >> (24 - 8 * i)); }
}

static void ctr(const struct aes_key *key, const unsigned char nonce[12], unsigned char *data, size_t bytes)
{
    unsigned char block[16];
    for (uint32_t index = 2; bytes; ++index) {
        counter(block, nonce, index);
        aes_prepared(key, block, block);
        size_t n = bytes < 16 ? bytes : 16;
        for (size_t i = 0; i < n; ++i) { data[i] ^= block[i]; }
        data += n;
        bytes -= n;
    }
    crypto_wipe(block, sizeof(block));
}

static void auth(
    const struct aes_key *key, const unsigned char nonce[12], const void *aad, size_t aad_bytes, const void *data,
    size_t bytes, unsigned char tag[16])
{
    unsigned char h[16] = {0}, sum[16] = {0}, lengths[16], first[16];
    aes_prepared(key, h, h);
    ghash(sum, h, aad, aad_bytes, key->features);
    ghash(sum, h, data, bytes, key->features);
    for (unsigned i = 0; i < 8; ++i) {
        lengths[i] = (unsigned char)(((uint64_t)aad_bytes * 8) >> (56 - 8 * i));
        lengths[i + 8] = (unsigned char)(((uint64_t)bytes * 8) >> (56 - 8 * i));
    }
    ghash(sum, h, lengths, sizeof(lengths), key->features);
    counter(first, nonce, 1);
    aes_prepared(key, first, first);
    for (unsigned i = 0; i < 16; ++i) { tag[i] = first[i] ^ sum[i]; }
    crypto_wipe(h, sizeof(h));
    crypto_wipe(sum, sizeof(sum));
    crypto_wipe(first, sizeof(first));
}

static bool valid(
    const void *key, const void *nonce, const void *aad, size_t aad_bytes, const void *data, size_t bytes,
    const void *tag)
{ return key && nonce && (aad || !aad_bytes) && (data || !bytes) && tag && bytes <= 16640 && aad_bytes <= 16640; }

bool aes_gcm_seal(
    const unsigned char *key, unsigned key_bytes, const unsigned char nonce[12], const void *aad, size_t aad_bytes,
    void *data, size_t bytes, unsigned char tag[16])
{
    if ((key_bytes != 16 && key_bytes != 32) || !valid(key, nonce, aad, aad_bytes, data, bytes, tag)) { return false; }
    struct aes_key schedule;
    aes_prepare(&schedule, key, key_bytes);
    ctr(&schedule, nonce, data, bytes);
    auth(&schedule, nonce, aad, aad_bytes, data, bytes, tag);
    crypto_wipe(&schedule, sizeof(schedule));
    return true;
}

bool aes_gcm_open(
    const unsigned char *key, unsigned key_bytes, const unsigned char nonce[12], const void *aad, size_t aad_bytes,
    void *data, size_t bytes, const unsigned char tag[16])
{
    if ((key_bytes != 16 && key_bytes != 32) || !valid(key, nonce, aad, aad_bytes, data, bytes, tag)) { return false; }
    unsigned char expected[16];
    struct aes_key schedule;
    aes_prepare(&schedule, key, key_bytes);
    auth(&schedule, nonce, aad, aad_bytes, data, bytes, expected);
    bool ok = crypto_equal(tag, expected, sizeof(expected));
    crypto_wipe(expected, sizeof(expected));
    if (ok) { ctr(&schedule, nonce, data, bytes); }
    crypto_wipe(&schedule, sizeof(schedule));
    return ok;
}

bool aes128_gcm_seal(
    const unsigned char key[16], const unsigned char nonce[12], const void *aad, size_t aad_bytes, void *data,
    size_t bytes, unsigned char tag[16])
{ return aes_gcm_seal(key, 16, nonce, aad, aad_bytes, data, bytes, tag); }

bool aes128_gcm_open(
    const unsigned char key[16], const unsigned char nonce[12], const void *aad, size_t aad_bytes, void *data,
    size_t bytes, const unsigned char tag[16])
{ return aes_gcm_open(key, 16, nonce, aad, aad_bytes, data, bytes, tag); }
