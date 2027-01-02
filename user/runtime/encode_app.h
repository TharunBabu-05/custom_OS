#ifndef OUROS_ENCODE_APP_H
#define OUROS_ENCODE_APP_H
/* The base64 and base32 programs (task 626): NAME [-d] [-w COLUMNS] [FILE]. */
#include "encode.h"
#include "file_input.h"
#include "libc.h"
#include "text_io.h"

static inline bool enc_stdout(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static inline int enc_tool(bool base32)
{
    const char *name = base32 ? "base32" : "base64";
    int64_t argc = uos_argc();
    unsigned at = 1, wrap = 76;
    bool decoding = false;
    char arg[16];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-d")) {
            decoding = true;
        } else if (!strcmp(arg, "-w") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0 &&
                   app_args_uint(arg, 100000, &wrap)) {
        } else {
            printf("Usage: %s [-d] [-w COLUMNS] [FILE]\n", name);
            return 2;
        }
    }
    if (argc - at > 1) {
        printf("%s: one file at most\n", name);
        return 2;
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        printf("%s: cannot open input\n", name);
        return 1;
    }
    struct enc_codec codec;
    enc_init(&codec, base32, wrap);
    char chunk[TEXT_IO_BYTES];
    for (;;) {
        int64_t n = file_input_read(input, chunk, sizeof(chunk));
        if (n < 0) {
            printf("%s: read failed\n", name);
            return file_input_finish(input, 1);
        }
        if (!n) { break; }
        bool ok = decoding ? enc_decode(&codec, chunk, (size_t)n, enc_stdout, NULL)
                           : enc_encode(&codec, (const unsigned char *)chunk, (size_t)n, enc_stdout, NULL);
        if (!ok) { return file_input_finish(input, 1); }
        if (codec.failed) { break; }
    }
    if (decoding ? !enc_decode_end(&codec) : !enc_encode_end(&codec, enc_stdout, NULL)) {
        if (decoding) { printf("%s: invalid input\n", name); }
        return file_input_finish(input, 1);
    }
    return file_input_finish(input, 0);
}
#endif
