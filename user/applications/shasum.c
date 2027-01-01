/* shasum [-a 256|512] [-c] [FILE...] (task 626): SHA-256 or SHA-512 sums in
 * the sha256sum format "HEX  NAME"; -c checks such lines and reports each
 * file as OK or FAILED. (sha256sum does not fit an 8.3 boot file name.) */
#include "encode_app.h"
#include "sha256.h"
#include "sha384.h"

/* The digest of a file or standard input (path "-"); false when unreadable. */
static bool digest_of(const char *path, bool wide, unsigned char *digest)
{
    int64_t input = file_input_open(path);
    if (input < 0) { return false; }
    struct sha256 narrow;
    struct sha384 broad;
    if (wide) {
        sha512_init(&broad);
    } else {
        sha256_init(&narrow);
    }
    unsigned char chunk[TEXT_IO_BYTES];
    for (;;) {
        int64_t n = file_input_read(input, chunk, sizeof(chunk));
        if (n < 0) { return file_input_finish(input, 1) && false; }
        if (!n) { break; }
        if (wide) {
            sha384_update(&broad, chunk, (size_t)n);
        } else {
            sha256_update(&narrow, chunk, (size_t)n);
        }
    }
    if (wide) {
        sha512_final(&broad, digest);
    } else {
        sha256_final(&narrow, digest);
    }
    return !file_input_finish(input, 0);
}

static bool print_sum(const unsigned char *digest, size_t bytes, const char *name)
{
    char hex[129];
    for (size_t i = 0; i < bytes; ++i) {
        hex[2 * i] = "0123456789abcdef"[digest[i] >> 4];
        hex[2 * i + 1] = "0123456789abcdef"[digest[i] & 15];
    }
    return text_write(hex, 2 * bytes) && text_write("  ", 2) && text_write(name, strlen(name)) && text_write("\n", 1);
}

static int check(unsigned arg, unsigned *failures, unsigned *unreadable)
{
    struct text_reader reader = {.input = text_open_input(arg)};
    if (reader.input < 0) {
        uos_puts("shasum: cannot open check file\n");
        return 1;
    }
    unsigned char line[TEXT_LINE_BYTES + 1];
    size_t bytes;
    bool newline;
    int status, result = 0;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        line[bytes] = 0;
        unsigned char want[64], got[64];
        size_t length;
        const char *name = enc_check_line((const char *)line, want, &length);
        if (!name) {
            uos_puts("shasum: improperly formatted line\n");
            result = 1;
            continue;
        }
        bool ok = digest_of(name, length == 64, got);
        if (!ok) { ++*unreadable; }
        ok = ok && !memcmp(want, got, length);
        if (!ok) { ++*failures; }
        if (!text_write(name, strlen(name)) || !text_write(ok ? ": OK\n" : ": FAILED\n", ok ? 5 : 9)) { result = 1; }
    }
    if (status < 0) { result = 1; }
    return file_input_finish(reader.input, result);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, bits = 256;
    bool checking = false;
    char arg[256];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-c")) {
            checking = true;
        } else if (!strcmp(arg, "-a") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0 &&
                   (!strcmp(arg, "256") || !strcmp(arg, "512"))) {
            bits = arg[0] == '2' ? 256 : 512;
        } else {
            uos_puts("Usage: shasum [-a 256|512] [-c] [FILE...]\n");
            return 2;
        }
    }
    int result = 0;
    if (checking) {
        unsigned failures = 0, unreadable = 0;
        for (unsigned i = at; i < argc || (i == at && at == argc); ++i) {
            if (check(i < argc ? i : 0, &failures, &unreadable)) { result = 1; }
            if (i >= argc) { break; }
        }
        if (failures) {
            printf(
                "shasum: WARNING: %u computed checksum%s did NOT match (%u unreadable)\n", failures,
                failures == 1 ? "" : "s", unreadable);
            result = 1;
        }
        return result;
    }
    unsigned char digest[64];
    for (unsigned i = at; i < argc || (i == at && at == argc); ++i) {
        if (i < argc && uos_arg(i, arg, sizeof(arg)) <= 0) { return 2; }
        const char *name = i < argc ? arg : "-";
        if (!digest_of(name, bits == 512, digest)) {
            printf("shasum: %s: cannot read\n", name);
            result = 1;
        } else if (!print_sum(digest, bits / 8, name)) {
            return 1;
        }
        if (i >= argc) { break; }
    }
    return result;
}
