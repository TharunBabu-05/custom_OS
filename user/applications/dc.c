/* dc [-e PROGRAM]... [FILE] (task 670): the RPN calculator on big integers. */
#include "dc_engine.h"
#include "libc.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct dc calc;
    dc_init(&calc, write_out, write_out, NULL);
    unsigned at = 1;
    bool expressions = false;
    static char text[512];
    for (; at + 1 < argc; at += 2) {
        if (uos_arg(at, text, sizeof(text)) != 2 || text[0] != '-' || text[1] != 'e') { break; }
        int64_t n = uos_arg(at + 1, text, sizeof(text));
        if (n < 0 || !dc_run(&calc, text, (size_t)n) || !dc_run(&calc, "\n", 1)) { return 1; }
        expressions = true;
    }
    if (argc - at > 1) {
        uos_puts("Usage: dc [-e PROGRAM]... [FILE]\n");
        return 2;
    }
    if (!expressions || at < argc) {
        int64_t input = text_open_input(at < argc ? at : 0);
        if (input < 0) {
            uos_puts("dc: cannot open input\n");
            return 1;
        }
        char chunk[TEXT_IO_BYTES];
        int64_t n;
        while (!calc.quit && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
            if (!dc_run(&calc, chunk, (size_t)n)) { return file_input_finish(input, 1); }
        }
        (void)file_input_finish(input, 0);
    }
    return dc_end(&calc) ? 0 : 1;
}
