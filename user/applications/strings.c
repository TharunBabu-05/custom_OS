/* strings [-n MIN] [-t d|o|x] [FILE...] (task 664): printable runs of at
 * least MIN (default 4) characters, optionally with their offsets. */
#include "filetype.h"
#include "libc.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, min = 4;
    char radix = 0, arg[16];
    for (; at + 1 < argc; at += 2) {
        if (uos_arg(at, arg, sizeof(arg)) != 2 || arg[0] != '-') { break; }
        char option = arg[1];
        bool ok = uos_arg(at + 1, arg, sizeof(arg)) > 0;
        if (option == 'n') {
            ok = ok && app_args_uint(arg, 256, &min) && min;
        } else if (option == 't') {
            ok = ok && (arg[0] == 'd' || arg[0] == 'o' || arg[0] == 'x') && !arg[1];
            radix = arg[0];
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: strings [-n MIN] [-t d|o|x] [FILE...]\n");
            return 2;
        }
    }
    int result = 0;
    for (unsigned a = at < argc ? at : 0; a < (at < argc ? (unsigned)argc : 1u); ++a) {
        int64_t input = text_open_input(a);
        if (input < 0) {
            uos_puts("strings: cannot open input\n");
            result = 1;
            continue;
        }
        struct ft_strings s;
        ft_strings_init(&s, min, radix);
        unsigned char chunk[TEXT_IO_BYTES];
        int64_t n;
        while ((n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
            if (!ft_strings_feed(&s, chunk, (size_t)n, write_out, NULL)) { return file_input_finish(input, 1); }
        }
        if (n < 0 || !ft_strings_end(&s, write_out, NULL)) { result = 1; }
        (void)file_input_finish(input, 0);
    }
    return result;
}
