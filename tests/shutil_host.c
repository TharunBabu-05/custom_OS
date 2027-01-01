/* printf, seq and the xargs reader (task 624), with the output of GNU
 * coreutils printf and seq and of GNU findutils xargs. */
#include "shutil.h"
#include <stdio.h>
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
static bool ignore(void *context, const char *data, size_t bytes)
{
    (void)context;
    (void)data;
    (void)bytes;
    return true;
}

struct pcase {
    const char *format, *args[4], *expect;
    int status;
};
static const struct pcase printf_cases[] = {
    {"%s-%s\\n", {"a", "b"}, "a-b\n", 0},
    {"%d %d\\n", {"1", "2", "3"}, "1 2\n3 0\n", 0},
    {"%5s|%-5s|\\n", {"ab", "cd"}, "   ab|cd   |\n", 0},
    {"%.2s\\n", {"abcdef"}, "ab\n", 0},
    {"%05d\\n", {"42"}, "00042\n", 0},
    {"%+d % d\\n", {"5", "5"}, "+5  5\n", 0},
    {"%x %X %o %#x\\n", {"255", "255", "8", "255"}, "ff FF 10 0xff\n", 0},
    {"%u\\n", {"-1"}, "18446744073709551615\n", 0},
    {"%c%c\\n", {"hello", "world"}, "hw\n", 0},
    {"%d\\n", {"'A"}, "65\n", 0},
    {"%d\\n", {"0x1f"}, "31\n", 0},
    {"%d\\n", {"010"}, "8\n", 0},
    {"%b\\n", {"a\\tb"}, "a\tb\n", 0},
    {"%b|\\n", {"x\\cy"}, "x", 0},
    {"%b\\n", {"\\0101"}, "A\n", 0},
    {"a\\tb\\n", {NULL}, "a\tb\n", 0},
    {"\\101\\n", {NULL}, "A\n", 0},
    {"%%\\n", {NULL}, "%\n", 0},
    {"%*d|\\n", {"5", "42"}, "   42|\n", 0},
    {"%-*d|\\n", {"4", "7"}, "7   |\n", 0},
    {"%.3f\\n", {"3.14159"}, "3.142\n", 0},
    {"%e\\n", {"12345.678"}, "1.234568e+04\n", 0},
    {"%g\\n", {"0.0001"}, "0.0001\n", 0},
    {"%g\\n", {"100000"}, "100000\n", 0},
    {"%g\\n", {"1000000"}, "1e+06\n", 0},
    {"%g\\n", {"3.50"}, "3.5\n", 0},
    {"%G\\n", {"0.00001234"}, "1.234E-05\n", 0},
    {"%08.3g|\\n", {"-2.5"}, "-00002.5|\n", 0},
    {"%5.1f|\\n", {"2.26"}, "  2.3|\n", 0},
    {"%d\\n", {"abc"}, "0\n", 1},
    {"%d\\n", {"12x"}, "12\n", 1},
    {"%q\\n", {NULL}, "", 2},
    {"%s\\n", {NULL}, "\n", 0},
    {"no args\\n", {"extra"}, "no args\n", 0},
    {"%s %s\\n", {"a"}, "a \n", 0},
    {"[%3c]\\n", {"z"}, "[  z]\n", 0},
    {"stop\\cnow", {NULL}, "stop", 0},
};

struct scase {
    const char *first, *increment, *last, *separator;
    bool pad;
    const char *expect;
    int status;
};
static const struct scase seq_cases[] = {
    {"1", NULL, "3", "\n", false, "1\n2\n3\n", 0},
    {"1", "2", "9", "\n", false, "1\n3\n5\n7\n9\n", 0},
    {"5", "-2", "1", "\n", false, "5\n3\n1\n", 0},
    {"0.5", "0.25", "1", "\n", false, "0.50\n0.75\n1.00\n", 0},
    {"-1", NULL, "1", "\n", false, "-1\n0\n1\n", 0},
    {"8", NULL, "10", "\n", true, "08\n09\n10\n", 0},
    {"-5", NULL, "-3", "\n", true, "-5\n-4\n-3\n", 0},
    {"1", NULL, "3", ",", false, "1,2,3\n", 0},
    {"3", NULL, "1", "\n", false, "", 0},
    {"1", "0", "3", "\n", false, "", 1},
    {"x", NULL, "3", "\n", false, "", 1},
    {"1.5", NULL, "3", "\n", false, "1.5\n2.5\n", 0},
};

struct source {
    const char *data;
    size_t at, bytes;
};
static int source_getc(void *context)
{
    struct source *s = context;
    return s->at < s->bytes ? (unsigned char)s->data[s->at++] : -1;
}

struct xcase {
    enum shutil_xargs_mode mode;
    const char *input;
    size_t bytes;
    const char *items[4];
    int last;
};
static const struct xcase xargs_cases[] = {
    {XARGS_WORDS, "a b\tc\n  d", 10, {"a", "b", "c", "d"}, 0},
    {XARGS_WORDS, "'x y' \"z w\" e\\ f", 17, {"x y", "z w", "e f"}, 0},
    {XARGS_WORDS, "'abc", 4, {NULL}, -1},
    {XARGS_NUL, "a b\0c\0", 6, {"a b", "c"}, 0},
    {XARGS_LINES, "  one two\n\nthree\n", 17, {"one two", "three"}, 0},
};

int main(void)
{
    unsigned failed = 0, total = 0;
    for (size_t i = 0; i < sizeof(printf_cases) / sizeof(*printf_cases); ++i, ++total) {
        const struct pcase *c = &printf_cases[i];
        unsigned count = 0;
        while (count < 4 && c->args[count]) { ++count; }
        /* The formats above are written as a shell passes them: escapes unexpanded. */
        char format[128];
        size_t n = 0;
        for (const char *f = c->format; *f; ++f) { format[n++] = *f; }
        format[n] = 0;
        used = 0;
        output[0] = 0;
        int status = shutil_printf(format, c->args, count, collect, NULL, ignore);
        if (status != c->status || strcmp(output, c->expect)) {
            printf(
                "FAIL printf %zu '%s': expected [%s] %d, got [%s] %d\n", i + 1, c->format, c->expect, c->status, output,
                status);
            ++failed;
        }
    }
    for (size_t i = 0; i < sizeof(seq_cases) / sizeof(*seq_cases); ++i, ++total) {
        const struct scase *c = &seq_cases[i];
        used = 0;
        output[0] = 0;
        int status = shutil_seq(c->first, c->increment, c->last, c->separator, c->pad, collect, NULL);
        if (status != c->status || strcmp(output, c->expect)) {
            printf("FAIL seq %zu: expected [%s] %d, got [%s] %d\n", i + 1, c->expect, c->status, output, status);
            ++failed;
        }
    }
    for (size_t i = 0; i < sizeof(xargs_cases) / sizeof(*xargs_cases); ++i, ++total) {
        const struct xcase *c = &xargs_cases[i];
        struct source source = {c->input, 0, c->bytes};
        char item[64];
        int result;
        unsigned k = 0;
        bool ok = true;
        while ((result = shutil_xargs_next(c->mode, source_getc, &source, item, sizeof(item))) == 1) {
            ok = ok && k < 4 && c->items[k] && !strcmp(item, c->items[k]);
            ++k;
        }
        ok = ok && result == c->last && (k == 4 || !c->items[k]);
        if (!ok) {
            printf("FAIL xargs %zu: %u items, last %d\n", i + 1, k, result);
            ++failed;
        }
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u printf, seq and xargs cases.\n", total);
    return 0;
}
