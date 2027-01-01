/* sed (task 622): sed [-n] [-E|-r] [-i] [-e SCRIPT]... [SCRIPT] [FILE...]
 *
 * Files are read as one stream, so line numbers and $ span them. With -i
 * each file is edited on its own: the output goes to FILE.sed and then
 * atomically replaces FILE. Output lines always end with a newline. */
#include "libc.h"
#include "sed_engine.h"
#include "text_io.h"

enum { SCRIPT_BYTES = 4096 };

struct input {
    struct text_reader reader;
    unsigned next_arg, last_arg;
    bool open, stdin_only, failed;
    int64_t output; /* 0: standard output; otherwise a file handle (-i) */
};

static struct sed editor;
static char script[SCRIPT_BYTES];

static bool open_next(struct input *in)
{
    while (!in->open) {
        if (in->stdin_only) {
            in->reader = (struct text_reader){.input = 0};
            in->stdin_only = false;
            in->open = true;
            return true;
        }
        if (in->next_arg > in->last_arg) { return false; }
        char name[256];
        unsigned arg = in->next_arg++;
        int64_t handle = text_open_input(arg);
        if (handle < 0) {
            if (uos_arg(arg, name, sizeof(name)) <= 0) { name[0] = 0; }
            printf("sed: %s: cannot open\n", name);
            in->failed = true;
            return false;
        }
        in->reader = (struct text_reader){.input = handle};
        in->open = true;
    }
    return true;
}

static int read_line(void *context, char *line, size_t *bytes)
{
    struct input *in = context;
    for (;;) {
        if (!open_next(in)) { return in->failed ? -1 : 0; }
        bool newline;
        int status = text_read_line(&in->reader, (unsigned char *)line, bytes, &newline);
        if (status > 0) { return 1; }
        if (status < 0) {
            (void)text_line_error("sed", status);
            return -1;
        }
        if (in->reader.input && uos_close((uint64_t)in->reader.input)) { return -1; }
        in->open = false;
    }
}

static bool write_out(void *context, const char *data, size_t bytes)
{
    const struct input *in = context;
    if (!in->output) { return text_write(data, bytes); }
    while (bytes) {
        int64_t n = uos_write_file((uint64_t)in->output, data, bytes);
        if (n <= 0 || (uint64_t)n > bytes) { return false; }
        data += n;
        bytes -= (size_t)n;
    }
    return true;
}

static int usage(void)
{
    uos_puts("Usage: sed [-n] [-E] [-i] [-e SCRIPT]... [SCRIPT] [FILE...]\n");
    return 2;
}

static bool add_script(size_t *used, unsigned arg)
{
    if (*used) { script[(*used)++] = '\n'; }
    /* The kernel copies at most 512 bytes per argument (all arguments share
     * 512 bytes anyway). */
    size_t room = sizeof(script) - *used;
    if (room > 512) { room = 512; }
    int64_t n = uos_arg(arg, script + *used, room);
    if (n < 0 || (size_t)n >= room) { return false; }
    *used += (size_t)n;
    script[*used] = 0;
    return true;
}

static int report(int status)
{
    if (status == 2) { printf("sed: %s\n", editor.error); }
    return status ? (status == 2 ? 4 : 2) : 0;
}

/* -i: edit one file through FILE.sed. */
static int in_place(unsigned arg)
{
    char name[240], temporary[256];
    int64_t n = uos_arg(arg, name, sizeof(name));
    if (n <= 0 || (size_t)n >= sizeof(name)) { return usage(); }
    memcpy(temporary, name, (size_t)n);
    memcpy(temporary + n, ".sed", 5);
    int64_t output = uos_open(temporary, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (output < 0) {
        printf("sed: %s: cannot create\n", temporary);
        return 4;
    }
    struct input in = {.next_arg = arg, .last_arg = arg, .output = output};
    int status = sed_run(&editor, read_line, write_out, &in);
    if (in.open && in.reader.input) { (void)uos_close((uint64_t)in.reader.input); }
    if (uos_close((uint64_t)output) && !status) { status = 1; }
    if (status) {
        (void)uos_remove(temporary, 0);
        return report(status);
    }
    if (uos_publish(temporary, name) < 0) {
        printf("sed: %s: cannot replace\n", name);
        (void)uos_remove(temporary, 0);
        return 4;
    }
    return 0;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    int flags = 0;
    bool edit = false, have_script = false;
    size_t used = 0;
    char arg[8];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (n == 2 && arg[1] == '-') {
            ++at;
            break;
        }
        if (n >= (int64_t)sizeof(arg)) { return usage(); }
        for (int64_t i = 1; i < n; ++i) {
            if (arg[i] == 'n') {
                flags |= SED_QUIET;
            } else if (arg[i] == 'E' || arg[i] == 'r') {
                flags |= SED_EXTENDED;
            } else if (arg[i] == 'i') {
                edit = true;
            } else if (arg[i] == 'e' && i == n - 1 && at + 1 < argc) {
                if (!add_script(&used, ++at)) { return usage(); }
                have_script = true;
            } else {
                return usage();
            }
        }
    }
    if (!have_script) {
        if (at >= argc || !add_script(&used, at++)) { return usage(); }
    }
    if (!sed_compile(&editor, script, flags)) {
        printf("sed: %s\n", editor.error);
        return 1;
    }
    int result = 0;
    if (edit) {
        if (at >= argc) { return usage(); }
        for (; at < argc && !result; ++at) { result = in_place(at); }
    } else {
        struct input in = {.next_arg = at, .last_arg = (unsigned)argc - 1, .stdin_only = at >= argc};
        result = report(sed_run(&editor, read_line, write_out, &in));
        if (in.open && in.reader.input) { (void)uos_close((uint64_t)in.reader.input); }
    }
    sed_free(&editor);
    return result;
}
