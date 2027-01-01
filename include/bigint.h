#ifndef OUROS_BIGINT_H
#define OUROS_BIGINT_H
/* Signed big integers (task 670) in 32-bit limbs with a fixed capacity of
 * BN_LIMBS * 32 bits, so no allocation is needed. An operation whose result
 * would not fit returns false and leaves its result undefined. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { BN_LIMBS = 160 };
struct bn {
    uint32_t limb[BN_LIMBS];
    unsigned used; /* limbs in use; 0 for zero */
    bool negative;
};

void bn_set_u64(struct bn *, uint64_t);
bool bn_is_zero(const struct bn *);
int bn_compare(const struct bn *, const struct bn *);
bool bn_add(struct bn *r, const struct bn *a, const struct bn *b);
bool bn_sub(struct bn *r, const struct bn *a, const struct bn *b);
bool bn_mul(struct bn *r, const struct bn *a, const struct bn *b);
/* Truncating division: q = a / b toward zero, r has the sign of a. Either
 * output may be NULL. False for b = 0. */
bool bn_divmod(struct bn *q, struct bn *r, const struct bn *a, const struct bn *b);
/* a to the power e (e >= 0). */
bool bn_pow(struct bn *r, const struct bn *a, const struct bn *e);
/* a^e mod m with e >= 0 and m != 0; the result has the sign of a^e mod m
 * as truncating division gives it. */
bool bn_powmod(struct bn *r, const struct bn *a, const struct bn *e, const struct bn *m);
void bn_gcd(struct bn *r, const struct bn *a, const struct bn *b);
/* The integer square root of a >= 0. */
bool bn_sqrt(struct bn *r, const struct bn *a);
/* Digits 0-9 and A-F (or a-f) in radix 2..16, with a leading '-' or '_'
 * for negative numbers. False for an invalid digit or an overflow. */
bool bn_parse(struct bn *, const char *text, size_t bytes, unsigned radix);
/* Writes a NUL-terminated number in radix 2..16 (upper-case digits, a
 * leading '-'); returns its length, or 0 when capacity is too small. */
size_t bn_format(const struct bn *, unsigned radix, char *out, size_t capacity);
#endif
