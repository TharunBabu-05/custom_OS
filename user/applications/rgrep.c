/* rgrep [-Eivnlc] [--include=GLOB]... PATTERN [PATH...] (task 707): grep
 * every file under each PATH (the current directory by default) for a
 * POSIX regular expression, basic or with -E extended. -i ignores case,
 * -v selects lines that do not match, -n numbers lines, -c counts selected
 * lines per file and -l prints only the names of files with one. Up to
 * four --include globs limit the search to files whose base name matches
 * one. Each line is printed as PATH:LINE (PATH:N:LINE with -n). Files with
 * a NUL byte in their first 512 bytes are skipped as binary, as grep -I
 * does. Exit status: 0 when a line was selected, 1 when none was, 2 on an
 * error. */
#include "dir_walk.h"
#include "libc.h"
#include "regex.h"
#include "rgrep_engine.h"
#include "text_io.h"

struct search {
    struct rgrep grep;
    bool strip_dot, failed;
};

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static void search_file(struct search *s, const char *path)
{
    const char *shown = s->strip_dot && path[0] == '.' && path[1] == '/' ? path + 2 : path;
    int64_t input = uos_open(path, UOS_READ);
    if (input < 0) {
        printf("rgrep: %s: cannot open\n", shown);
        s->failed = true;
        return;
    }
    unsigned char head[TEXT_IO_BYTES];
    int64_t got = uos_pread((uint64_t)input, head, sizeof(head), 0);
    if (got < 0 || rg_binary(head, (size_t)got)) {
        if (got < 0) {
            printf("rgrep: %s: read failed\n", shown);
            s->failed = true;
        }
        (void)uos_close((uint64_t)input);
        return;
    }
    static struct text_reader reader;
    reader = (struct text_reader){.input = input};
    static unsigned char line[TEXT_LINE_BYTES + 1];
    size_t bytes;
    bool newline;
    int status;
    rg_file_begin(&s->grep, shown);
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        int more = rg_line(&s->grep, (char *)line, bytes);
        if (more < 0) { s->failed = true; }
        if (more <= 0) { break; }
    }
    if (status < 0) {
        printf("rgrep: %s: %s\n", shown, status == -2 ? "line too long" : "read failed");
        s->failed = true;
    }
    if (!rg_file_end(&s->grep)) { s->failed = true; }
    (void)uos_close((uint64_t)input);
}

static bool visit(const char *path, const char *name, const struct uos_entry *entry, void *context)
{
    struct search *s = context;
    if (entry->type == UOS_FILE && rg_wanted(&s->grep, name)) { search_file(s, path); }
    return true;
}

static int usage(void)
{
    uos_puts("Usage: rgrep [-Eivnlc] [--include=GLOB]... PATTERN [PATH...]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct search s;
    static char globs[RG_GLOBS][128], pattern[256];
    struct rg_options options = {0};
    unsigned at = 1;
    char arg[160];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (n >= (int64_t)sizeof(arg)) { return usage(); }
        if (!strcmp(arg, "--")) {
            ++at;
            break;
        }
        if (!strncmp(arg, "--include=", 10)) {
            if (options.includes == RG_GLOBS || !arg[10]) { return usage(); }
            strlcpy(globs[options.includes], arg + 10, sizeof(globs[0]));
            options.include[options.includes] = globs[options.includes];
            ++options.includes;
            continue;
        }
        for (int64_t i = 1; i < n; ++i) {
            switch (arg[i]) {
                case 'E': options.extended = true; break;
                case 'i': options.icase = true; break;
                case 'v': options.invert = true; break;
                case 'n': options.numbers = true; break;
                case 'l': options.names_only = true; break;
                case 'c': options.count = true; break;
                default: return usage();
            }
        }
    }
    int64_t bytes = at < argc ? uos_arg(at++, pattern, sizeof(pattern)) : -1;
    if (bytes < 0 || bytes >= (int64_t)sizeof(pattern)) { return usage(); }
    int error = rg_init(&s.grep, pattern, &options, write_out, NULL);
    if (error) {
        char message[64];
        regerror(error, &s.grep.regex, message, sizeof(message));
        printf("rgrep: %s\n", message);
        return 2;
    }
    char path[DIR_WALK_PATH_BYTES];
    s.strip_dot = at >= argc;
    for (unsigned a = at; a < (s.strip_dot ? at + 1 : (unsigned)argc); ++a) {
        if (s.strip_dot) {
            strlcpy(path, ".", sizeof(path));
        } else if (uos_arg(a, path, sizeof(path)) <= 0) {
            rg_free(&s.grep);
            return usage();
        }
        enum dir_walk_result result = dir_walk(path, visit, &s);
        if (result != DIR_WALK_OK) {
            printf("rgrep: %s: %s", path, dir_walk_error(result));
            s.failed = true;
        }
    }
    rg_free(&s.grep);
    return s.failed ? 2 : s.grep.total ? 0 : 1;
}
