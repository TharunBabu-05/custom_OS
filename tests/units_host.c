/* units (task 693). Conversions come from scripts/units-vectors.py (exact
 * Python fractions on an independently derived table); the literal cases
 * below are published values (NIST SP 811 and Handbook 44, IAU 2012). */
#include "units.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;

static void check(const char *value, const char *from, const char *to, unsigned digits, const char *expect)
{
    char out[UN_RESULT_BYTES];
    ++total;
    enum un_status status = un_convert(value, from, to, digits, out);
    if (status != UN_OK || strcmp(out, expect)) {
        if (++failed <= 20) {
            printf(
                "FAIL %s %s -> %s (%u digits): expected %s, got %s (status %d)\n", value, from, to, digits, expect, out,
                status);
        }
    }
}

static void check_status(const char *value, const char *from, const char *to, unsigned digits, enum un_status expect)
{
    char out[UN_RESULT_BYTES];
    ++total;
    enum un_status status = un_convert(value, from, to, digits, out);
    if (status != expect) {
        ++failed;
        printf("FAIL %s %s -> %s: expected status %d, got %d\n", value, from, to, expect, status);
    }
}

static const struct {
    const char *value, *from, *to, *expect;
} published[] = {
    {"1", "mi", "km", "1.609344"},
    {"1", "in", "cm", "2.54"},
    {"1", "gal", "L", "3.785411784"},
    {"1", "lb", "kg", "0.45359237"},
    {"100", "F", "C", "37.77777778"},
    {"-40", "C", "F", "-40"},
    {"0", "K", "C", "-273.15"},
    {"1", "ly", "m", "9.460730473e+15"},
    {"1", "au", "km", "149597870.7"},
    {"1", "GiB", "B", "1073741824"},
    {"1", "floz", "mL", "29.57352956"},
    {"1", "impgal", "L", "4.54609"},
    {"1", "kn", "km/h", "1.852"},
    {"1", "mph", "km/h", "1.609344"},
    {"1", "yr", "d", "365.25"},
    {"1", "pc", "ly", "3.261563777"},
    {"1", "c", "km/s", "299792.458"},
    {"1", "acreft", "m3", "1233.481838"},
    {"98.6", "F", "C", "37"},
    {"1", "ozt", "g", "31.1034768"},
    {"1", "slug", "kg", "14.59390294"},
    {"1", "nmi", "mi", "1.150779448"},
    {"1", "MB", "KiB", "976.5625"},
    {"1", "Mbit", "kB", "125"},
    {"12", "kilometres", "miles", "7.456454307"},
    {"6", "feet", "inches", "72"},
    {"1", "st", "lb", "14"},
    {"1", "bbl", "gal", "42"},
    {"212", "degF", "kelvin", "373.15"},
    {"1", "cup", "tbsp", "16"},
    {"3", "\xc2\xb5s", "ns", "3000"},
    {"1", "\xc3\x85", "nm", "0.1"},
    {"1", "fortnight", "h", "336"},
    {"1", "kibibytes", "bits", "8192"},
};

int main(int argc, char **argv)
{
    if (argc != 2) {
        puts("usage: test-units VECTORS");
        return 2;
    }
    for (size_t i = 0; i < sizeof(published) / sizeof(published[0]); ++i) {
        check(published[i].value, published[i].from, published[i].to, 10, published[i].expect);
    }
    /* Digits, rounding half to even and the %g layout. */
    check("2.5", "m", "m", 1, "2");
    check("3.5", "m", "m", 1, "4");
    check("9.96", "m", "m", 2, "10");
    check("0.0001", "m", "m", 10, "0.0001");
    check("0.00001", "m", "m", 10, "1e-05");
    check("1", "m", "m", 40, "1");
    check("1", "in", "nm", 3, "2.54e+07");
    check("1", "km", "mm", 6, "1e+06");
    check("1", "km", "mm", 7, "1000000");
    check("2", "ft", "mi", 40, "0.0003787878787878787878787878787878787878788");
    check("1/3", "h", "min", 10, "20");
    check("0", "C", "C", 10, "0");
    check_status("1", "m", "kg", 10, UN_MISMATCH);
    check_status("1", "parsnip", "m", 10, UN_UNKNOWN_FROM);
    check_status("1", "m", "KB", 10, UN_UNKNOWN_TO);
    check_status("1", "KiB", "Kim", 10, UN_UNKNOWN_TO); /* binary prefixes are for data only */
    check_status("1x", "m", "ft", 10, UN_BAD_NUMBER);
    check_status("1e", "m", "ft", 10, UN_BAD_NUMBER);
    check_status("1e401", "m", "ft", 10, UN_BAD_NUMBER);
    check_status("1/0", "m", "ft", 10, UN_BAD_NUMBER);
    check_status("1", "m", "ft", 0, UN_BAD_NUMBER);
    check_status("1", "m", "ft", UN_DIGITS_MAX + 1, UN_BAD_NUMBER);
    enum un_kind kind;
    ++total;
    if (!un_kind_of("kilogram", &kind) || kind != UN_MASS || un_kind_of("kilo", &kind)) {
        ++failed;
        puts("FAIL un_kind_of");
    }
    FILE *file = fopen(argv[1], "r");
    if (!file) {
        printf("FAIL cannot open %s\n", argv[1]);
        return 1;
    }
    char line[512], value[128], from[64], to[64], expect[128];
    unsigned digits, vectors = 0;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "%127s %63s %63s %u %127s", value, from, to, &digits, expect) != 5) {
            printf("FAIL malformed vector: %s", line);
            ++failed;
            continue;
        }
        check(value, from, to, digits, expect);
        ++vectors;
    }
    fclose(file);
    if (failed) {
        printf("%u of %u units cases failed\n", failed, total);
        return 1;
    }
    printf(
        "PASS: %u units cases (%u from Python, %u published values)\n", total, vectors,
        (unsigned)(sizeof(published) / sizeof(published[0])));
    return 0;
}
