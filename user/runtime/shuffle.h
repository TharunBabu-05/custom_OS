#ifndef OUROS_SHUFFLE_H
#define OUROS_SHUFFLE_H
/* shuf (task 668): xoshiro256** seeded through splitmix64, an unbiased
 * bounded draw, and Fisher-Yates. The same seed gives the same order. */
#include <stddef.h>
#include <stdint.h>

struct sh_random {
    uint64_t s[4];
};
void sh_seed(struct sh_random *, uint64_t seed);
uint64_t sh_next(struct sh_random *);
/* Uniform in [0, bound) for bound > 0, by rejection (no modulo bias). */
uint64_t sh_below(struct sh_random *, uint64_t bound);
/* Shuffles order[0..count) in place. */
void sh_shuffle(struct sh_random *, uint32_t *order, size_t count);
#endif
