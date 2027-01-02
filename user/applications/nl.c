/* nl [-b a|t|n] [-n ln|rn|rz] [-w WIDTH] [-s SEP] [-v START] [-i STEP] [FILE] (task 625). */
#include "textcols_app.h"

static bool nl_line(const char *line, size_t bytes, void *context)
{ return tc_nl_line(context, line, bytes, tc_stdout, NULL); }

int app_main(void)
{
    int64_t argc = uos_argc();
    static char separator[32] = "\t";
    struct tc_nl s = {'t', "rn", 6, separator, 1, 1};
    unsigned at = 1, value;
    char arg[8], option[8];
    for (; at + 1 < argc; at += 2) {
        if (uos_arg(at, option, sizeof(option)) != 2 || option[0] != '-') { break; }
        bool ok = true;
        switch (option[1]) {
            case 'b':
                ok = uos_arg(at + 1, arg, sizeof(arg)) == 1 && (arg[0] == 'a' || arg[0] == 't' || arg[0] == 'n');
                s.style = arg[0];
                break;
            case 'n':
                ok = uos_arg(at + 1, arg, sizeof(arg)) == 2 &&
                    (!strcmp(arg, "ln") || !strcmp(arg, "rn") || !strcmp(arg, "rz"));
                memcpy(s.format, arg, 3);
                break;
            case 'w': ok = tc_number(at + 1, 60, &s.width) && s.width; break;
            case 's': ok = uos_arg(at + 1, separator, sizeof(separator)) >= 0; break;
            case 'v':
                ok = tc_number(at + 1, 1000000000, &value);
                s.next = (long)value;
                break;
            case 'i':
                ok = tc_number(at + 1, 1000000, &value) && value;
                s.increment = (long)value;
                break;
            default: ok = false; break;
        }
        if (!ok) {
            uos_puts("Usage: nl [-b a|t|n] [-n ln|rn|rz] [-w WIDTH] [-s SEP] [-v START] [-i STEP] [FILE]\n");
            return 2;
        }
    }
    if (argc - at > 1) {
        uos_puts("nl: one file at most\n");
        return 2;
    }
    return tc_each_line("nl", at, (unsigned)argc - 1, nl_line, &s);
}
