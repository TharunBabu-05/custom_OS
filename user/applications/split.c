/* split [-l LINES | -b BYTES[k|m]] [-a LENGTH] [-d] [FILE [PREFIX]] (task 662). */
#include "filesplit_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct pieces p = {.tool = "split", .prefix = "x", .digits = 2};
    unsigned long lines = 1000, bytes = 0;
    unsigned at = 1;
    char arg[24];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        if (!strcmp(arg, "-d")) {
            p.numeric = true;
        } else if ((!strcmp(arg, "-l") || !strcmp(arg, "-b") || !strcmp(arg, "-a")) && at + 1 < argc) {
            char option = arg[1], *end;
            ok = uos_arg(++at, arg, sizeof(arg)) > 0;
            unsigned long value = ok ? strtoul(arg, &end, 10) : 0;
            if (ok && option == 'b' && (*end == 'k' || *end == 'm')) { value <<= *end++ == 'k' ? 10 : 20; }
            ok = ok && value && !*end;
            if (option == 'l') { lines = value; }
            if (option == 'b') { bytes = value; }
            if (option == 'a') {
                ok = ok && value <= 8;
                p.digits = (unsigned)value;
            }
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: split [-l LINES | -b BYTES[k|m]] [-a LENGTH] [-d] [FILE [PREFIX]]\n");
            return 2;
        }
    }
    if (argc - at > 2) { return 2; }
    p.reader = (struct text_reader){.input = text_open_input(at < argc ? at : 0)};
    if (p.reader.input < 0) {
        uos_puts("split: cannot open input\n");
        return 1;
    }
    if (at + 1 < argc && uos_arg(at + 1, p.prefix, sizeof(p.prefix)) <= 0) { return 2; }
    struct fs_io io = {fs_app_read_line, fs_app_read, fs_app_open, fs_app_write, &p};
    int status = bytes ? fs_split_bytes(&io, bytes) : fs_split_lines(&io, lines);
    if (!fs_app_close(&p) && !status) { status = 2; }
    return file_input_finish(p.reader.input, status ? 1 : 0);
}
