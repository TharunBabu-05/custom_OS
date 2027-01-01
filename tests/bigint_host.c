/* Big integers (task 670) against Python's integers (bigint-vectors.py). */
#include "bigint.h"
#include <stdio.h>
#include <string.h>

static bool parse_hex(struct bn *n, const char *s) { return bn_parse(n, s, strlen(s), 16); }

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *in = fopen(argv[1], "r");
    if (!in) { return 2; }
    static char line[2048], op[16], a_text[600], b_text[600], c_text[600], want[1200], got[1600];
    unsigned cases = 0, failed = 0;
    while (fgets(line, sizeof(line), in)) {
        if (sscanf(line, "%15s %599s %599s %599s %1199s", op, a_text, b_text, c_text, want) != 5) { return 2; }
        static struct bn a, b, c, r;
        if (!parse_hex(&a, a_text) || !parse_hex(&b, b_text) || !parse_hex(&c, c_text)) { return 2; }
        bool ok;
        unsigned radix = 16;
        if (!strcmp(op, "add")) {
            ok = bn_add(&r, &a, &b);
        } else if (!strcmp(op, "sub")) {
            ok = bn_sub(&r, &a, &b);
        } else if (!strcmp(op, "mul")) {
            ok = bn_mul(&r, &a, &b);
        } else if (!strcmp(op, "div")) {
            ok = bn_divmod(&r, NULL, &a, &b);
        } else if (!strcmp(op, "mod")) {
            ok = bn_divmod(NULL, &r, &a, &b);
        } else if (!strcmp(op, "pow")) {
            ok = bn_pow(&r, &a, &b);
        } else if (!strcmp(op, "powmod")) {
            ok = bn_powmod(&r, &a, &b, &c);
        } else if (!strcmp(op, "gcd")) {
            bn_gcd(&r, &a, &b);
            ok = true;
        } else if (!strcmp(op, "sqrt")) {
            ok = bn_sqrt(&r, &a);
        } else {
            r = a;
            radix = b.used ? b.limb[0] : 10;
            ok = true;
        }
        ok = ok && bn_format(&r, radix, got, sizeof(got)) && !strcmp(got, want);
        if (!ok) {
            if (failed < 5) { printf("FAIL %s %s %s: got %s want %s\n", op, a_text, b_text, got, want); }
            ++failed;
        }
        ++cases;
    }
    fclose(in);
    static struct bn x, y;
    bn_set_u64(&x, 5);
    y.used = 0;
    y.negative = false;
    if (bn_divmod(&x, NULL, &x, &y) || bn_parse(&x, "12G", 3, 16) || bn_parse(&x, "", 0, 10)) {
        printf("FAIL division by zero or bad digits accepted\n");
        ++failed;
    }
    if (failed || cases != 1000) {
        printf("%u of %u big-integer cases failed\n", failed, cases);
        return 1;
    }
    printf("PASS: %u big-integer operations match Python's integers.\n", cases);
    return 0;
}
