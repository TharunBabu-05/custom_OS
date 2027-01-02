/* utags [-n] [-L LIST] [FILE...] (task 687): writes a ctags-format tags
 * file for C sources to standard output, sorted by name. -n gives line
 * numbers instead of search patterns; -L reads more file names, one a
 * line, from LIST (- for standard input). */
#include "ctags.h"
#include "libc.h"
#include "text_io.h"

static struct ct_index tags;
static char source[262144];

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static bool scan_file(const char *path)
{
    int64_t input = uos_open(path, UOS_READ);
    if (input < 0) {
        printf("utags: %s: cannot open\n", path);
        return false;
    }
    size_t used = 0;
    int64_t n = 0;
    char probe;
    while (used < sizeof(source) &&
           (n = uos_read(
                (uint64_t)input, source + used,
                sizeof(source) - used < TEXT_IO_BYTES ? sizeof(source) - used : TEXT_IO_BYTES)) > 0) {
        used += (size_t)n;
    }
    bool large = n >= 0 && used == sizeof(source) && uos_read((uint64_t)input, &probe, 1) > 0;
    (void)uos_close((uint64_t)input);
    if (n < 0) {
        printf("utags: %s: read failed\n", path);
        return false;
    }
    if (large) {
        printf("utags: %s: larger than 256 KiB\n", path);
        return false;
    }
    if (!ct_scan(&tags, path, source, used)) {
        printf("utags: %s: more than %u tags or %u KiB of tag text\n", path, CT_TAGS, CT_POOL / 1024);
        return false;
    }
    return true;
}

static bool scan_list(unsigned arg)
{
    char name[256];
    if (uos_arg(arg, name, sizeof(name)) <= 0) { return false; }
    struct text_reader reader = {.input = strcmp(name, "-") ? text_open_input(arg) : 0};
    if (reader.input < 0) {
        printf("utags: %s: cannot open\n", name);
        return false;
    }
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline, ok = true;
    int status = 0;
    while (ok && (status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        while (bytes && (line[bytes - 1] == '\r' || line[bytes - 1] == ' ')) { --bytes; }
        if (!bytes) { continue; }
        if (bytes >= 256) {
            uos_puts("utags: file name too long\n");
            ok = false;
            break;
        }
        line[bytes] = 0;
        ok = scan_file((const char *)line);
    }
    if (ok && status < 0) { ok = !text_line_error("utags", status); }
    return file_input_finish(reader.input, ok ? 0 : 1) == 0 && ok;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    bool numbers = false, any = false;
    char arg[256];
    ct_init(&tags);
    for (unsigned at = 1; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0) { goto usage; }
        if (!strcmp(arg, "-n")) {
            numbers = true;
        } else if (!strcmp(arg, "-L")) {
            if (++at >= argc) { goto usage; }
            if (!scan_list(at)) { return 1; }
            any = true;
        } else if (arg[0] == '-') {
            goto usage;
        } else {
            if (!scan_file(arg)) { return 1; }
            any = true;
        }
    }
    if (!any) { goto usage; }
    return ct_emit(&tags, numbers, write_out, NULL) ? 0 : 1;
usage:
    uos_puts("Usage: utags [-n] [-L LIST] [FILE...]\n");
    return 2;
}
