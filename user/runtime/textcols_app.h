#ifndef OUROS_TEXTCOLS_APP_H
#define OUROS_TEXTCOLS_APP_H
/* File handling shared by the column and line tools (task 625): operands
 * are paths or "-" for standard input. */
#include "libc.h"
#include "text_io.h"
#include "textcols.h"

struct tc_files {
    struct text_reader readers[TC_SOURCES];
    unsigned count;
    const char *tool;
};

static inline bool tc_stdout(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

/* Opens arguments first..last (or standard input when first > last). */
static inline bool tc_files_open(struct tc_files *f, unsigned first, unsigned last)
{
    f->count = 0;
    if (first > last) {
        f->readers[f->count++] = (struct text_reader){.input = 0};
        return true;
    }
    for (unsigned arg = first; arg <= last; ++arg) {
        if (f->count == TC_SOURCES) {
            printf("%s: too many files\n", f->tool);
            return false;
        }
        int64_t input = text_open_input(arg);
        if (input < 0) {
            char name[256];
            if (uos_arg(arg, name, sizeof(name)) <= 0) { name[0] = 0; }
            printf("%s: %s: cannot open\n", f->tool, name);
            return false;
        }
        f->readers[f->count++] = (struct text_reader){.input = input};
    }
    return true;
}

static inline int tc_files_read(void *context, unsigned source, char *line, size_t *bytes)
{
    struct tc_files *f = context;
    bool newline;
    int status = text_read_line(&f->readers[source], (unsigned char *)line, bytes, &newline);
    if (status < 0) {
        (void)text_line_error(f->tool, status);
        return -1;
    }
    return status;
}

static inline int tc_files_close(struct tc_files *f, int status)
{
    for (unsigned i = 0; i < f->count; ++i) {
        if (f->readers[i].input && uos_close((uint64_t)f->readers[i].input) && !status) { status = 1; }
    }
    return status;
}

/* Runs line() over every line of each operand first..last in turn. */
typedef bool (*tc_line_tool)(const char *line, size_t bytes, void *settings);
static inline int tc_each_line(const char *tool, unsigned first, unsigned last, tc_line_tool line, void *settings)
{
    struct tc_files f = {.tool = tool};
    int status = 0;
    for (unsigned arg = first; arg <= last || (first > last && arg == first); ++arg) {
        if (!tc_files_open(&f, first > last ? first : arg, first > last ? last : arg)) { return 1; }
        static char text[TC_LINE_BYTES];
        size_t bytes;
        int r;
        while ((r = tc_files_read(&f, 0, text, &bytes)) > 0) {
            if (!line(text, bytes, settings)) {
                r = -1;
                break;
            }
        }
        if (r < 0) { status = 1; }
        status = tc_files_close(&f, status);
        if (first > last) { break; }
    }
    return status;
}

/* A number operand. */
static inline bool tc_number(unsigned arg, unsigned limit, unsigned *value)
{
    char text[16];
    return uos_arg(arg, text, sizeof(text)) > 0 && app_args_uint(text, limit, value);
}
#endif
