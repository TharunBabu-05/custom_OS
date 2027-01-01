/* shuf engine (task 668): the xoshiro256** reference outputs, reproducible
 * shuffles that are permutations, and uniform positions. */
#include "shuffle.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    unsigned failed = 0;
    /* The reference implementation with state {1, 2, 3, 4} gives these first outputs. */
    struct sh_random r = {{1, 2, 3, 4}};
    static const uint64_t reference[] = {11520, 0, 1509978240, 1215971899390074240u};
    for (int i = 0; i < 4; ++i) {
        uint64_t v = sh_next(&r);
        if (v != reference[i]) { printf("FAIL xoshiro256** output %d: %llu\n", i, (unsigned long long)v), ++failed; }
    }
    uint32_t a[100], b[100];
    for (uint32_t i = 0; i < 100; ++i) { a[i] = b[i] = i; }
    sh_seed(&r, 42);
    sh_shuffle(&r, a, 100);
    sh_seed(&r, 42);
    sh_shuffle(&r, b, 100);
    bool seen[100] = {0}, moved = false;
    for (uint32_t i = 0; i < 100; ++i) {
        seen[a[i]] = true;
        moved = moved || a[i] != i;
    }
    bool permutation = true;
    for (int i = 0; i < 100; ++i) { permutation = permutation && seen[i]; }
    if (memcmp(a, b, sizeof(a)) || !permutation || !moved) { printf("FAIL shuffle\n"), ++failed; }
    /* Each of 4 items lands in each position about a quarter of the time. */
    unsigned counts[4][4] = {{0}};
    sh_seed(&r, 7);
    for (int trial = 0; trial < 40000; ++trial) {
        uint32_t o[4] = {0, 1, 2, 3};
        sh_shuffle(&r, o, 4);
        for (int p = 0; p < 4; ++p) { ++counts[o[p]][p]; }
    }
    for (int i = 0; i < 4; ++i) {
        for (int p = 0; p < 4; ++p) {
            if (counts[i][p] < 9500 || counts[i][p] > 10500) {
                printf("FAIL uniformity: item %d at %d %u times\n", i, p, counts[i][p]);
                ++failed;
            }
        }
    }
    for (int i = 0; i < 1000; ++i) {
        if (sh_below(&r, 3) >= 3) { printf("FAIL bound\n"), ++failed; }
    }
    if (failed) { return 1; }
    printf("PASS: xoshiro256** reference outputs, reproducible permutations and uniform positions.\n");
    return 0;
}
