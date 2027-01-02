/* tsort [FILE] (task 666): topological order of the pairs in FILE. */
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
    if (argc > 2) {
        uos_puts("Usage: tsort [FILE]\n");
        return 2;
    }
    static struct tb_graph graph;
    tb_graph_init(&graph);
    struct text_reader reader = {.input = text_open_input(argc == 2 ? 1 : 0)};
    if (reader.input < 0) {
        uos_puts("tsort: cannot open input\n");
        return 1;
    }
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline, have_first = false;
    static char first[TEXT_LINE_BYTES];
    size_t first_bytes = 0;
    int status;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        for (size_t i = 0; i < bytes;) {
            while (i < bytes && (line[i] == ' ' || line[i] == '\t')) { ++i; }
            size_t start = i;
            while (i < bytes && line[i] != ' ' && line[i] != '\t') { ++i; }
            if (i == start) { break; }
            if (!have_first) {
                memcpy(first, line + start, i - start);
                first_bytes = i - start;
                have_first = true;
            } else {
                if (!tb_graph_pair(&graph, first, first_bytes, (const char *)line + start, i - start)) {
                    uos_puts("tsort: input too large\n");
                    return file_input_finish(reader.input, 1);
                }
                have_first = false;
            }
        }
    }
    (void)file_input_finish(reader.input, 0);
    if (status < 0) { return 1; }
    if (have_first) {
        uos_puts("tsort: input contains an odd number of tokens\n");
        return 1;
    }
    return tb_tsort(&graph, write_out, write_out, NULL) ? 1 : 0;
}
