/* ustats (task 705) against Python 3.12's statistics module: the reports
 * come from scripts/ustats-vectors.py, which runs statistics on Decimal
 * data with 100-digit precision. */
#include "ustats.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char output[8192];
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

static unsigned failed, total;

static void check_parse(const char *text, bool ok, long long expect_units)
{
    us_value v = 0;
    ++total;
    bool got = us_parse(text, strlen(text), &v);
    if (got != ok || (ok && v != (us_value)expect_units)) {
        ++failed;
        printf("FAIL parse [%s]: expected %d %lld, got %d %lld\n", text, ok, expect_units, got, (long long)v);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        puts("usage: test-ustats VECTORS");
        return 2;
    }
    check_parse("1", true, 1000000000);
    check_parse("-2.5", true, -2500000000);
    check_parse("+0.000000001", true, 1);
    check_parse("1e-9", true, 1);
    check_parse("1.5e3", true, 1500000000000);
    check_parse("1.0000000000", true, 1000000000);
    check_parse(".5", true, 500000000);
    check_parse("1200e-2", true, 12000000000);
    check_parse("0", true, 0);
    check_parse("-0.0", true, 0);
    check_parse("1.0000000001", false, 0);
    check_parse("1e-10", false, 0);
    check_parse("1e28", false, 0);
    check_parse("abc", false, 0);
    check_parse("", false, 0);
    check_parse("-", false, 0);
    check_parse("1e", false, 0);
    check_parse("1.2.3", false, 0);
    check_parse("1,5", false, 0);
    us_value big;
    ++total;
    if (!us_parse("9999999999999999999999999999.999999999", 38, &big) || big <= 0) {
        ++failed;
        puts("FAIL parse of the largest value");
    }
    FILE *file = fopen(argv[1], "r");
    if (!file) {
        printf("FAIL cannot open %s\n", argv[1]);
        return 1;
    }
    static char line[16384];
    static us_value values[256];
    static uint32_t index[256], temp[256];
    unsigned reports = 0;
    while (fgets(line, sizeof(line), file)) {
        char *fields[5] = {line};
        unsigned f = 1;
        for (char *p = line; *p && f < 5; ++p) {
            if (*p == '|') {
                *p = 0;
                fields[f++] = p + 1;
            }
        }
        line[strcspn(line, "\n")] = 0;
        if (f != 5) {
            puts("FAIL malformed vector");
            ++failed;
            continue;
        }
        fields[4][strcspn(fields[4], "\n")] = 0;
        struct us_options o;
        us_defaults(&o);
        o.decimals = (unsigned)atoi(fields[0]);
        o.inclusive = !strcmp(fields[1], "inclusive");
        o.count = 0;
        for (char *p = fields[2]; *p && o.count < US_PERCENTILES; ++p) {
            o.percentiles[o.count++] = (unsigned)strtoul(p, &p, 10);
            if (!*p) { break; }
        }
        size_t n = 0;
        bool parsed = true;
        for (char *word = strtok(fields[3], " "); word && n < 256; word = strtok(NULL, " ")) {
            parsed &= us_parse(word, strlen(word), &values[n++]);
        }
        used = 0;
        output[0] = 0;
        ++total;
        ++reports;
        bool ok = parsed && us_report(values, n, index, temp, &o, collect, NULL);
        for (char *p = output; *p; ++p) {
            if (*p == '\n') { *p = ';'; }
        }
        if (used) { output[used - 1] = 0; }
        if (!ok || strcmp(output, fields[4])) {
            if (++failed <= 10) {
                printf(
                    "FAIL [%s] %s %s:\n  expected %s\n  got      %s\n", fields[3], fields[0], fields[1], fields[4],
                    output);
            }
        }
    }
    fclose(file);
    if (failed) {
        printf("%u of %u ustats cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u ustats cases (%u reports from Python's statistics)\n", total, reports);
    return 0;
}
