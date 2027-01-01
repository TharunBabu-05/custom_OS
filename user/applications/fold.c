/* fold [-s] [-w WIDTH] [FILE...] (task 625). */
#include "textcols_app.h"

struct settings {
    unsigned width;
    bool spaces;
};
static bool fold_line(const char *line, size_t bytes, void *context)
{
    const struct settings *s = context;
    return tc_fold(line, bytes, s->width, s->spaces, tc_stdout, NULL);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct settings s = {80, false};
    unsigned at = 1;
    char arg[8];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-s")) {
            s.spaces = true;
        } else if (!strcmp(arg, "-w") && at + 1 < argc && tc_number(++at, 4096, &s.width) && s.width) {
        } else {
            uos_puts("Usage: fold [-s] [-w WIDTH] [FILE...]\n");
            return 2;
        }
    }
    return tc_each_line("fold", at, (unsigned)argc - 1, fold_line, &s);
}
