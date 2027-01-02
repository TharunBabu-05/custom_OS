/* qprint [-d] [-t] [-b] [-H] [FILE] (task 698): RFC 2045 quoted-printable
 * encoding of FILE or standard input, or decoding with -d. -t encodes
 * every space and tab, -b encodes line ends too (binary data), and -H uses
 * the RFC 2047 header form ("_" for space), as Python's quopri does. */
#include "file_input.h"
#include "libc.h"
#include "qprint.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    bool decode = false, quotetabs = false, binary = false, header = false;
    unsigned at = 1;
    char arg[16];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) != 2 || arg[0] != '-') { break; }
        if (arg[1] == 'd') {
            decode = true;
        } else if (arg[1] == 't') {
            quotetabs = true;
        } else if (arg[1] == 'b') {
            binary = true;
        } else if (arg[1] == 'H') {
            header = true;
        } else {
            at = (unsigned)argc + 1;
        }
    }
    if (at > argc || argc - at > 1) {
        uos_puts("Usage: qprint [-d] [-t] [-b] [-H] [FILE]\n");
        return 2;
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("qprint: cannot open input\n");
        return 1;
    }
    static struct qp_encoder encoder;
    static struct qp_decoder decoder;
    if (decode) {
        qp_decode_init(&decoder, header);
    } else {
        qp_encode_init(&encoder, quotetabs, binary, header);
    }
    unsigned char chunk[TEXT_IO_BYTES];
    int64_t n = 0;
    bool ok = true;
    while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        ok = decode ? qp_decode_feed(&decoder, (const char *)chunk, (size_t)n, write_out, NULL)
                    : qp_encode_feed(&encoder, chunk, (size_t)n, write_out, NULL);
    }
    ok = ok && n == 0 && (decode ? qp_decode_end(&decoder, write_out, NULL) : qp_encode_end(&encoder, write_out, NULL));
    return file_input_finish(input, ok ? 0 : 1);
}
