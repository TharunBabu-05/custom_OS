#include "x25519.h"
#include "crypto.h"
#include <stdint.h>

typedef struct {
    uint64_t limb[16];
} field;
static const field prime = {
    {65517, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535, 32767}};

static void carry(field *value)
{
    /* Radix 2^16, with 2^256 congruent to 38 modulo 2^255 - 19. */
    for (unsigned pass = 0; pass < 4; ++pass) {
        for (unsigned i = 0; i < 15; ++i) {
            value->limb[i + 1] += value->limb[i] >> 16;
            value->limb[i] &= 65535;
        }
        value->limb[0] += 38 * (value->limb[15] >> 16);
        value->limb[15] &= 65535;
    }
}

static field add(field a, field b)
{
    for (unsigned i = 0; i < 16; ++i) { a.limb[i] += b.limb[i]; }
    carry(&a);
    return a;
}

static field subtract(field a, field b)
{
    for (unsigned i = 0; i < 16; ++i) { a.limb[i] += 4 * prime.limb[i] - b.limb[i]; }
    carry(&a);
    return a;
}

static field multiply(field a, field b)
{
    uint64_t product[31] = {0};
    for (unsigned i = 0; i < 16; ++i) {
        for (unsigned j = 0; j < 16; ++j) { product[i + j] += a.limb[i] * b.limb[j]; }
    }
    for (unsigned i = 16; i < 31; ++i) { product[i - 16] += 38 * product[i]; }
    for (unsigned i = 0; i < 16; ++i) { a.limb[i] = product[i]; }
    carry(&a);
    crypto_wipe(product, sizeof(product));
    return a;
}

static field square(field a) { return multiply(a, a); }

static void swap(field *a, field *b, unsigned flag)
{
    uint64_t mask = 0 - (uint64_t)flag;
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t difference = mask & (a->limb[i] ^ b->limb[i]);
        a->limb[i] ^= difference;
        b->limb[i] ^= difference;
    }
}

static field invert(field value)
{
    field result = {{1}};
    /* The low byte of p - 2 is 0xeb. Bits 8 through 254 are all set. */
    for (unsigned bit = 255; bit--;) {
        result = square(result);
        if (bit >= 8 || ((0xebu >> bit) & 1)) { result = multiply(result, value); }
    }
    return result;
}

static void encode(field *value, unsigned char out[32])
{
    /* The carried value is below 2^256. At most two subtractions reduce it. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        field reduced;
        uint64_t borrow = 0;
        for (unsigned i = 0; i < 16; ++i) {
            uint64_t digit = value->limb[i] - prime.limb[i] - borrow;
            borrow = digit >> 63;
            reduced.limb[i] = digit & 65535;
        }
        swap(value, &reduced, (unsigned)(borrow ^ 1));
        crypto_wipe(&reduced, sizeof(reduced));
    }
    for (unsigned i = 0; i < 16; ++i) {
        out[2 * i] = (unsigned char)value->limb[i];
        out[2 * i + 1] = (unsigned char)(value->limb[i] >> 8);
    }
}

bool x25519(const unsigned char scalar[32], const unsigned char peer[32], unsigned char out[32])
{
    static const field a24 = {{121665 & 65535, 121665 >> 16}};
    static const unsigned char zero[32] = {0};
    unsigned char key[32];
    field u, x2 = {{1}}, z2 = {{0}}, x3, z3 = {{1}};
    for (unsigned i = 0; i < 32; ++i) { key[i] = scalar[i]; }
    key[0] &= 248;
    key[31] = (key[31] & 127) | 64;
    for (unsigned i = 0; i < 16; ++i) { u.limb[i] = peer[2 * i] | ((uint64_t)peer[2 * i + 1] << 8); }
    u.limb[15] &= 32767;
    x3 = u;
    unsigned previous = 0;
    for (unsigned bit = 255; bit--;) {
        unsigned next = (key[bit / 8] >> (bit % 8)) & 1;
        swap(&x2, &x3, previous ^ next);
        swap(&z2, &z3, previous ^ next);
        previous = next;
        field a = add(x2, z2), b = subtract(x2, z2), aa = square(a), bb = square(b);
        field e = subtract(aa, bb), da = multiply(subtract(x3, z3), a), cb = multiply(add(x3, z3), b);
        x3 = square(add(da, cb));
        z3 = multiply(u, square(subtract(da, cb)));
        x2 = multiply(aa, bb);
        z2 = multiply(e, add(aa, multiply(a24, e)));
    }
    swap(&x2, &x3, previous);
    swap(&z2, &z3, previous);
    x2 = multiply(x2, invert(z2));
    encode(&x2, out);
    crypto_wipe(key, sizeof(key));
    crypto_wipe(&x2, sizeof(x2));
    crypto_wipe(&z2, sizeof(z2));
    crypto_wipe(&x3, sizeof(x3));
    crypto_wipe(&z3, sizeof(z3));
    return !crypto_equal(out, zero, sizeof(zero));
}
