/* cksum and sum (task 663) against GNU coreutils: "123456789" is the POSIX
 * CRC check value, "hello\n" is what `echo hello | cksum` and `sum` print. */
#include "checksums.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    unsigned failed = 0;
    struct ck_state s;
    ck_init(&s);
    ck_update(&s, "123456789", 9);
    if (ck_posix(&s) != 930766865u) { printf("FAIL cksum 123456789: %u\n", ck_posix(&s)), ++failed; }
    ck_init(&s);
    ck_update(&s, "hel", 3);
    ck_update(&s, "lo\n", 3);
    if (ck_posix(&s) != 3015617425u || ck_bsd(&s) != 36979 || ck_sysv(&s) != 542) {
        printf("FAIL hello: %u %u %u\n", ck_posix(&s), ck_bsd(&s), ck_sysv(&s));
        ++failed;
    }
    ck_init(&s);
    if (ck_posix(&s) != 4294967295u || ck_bsd(&s) || ck_sysv(&s)) { printf("FAIL empty\n"), ++failed; }
    /* 70,000 bytes of 0xff: the System V sum folds twice, and the length takes three bytes. */
    static unsigned char ones[70000];
    memset(ones, 0xff, sizeof(ones));
    ck_init(&s);
    ck_update(&s, ones, sizeof(ones));
    unsigned long long total = 255ull * sizeof(ones);
    unsigned long r = (unsigned long)((total & 0xffff) + ((total & 0xffffffff) >> 16));
    if (ck_sysv(&s) != ((r & 0xffff) + (r >> 16))) { printf("FAIL sysv fold: %u\n", ck_sysv(&s)), ++failed; }
    /* The CRC from an independent Python implementation of POSIX cksum. */
    if (ck_posix(&s) != 2060310866u) { printf("FAIL cksum 70000 bytes: %u\n", ck_posix(&s)), ++failed; }
    if (failed) { return 1; }
    printf("PASS: 5 cksum and sum cases (POSIX check value, GNU outputs, empty input, folding, a long input).\n");
    return 0;
}
