/* tree [-a] [-d] [-s] [-L LEVEL] [--charset=ascii|utf-8] [DIR...] (task 708):
 * directory trees in the layout of the Unix tree command, with a summary
 * line. The layout is in user/runtime/tree_view.c. */
#include "libc.h"
#include "text_io.h"
#include "tree_view.h"

static struct tv_tree tree;
static char output[TEXT_IO_BYTES];
static size_t pending;

static bool flush(void)
{
    bool ok = text_write(output, pending);
    pending = 0;
    return ok;
}

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    while (bytes) {
        if (pending == sizeof(output) && !flush()) { return false; }
        size_t n = sizeof(output) - pending < bytes ? sizeof(output) - pending : bytes;
        memcpy(output + pending, data, n);
        pending += n;
        data += n;
        bytes -= n;
    }
    return true;
}

static void convert(const struct uos_entry *from, struct tv_entry *to)
{
    size_t n = strnlen(from->name, sizeof(from->name));
    /* A name that fills the field has no terminator: leave it out. */
    if (n >= sizeof(to->name)) { n = 0; }
    memcpy(to->name, from->name, n);
    to->name[n] = 0;
    to->bytes = from->bytes;
    to->directory = from->type == UOS_DIRECTORY;
}

static int os_stat(void *context, const char *path, struct tv_entry *entry)
{
    (void)context;
    struct uos_entry found;
    if (uos_stat(path, &found)) { return -1; }
    convert(&found, entry);
    return 0;
}

static int os_list(void *context, const char *path, unsigned index, struct tv_entry *entry)
{
    (void)context;
    struct uos_entry found;
    int64_t r = uos_readdir(path, index, &found);
    if (r <= 0) { return r < 0 ? -1 : 0; }
    convert(&found, entry);
    return 1;
}

static int usage(void)
{
    uos_puts("Usage: tree [-a] [-d] [-s] [-L LEVEL] [--charset=ascii|utf-8] [DIR...]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct tv_options options = {0};
    static char roots[8][TV_PATH_BYTES];
    unsigned count = 0;
    bool options_done = false;
    char arg[TV_PATH_BYTES];
    for (unsigned at = 1; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0) { return usage(); }
        if (options_done || arg[0] != '-' || !arg[1]) {
            strlcpy(roots[count++], arg, sizeof(roots[0]));
        } else if (!strcmp(arg, "--")) {
            options_done = true;
        } else if (!strcmp(arg, "-a")) {
            options.all = true;
        } else if (!strcmp(arg, "-d")) {
            options.directories = true;
        } else if (!strcmp(arg, "-s")) {
            options.sizes = true;
        } else if (!strcmp(arg, "-L") && at + 1 < argc) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, 1000, &options.depth) || !options.depth) {
                uos_puts("tree: Invalid level, must be greater than 0.\n");
                return 2;
            }
        } else if (!strcmp(arg, "--charset=utf-8") || !strcmp(arg, "--charset=UTF-8")) {
            options.utf8 = true;
        } else if (!strcmp(arg, "--charset=ascii") || !strcmp(arg, "--charset=ASCII")) {
            options.utf8 = false;
        } else {
            return usage();
        }
    }
    if (!count) { strlcpy(roots[count++], ".", sizeof(roots[0])); }
    const struct tv_source source = {os_stat, os_list, write_out, NULL};
    tv_init(&tree, &options, &source);
    for (unsigned i = 0; i < count; ++i) {
        enum tv_result result = tv_print(&tree, roots[i]);
        if (result != TV_OK) {
            (void)flush();
            if (result == TV_LIMIT) { uos_puts("tree: too many entries or a path too long\n"); }
            return 1;
        }
    }
    if (!tv_report(&tree) || !flush()) { return 1; }
    return tree.counts.errors ? 1 : 0;
}
