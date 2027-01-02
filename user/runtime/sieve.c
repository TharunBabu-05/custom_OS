/* primes (task 701): a segmented sieve of Eratosthenes over odd numbers. */
#include "sieve.h"
#include "numtheory.h"

/* Composites below 65537^2 have a factor below 2^16; past it, survivors are tested. */
static const uint64_t sieved_exactly = UINT64_C(65537) * 65537;

static void base_primes(struct sieve *s)
{
    /* composite[i] stands for 2i + 1 below 2^16. */
    uint8_t *odd = s->composite;
    for (unsigned i = 0; i < 32768; ++i) { odd[i] = 0; }
    s->base_count = 0;
    for (unsigned i = 1; i < 32768; ++i) {
        if (odd[i]) { continue; }
        unsigned p = 2 * i + 1;
        s->base[s->base_count++] = p;
        for (unsigned j = p * p / 2; j < 32768; j += p) { odd[j] = 1; }
    }
}

/* Sieves the segment of s->size odd numbers from s->low. */
static void sieve_segment(struct sieve *s)
{
    for (size_t i = 0; i < s->size; ++i) { s->composite[i] = 0; }
    uint64_t last = s->low + 2 * (uint64_t)(s->size - 1);
    for (unsigned k = 0; k < s->base_count; ++k) {
        uint64_t p = s->base[k];
        if (p * p > last) { break; }
        uint64_t index;
        if (s->low <= p * p) {
            index = (p * p - s->low) / 2;
        } else {
            /* The first odd multiple of p at or after low. */
            uint64_t offset = s->low % p ? p - s->low % p : 0;
            if (offset & 1) { offset += p; }
            index = offset / 2;
        }
        for (; index < s->size; index += p) { s->composite[index] = 1; }
    }
    s->index = 0;
}

/* Loads the next segment; false when the range is done. */
static bool advance(struct sieve *s)
{
    if (s->done) { return false; }
    if (s->size) {
        uint64_t left = (s->stop - s->low + 1) / 2;
        if (left <= s->size) {
            s->done = true;
            return false;
        }
        s->low += 2 * (uint64_t)s->size;
    }
    uint64_t left = (s->stop - s->low + 1) / 2;
    s->size = left < SV_SEGMENT ? (size_t)left : SV_SEGMENT;
    sieve_segment(s);
    return true;
}

void sieve_init(struct sieve *s, uint64_t low, uint64_t stop)
{
    if (!s->base_count) { base_primes(s); }
    s->stop = stop;
    s->two = low <= 2 && 2 < stop;
    s->low = low < 3 ? 3 : low | 1;
    s->done = s->low >= stop;
    s->size = s->index = 0;
}

static bool survivor(const struct sieve *s, size_t i, uint64_t *prime)
{
    if (s->composite[i]) { return false; }
    uint64_t n = s->low + 2 * (uint64_t)i;
    if (n >= sieved_exactly && !nt_is_prime(n)) { return false; }
    *prime = n;
    return true;
}

bool sieve_next(struct sieve *s, uint64_t *prime)
{
    if (s->two) {
        s->two = false;
        *prime = 2;
        return true;
    }
    for (;;) {
        if (s->index == s->size && !advance(s)) { return false; }
        while (s->index < s->size) {
            if (survivor(s, s->index++, prime)) { return true; }
        }
    }
}

uint64_t sieve_count(struct sieve *s, uint64_t low, uint64_t stop)
{
    if (low >= stop) { return 0; }
    sieve_init(s, low, stop);
    uint64_t count = s->two, prime;
    s->two = false;
    while (advance(s)) {
        for (size_t i = 0; i < s->size; ++i) { count += survivor(s, i, &prime); }
        s->index = s->size;
    }
    return count;
}

static size_t format(char *out, uint64_t value, bool hex)
{
    char digits[24];
    size_t n = 0;
    unsigned radix = hex ? 16 : 10;
    do {
        digits[n++] = "0123456789abcdef"[value % radix];
        value /= radix;
    } while (value);
    for (size_t i = 0; i < n; ++i) { out[i] = digits[n - 1 - i]; }
    return n;
}

bool sieve_print(struct sieve *s, uint64_t low, uint64_t stop, bool hex, bool gaps, sv_write write, void *context)
{
    char buffer[1024];
    size_t used = 0;
    uint64_t prime, previous = 0;
    bool first = true;
    if (low >= stop) { return true; }
    sieve_init(s, low, stop);
    while (sieve_next(s, &prime)) {
        if (used > sizeof(buffer) - 64) {
            if (!write(context, buffer, used)) { return false; }
            used = 0;
        }
        used += format(buffer + used, prime, hex);
        if (gaps && !first) {
            buffer[used++] = ' ';
            buffer[used++] = '(';
            used += format(buffer + used, prime - previous, hex);
            buffer[used++] = ')';
        }
        buffer[used++] = '\n';
        previous = prime;
        first = false;
    }
    return !used || write(context, buffer, used);
}
