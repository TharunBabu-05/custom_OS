/* jfmt [-c | -i N | -t] [-s] [-u] [-q] [FILE] (task 692): checks JSON and
 * writes it as python -m json.tool does, with four spaces per level, N
 * spaces (-i), tabs (-t) or compact (-c). -s sorts keys, -u keeps text
 * outside ASCII as UTF-8 and -q only checks. An error prints Python's
 * message, line and column and exits with 1. Input is at most 1 MiB. */
#include "json_format.h"
#include "libc.h"
#include "text_io.h"

enum { JFMT_INPUT = 1 << 20 };

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static void *map(size_t bytes)
{
    int64_t base = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    return base < 0 ? NULL : (void *)(uintptr_t)base;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct jf_style style = {.indent = 4, .ascii = true};
    bool quiet = false, usage = false;
    unsigned at = 1;
    char arg[16];
    for (; at < argc && !usage; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        unsigned indent = 0;
        if (!strcmp(arg, "-c")) {
            style.indent = -1;
        } else if (!strcmp(arg, "-t")) {
            style.tab = true;
        } else if (!strcmp(arg, "-s")) {
            style.sort_keys = true;
        } else if (!strcmp(arg, "-u")) {
            style.ascii = false;
        } else if (!strcmp(arg, "-q")) {
            quiet = true;
        } else if (!strcmp(arg, "-i") && at + 1 < argc) {
            usage = uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, 64, &indent);
            style.indent = (int)indent;
        } else {
            usage = true;
        }
    }
    if (usage || argc - at > 1) {
        uos_puts("Usage: jfmt [-c | -i N | -t] [-s] [-u] [-q] [FILE]\n");
        return 2;
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("jfmt: cannot open input\n");
        return 1;
    }
    char *data = map(JFMT_INPUT);
    if (!data) {
        uos_puts("jfmt: out of memory\n");
        return file_input_finish(input, 1);
    }
    size_t used = 0;
    for (;;) {
        if (used == JFMT_INPUT) {
            uos_puts("jfmt: input larger than 1 MiB\n");
            return file_input_finish(input, 1);
        }
        size_t room = JFMT_INPUT - used > TEXT_IO_BYTES ? TEXT_IO_BYTES : JFMT_INPUT - used;
        /* The kernel copies only into pages already mapped: touch them. */
        data[used] = 0;
        data[used + room - 1] = 0;
        int64_t n = file_input_read(input, data + used, room);
        if (n < 0) {
            uos_puts("jfmt: read failed\n");
            return file_input_finish(input, 1);
        }
        if (!n) { break; }
        used += (size_t)n;
    }
    if (file_input_finish(input, 0)) { return 1; }
    /* Half a node per byte and a text arena as large as the input always suffice. */
    uint32_t capacity = (uint32_t)(used / 2 + 2);
    struct jf_node *nodes = map(capacity * sizeof(struct jf_node));
    char *text = map(used + 1);
    if (!nodes || !text) {
        uos_puts("jfmt: out of memory\n");
        return 1;
    }
    static struct jf_doc doc;
    jf_init(&doc, nodes, capacity, text, used + 1);
    enum jf_status status = jf_parse(&doc, data, used);
    if (status != JF_OK) {
        printf(
            "jfmt: %s: line %lu column %lu (char %lu)\n", doc.error.message, doc.error.line, doc.error.column,
            (unsigned long)doc.error.offset);
        return 1;
    }
    if (quiet) { return 0; }
    return jf_write(&doc, &style, write_out, NULL) ? 0 : 1;
}
