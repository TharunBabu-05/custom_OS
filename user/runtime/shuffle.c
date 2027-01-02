/* shuf engine (task 668); see shuffle.h. xoshiro256** and splitmix64 are
 * public-domain algorithms by Blackman and Vigna. */
#include "shuffle.h"

static uint64_t splitmix(uint64_t *x)
{
    uint64_t z = (*x += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

void sh_seed(struct sh_random *r, uint64_t seed)
{
    for (int i = 0; i < 4; ++i) { r->s[i] = splitmix(&seed); }
}

static uint64_t rotl(uint64_t x, int k) { return x << k | x >> (64 - k); }

uint64_t sh_next(struct sh_random *r)
{
    uint64_t *s = r->s, result = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rotl(s[3], 45);
    return result;
}

uint64_t sh_below(struct sh_random *r, uint64_t bound)
{
    uint64_t limit = UINT64_MAX - UINT64_MAX % bound;
    uint64_t x;
    do {
        x = sh_next(r);
    } while (x >= limit);
    return x % bound;
}

void sh_shuffle(struct sh_random *r, uint32_t *order, size_t count)
{
    for (size_t i = count; i > 1; --i) {
        size_t j = (size_t)sh_below(r, i);
        uint32_t t = order[i - 1];
        order[i - 1] = order[j];
        order[j] = t;
    }
}
