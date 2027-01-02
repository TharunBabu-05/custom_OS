/* Shamir secret sharing over GF(2^8) (task 680). Multiplication is a
 * branch-free shift-and-add, and the inverse is a^254, so neither leaks
 * secret bytes through tables or timing. */
#include "shamir.h"

uint8_t gf256_mul(uint8_t a, uint8_t b)
{
    unsigned product = 0, x = a;
    for (unsigned bit = 0; bit < 8; ++bit) {
        product ^= x & (0u - (b >> bit & 1u));
        /* Multiply x by the polynomial x, reducing by 0x11b. */
        x = (x << 1) ^ (0x11bu & (0u - (x >> 7 & 1u)));
    }
    return (uint8_t)product;
}

uint8_t gf256_inv(uint8_t a)
{
    /* a^254 = a^(2+4+8+16+32+64+128). */
    uint8_t result = 1, square = a;
    for (unsigned bit = 1; bit < 8; ++bit) {
        square = gf256_mul(square, square);
        result = gf256_mul(result, square);
    }
    return result;
}

bool shamir_share(const uint8_t *secret, size_t bytes, const uint8_t *coefficients, unsigned k, uint8_t x, uint8_t *y)
{
    if (!x || !k || k > 255 || !y || (!secret && bytes) || (!coefficients && k > 1 && bytes)) { return false; }
    for (size_t j = 0; j < bytes; ++j) {
        /* Horner's rule from the highest coefficient down to the secret. */
        uint8_t value = 0;
        for (unsigned c = k - 1; c >= 1; --c) { value = gf256_mul(value, x) ^ coefficients[(c - 1) * bytes + j]; }
        y[j] = gf256_mul(value, x) ^ secret[j];
    }
    return true;
}

bool shamir_combine(const uint8_t *x, const uint8_t *y, unsigned count, size_t bytes, uint8_t *secret)
{
    if (!count || count > 255 || !x || !secret || (!y && bytes)) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        if (!x[i]) { return false; }
        for (unsigned j = 0; j < i; ++j) {
            if (x[i] == x[j]) { return false; }
        }
    }
    for (size_t b = 0; b < bytes; ++b) { secret[b] = 0; }
    for (unsigned i = 0; i < count; ++i) {
        /* The Lagrange basis at 0: the product of x_j / (x_j - x_i), where
         * subtraction in GF(2^8) is XOR. */
        uint8_t numerator = 1, denominator = 1;
        for (unsigned j = 0; j < count; ++j) {
            if (j == i) { continue; }
            numerator = gf256_mul(numerator, x[j]);
            denominator = gf256_mul(denominator, x[j] ^ x[i]);
        }
        uint8_t basis = gf256_mul(numerator, gf256_inv(denominator));
        const uint8_t *row = y + (size_t)i * bytes;
        for (size_t b = 0; b < bytes; ++b) { secret[b] ^= gf256_mul(basis, row[b]); }
    }
    return true;
}

size_t shamir_format(uint8_t x, const uint8_t *y, size_t bytes, char *out, size_t cap)
{
    unsigned digits = x >= 100 ? 3 : x >= 10 ? 2 : 1;
    if (!out || (!y && bytes) || cap < digits + 2 || bytes > (cap - digits - 2) / 2) { return 0; }
    for (unsigned d = digits, value = x; d; --d, value /= 10) { out[d - 1] = (char)('0' + value % 10); }
    size_t at = digits;
    out[at++] = '-';
    for (size_t i = 0; i < bytes; ++i) {
        out[at++] = "0123456789abcdef"[y[i] >> 4];
        out[at++] = "0123456789abcdef"[y[i] & 15];
    }
    out[at] = 0;
    return at;
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0'
        : c >= 'a' && c <= 'f'  ? c - 'a' + 10
        : c >= 'A' && c <= 'F'  ? c - 'A' + 10
                                : -1;
}

bool shamir_parse(const char *text, size_t n, uint8_t *x, uint8_t *y, size_t cap, size_t *bytes)
{
    if (!text || !x || !bytes || (!y && cap)) { return false; }
    size_t at = 0;
    unsigned value = 0;
    while (at < n && at < 4 && text[at] >= '0' && text[at] <= '9') {
        value = value * 10 + (unsigned)(text[at++] - '0');
    }
    if (!at || at > 3 || text[0] == '0' || value > 255 || at == n || text[at] != '-') { return false; }
    ++at;
    size_t hex = n - at;
    if (!hex || hex % 2 || hex / 2 > cap) { return false; }
    for (size_t i = 0; i < hex / 2; ++i) {
        int high = hexval(text[at + 2 * i]), low = hexval(text[at + 2 * i + 1]);
        if (high < 0 || low < 0) { return false; }
        y[i] = (uint8_t)(high << 4 | low);
    }
    *x = (uint8_t)value;
    *bytes = hex / 2;
    return true;
}
