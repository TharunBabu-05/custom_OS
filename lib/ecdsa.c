#include "ecdsa.h"
#include "p256.h"
#include "crypto.h"
#include <stdint.h>

/* Scalar arithmetic modulo the P-256 group order n. Signing feeds the private
 * key and nonce through these helpers, so none of them branches on, or
 * indexes memory by, a scalar value. Loop counts depend only on public sizes;
 * conditional results are chosen with masks. The only exponent with
 * data-dependent control flow is the public constant n-2 in invert(). */
struct scalar {
    uint32_t v[8];
};
static const struct scalar order = {
    {0xfc632551, 0xf3b9cac2, 0xa7179e84, 0xbce6faad, 0xffffffff, 0xffffffff, 0, 0xffffffff}};
static const struct scalar one = {{1}};

/* All-ones when bit is 1. The empty asm hides the value from the optimizer
 * so masked selection is not turned back into a branch. */
static uint32_t mask_of(uint32_t bit)
{
    uint32_t mask = 0u - (bit & 1u);
#if defined(__GNUC__) || defined(__clang__)
    __asm__("" : "+r"(mask));
#endif
    return mask;
}
static void select_scalar(struct scalar *out, const struct scalar *a, const struct scalar *b, uint32_t bit)
{
    uint32_t mask = mask_of(bit);
    for (unsigned i = 0; i < 8; ++i) { out->v[i] = (a->v[i] & ~mask) | (b->v[i] & mask); }
}
static struct scalar decode(const unsigned char in[32])
{
    struct scalar out;
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned char *p = in + 28 - 4 * i;
        out.v[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    return out;
}
static void encode(const struct scalar *value, unsigned char out[32])
{
    for (unsigned i = 0; i < 32; ++i) { out[31 - i] = (unsigned char)(value->v[i / 4] >> (8 * (i % 4))); }
}
static uint32_t subtract(struct scalar *out, const struct scalar *a, const struct scalar *b)
{
    uint64_t borrow = 0;
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t diff = (uint64_t)a->v[i] - b->v[i] - borrow;
        out->v[i] = (uint32_t)diff;
        borrow = diff >> 63;
    }
    return (uint32_t)borrow;
}
/* Reduce a value below 2n into [0,n). */
static struct scalar reduce(const struct scalar *value)
{
    struct scalar diff, out;
    uint32_t borrow = subtract(&diff, value, &order);
    select_scalar(&out, &diff, value, borrow);
    crypto_wipe(&diff, sizeof(diff));
    return out;
}
/* Inputs in [0,n); output in [0,n). */
static struct scalar add(const struct scalar *a, const struct scalar *b)
{
    struct scalar sum, diff, out;
    uint64_t carry = 0;
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t n = (uint64_t)a->v[i] + b->v[i] + carry;
        sum.v[i] = (uint32_t)n;
        carry = n >> 32;
    }
    uint32_t borrow = subtract(&diff, &sum, &order);
    /* Use the difference when the sum overflowed 2^256 or reached n. */
    select_scalar(&out, &sum, &diff, (uint32_t)carry | (borrow ^ 1u));
    crypto_wipe(&sum, sizeof(sum));
    crypto_wipe(&diff, sizeof(diff));
    return out;
}
/* Fixed 256-step double-and-add: every step performs both additions and
 * keeps one result by mask, whatever the bits of b. */
static struct scalar multiply(const struct scalar *a, const struct scalar *b)
{
    struct scalar result = {0}, power = *a, sum;
    for (unsigned i = 0; i < 256; ++i) {
        sum = add(&result, &power);
        select_scalar(&result, &result, &sum, (b->v[i / 32] >> (i % 32)) & 1u);
        power = add(&power, &power);
    }
    crypto_wipe(&power, sizeof(power));
    crypto_wipe(&sum, sizeof(sum));
    return result;
}
/* Fermat inversion s^(n-2). The exponent is public; every step squares and
 * multiplies, and masking keeps the product only for set exponent bits. */
static struct scalar invert(const struct scalar *s)
{
    struct scalar e = order, result = one, product;
    e.v[0] -= 2;
    for (unsigned i = 256; i--;) {
        result = multiply(&result, &result);
        product = multiply(&result, s);
        select_scalar(&result, &result, &product, (e.v[i / 32] >> (i % 32)) & 1u);
    }
    crypto_wipe(&product, sizeof(product));
    return result;
}
bool ecdsa_p256_verify(
    const unsigned char key[64], const unsigned char hash[32], const unsigned char r[32], const unsigned char s[32])
{
    if (!hash || !p256_scalar_valid(r) || !p256_scalar_valid(s) || !p256_point_valid(key)) { return false; }
    struct scalar z = decode(hash), rr = decode(r), ss = decode(s);
    z = reduce(&z);
    struct scalar inverse = invert(&ss), u1 = multiply(&z, &inverse), u2 = multiply(&rr, &inverse);
    unsigned char scalar[32], a[64], b[64];
    encode(&u2, scalar);
    if (!p256_multiply(scalar, key, b)) { return false; }
    encode(&u1, scalar);
    unsigned any = 0;
    for (unsigned i = 0; i < 32; ++i) { any |= scalar[i]; }
    if (any) {
        p256_generator(a);
        if (!p256_multiply(scalar, a, a) || !p256_add(a, b, b)) { return false; }
    }
    struct scalar x = decode(b);
    x = reduce(&x);
    uint32_t different = 0;
    for (unsigned i = 0; i < 8; ++i) { different |= x.v[i] ^ rr.v[i]; }
    return different == 0;
}

