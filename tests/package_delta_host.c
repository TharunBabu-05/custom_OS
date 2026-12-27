/* Host checks for package deltas (task 607). */
#include "package_delta.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static size_t op(unsigned char *d, size_t at, unsigned kind, uint32_t a, uint32_t b)
{
    d[at++] = (unsigned char)kind;
    for (unsigned i = 0; i < 4; ++i) { d[at++] = (unsigned char)(a >> (8 * i)); }
    if (kind == PACKAGE_DELTA_COPY) {
        for (unsigned i = 0; i < 4; ++i) { d[at++] = (unsigned char)(b >> (8 * i)); }
    }
    return at;
}

int main(void)
{
    const unsigned char base[] = "hello, old world!";
    unsigned char delta[64], out[32];
    size_t n = op(delta, 0, PACKAGE_DELTA_COPY, 0, 7);
    n = op(delta, n, PACKAGE_DELTA_ADD, 3, 0);
    memcpy(delta + n, "new", 3);
    n += 3;
    n = op(delta, n, PACKAGE_DELTA_COPY, 10, 7);
    assert(package_delta_apply(base, 17, delta, n, out, 17) && !memcmp(out, "hello, new world!", 17));
    assert(!package_delta_apply(base, 17, delta, n, out, 18)); /* output size must match */
    assert(!package_delta_apply(base, 17, delta, n, out, 16)); /* and must not overflow */
    assert(!package_delta_apply(base, 16, delta, n, out, 17)); /* copy past the base */
    assert(!package_delta_apply(base, 17, delta, n - 1, out, 17)); /* a truncated operation */
    unsigned char bad[16];
    size_t m = op(bad, 0, PACKAGE_DELTA_ADD, 9, 0);
    memcpy(bad + m, "abc", 3);
    assert(!package_delta_apply(base, 17, bad, m + 3, out, 9)); /* an ADD longer than the delta */
    bad[0] = 7;
    assert(!package_delta_apply(base, 17, bad, 5, out, 9)); /* an unknown operation */
    m = op(bad, 0, PACKAGE_DELTA_COPY, 0, 0);
    assert(!package_delta_apply(base, 17, bad, m, out, 0)); /* empty operations are refused */
    assert(package_delta_apply(base, 17, NULL, 0, out, 0)); /* an empty member */
    puts(
        "PASS: package deltas rebuild a member from COPY and ADD operations and refuse bad bounds, truncation and "
        "unknown operations.");
    return 0;
}
