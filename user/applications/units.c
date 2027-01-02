/* units [-d DIGITS] [VALUE] FROM TO | units -l [KIND] | units [-d DIGITS] < LINES
 * (task 693): converts VALUE (1 by default) and prints the result with ten
 * significant digits, or DIGITS, and the target unit. Without a unit it
 * reads "VALUE FROM TO" lines from standard input. -l lists the units of a
 * kind (length, mass, time, volume, speed, data or temperature). */
#include "libc.h"
#include "text_io.h"
#include "units.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static int convert(const char *value, const char *from, const char *to, unsigned digits)
{
    char out[UN_RESULT_BYTES];
    switch (un_convert(value, from, to, digits, out)) {
        case UN_OK: printf("%s %s\n", out, to); return 0;
        case UN_BAD_NUMBER: printf("units: '%s' is not a number\n", value); return 1;
        case UN_UNKNOWN_FROM: printf("units: unknown unit '%s'\n", from); return 1;
        case UN_UNKNOWN_TO: printf("units: unknown unit '%s'\n", to); return 1;
        default: {
            enum un_kind a = UN_LENGTH, b = UN_LENGTH;
            (void)un_kind_of(from, &a);
            (void)un_kind_of(to, &b);
            printf("units: cannot convert %s (%s) to %s (%s)\n", from, un_kind_name(a), to, un_kind_name(b));
            return 1;
        }
    }
}

/* Splits a line into at most three words. */
static unsigned split(char *line, char *words[3])
{
    unsigned count = 0;
    for (char *p = line; *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\r') { *p++ = 0; }
        if (!*p) { break; }
        if (count == 3) { return 4; }
        words[count++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r') { ++p; }
    }
    return count;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned digits = 10, at = 1;
    static char args[3][128];
    char option[16];
    if (argc > 1 && uos_arg(1, option, sizeof(option)) > 0 && !strcmp(option, "-l")) {
        char kind[16] = "";
        if (argc > 3 || (argc == 3 && uos_arg(2, kind, sizeof(kind)) <= 0)) { return 2; }
        int status = 0;
        for (unsigned k = 0; k < UN_KINDS; ++k) {
            if (kind[0] && strcmp(kind, un_kind_name((enum un_kind)k))) { continue; }
            if (!kind[0]) { printf("%s:\n", un_kind_name((enum un_kind)k)); }
            if (!un_list((enum un_kind)k, write_out, NULL)) { return 1; }
            status = 1;
        }
        if (!status) { printf("units: no kind '%s'\n", kind); }
        return status ? 0 : 2;
    }
    if (argc > 2 && uos_arg(1, option, sizeof(option)) > 0 && !strcmp(option, "-d")) {
        if (uos_arg(2, option, sizeof(option)) <= 0 || !app_args_uint(option, UN_DIGITS_MAX, &digits) || !digits) {
            uos_puts("units: DIGITS is 1 to 40\n");
            return 2;
        }
        at = 3;
    }
    unsigned words = (unsigned)argc - at;
    if (words == 1 || words > 3) {
        uos_puts("Usage: units [-d DIGITS] [VALUE] FROM TO | units -l [KIND]\n");
        return 2;
    }
    if (words) {
        for (unsigned i = 0; i < words; ++i) {
            if (uos_arg(at + i, args[i], sizeof(args[i])) <= 0) { return 2; }
        }
        return words == 2 ? convert("1", args[0], args[1], digits) : convert(args[0], args[1], args[2], digits);
    }
    struct text_reader reader = {.input = 0};
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline;
    int status, result = 0;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        char *w[3];
        if (bytes == sizeof(line)) { return text_line_error("units", -2); }
        line[bytes] = 0;
        unsigned n = split((char *)line, w);
        if (!n) { continue; }
        if (n == 2) {
            result |= convert("1", w[0], w[1], digits);
        } else if (n == 3) {
            result |= convert(w[0], w[1], w[2], digits);
        } else {
            uos_puts("units: expected VALUE FROM TO\n");
            result = 1;
        }
    }
    return status < 0 ? text_line_error("units", status) : result;
}
