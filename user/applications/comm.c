/* comm [-123] FILE1 FILE2 (task 625). */
#include "textcols_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, suppress = 0;
    char arg[8];
    for (; at + 2 < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        for (int64_t i = 1; i < n; ++i) {
            if (arg[i] < '1' || arg[i] > '3') { goto usage; }
            suppress |= 1u << (arg[i] - '1');
        }
    }
    if (argc - at != 2) { goto usage; }
    struct tc_files f = {.tool = "comm"};
    if (!tc_files_open(&f, at, at + 1)) { return 1; }
    struct tc_io io = {tc_files_read, tc_stdout, &f};
    return tc_files_close(&f, tc_comm(&io, suppress));
usage:
    uos_puts("Usage: comm [-123] FILE1 FILE2\n");
    return 2;
}
