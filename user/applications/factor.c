/* factor [NUMBER...] (task 667): prime factors of 64-bit numbers given as
 * arguments or, without arguments, read from standard input. */
#include "libc.h"
#include "numtheory.h"
#include "text_io.h"

static bool factor_one(const char *text, size_t bytes)
{
    uint64_t n = 0;
    bool valid = bytes > 0 && bytes <= 20;
    for (size_t i = 0; valid && i < bytes; ++i) {
        unsigned d = (unsigned)(text[i] - '0');
        valid = d <= 9 && n <= (UINT64_MAX - d) / 10;
        n = n * 10 + d;
    }
    if (!valid) {
        printf("factor: '%.*s' is not a valid positive integer\n", (int)bytes, text);
        return false;
    }
    uint64_t factors[64];
    unsigned count = nt_factor(n, factors);
    printf("%llu:", (unsigned long long)n);
    for (unsigned i = 0; i < count; ++i) { printf(" %llu", (unsigned long long)factors[i]); }
    printf("\n");
    return true;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    int result = 0;
    char arg[32];
    for (unsigned i = 1; i < argc; ++i) {
        int64_t n = uos_arg(i, arg, sizeof(arg));
        if (n < 0 || !factor_one(arg, (size_t)n)) { result = 1; }
    }
    if (argc > 1) { return result; }
    struct text_reader reader = {.input = 0};
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline;
    int status;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        for (size_t at = 0; at < bytes;) {
            while (at < bytes && (line[at] == ' ' || line[at] == '\t')) { ++at; }
            size_t start = at;
            while (at < bytes && line[at] != ' ' && line[at] != '\t') { ++at; }
            if (at > start && !factor_one((const char *)line + start, at - start)) { result = 1; }
        }
    }
    return status < 0 ? 1 : result;
}
