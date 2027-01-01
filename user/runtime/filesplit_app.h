#ifndef OUROS_FILESPLIT_APP_H
#define OUROS_FILESPLIT_APP_H
/* Input and piece files for split and csplit (task 662). */
#include "filesplit.h"
#include "libc.h"
#include "text_io.h"

struct pieces {
    struct text_reader reader;
    const char *tool;
    char prefix[200];
    unsigned digits;
    bool numeric, quiet, sizes;
    int64_t output;
    unsigned count;
    unsigned long bytes;
};

static inline int fs_app_read_line(void *context, char *line, size_t *bytes, bool *newline)
{
    struct pieces *p = context;
    int status = text_read_line(&p->reader, (unsigned char *)line, bytes, newline);
    if (status < 0) {
        (void)text_line_error(p->tool, status);
        return -1;
    }
    return status;
}

static inline long fs_app_read(void *context, char *data, size_t capacity)
{
    struct pieces *p = context;
    return (long)file_input_read(p->reader.input, data, capacity > TEXT_IO_BYTES ? TEXT_IO_BYTES : capacity);
}

static inline bool fs_app_name(const struct pieces *p, unsigned index, char *out, size_t capacity)
{
    char suffix[16];
    size_t n = strlen(p->prefix);
    if (!fs_suffix(index, p->digits, p->numeric, suffix) || n + p->digits + 1 > capacity) { return false; }
    memcpy(out, p->prefix, n);
    memcpy(out + n, suffix, p->digits + 1);
    return true;
}

/* Closes the current piece, printing its size for csplit unless -s. */
static inline bool fs_app_close(struct pieces *p)
{
    if (!p->output) { return true; }
    bool ok = !uos_close((uint64_t)p->output);
    p->output = 0;
    if (p->sizes && !p->quiet) { printf("%lu\n", p->bytes); }
    return ok;
}

static inline bool fs_app_open(void *context, unsigned index)
{
    struct pieces *p = context;
    char name[256];
    if (!fs_app_close(p)) { return false; }
    if (!fs_app_name(p, index, name, sizeof(name))) {
        printf("%s: out of file suffixes\n", p->tool);
        return false;
    }
    int64_t handle = uos_open(name, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (handle < 0) {
        printf("%s: %s: cannot create\n", p->tool, name);
        return false;
    }
    p->output = handle;
    p->count = index + 1;
    p->bytes = 0;
    return true;
}

static inline bool fs_app_write(void *context, const char *data, size_t bytes)
{
    struct pieces *p = context;
    p->bytes += bytes;
    while (bytes) {
        int64_t n = uos_write_file((uint64_t)p->output, data, bytes);
        if (n <= 0 || (uint64_t)n > bytes) { return false; }
        data += n;
        bytes -= (size_t)n;
    }
    return true;
}
#endif
