/* column [-t] [-s SEPARATORS] [-o SEPARATOR] [-x] [-c WIDTH] [FILE...]
 * (task 666): -t aligns a table, otherwise entries fill columns. */
#include "libc.h"
#include "tabulate.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct tb_table table;
    static char separators[32], joiner[32];
    bool tabular = false, across = false, have_separators = false, have_joiner = false;
    unsigned width = 80, at = 1;
    char arg[16];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        if (!strcmp(arg, "-t")) {
            tabular = true;
        } else if (!strcmp(arg, "-x")) {
            across = true;
        } else if (!strcmp(arg, "-s") && at + 1 < argc) {
            ok = uos_arg(++at, separators, sizeof(separators)) > 0;
            have_separators = true;
        } else if (!strcmp(arg, "-o") && at + 1 < argc) {
            ok = uos_arg(++at, joiner, sizeof(joiner)) >= 0;
            have_joiner = true;
        } else if (!strcmp(arg, "-c") && at + 1 < argc) {
            ok = uos_arg(++at, arg, sizeof(arg)) > 0 && app_args_uint(arg, 10000, &width) && width;
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: column [-t] [-s SEPARATORS] [-o SEPARATOR] [-x] [-c WIDTH] [FILE...]\n");
            return 2;
        }
    }
    for (unsigned a = at < argc ? at : 0; a < (at < argc ? (unsigned)argc : 1u); ++a) {
        struct text_reader reader = {.input = text_open_input(a)};
        if (reader.input < 0) {
            uos_puts("column: cannot open input\n");
            return 1;
        }
        unsigned char line[TEXT_LINE_BYTES];
        size_t bytes;
        bool newline;
        int status;
        while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
            if (!tb_add_line(&table, (const char *)line, bytes)) {
                uos_puts("column: input too large\n");
                return file_input_finish(reader.input, 1);
            }
        }
        if (status < 0) { return file_input_finish(reader.input, text_line_error("column", status) ? 1 : 1); }
        (void)file_input_finish(reader.input, 0);
    }
    bool ok = tabular
        ? tb_table(&table, have_separators ? separators : NULL, have_joiner ? joiner : NULL, write_out, NULL)
        : tb_fill(&table, width, across, write_out, NULL);
    return ok ? 0 : 1;
}
