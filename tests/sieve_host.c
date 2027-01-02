/* primes (task 701): counts against the known values of pi(x) up to 10^9
 * and 2^30, and windows near 2^32, 10^12, 10^18 and 2^64 against primes
 * listed by a Python Miller-Rabin (pow() with the first 12 prime bases). */
#include "sieve.h"
#include <stdio.h>
#include <string.h>

static struct sieve sieve;
static unsigned failed, total;
static void check(bool ok, const char *what)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", what);
        ++failed;
    }
}
static char output[4096];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}
/* The count, the sum modulo 2^64, the first and the last prime of a window. */
static void window(uint64_t low, uint64_t stop, unsigned count, uint64_t sum, uint64_t first, uint64_t last)
{
    uint64_t p, n = 0, s = 0, a = 0, z = 0;
    sieve_init(&sieve, low, stop);
    while (sieve_next(&sieve, &p)) {
        if (!n++) { a = p; }
        s += p;
        z = p;
    }
    char what[96];
    snprintf(what, sizeof(what), "window %llu +%llu", (unsigned long long)low, (unsigned long long)(stop - low));
    check(n == count && s == sum && a == first && z == last && sieve_count(&sieve, low, stop) == count, what);
}

int main(void)
{
    /* pi(10^k) and pi(2^k) (OEIS A006880 and A007053). */
    static const uint64_t pi10[] = {0, 4, 25, 168, 1229, 9592, 78498, 664579, 5761455, 50847534};
    uint64_t x = 1;
    for (int k = 1; k <= 9; ++k) {
        x *= 10;
        char what[64];
        snprintf(what, sizeof(what), "pi(10^%d)", k);
        check(sieve_count(&sieve, 0, x + 1) == pi10[k], what);
    }
    static const struct {
        int k;
        uint64_t pi;
    } pi2[] = {{1, 1},    {2, 2},     {3, 4},      {4, 6},        {8, 54},
               {10, 172}, {16, 6542}, {20, 82025}, {24, 1077871}, {30, 54400028}};
    for (size_t i = 0; i < sizeof(pi2) / sizeof(*pi2); ++i) {
        char what[64];
        snprintf(what, sizeof(what), "pi(2^%d)", pi2[i].k);
        check(sieve_count(&sieve, 0, (UINT64_C(1) << pi2[i].k) + 1) == pi2[i].pi, what);
    }
    check(
        sieve_count(&sieve, 0, 2) == 0 && sieve_count(&sieve, 2, 3) == 1 && sieve_count(&sieve, 3, 3) == 0 &&
            sieve_count(&sieve, 9, 10) == 0 && sieve_count(&sieve, 100, 50) == 0,
        "small ranges");
    window(UINT64_C(4294966296), UINT64_C(4294966296) + 2000, 92, 395137002452u, 4294966297u, 4294968289u);
    window(1000000000000u, 1000000000000u + 2000, 70, 70000000068544u, 1000000000039u, 1000000001999u);
    window(
        1000000000000000000u, 1000000000000000000u + 1000, 23, 4553255926290459793u, 1000000000000000003u,
        1000000000000000997u);
    window(18446744073709549616u, UINT64_MAX, 46, 18446744073709502946u, 18446744073709549621u, 18446744073709551557u);
    /* The ten primes below 2^64 are 2^64 less 59, 83, 95, 179, 189, 257, 279, 323, 353 and 363. */
    {
        static const unsigned below[] = {363, 353, 323, 279, 257, 189, 179, 95, 83, 59};
        uint64_t p;
        bool ok = true;
        sieve_init(&sieve, UINT64_MAX - 399, UINT64_MAX);
        for (int i = 0; i < 10; ++i) { ok = ok && sieve_next(&sieve, &p) && p == 0 - (uint64_t)below[i]; }
        check(ok && !sieve_next(&sieve, &p), "the primes below 2^64");
    }
    used = 0;
    check(
        sieve_print(&sieve, 0, 30, false, false, collect, NULL) &&
            !strcmp(output, "2\n3\n5\n7\n11\n13\n17\n19\n23\n29\n"),
        "printing");
    used = 0;
    check(
        sieve_print(&sieve, 10, 30, true, true, collect, NULL) &&
            !strcmp(output, "b\nd (2)\n11 (4)\n13 (2)\n17 (4)\n1d (6)\n"),
        "hex and gaps");
    if (failed) {
        printf("%u of %u sieve cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u sieve cases (pi(x) to 10^9 and 2^30, windows near 2^32, 10^12, 10^18 and 2^64).\n", total);
    return 0;
}
