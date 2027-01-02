/* join [-1 FIELD] [-2 FIELD] [-t CHAR] [-a 1|2] FILE1 FILE2 (task 625). */
#include "textcols_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, field1 = 1, field2 = 1, unpaired = 0;
    char separator = 0, arg[8];
    for (; at + 2 < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = at + 1 < argc;
        if (ok && !strcmp(arg, "-1")) {
            ok = tc_number(++at, TC_FIELDS, &field1) && field1;
        } else if (ok && !strcmp(arg, "-2")) {
            ok = tc_number(++at, TC_FIELDS, &field2) && field2;
        } else if (ok && !strcmp(arg, "-a")) {
            ok = tc_number(++at, 2, &unpaired) && unpaired;
        } else if (ok && !strcmp(arg, "-t")) {
            ok = uos_arg(++at, arg, sizeof(arg)) == 1;
            separator = arg[0];
        } else {
            ok = false;
        }
        if (!ok) { break; }
    }
    if (argc - at != 2) {
        uos_puts("Usage: join [-1 FIELD] [-2 FIELD] [-t CHAR] [-a 1|2] FILE1 FILE2\n");
        return 2;
    }
    struct tc_files f = {.tool = "join"};
    if (!tc_files_open(&f, at, at + 1)) { return 1; }
    struct tc_io io = {tc_files_read, tc_stdout, &f};
    int status = tc_join(&io, field1, field2, separator, unpaired);
    if (status == 1) { uos_puts("join: read error, too many fields or too many equal keys\n"); }
    return tc_files_close(&f, status);
}
