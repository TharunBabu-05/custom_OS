/* primes [-h] [-d] [-c] [START [STOP]] (task 701): the primes p with
 * START <= p < STOP, one a line, as BSD primes prints them. STOP defaults
 * to 2^64 - 1, and without START the first number on standard input is
 * used. -h prints hex, -d adds the gap from the prime before as " (GAP)",
 * and -c prints only how many there are. Numbers are decimal or 0x hex. */
#include "file_input.h"
#include "libc.h"
#include "sieve.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}
/* A whole 64-bit number, refusing signs, overflow and trailing text. */
static bool parse(const char *text, uint64_t *value)
{
    unsigned radix = 10;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        radix = 16;
        text += 2;
    }
    uint64_t v = 0;
    if (!*text) { return false; }
    for (; *text; ++text) {
        int c = tolower((unsigned char)*text),
            digit = c >= '0' && c <= '9' ? c - '0'
            : c >= 'a' && c <= 'f'       ? c - 'a' + 10
                                         : 99;
        if (digit >= (int)radix || v > (UINT64_MAX - (uint64_t)digit) / radix) { return false; }
        v = v * radix + (uint64_t)digit;
    }
    *value = v;
    return true;
}
static int usage(void)
{
    uos_puts("Usage: primes [-h] [-d] [-c] [START [STOP]]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    bool hex = false, gaps = false, count = false;
    unsigned at = 1;
    char arg[32];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) != 2 || arg[0] != '-' || (arg[1] >= '0' && arg[1] <= '9')) { break; }
        if (arg[1] == 'h') {
            hex = true;
        } else if (arg[1] == 'd') {
            gaps = true;
        } else if (arg[1] == 'c') {
            count = true;
        } else {
            return usage();
        }
    }
    uint64_t start = 0, stop = UINT64_MAX;
    if (argc - at > 2) { return usage(); }
    if (at < argc) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0 || !parse(arg, &start)) { return usage(); }
        if (at + 1 < argc && (uos_arg(at + 1, arg, sizeof(arg)) <= 0 || !parse(arg, &stop))) { return usage(); }
    } else {
        /* The start from the first line of standard input. */
        char line[64];
        size_t n = 0;
        for (char c; n < sizeof(line) - 1 && file_input_read(0, &c, 1) == 1 && c != '\n';) {
            if (c != '\r' && c != ' ' && c != '\t') { line[n++] = c; }
        }
        line[n] = 0;
        if (!parse(line, &start)) {
            uos_puts("primes: no start number\n");
            return 1;
        }
    }
    if (start > stop) {
        uos_puts("primes: start value must be less than stop value\n");
        return 1;
    }
    static struct sieve sieve;
    if (count) {
        printf("%llu\n", (unsigned long long)sieve_count(&sieve, start, stop));
        return 0;
    }
    return sieve_print(&sieve, start, stop, hex, gaps, write_out, NULL) ? 0 : 1;
}
