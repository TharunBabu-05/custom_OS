/* ucert [FILE]  (task 681)
 * Prints an X.509 certificate's version, serial, signature algorithm,
 * issuer, validity, subject, key type and size, basic constraints, subject
 * alternative names and SHA-256 fingerprint, as the matching lines of
 * "openssl x509 -text -noout" and "-fingerprint -sha256". The file (standard
 * input by default, at most 64 KiB) is DER or PEM; PEM gives its first
 * certificate. */
#include "app_args.h"
#include "file_input.h"
#include "libc.h"
#include "text_io.h"
#include "x509_info.h"

enum { FILE_MAX = 64 << 10 };

static bool emit(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    static uint8_t file[FILE_MAX + 1], der[FILE_MAX];
    int64_t argc = uos_argc();
    char path[APP_ARG_BYTES];
    if (argc > 2 || (argc == 2 && uos_arg(1, path, sizeof(path)) <= 0)) {
        uos_puts("Usage: ucert [FILE]\n");
        return 2;
    }
    const char *name = argc == 2 ? path : "-";
    int64_t input = file_input_open(name);
    if (input < 0) {
        printf("ucert: %s: cannot open\n", name);
        return 1;
    }
    /* Reads go through a stack buffer, which is always mapped writable. */
    uint8_t chunk[TEXT_IO_BYTES];
    size_t used = 0;
    for (int64_t n; used <= FILE_MAX && (n = file_input_read(input, chunk, sizeof(chunk))) != 0;) {
        if (n < 0) {
            printf("ucert: %s: read failed\n", name);
            return file_input_finish(input, 1);
        }
        for (int64_t i = 0; i < n && used <= FILE_MAX; ++i) { file[used++] = chunk[i]; }
    }
    if (file_input_finish(input, 0)) { return 1; }
    if (used > FILE_MAX) {
        printf("ucert: %s: larger than 64 KiB\n", name);
        return 1;
    }
    const uint8_t *cert = file;
    size_t bytes = used;
    if (!used || file[0] != 0x30) {
        bytes = x509_info_pem((const char *)file, used, der, sizeof(der));
        cert = der;
    }
    if (!bytes || !x509_info_print(cert, bytes, emit, NULL)) {
        printf("ucert: %s: not an X.509 certificate\n", name);
        return 1;
    }
    return 0;
}
