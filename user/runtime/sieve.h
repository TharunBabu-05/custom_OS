#ifndef OUROS_SIEVE_H
#define OUROS_SIEVE_H
/* primes (task 701): a segmented sieve of Eratosthenes over odd numbers
 * for any 64-bit range. The primes below 2^16 sieve every segment; above
 * 65537^2 what survives them is confirmed by nt_is_prime (numtheory.h). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*sv_write)(void *context, const char *data, size_t bytes);
enum { SV_BASE = 6541 /* odd primes below 2^16 */, SV_SEGMENT = 1 << 16 /* odd numbers a segment */ };

struct sieve {
    uint64_t stop, low; /* the range is low <= p < stop; low is the segment's first odd number */
    bool two, done;
    size_t size, index;
    unsigned base_count;
    uint32_t base[SV_BASE];
    uint8_t composite[SV_SEGMENT];
};
/* The primes p with low <= p < stop, in order. The struct starts zeroed
 * (static): the first init fills base once. */
void sieve_init(struct sieve *, uint64_t low, uint64_t stop);
bool sieve_next(struct sieve *, uint64_t *prime);
/* How many primes p have low <= p < stop: pi(stop - 1) - pi(low - 1). */
uint64_t sieve_count(struct sieve *, uint64_t low, uint64_t stop);
/* One prime a line, in decimal or hex, and with gaps " (GAP)" after the
 * first, the difference from the prime before. */
bool sieve_print(struct sieve *, uint64_t low, uint64_t stop, bool hex, bool gaps, sv_write, void *context);
#endif
