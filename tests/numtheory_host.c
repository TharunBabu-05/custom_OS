/* factor (task 667) against factorisations built by numtheory-vectors.py. */
#include "numtheory.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *in = fopen(argv[1], "r");
    if (!in) { return 2; }
    char line[512];
    unsigned cases = 0, failed = 0;
    while (fgets(line, sizeof(line), in)) {
        char *at = line, *end;
        uint64_t n = strtoull(at, &end, 10), want[64], got[64];
        unsigned count = 0;
        for (at = end; count < 64; at = end) {
            uint64_t f = strtoull(at, &end, 10);
            if (end == at) { break; }
            want[count++] = f;
        }
        unsigned found = nt_factor(n, got);
        bool ok = found == count;
        for (unsigned i = 0; ok && i < count; ++i) { ok = got[i] == want[i]; }
        ok = ok && nt_is_prime(n) == (count == 1);
        if (!ok) {
            printf("FAIL %" PRIu64 ": %u factors\n", n, found);
            ++failed;
        }
        ++cases;
    }
    fclose(in);
    uint64_t f[64];
    if (nt_factor(0, f) || nt_factor(1, f) || nt_factor(UINT64_MAX, f) != 7 || nt_is_prime(1) ||
        !nt_is_prime(18446744073709551557u)) {
        printf("FAIL edge cases\n");
        ++failed;
    }
    if (failed || cases != 1000) {
        printf("%u of %u factorisations failed\n", failed, cases);
        return 1;
    }
    printf("PASS: %u factorisations and primality results match numbers built from known primes.\n", cases);
    return 0;
}
