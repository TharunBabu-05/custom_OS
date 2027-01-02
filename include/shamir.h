#ifndef OUROS_SHAMIR_H
#define OUROS_SHAMIR_H
/* Shamir secret sharing over GF(2^8) with the AES polynomial
 * x^8 + x^4 + x^3 + x + 1 (task 680). Field operations take constant time. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

uint8_t gf256_mul(uint8_t, uint8_t);
/* The multiplicative inverse; 0 maps to 0. */
uint8_t gf256_inv(uint8_t);
/* The share at x (1 to 255) of a threshold-k split, k from 1 to 255: for
 * each byte j, y[j] = secret[j] + sum over c = 1..k-1 of
 * coefficients[(c - 1) * bytes + j] * x^c. The coefficients are uniformly
 * random and are the same for every share. */
bool shamir_share(const uint8_t *secret, size_t bytes, const uint8_t *coefficients, unsigned k, uint8_t x, uint8_t *y);
/* Lagrange interpolation at 0 of count shares with distinct non-zero x;
 * y holds count rows of bytes bytes. Any k shares of a threshold-k split
 * give its secret; fewer give an unrelated value. */
bool shamir_combine(const uint8_t *x, const uint8_t *y, unsigned count, size_t bytes, uint8_t *secret);
/* The text form "X-HEX", X in decimal without leading zeros. Returns its
 * length (it is also NUL-terminated), or 0 when cap is too small. */
size_t shamir_format(uint8_t x, const uint8_t *y, size_t bytes, char *out, size_t cap);
/* Parses one share of n bytes of text; false when it is malformed or has
 * more than cap bytes of hex. */
bool shamir_parse(const char *text, size_t n, uint8_t *x, uint8_t *y, size_t cap, size_t *bytes);
#endif
