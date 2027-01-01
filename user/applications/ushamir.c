/* ushamir split K N [FILE]
 * ushamir combine [FILE...]  (task 680)
 * split reads a secret of 1 to 1024 bytes (standard input by default) and
 * prints N shares "X-HEX" with x = 1..N, any K of which recover it
 * (2 <= K <= N <= 255). combine reads share lines and prints the secret.
 * Shares are over GF(2^8) with coefficients from the kernel's random source. */
#include "app_args.h"
#include "file_input.h"
#include "libc.h"
#include "shamir.h"
#include "text_io.h"

enum { SECRET_MAX = 1024, SHARES_MAX = 255, LINE_MAX = 4 + 2 * SECRET_MAX + 1, ROWS_BYTES = 256 * SECRET_MAX };

static int usage(void)
{
    uos_puts("Usage: ushamir split K N [FILE]\n       ushamir combine [FILE...]\n");
    return 2;
}

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) { *v++ = 0; }
}

static int split(unsigned k, unsigned n, const char *path)
{
    static uint8_t secret[SECRET_MAX + 1], y[SECRET_MAX];
    static char line[LINE_MAX];
    int64_t input = file_input_open(path);
    if (input < 0) {
        printf("ushamir: %s: cannot open\n", path);
        return 1;
    }
    /* Reads go through a stack buffer, which is always mapped writable. */
    uint8_t chunk[TEXT_IO_BYTES];
    size_t bytes = 0;
    while (bytes <= SECRET_MAX) {
        int64_t got = file_input_read(input, chunk, sizeof(chunk));
        if (got < 0) {
            uos_puts("ushamir: read failed\n");
            return file_input_finish(input, 1);
        }
        if (!got) { break; }
        for (int64_t i = 0; i < got && bytes <= SECRET_MAX; ++i) { secret[bytes++] = chunk[i]; }
    }
    if (file_input_finish(input, 0)) { return 1; }
    if (!bytes || bytes > SECRET_MAX) {
        uos_puts("ushamir: the secret must be 1 to 1024 bytes\n");
        return 1;
    }
    size_t coefficient_bytes = (size_t)(k - 1) * bytes;
    int64_t mapped = uos_mmap(0, coefficient_bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (mapped < 0) {
        uos_puts("ushamir: out of memory\n");
        return 1;
    }
    uint8_t *coefficients = (uint8_t *)(uintptr_t)mapped;
    /* The kernel returns at most UOS_RANDOM_MAX bytes a call. */
    int result = 0;
    for (size_t at = 0; at < coefficient_bytes;) {
        size_t take = coefficient_bytes - at < UOS_RANDOM_MAX ? coefficient_bytes - at : UOS_RANDOM_MAX;
        if (uos_random(chunk, take)) {
            uos_puts("ushamir: no random bytes\n");
            result = 1;
            break;
        }
        for (size_t i = 0; i < take; ++i) { coefficients[at + i] = chunk[i]; }
        at += take;
    }
    for (unsigned x = 1; !result && x <= n; ++x) {
        shamir_share(secret, bytes, coefficients, k, (uint8_t)x, y);
        size_t length = shamir_format((uint8_t)x, y, bytes, line, sizeof(line) - 1);
        line[length++] = '\n';
        if (!text_write(line, length)) { result = 1; }
    }
    wipe(chunk, sizeof(chunk));
    wipe(coefficients, coefficient_bytes);
    wipe(secret, sizeof(secret));
    wipe(y, sizeof(y));
    uos_munmap(coefficients, coefficient_bytes);
    return result;
}

static int combine(int64_t argc)
{
    static uint8_t x[SHARES_MAX], secret[SECRET_MAX];
    static unsigned char line[TEXT_LINE_BYTES + 1];
    int64_t mapped = uos_mmap(0, ROWS_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (mapped < 0) {
        uos_puts("ushamir: out of memory\n");
        return 1;
    }
    uint8_t *rows = (uint8_t *)(uintptr_t)mapped;
    unsigned count = 0, number = 0;
    size_t bytes = 0;
    int result = 0;
    for (unsigned arg = argc > 2 ? 2 : 0; !result && arg < (argc > 2 ? (unsigned)argc : 1u); ++arg) {
        struct text_reader reader = {.input = text_open_input(arg)};
        if (reader.input < 0) {
            uos_puts("ushamir: cannot open share file\n");
            result = 1;
            break;
        }
        size_t n;
        bool newline;
        int status;
        while (!result && (status = text_read_line(&reader, line, &n, &newline)) > 0) {
            ++number;
            if (n && line[n - 1] == '\r') { --n; }
            if (!n) { continue; }
            size_t got;
            if (count == SHARES_MAX) {
                uos_puts("ushamir: more than 255 shares\n");
                result = 1;
            } else if (!shamir_parse(
                           (const char *)line, n, &x[count], rows + (size_t)count * SECRET_MAX, SECRET_MAX, &got)) {
                printf("ushamir: line %u: not a share\n", number);
                result = 1;
            } else if (count && got != bytes) {
                printf("ushamir: line %u: shares differ in length\n", number);
                result = 1;
            } else {
                for (unsigned i = 0; i < count; ++i) {
                    if (x[i] == x[count]) {
                        printf("ushamir: share %u appears twice\n", x[count]);
                        result = 1;
                    }
                }
                bytes = got;
                ++count;
            }
        }
        if (!result && status < 0) { result = text_line_error("ushamir", status); }
        result = file_input_finish(reader.input, result);
    }
    if (!result && !count) {
        uos_puts("ushamir: no shares\n");
        result = 1;
    }
    if (!result) {
        /* The rows are SECRET_MAX apart; pack them for the library. */
        for (unsigned i = 1; i < count; ++i) {
            for (size_t b = 0; b < bytes; ++b) { rows[(size_t)i * bytes + b] = rows[(size_t)i * SECRET_MAX + b]; }
        }
        if (!shamir_combine(x, rows, count, bytes, secret) || !text_write(secret, bytes)) { result = 1; }
    }
    wipe(secret, sizeof(secret));
    wipe(rows, (size_t)count * SECRET_MAX);
    uos_munmap(rows, ROWS_BYTES);
    return result;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char arg[APP_ARG_BYTES];
    if (argc < 2 || uos_arg(1, arg, sizeof(arg)) <= 0) { return usage(); }
    if (!strcmp(arg, "combine")) { return combine(argc); }
    unsigned k, n;
    char text[8];
    if (strcmp(arg, "split") || argc < 4 || argc > 5 || uos_arg(2, text, sizeof(text)) <= 0 ||
        !app_args_uint(text, SHARES_MAX, &k) || uos_arg(3, text, sizeof(text)) <= 0 ||
        !app_args_uint(text, SHARES_MAX, &n)) {
        return usage();
    }
    if (k < 2 || k > n) {
        uos_puts("ushamir: K must be at least 2 and at most N\n");
        return 2;
    }
    if (argc == 5 && uos_arg(4, arg, sizeof(arg)) <= 0) { return usage(); }
    return split(k, n, argc == 5 ? arg : "-");
}
