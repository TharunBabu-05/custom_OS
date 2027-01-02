/* csplit [-f PREFIX] [-n DIGITS] [-s] [-k] FILE OPERAND... (task 662):
 * OPERAND is N, /RE/[+N], %RE%[+N] or {N}. Prints each piece's size
 * unless -s; on an error removes the pieces unless -k. */
#include "filesplit_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct pieces p = {.tool = "csplit", .prefix = "xx", .digits = 2, .numeric = true, .sizes = true};
    bool keep = false;
    unsigned at = 1;
    char arg[24];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        unsigned digits = 0;
        if (!strcmp(arg, "-s")) {
            p.quiet = true;
        } else if (!strcmp(arg, "-k")) {
            keep = true;
        } else if (!strcmp(arg, "-f") && at + 1 < argc) {
            ok = uos_arg(++at, p.prefix, sizeof(p.prefix)) > 0;
        } else if (!strcmp(arg, "-n") && at + 1 < argc) {
            ok = uos_arg(++at, arg, sizeof(arg)) > 0 && app_args_uint(arg, 8, &digits) && digits;
            p.digits = digits;
        } else {
            ok = false;
        }
        if (!ok) { goto usage; }
    }
    if (argc - at < 2) { goto usage; }
    static char operand_text[APP_ARG_BYTES];
    const char *operands[APP_ARG_LIMIT];
    unsigned count = 0;
    size_t used = 0;
    for (unsigned i = at + 1; i < argc; ++i) {
        int64_t n = uos_arg(i, operand_text + used, sizeof(operand_text) - used);
        if (n < 0) { goto usage; }
        operands[count++] = operand_text + used;
        used += (size_t)n + 1;
    }
    static struct fs_patterns patterns;
    if (!fs_csplit_parse(&patterns, operands, count)) {
        printf("csplit: %s\n", patterns.error);
        return 1;
    }
    p.reader = (struct text_reader){.input = text_open_input(at)};
    if (p.reader.input < 0) {
        uos_puts("csplit: cannot open input\n");
        return 1;
    }
    struct fs_io io = {fs_app_read_line, fs_app_read, fs_app_open, fs_app_write, &p};
    int status = fs_csplit(&patterns, &io);
    if (status == 1 && patterns.error[0]) { printf("csplit: %s\n", patterns.error); }
    if (!fs_app_close(&p) && !status) { status = 2; }
    fs_csplit_free(&patterns);
    if (status && !keep) {
        char name[256];
        for (unsigned i = 0; i < p.count; ++i) {
            if (fs_app_name(&p, i, name, sizeof(name))) { (void)uos_remove(name, 0); }
        }
    }
    return file_input_finish(p.reader.input, status ? 1 : 0);
usage:
    uos_puts("Usage: csplit [-f PREFIX] [-n DIGITS] [-s] [-k] FILE OPERAND...\n");
    return 2;
}
