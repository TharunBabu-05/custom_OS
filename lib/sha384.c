#include "sha384.h"
#include "crypto.h"
#include <string.h>

static const uint64_t constants[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
    0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
    0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
    0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
    0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
    0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
    0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
    0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
    0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
    0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
    0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
    0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817};

static uint64_t rotate(uint64_t value, unsigned bits) { return (value >> bits) | (value << (64 - bits)); }

static void put64(unsigned char *data, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) { data[7 - i] = (unsigned char)(value >> (i * 8)); }
}

static void compress(struct sha384 *hash, const unsigned char *data)
{
    uint64_t words[16], a = hash->state[0], b = hash->state[1], c = hash->state[2], d = hash->state[3],
                        e = hash->state[4], f = hash->state[5], g = hash->state[6], h = hash->state[7];
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t word = 0;
        for (unsigned j = 0; j < 8; ++j) { word = (word << 8) | data[i * 8 + j]; }
        words[i] = word;
    }
    for (unsigned i = 0; i < 80; ++i) {
        unsigned at = i % 16;
        if (i >= 16) {
            uint64_t x = words[(i - 15) % 16], y = words[(i - 2) % 16];
            words[at] += (rotate(x, 1) ^ rotate(x, 8) ^ (x >> 7)) + words[(i - 7) % 16] +
                (rotate(y, 19) ^ rotate(y, 61) ^ (y >> 6));
        }
        uint64_t t1 =
            h + (rotate(e, 14) ^ rotate(e, 18) ^ rotate(e, 41)) + ((e & f) ^ (~e & g)) + constants[i] + words[at];
        uint64_t t2 = (rotate(a, 28) ^ rotate(a, 34) ^ rotate(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    hash->state[0] += a;
    hash->state[1] += b;
    hash->state[2] += c;
    hash->state[3] += d;
    hash->state[4] += e;
    hash->state[5] += f;
    hash->state[6] += g;
    hash->state[7] += h;
    crypto_wipe(words, sizeof(words));
}

void sha384_init(struct sha384 *hash)
{
    *hash = (struct sha384){
        .state = {
            0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939, 0x67332667ffc00b31,
            0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4}};
}

void sha384_update(struct sha384 *hash, const void *data, size_t bytes)
{
    const unsigned char *input = data;
    size_t used = hash->lower_bytes % 128;
    hash->lower_bytes += bytes;
    if (hash->lower_bytes < bytes) { ++hash->upper_bytes; }
    while (bytes) {
        size_t count = bytes < 128 - used ? bytes : 128 - used;
        memcpy(hash->block + used, input, count);
        used += count;
        input += count;
        bytes -= count;
        if (used == 128) {
            compress(hash, hash->block);
            used = 0;
        }
    }
}

void sha512_init(struct sha384 *hash)
{
    *hash = (struct sha384){
        .state = {
            0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1, 0x510e527fade682d1,
            0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179}};
}

static void finish(struct sha384 *hash, unsigned char *digest, unsigned words)
{
    size_t used = hash->lower_bytes % 128;
    hash->block[used++] = 0x80;
    if (used > 112) {
        memset(hash->block + used, 0, 128 - used);
        compress(hash, hash->block);
        used = 0;
    }
    memset(hash->block + used, 0, 112 - used);
    put64(hash->block + 112, (hash->upper_bytes << 3) | (hash->lower_bytes >> 61));
    put64(hash->block + 120, hash->lower_bytes << 3);
    compress(hash, hash->block);
    for (unsigned i = 0; i < words; ++i) { put64(digest + 8 * i, hash->state[i]); }
    crypto_wipe(hash, sizeof(*hash));
}

void sha384_final(struct sha384 *hash, unsigned char digest[48]) { finish(hash, digest, 6); }
void sha512_final(struct sha384 *hash, unsigned char digest[64]) { finish(hash, digest, 8); }
