/* b2sum [-l BITS] [-c] [FILE...] (task 677): BLAKE2b sums in the format
 * "HEX  NAME"; -l sets the digest length (8 to 512 bits, a multiple of 8);
 * -c checks such lines, taking each digest's length from its hex. */
#include "blake2b.h"
#include "file_input.h"
#include "libc.h"
#include "text_io.h"

static bool digest_of(const char *path, size_t bytes, uint8_t *out)
{
    int64_t input = file_input_open(path);
    if (input < 0) { return false; }
    struct blake2b s;
    blake2b_init(&s, bytes, NULL, 0);
    unsigned char chunk[TEXT_IO_BYTES];
    for (int64_t n; (n = file_input_read(input, chunk, sizeof(chunk))) != 0;) {
        if (n < 0) { return file_input_finish(input, 1) && false; }
        blake2b_update(&s, chunk, (size_t)n);
    }
    blake2b_final(&s, out);
    return !file_input_finish(input, 0);
}

static bool print_sum(const uint8_t *digest, size_t bytes, const char *name)
{
    char hex[129];
    for (size_t i = 0; i < bytes; ++i) {
        hex[2 * i] = "0123456789abcdef"[digest[i] >> 4];
        hex[2 * i + 1] = "0123456789abcdef"[digest[i] & 15];
    }
    return text_write(hex, 2 * bytes) && text_write("  ", 2) && text_write(name, strlen(name)) && text_write("\n", 1);
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0'
        : c >= 'a' && c <= 'f'  ? c - 'a' + 10
        : c >= 'A' && c <= 'F'  ? c - 'A' + 10
                                : -1;
}

static int check(unsigned arg, unsigned *failures)
{
    struct text_reader reader = {.input = text_open_input(arg)};
    if (reader.input < 0) {
        uos_puts("b2sum: cannot open check file\n");
        return 1;
    }
    unsigned char line[TEXT_LINE_BYTES + 1];
    size_t bytes;
    bool newline;
    int status, result = 0;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        line[bytes] = 0;
        size_t n = 0;
        while (hexval((char)line[n]) >= 0) { ++n; }
        if (!n || n % 2 || n > 128 || line[n] != ' ' || (line[n + 1] != ' ' && line[n + 1] != '*') || !line[n + 2]) {
            uos_puts("b2sum: improperly formatted line\n");
            result = 1;
            continue;
        }
        uint8_t want[64], got[64];
        for (size_t i = 0; i < n / 2; ++i) {
            want[i] = (uint8_t)(hexval((char)line[2 * i]) << 4 | hexval((char)line[2 * i + 1]));
        }
        const char *name = (const char *)line + n + 2;
        bool ok = digest_of(name, n / 2, got) && !memcmp(want, got, n / 2);
        if (!ok) { ++*failures; }
        if (!text_write(name, strlen(name)) || !text_write(ok ? ": OK\n" : ": FAILED\n", ok ? 5 : 9)) { result = 1; }
    }
    return file_input_finish(reader.input, status < 0 ? 1 : result);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, bits = 512;
    bool checking = false;
    char arg[256];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-c")) {
            checking = true;
        } else if (!strcmp(arg, "-l") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0 &&
                   app_args_uint(arg, 512, &bits) && bits && !(bits % 8)) {
        } else {
            uos_puts("Usage: b2sum [-l BITS] [-c] [FILE...]\n");
            return 2;
        }
    }
    int result = 0;
    if (checking) {
        unsigned failures = 0;
        for (unsigned i = at < argc ? at : 0; i < (at < argc ? (unsigned)argc : 1u); ++i) {
            if (check(i, &failures)) { result = 1; }
        }
        if (failures) {
            printf("b2sum: WARNING: %u computed checksum%s did NOT match\n", failures, failures == 1 ? "" : "s");
            result = 1;
        }
        return result;
    }
    uint8_t digest[64];
    for (unsigned i = at < argc ? at : 0; i < (at < argc ? (unsigned)argc : 1u); ++i) {
        if (i && uos_arg(i, arg, sizeof(arg)) <= 0) { return 2; }
        const char *name = i ? arg : "-";
        if (!digest_of(name, bits / 8, digest)) {
            printf("b2sum: %s: cannot read\n", name);
            result = 1;
        } else if (!print_sum(digest, bits / 8, name)) {
            return 1;
        }
    }
    return result;
}
