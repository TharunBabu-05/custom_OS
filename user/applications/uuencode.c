/* uuencode [-m] [FILE] NAME (task 697): writes FILE, or standard input, in
 * the POSIX traditional form, or in base64 with -m, to be decoded as NAME. */
#include "file_input.h"
#include "libc.h"
#include "text_io.h"
#include "uucode.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    bool base64 = false;
    char name[UU_NAME_MAX + 1];
    if (at < argc && uos_arg(at, name, sizeof(name)) == 2 && !strcmp(name, "-m")) {
        base64 = true;
        ++at;
    }
    if (argc - at < 1 || argc - at > 2 || uos_arg((unsigned)argc - 1, name, sizeof(name)) <= 0) {
        uos_puts("Usage: uuencode [-m] [FILE] NAME\n");
        return 2;
    }
    int64_t input = text_open_input(argc - at == 2 ? at : 0);
    if (input < 0) {
        uos_puts("uuencode: cannot open input\n");
        return 1;
    }
    static struct uu_encoder encoder;
    bool ok = uu_encode_begin(&encoder, base64, 0644, name, write_out, NULL);
    unsigned char chunk[TEXT_IO_BYTES];
    int64_t n = 0;
    while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        ok = uu_encode_feed(&encoder, chunk, (size_t)n, write_out, NULL);
    }
    ok = ok && n == 0 && uu_encode_end(&encoder, write_out, NULL);
    return file_input_finish(input, ok ? 0 : 1);
}
