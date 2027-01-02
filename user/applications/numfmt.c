/* numfmt [--from=UNIT] [--to=UNIT] [--round=METHOD] [--padding=N]
 * [--suffix=S] [--from-unit=N] [--to-unit=N] [--] [NUMBER...] (task 694):
 * converts numbers to and from SI and IEC suffixes as GNU numfmt does. Each
 * NUMBER, or each line of standard input, has its first field converted.
 * Option errors exit with 1 and conversion errors with 2. */
#include "libc.h"
#include "numfmt.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static bool starts(const char *arg, const char *option, const char **value)
{
    size_t n = strlen(option);
    if (strncmp(arg, option, n)) { return false; }
    *value = arg + n;
    return true;
}

static int invalid_argument(const char *value, const char *option)
{
    printf("numfmt: invalid argument '%s' for '%s'\n", value, option);
    return 1;
}

/* A positive unit size, or padding other than zero. */
static bool parse_long(const char *text, long long *out)
{
    bool negative = *text == '-';
    text += negative;
    if (!*text) { return false; }
    unsigned long long v = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || v > 100000000000000000ull) { return false; }
        v = v * 10 + (unsigned)(*text - '0');
    }
    *out = negative ? -(long long)v : (long long)v;
    return true;
}

static int convert(const struct nf_options *o, const char *line, size_t bytes)
{
    char error[NF_OUTPUT_BYTES];
    if (nf_line(o, line, bytes, write_out, NULL, error) == NF_OK) { return 0; }
    if (error[0]) { printf("numfmt: %s\n", error); }
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct nf_options o;
    nf_defaults(&o);
    static char args[8][512], suffix[512];
    unsigned at = 1;
    for (; at < argc; ++at) {
        char *arg = args[at];
        if (uos_arg(at, arg, sizeof(args[at])) < 0) { return 1; }
        const char *value;
        long long number;
        if (!strcmp(arg, "--")) {
            ++at;
            break;
        }
        if (strncmp(arg, "--", 2)) { break; }
        if (starts(arg, "--from=", &value)) {
            if (!nf_scale_name(value, true, &o.from)) { return invalid_argument(value, "--from"); }
        } else if (starts(arg, "--to=", &value)) {
            if (!nf_scale_name(value, false, &o.to)) { return invalid_argument(value, "--to"); }
        } else if (starts(arg, "--round=", &value)) {
            if (!nf_round_name(value, &o.round)) { return invalid_argument(value, "--round"); }
        } else if (starts(arg, "--padding=", &value)) {
            if (!parse_long(value, &number) || !number || number > 4096 || number < -4096) {
                printf("numfmt: invalid padding value '%s'\n", value);
                return 1;
            }
            o.padding = (int)number;
        } else if (starts(arg, "--suffix=", &value)) {
            strlcpy(suffix, value, sizeof(suffix));
            o.suffix = suffix;
        } else if (starts(arg, "--from-unit=", &value) || starts(arg, "--to-unit=", &value)) {
            if (!parse_long(value, &number) || number <= 0) {
                printf("numfmt: invalid unit size: '%s'\n", value);
                return 1;
            }
            *(arg[2] == 'f' ? &o.from_unit : &o.to_unit) = (uint64_t)number;
        } else {
            uos_puts(
                "Usage: numfmt [--from=UNIT] [--to=UNIT] [--round=METHOD] [--padding=N] [--suffix=S]\n"
                "              [--from-unit=N] [--to-unit=N] [--] [NUMBER...]\n");
            return 1;
        }
    }
    if (at < argc) {
        for (; at < argc; ++at) {
            char *arg = args[at];
            if (uos_arg(at, arg, sizeof(args[at])) < 0) { return 1; }
            if (convert(&o, arg, strlen(arg))) { return 2; }
        }
        return 0;
    }
    struct text_reader reader = {.input = 0};
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline;
    int status;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        if (convert(&o, (const char *)line, bytes)) { return 2; }
    }
    return status < 0 ? text_line_error("numfmt", status) : 0;
}
