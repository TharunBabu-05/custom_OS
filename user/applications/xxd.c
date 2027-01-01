/* xxd [-p | -i] [-r] [-u] [-c COLUMNS] [-g GROUP] [-s SKIP] [-l LENGTH] [FILE]
 * (task 676): hex dumps, plain hex and C include output, and -r to turn a
 * dump (or plain hex with -p) back into bytes on standard output. */
#include "libc.h"
#include "text_io.h"
#include "xxd_engine.h"

static bool write_out(void *context, const void *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    enum xx_style style = XX_DUMP;
    bool reverse = false, upper = false;
    unsigned columns = 0, group = 2, at = 1;
    unsigned long skip = 0, limit = ~0ul;
    char arg[32], name[64] = "";
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        char *end;
        if (!strcmp(arg, "-p")) {
            style = XX_PLAIN;
        } else if (!strcmp(arg, "-i")) {
            style = XX_INCLUDE;
        } else if (!strcmp(arg, "-r")) {
            reverse = true;
        } else if (!strcmp(arg, "-u")) {
            upper = true;
        } else if ((!strcmp(arg, "-c") || !strcmp(arg, "-g") || !strcmp(arg, "-s") || !strcmp(arg, "-l")) &&
                   at + 1 < argc) {
            char option = arg[1];
            ok = uos_arg(++at, arg, sizeof(arg)) > 0;
            unsigned long v = ok ? strtoul(arg, &end, 0) : 0;
            ok = ok && !*end;
            if (option == 'c') { ok = ok && v <= 256, columns = (unsigned)v; }
            if (option == 'g') { ok = ok && v <= 256, group = (unsigned)v; }
            if (option == 's') { skip = v; }
            if (option == 'l') { limit = v; }
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: xxd [-p | -i] [-r] [-u] [-c COLUMNS] [-g GROUP] [-s SKIP] [-l LENGTH] [FILE]\n");
            return 2;
        }
    }
    if (argc - at > 1) { return 2; }
    if (at < argc && uos_arg(at, name, sizeof(name)) < 0) { return 2; }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("xxd: cannot open input\n");
        return 1;
    }
    static struct xx_dump dump;
    static struct xx_reverse back;
    if (reverse) {
        xx_reverse_init(&back, style == XX_PLAIN);
    } else {
        xx_dump_init(&dump, style, columns, group, upper, skip, name);
    }
    unsigned char chunk[TEXT_IO_BYTES];
    unsigned long seen = 0;
    bool ok = true;
    for (int64_t n; ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0;) {
        size_t from = 0, count = (size_t)n;
        if (!reverse) {
            /* -s skips bytes, -l stops after LENGTH of them. */
            if (seen + count <= skip) {
                seen += count;
                continue;
            }
            if (seen < skip) { from = skip - seen; }
            unsigned long dumped = seen + from > skip ? seen + from - skip : 0;
            if (dumped >= limit) { break; }
            if (count - from > limit - dumped) { count = from + (size_t)(limit - dumped); }
            ok = xx_dump_feed(&dump, chunk + from, count - from, write_out, NULL);
        } else {
            ok = xx_reverse_feed(&back, (const char *)chunk, count, write_out, NULL);
        }
        seen += (unsigned long)n;
    }
    ok = ok && (reverse ? xx_reverse_end(&back, write_out, NULL) : xx_dump_end(&dump, write_out, NULL));
    if (reverse && back.too_far) {
        uos_puts("xxd: skipped lines whose offsets go backwards or jump over 16 MiB ahead\n");
        ok = false;
    }
    return file_input_finish(input, ok ? 0 : 1);
}
