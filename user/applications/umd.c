/* umd [-H] [FILE] (task 672): renders Markdown (a CommonMark subset) as
 * terminal text, or as HTML with -H. */
#include "libc.h"
#include "markdown.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    enum md_format format = MD_TEXT;
    char arg[8];
    if (argc > 1 && uos_arg(1, arg, sizeof(arg)) == 2 && !strcmp(arg, "-H")) {
        format = MD_HTML;
        at = 2;
    }
    if (argc - at > 1) {
        uos_puts("Usage: umd [-H] [FILE]\n");
        return 2;
    }
    static char text[65536];
    size_t used = 0;
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("umd: cannot open input\n");
        return 1;
    }
    for (int64_t n; used < sizeof(text) &&
         (n = file_input_read(
              input, text + used, sizeof(text) - used > TEXT_IO_BYTES ? TEXT_IO_BYTES : sizeof(text) - used)) > 0;) {
        used += (size_t)n;
    }
    (void)file_input_finish(input, 0);
    if (!md_render(text, used, format, write_out, NULL)) {
        uos_puts("umd: output failed or input larger than 64 KiB\n");
        return 1;
    }
    return 0;
}
