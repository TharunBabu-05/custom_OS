/* 64-bit factorisation (task 667): trial division by small primes, then
 * Miller-Rabin and Brent's variant of Pollard's rho. */
#include "numtheory.h"

/* The remainder of (high:low) / v for high < v, by the two-digit long
 * division of Hacker's Delight (divlu). OurOS programs do not link libgcc,
 * whose 128-bit division a plain % on __int128 would need. */
static uint64_t mod128(uint64_t high, uint64_t low, uint64_t v)
{
    const uint64_t base = UINT64_C(1) << 32;
    unsigned shift = (unsigned)__builtin_clzll(v);
    v <<= shift;
    uint64_t vn1 = v >> 32, vn0 = v & 0xffffffffu;
    uint64_t un32 = shift ? high << shift | low >> (64 - shift) : high, un10 = low << shift;
    uint64_t un1 = un10 >> 32, un0 = un10 & 0xffffffffu;
    uint64_t q1 = un32 / vn1, rhat = un32 - q1 * vn1;
    while (q1 >= base || q1 * vn0 > base * rhat + un1) {
        --q1;
        rhat += vn1;
        if (rhat >= base) { break; }
    }
    uint64_t un21 = un32 * base + un1 - q1 * v;
    uint64_t q0 = un21 / vn1;
    rhat = un21 - q0 * vn1;
    while (q0 >= base || q0 * vn0 > base * rhat + un0) {
        --q0;
        rhat += vn1;
        if (rhat >= base) { break; }
    }
    return (un21 * base + un0 - q0 * v) >> shift;
}

static uint64_t mulmod(uint64_t a, uint64_t b, uint64_t m)
{
    unsigned __int128 product = (unsigned __int128)(a % m) * (b % m);
    return mod128((uint64_t)(product >> 64), (uint64_t)product, m);
}

static uint64_t powmod(uint64_t base, uint64_t exponent, uint64_t m)
{
    uint64_t result = 1 % m;
    base %= m;
    while (exponent) {
        if (exponent & 1) { result = mulmod(result, base, m); }
        base = mulmod(base, base, m);
        exponent >>= 1;
    }
    return result;
}

bool nt_is_prime(uint64_t n)
{
    static const uint64_t bases[] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37};
    if (n < 2) { return false; }
    for (unsigned i = 0; i < 12; ++i) {
        if (n % bases[i] == 0) { return n == bases[i]; }
    }
    uint64_t d = n - 1;
    unsigned s = 0;
    while (!(d & 1)) {
        d >>= 1;
        ++s;
    }
    for (unsigned i = 0; i < 12; ++i) {
        uint64_t x = powmod(bases[i], d, n);
        if (x == 1 || x == n - 1) { continue; }
        bool composite = true;
        for (unsigned r = 1; r < s && composite; ++r) {
            x = mulmod(x, x, n);
            composite = x != n - 1;
        }
        if (composite) { return false; }
    }
    return true;
}

static uint64_t gcd(uint64_t a, uint64_t b)
{
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* A nontrivial factor of the odd composite n (Brent's rho). */
static uint64_t rho(uint64_t n)
{
    for (uint64_t c = 1;; ++c) {
        uint64_t y = 2, x, g = 1, q = 1, ys = 2;
        uint64_t r = 1, m = 128;
        do {
            x = y;
            for (uint64_t i = 0; i < r; ++i) { y = (mulmod(y, y, n) + c) % n; }
            for (uint64_t k = 0; k < r && g == 1; k += m) {
                ys = y;
                for (uint64_t i = 0; i < m && i < r - k; ++i) {
                    y = (mulmod(y, y, n) + c) % n;
                    q = mulmod(q, x > y ? x - y : y - x, n);
                }
                g = gcd(q, n);
            }
            r <<= 1;
        } while (g == 1);
        if (g == n) {
            do {
                ys = (mulmod(ys, ys, n) + c) % n;
                g = gcd(x > ys ? x - ys : ys - x, n);
            } while (g == 1);
        }
        if (g != n) { return g; }
    }
}

static void split(uint64_t n, uint64_t *factors, unsigned *count)
{
    if (n == 1) { return; }
    if (nt_is_prime(n)) {
        factors[(*count)++] = n;
        return;
    }
    uint64_t d = rho(n);
    split(d, factors, count);
    split(n / d, factors, count);
}

unsigned nt_factor(uint64_t n, uint64_t factors[64])
{
    unsigned count = 0;
    if (n < 2) { return 0; }
    for (uint64_t p = 2; p < 1000 && p * p <= n; p += p == 2 ? 1 : 2) {
        while (n % p == 0) {
            factors[count++] = p;
            n /= p;
        }
    }
    split(n, factors, &count);
    for (unsigned i = 1; i < count; ++i) {
        uint64_t v = factors[i];
        unsigned j = i;
        for (; j && factors[j - 1] > v; --j) { factors[j] = factors[j - 1]; }
        factors[j] = v;
    }
    return count;
}
