#ifndef OUROS_USTATS_H
#define OUROS_USTATS_H
/* ustats (task 705): count, sum, minimum, maximum, mean, median, mode,
 * sample and population variance and standard deviation, and percentiles
 * of numbers, as Python's statistics module defines them. Numbers are
 * fixed point (10^-9 units in 128 bits, so up to 28 integer digits and 9
 * decimals) and every result is computed exactly, with big integers for
 * sums and square roots, then rounded half to even to the decimals shown.
 * Percentiles are statistics.quantiles(n=100) cut points, by its
 * 'exclusive' method (the default) or 'inclusive'. mode is the most common
 * value, the first one seen when several are. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef __int128 us_value;
enum { US_DECIMALS = 9, US_PERCENTILES = 16, US_DECIMALS_MAX = 30 };

/* A decimal such as "-12.5" or "3e4", with at most 9 decimals once the
 * exponent is applied. False if it is not one, or is out of range. */
bool us_parse(const char *text, size_t bytes, us_value *);

struct us_options {
    unsigned decimals; /* shown, 0..US_DECIMALS_MAX; 6 by default */
    bool inclusive; /* quantiles(method='inclusive') */
    unsigned percentiles[US_PERCENTILES], count; /* each 1..99 */
};
void us_defaults(struct us_options *); /* 6 decimals, p25, p50 and p75 */

typedef bool (*us_write)(void *context, const char *data, size_t bytes);
/* Writes "name value" lines for n >= 1 values in input order. index and
 * temp hold n entries each. Sample statistics and percentiles of one value are "-". */
bool us_report(
    const us_value *values, size_t n, uint32_t *index, uint32_t *temp, const struct us_options *, us_write,
    void *context);
#endif
