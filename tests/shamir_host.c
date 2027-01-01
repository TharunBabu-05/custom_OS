/* Shamir secret sharing over GF(2^8) (task 680): FIPS-197 field examples,
 * the whole multiplication table and shares checked against an independent
 * Python implementation (log and antilog tables over the generator 3),
 * every K-subset of the shares recovering the secret, K-1 shares giving a
 * different value, and the share text form. */
#include "shamir.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void expect(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}
static void check(const char *name, const uint8_t *got, size_t n, const char *hex)
{
    char text[2 * 64 + 1];
    for (size_t i = 0; i < n; ++i) { snprintf(text + 2 * i, 3, "%02x", got[i]); }
    text[2 * n] = 0;
    ++total;
    if (strcmp(text, hex)) {
        printf("FAIL %s: %s\n", name, text);
        ++failed;
    }
}

/* Python: share(b"OurOS secret 680", bytes((i*37+11)&255 for i in range(32)), 3, x) for x = 1..5. */
static const char *const SHARES_A[5] = {
    "1fc582ff23f0a335d382d524f0e64880", "2e237abee7e35e1a3f5486cee9058572", "7e938a0e97338e4a8fa4369e39d5f5c2",
    "a46d83a86b4647ca4767ee737a463650", "f4dd73181b96979af7975e23aa9646e0"};

int main(void)
{
    /* FIPS-197 sections 4.2 and 4.2.1. */
    expect("{57}*{83} = {c1}", gf256_mul(0x57, 0x83) == 0xc1);
    expect("{57}*{13} = {fe}", gf256_mul(0x57, 0x13) == 0xfe);
    expect("{53} and {ca} are inverses", gf256_inv(0x53) == 0xca && gf256_inv(0xca) == 0x53);
    expect("0 has no inverse and maps to 0", gf256_inv(0) == 0);
    uint32_t hash = 0;
    bool inverses = true;
    for (unsigned a = 0; a < 256; ++a) {
        for (unsigned b = 0; b < 256; ++b) { hash = hash * 31 + gf256_mul((uint8_t)a, (uint8_t)b); }
        if (a) { inverses &= gf256_mul((uint8_t)a, gf256_inv((uint8_t)a)) == 1; }
    }
    expect("multiplication table matches the Python log-table field", hash == 0xb9f66f80u);
    expect("a * inv(a) = 1 for every non-zero a", inverses);

    const uint8_t *secret = (const uint8_t *)"OurOS secret 680";
    uint8_t coefficients[32], shares[5][16], got[16];
    for (unsigned i = 0; i < 32; ++i) { coefficients[i] = (uint8_t)(i * 37 + 11); }
    char name[64];
    for (unsigned i = 0; i < 5; ++i) {
        snprintf(name, sizeof(name), "K=3 share %u", i + 1);
        expect(name, shamir_share(secret, 16, coefficients, 3, (uint8_t)(i + 1), shares[i]));
        check(name, shares[i], 16, SHARES_A[i]);
    }
    /* Every 3 of the 5 shares recover it; every 2 give something else. */
    unsigned recovered = 0, differing = 0;
    for (unsigned mask = 0; mask < 32; ++mask) {
        uint8_t x[5], y[5][16];
        unsigned count = 0;
        for (unsigned i = 0; i < 5; ++i) {
            if (mask >> i & 1) {
                x[count] = (uint8_t)(i + 1);
                memcpy(y[count++], shares[i], 16);
            }
        }
        if (count < 2) { continue; }
        expect("combine", shamir_combine(x, y[0], count, 16, got));
        if (count >= 3) { recovered += !memcmp(got, secret, 16); }
        if (count == 2) {
            bool all = true;
            for (unsigned j = 0; j < 16; ++j) { all &= got[j] != secret[j]; }
            differing += all;
        }
    }
    expect("all 16 subsets of 3 to 5 shares recover the secret", recovered == 16);
    expect("all 10 pairs give a value differing in every byte", differing == 10);

    /* Python: a 1-byte secret with K=2, and shares at x = 1, 128, 255 with K=5. */
    uint8_t one = 0x2a, c = 0xc5, y[4];
    const char *b[] = {"ef", "bb", "7e"};
    for (unsigned i = 0; i < 3; ++i) {
        expect("K=2 one byte", shamir_share(&one, 1, &c, 2, (uint8_t)(i + 1), y));
        check("K=2 one byte", y, 1, b[i]);
    }
    uint8_t secret4[4] = {0xde, 0xad, 0xbe, 0xef}, c4[16], x3[3] = {1, 128, 255}, y3[3][4];
    for (unsigned i = 0; i < 16; ++i) { c4[i] = (uint8_t)(i * 101 + 7); }
    const char *want[] = {"ae7d7ebf", "66dc6065", "bfb67769"};
    for (unsigned i = 0; i < 3; ++i) {
        expect("K=5 share", shamir_share(secret4, 4, c4, 5, x3[i], y3[i]));
        check("K=5 share", y3[i], 4, want[i]);
    }
    uint8_t x5[5] = {1, 2, 128, 200, 255}, y5[5][4], out4[4];
    for (unsigned i = 0; i < 5; ++i) { shamir_share(secret4, 4, c4, 5, x5[i], y5[i]); }
    expect("K=5 from 5 scattered shares", shamir_combine(x5, y5[0], 5, 4, out4) && !memcmp(out4, secret4, 4));
    expect("K=1 shares are the secret", shamir_share(secret4, 4, NULL, 1, 9, y) && !memcmp(y, secret4, 4));

    uint8_t dx[2] = {3, 3}, zx[2] = {0, 1};
    expect("duplicate x refused", !shamir_combine(dx, shares[0], 2, 16, got));
    expect("x = 0 refused", !shamir_combine(zx, shares[0], 2, 16, got));
    expect("no shares refused", !shamir_combine(dx, shares[0], 0, 16, got));
    expect("x = 0 share refused", !shamir_share(secret, 16, coefficients, 3, 0, got));
    expect("k = 0 refused", !shamir_share(secret, 16, coefficients, 0, 1, got));

    char text[64];
    size_t n = shamir_format(200, (const uint8_t *)"\x01\xab", 2, text, sizeof(text));
    expect("format", n == 8 && !strcmp(text, "200-01ab"));
    expect("format needs room for the NUL", !shamir_format(200, (const uint8_t *)"\x01\xab", 2, text, 8));
    uint8_t px, py[4];
    size_t pn;
    expect(
        "parse", shamir_parse("200-01AB", 8, &px, py, 4, &pn) && px == 200 && pn == 2 && py[0] == 1 && py[1] == 0xab);
    expect("parse x = 7", shamir_parse("7-ff", 4, &px, py, 4, &pn) && px == 7 && pn == 1 && py[0] == 0xff);
    const char *bad[] = {"0-00", "256-00", "01-00", "1-0",     "1-zz",        "1-",
                         "-00",  "1:00",   "1-00 ", "1234-00", "1-0000000000"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        snprintf(name, sizeof(name), "parse refuses \"%s\"", bad[i]);
        expect(name, !shamir_parse(bad[i], strlen(bad[i]), &px, py, 4, &pn));
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u Shamir cases (FIPS-197 field, Python shares, every subset, text form).\n", total);
    return 0;
}
