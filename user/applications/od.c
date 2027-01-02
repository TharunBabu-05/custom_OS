/* od [-A o|d|x|n] [-t TYPE] [-v] [FILE] (task 626): TYPE is x1 x2 x4 o1 o2
 * o4 d1 d2 d4 u1 u2 u4 or c (default o2). Repeated 16-byte lines print as
 * one "*" unless -v. */
#include "encode_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    char radix = 'o', type[4] = "o2", arg[8];
    bool verbose = false;
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        if (!strcmp(arg, "-v")) {
            verbose = true;
        } else if (!strcmp(arg, "-A") && at + 1 < argc) {
            ok = uos_arg(++at, arg, sizeof(arg)) == 1 && strchr("odxn", arg[0]);
            radix = arg[0];
        } else if (!strcmp(arg, "-t") && at + 1 < argc) {
            ok = uos_arg(++at, arg, sizeof(arg)) > 0 && strlen(arg) < sizeof(type) && enc_od_valid_type(arg);
            if (ok) { strlcpy(type, arg, sizeof(type)); }
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: od [-A o|d|x|n] [-t x1|x2|x4|o1|o2|o4|d1|d2|d4|u1|u2|u4|c] [-v] [FILE]\n");
            return 2;
        }
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("od: cannot open input\n");
        return 1;
    }
    unsigned char line[16], previous[16];
    size_t fill = 0;
    uint64_t offset = 0;
    bool have_previous = false, starred = false;
    for (;;) {
        unsigned char chunk[TEXT_IO_BYTES];
        int64_t n = file_input_read(input, chunk, sizeof(chunk));
        if (n < 0) {
            uos_puts("od: read failed\n");
            return file_input_finish(input, 1);
        }
        for (int64_t i = 0; i <= n; ++i) {
            bool end = !n && i == n;
            if (i < n) { line[fill++] = chunk[i]; }
            if (fill < 16 && !end) { continue; }
            if (!fill) { break; }
            if (!verbose && fill == 16 && have_previous && !memcmp(line, previous, 16)) {
                if (!starred && !text_write("*\n", 2)) { return file_input_finish(input, 1); }
                starred = true;
            } else {
                if (!enc_od_line(type, radix, offset, line, fill, enc_stdout, NULL)) {
                    return file_input_finish(input, 1);
                }
                starred = false;
            }
            memcpy(previous, line, fill);
            have_previous = fill == 16;
            offset += fill;
            fill = 0;
            if (end) { break; }
        }
        if (!n) { break; }
    }
    if (radix != 'n' && (!enc_od_address(radix, offset, enc_stdout, NULL) || !text_write("\n", 1))) {
        return file_input_finish(input, 1);
    }
    return file_input_finish(input, 0);
}
