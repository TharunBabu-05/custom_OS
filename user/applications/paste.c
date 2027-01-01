/* paste [-s] [-d LIST] [FILE...] (task 625). */
#include "textcols_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    static char delimiters[64] = "\\t";
    bool serial = false;
    unsigned at = 1;
    char arg[8];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-s")) {
            serial = true;
        } else if (!strcmp(arg, "-d") && at + 1 < argc && uos_arg(++at, delimiters, sizeof(delimiters)) >= 0) {
        } else {
            uos_puts("Usage: paste [-s] [-d LIST] [FILE...]\n");
            return 2;
        }
    }
    struct tc_files f = {.tool = "paste"};
    if (!tc_files_open(&f, at, (unsigned)argc - 1)) { return 1; }
    struct tc_io io = {tc_files_read, tc_stdout, &f};
    return tc_files_close(&f, tc_paste(&io, f.count, delimiters, serial));
}
