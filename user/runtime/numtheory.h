#ifndef OUROS_NUMTHEORY_H
#define OUROS_NUMTHEORY_H
/* factor (task 667): 64-bit primality and factorisation. */
#include <stdbool.h>
#include <stdint.h>

/* Deterministic for every 64-bit n (Miller-Rabin with the first 12 primes). */
bool nt_is_prime(uint64_t n);
/* The prime factors of n in increasing order, with repeats (at most 64);
 * returns their count. 0 and 1 have none. */
unsigned nt_factor(uint64_t n, uint64_t factors[64]);
#endif
