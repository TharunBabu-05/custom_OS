/* ucdecl explain C... | ucdecl declare NAME as ENGLISH... | ucdecl [FILE]
 * (task 706): explains C declarations in English and turns English back
 * into C, like cdecl. The words of a command may be separate arguments or
 * one quoted argument. Without a command it reads one command a line from
 * FILE or standard input. */
#include "cdecl.h"
#include "libc.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static bool command(const char *line, size_t bytes, unsigned number)
{
    const char *error = "";
    if (cd_command(line, bytes, write_out, NULL, &error)) { return true; }
    if (number) {
        printf("ucdecl: line %u: %s\n", number, error);
    } else {
        printf("ucdecl: %s\n", error);
    }
    return false;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static char line[TEXT_LINE_BYTES + 1];
    size_t used = 0;
    char arg[512];
    if (argc > 1 && uos_arg(1, arg, sizeof(arg)) > 0 && (!strncmp(arg, "explain", 7) || !strncmp(arg, "declare", 7)) &&
        (arg[7] == ' ' || !arg[7])) {
        for (unsigned at = 1; at < argc; ++at) {
            int64_t n = uos_arg(at, arg, sizeof(arg));
            if (n < 0 || used + (size_t)n + 1 > sizeof(line)) { goto usage; }
            if (used) { line[used++] = ' '; }
            memcpy(line + used, arg, (size_t)n);
            used += (size_t)n;
        }
        return command(line, used, 0) ? 0 : 1;
    }
    if (argc > 2 || (argc == 2 && arg[0] == '-' && arg[1])) { goto usage; }
    struct text_reader reader = {.input = text_open_input(argc == 2 ? 1 : 0)};
    if (reader.input < 0) {
        uos_puts("ucdecl: cannot open input\n");
        return 1;
    }
    bool newline, ok = true;
    int status;
    unsigned number = 0;
    while ((status = text_read_line(&reader, (unsigned char *)line, &used, &newline)) > 0) {
        ++number;
        size_t start = 0;
        while (start < used && (line[start] == ' ' || line[start] == '\t' || line[start] == '\r')) { ++start; }
        if (start == used || line[start] == '#') { continue; }
        ok = command(line, used, number) && ok;
    }
    if (status < 0) { ok = !text_line_error("ucdecl", status) && ok; }
    return file_input_finish(reader.input, ok ? 0 : 1);
usage:
    uos_puts("Usage: ucdecl explain C... | ucdecl declare NAME as ENGLISH... | ucdecl [FILE]\n");
    return 2;
}
