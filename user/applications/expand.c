/* expand [-t N | -t LIST] [FILE...] (task 625). */
#include "textcols_app.h"

struct settings {
    unsigned stops[TC_STOPS], count;
};
static bool expand_line(const char *line, size_t bytes, void *context)
{
    const struct settings *s = context;
    return tc_expand(line, bytes, s->stops, s->count, tc_stdout, NULL);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct settings s = {{8}, 1};
    unsigned at = 1;
    char arg[128];
    if (at < argc && uos_arg(at, arg, sizeof(arg)) == 2 && !strcmp(arg, "-t")) {
        if (at + 1 >= argc || uos_arg(++at, arg, sizeof(arg)) <= 0) { goto usage; }
        s.count = 0;
        for (char *p = arg; *p;) {
            unsigned value = 0;
            char *start = p;
            while (*p >= '0' && *p <= '9') { value = value * 10 + (unsigned)(*p++ - '0'); }
            if (p == start || !value || value > 4096 || s.count == TC_STOPS ||
                (s.count && value <= s.stops[s.count - 1])) {
                goto usage;
            }
            s.stops[s.count++] = value;
            if (*p == ',' || *p == ' ') {
                ++p;
            } else if (*p) {
                goto usage;
            }
        }
        if (!s.count) { goto usage; }
        ++at;
    }
    return tc_each_line("expand", at, (unsigned)argc - 1, expand_line, &s);
usage:
    uos_puts("Usage: expand [-t N | -t N1,N2,...] [FILE...]\n");
    return 2;
}