/* RFC 6979 section 3.2 with HMAC-SHA-256 and qlen=hlen=256. Optional extra
 * data is appended to both K updates as RFC 6979 section 3.6 permits, giving
 * "hedged" nonces: unique per key and message even if the RNG fails, and
 * unpredictable to an observer when fresh entropy is present. */
static bool
nonce_hmac(const unsigned char key[32], const struct crypto_span *parts, size_t count, unsigned char out[32])
{ return hmac_sha256(key, 32, parts, count, out); }
bool ecdsa_p256_nonce(
    const unsigned char key[32], const unsigned char hash[32], const unsigned char *extra, size_t extra_bytes,
    unsigned char nonce[32])
{
    if (!nonce) { return false; }
    crypto_wipe(nonce, 32);
    if (!key || !hash || (!extra && extra_bytes) || extra_bytes > 64 || !p256_scalar_valid(key)) { return false; }
    unsigned char k[32] = {0}, v[32], h[32];
    for (unsigned i = 0; i < 32; ++i) { v[i] = 1; }
    /* bits2octets(h1): the hash as an integer, reduced modulo n. */
    struct scalar z = decode(hash);
    z = reduce(&z);
    encode(&z, h);
    static const unsigned char separator[2] = {0, 1};
    bool ok = true, found = false;
    for (unsigned round = 0; ok && round < 2; ++round) {
        const struct crypto_span seed[] = {{v, 32}, {separator + round, 1}, {key, 32}, {h, 32}, {extra, extra_bytes}};
        const struct crypto_span chain = {v, 32};
        ok = nonce_hmac(k, seed, extra_bytes ? 5 : 4, k) && nonce_hmac(k, &chain, 1, v);
    }
    /* A candidate is out of range with probability below 2^-32. */
    for (unsigned attempt = 0; ok && !found && attempt < 16; ++attempt) {
        const struct crypto_span chain = {v, 32};
        ok = nonce_hmac(k, &chain, 1, v);
        if (ok && p256_scalar_valid(v)) {
            for (unsigned i = 0; i < 32; ++i) { nonce[i] = v[i]; }
            found = true;
        } else if (ok) {
            const struct crypto_span retry[] = {{v, 32}, {separator, 1}};
            ok = nonce_hmac(k, retry, 2, k) && nonce_hmac(k, &chain, 1, v);
        }
    }
    crypto_wipe(k, sizeof(k));
    crypto_wipe(v, sizeof(v));
    crypto_wipe(h, sizeof(h));
    crypto_wipe(&z, sizeof(z));
    if (!found) { crypto_wipe(nonce, 32); }
    return found;
}

static unsigned der_scalar(unsigned char *out, const unsigned char value[32])
{
    unsigned first = 0;
    while (first < 31 && !value[first]) { ++first; }
    unsigned pad = value[first] >> 7;
    out[0] = 2;
    out[1] = (unsigned char)(32 - first + pad);
    if (pad) { out[2] = 0; }
    for (unsigned i = first; i < 32; ++i) { out[2 + pad + i - first] = value[i]; }
    return (unsigned)out[1] + 2;
}

size_t ecdsa_p256_sign(
    const unsigned char key[32], const unsigned char entropy[32], const unsigned char hash[32], unsigned char der[72])
{
    if (!hash || !der || !p256_scalar_valid(key)) { return 0; }
    unsigned char nonce[32], point[64], r_bytes[32], s_bytes[32];
    if (!ecdsa_p256_nonce(key, hash, entropy, entropy ? 32 : 0, nonce)) { return 0; }
    p256_generator(point);
    if (!p256_multiply(nonce, point, point)) {
        crypto_wipe(nonce, sizeof(nonce));
        return 0;
    }
    struct scalar r = decode(point), k = decode(nonce), d = decode(key), z = decode(hash);
    r = reduce(&r);
    z = reduce(&z);
    struct scalar rd = multiply(&r, &d), sum = add(&z, &rd), inverse = invert(&k), s = multiply(&inverse, &sum);
    encode(&r, r_bytes);
    encode(&s, s_bytes);
    size_t size = 0;
    if (p256_scalar_valid(r_bytes) && p256_scalar_valid(s_bytes)) {
        der[0] = 0x30;
        size = der_scalar(der + 2, r_bytes);
        size += der_scalar(der + 2 + size, s_bytes);
        der[1] = (unsigned char)size;
        size += 2;
    }
    crypto_wipe(&d, sizeof(d));
    crypto_wipe(&k, sizeof(k));
    crypto_wipe(&rd, sizeof(rd));
    crypto_wipe(&sum, sizeof(sum));
    crypto_wipe(&inverse, sizeof(inverse));
    crypto_wipe(&s, sizeof(s));
    crypto_wipe(nonce, sizeof(nonce));
    crypto_wipe(s_bytes, sizeof(s_bytes));
    crypto_wipe(point, sizeof(point));
    return size;
}
