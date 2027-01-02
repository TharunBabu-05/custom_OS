/* ustats [-d DECIMALS] [-i] [-p P,P,...] [FILE...] (task 705): statistics
 * of the numbers in the files or standard input, separated by blanks or
 * lines: count, sum, min, max, mean, median, mode, stdev, variance,
 * pstdev, pvariance and percentiles (25, 50 and 75 unless -p), as
 * Python's statistics module computes them, with six decimals unless -d.
 * -i uses the 'inclusive' quantile method. At most 131072 numbers. */
#include "libc.h"
#include "text_io.h"
#include "ustats.h"

enum { USTATS_VALUES = 131072 };

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static bool percentile_list(const char *text, struct us_options *o)
{
    o->count = 0;
    while (*text) {
        char *end;
        unsigned long p = strtoul(text, &end, 10);
        if (end == text || p < 1 || p > 99 || o->count == US_PERCENTILES || (*end && *end != ',')) { return false; }
        o->percentiles[o->count++] = (unsigned)p;
        text = *end ? end + 1 : end;
    }
    return o->count != 0;
}

static int usage(void)
{
    uos_puts("Usage: ustats [-d DECIMALS] [-i] [-p P,P,...] [FILE...]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct us_options options;
    us_defaults(&options);
    unsigned at = 1;
    char arg[128];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-i")) {
            options.inclusive = true;
        } else if (!strcmp(arg, "-d") && at + 1 < argc) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, US_DECIMALS_MAX, &options.decimals)) {
                return usage();
            }
        } else if (!strcmp(arg, "-p") && at + 1 < argc) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !percentile_list(arg, &options)) { return usage(); }
        } else {
            return usage();
        }
    }
    size_t bytes = USTATS_VALUES * (sizeof(us_value) + 2 * sizeof(uint32_t));
    int64_t base = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (base < 0) {
        uos_puts("ustats: out of memory\n");
        return 1;
    }
    us_value *values = (us_value *)(uintptr_t)base;
    uint32_t *index = (uint32_t *)(values + USTATS_VALUES), *temp = index + USTATS_VALUES;
    size_t n = 0;
    for (unsigned a = at < argc ? at : 0; a < (at < argc ? (unsigned)argc : 1u); ++a) {
        struct text_reader reader = {.input = text_open_input(a)};
        if (reader.input < 0) {
            uos_puts("ustats: cannot open input\n");
            return 1;
        }
        unsigned char line[TEXT_LINE_BYTES];
        size_t length;
        bool newline;
        int status;
        unsigned long number = 0;
        while ((status = text_read_line(&reader, line, &length, &newline)) > 0) {
            ++number;
            for (size_t i = 0; i < length;) {
                while (i < length && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) { ++i; }
                size_t start = i;
                while (i < length && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') { ++i; }
                if (start == i) { continue; }
                if (n == USTATS_VALUES) {
                    uos_puts("ustats: more than 131072 numbers\n");
                    return file_input_finish(reader.input, 1);
                }
                if (!us_parse((const char *)line + start, i - start, &values[n])) {
                    printf(
                        "ustats: line %lu: '%.*s' is not a number with at most 9 decimals below 1e28\n", number,
                        (int)(i - start), line + start);
                    return file_input_finish(reader.input, 1);
                }
                ++n;
            }
        }
        if (status < 0) { return file_input_finish(reader.input, text_line_error("ustats", status)); }
        if (file_input_finish(reader.input, 0)) { return 1; }
    }
    if (!n) {
        uos_puts("ustats: no numbers\n");
        return 1;
    }
    return us_report(values, n, index, temp, &options, write_out, NULL) ? 0 : 1;
}
