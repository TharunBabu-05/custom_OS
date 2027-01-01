/* grep (task 631): POSIX basic regular expressions by default, -E for
 * extended ones and -F for fixed strings, with -i -v -c -n -l -q -x -s and
 * -e PATTERN. Exit status: 0 when a line was selected, 1 when none was,
 * 2 on an error (with -q, a selected line still exits 0). */
#include "libc.h"
#include "regex.h"
#include "text_io.h"

struct grep {
    regex_t regex;
    char pattern[512];
    size_t pattern_bytes;
    bool extended, fixed, icase, invert, count, numbers, names_only, quiet, whole, silent, show_names;
};

static bool fixed_at(const struct grep *g, const unsigned char *line, size_t at)
{
    for (size_t i = 0; i < g->pattern_bytes; ++i) {
        int a = line[at + i], b = (unsigned char)g->pattern[i];
        if (g->icase ? tolower(a) != tolower(b) : a != b) { return false; }
    }
    return true;
}

static bool selected(const struct grep *g, unsigned char *line, size_t bytes)
{
    bool match = false;
    if (g->fixed) {
        if (g->whole) {
            match = bytes == g->pattern_bytes && fixed_at(g, line, 0);
        } else if (g->pattern_bytes <= bytes) {
            for (size_t at = 0; !match && at <= bytes - g->pattern_bytes; ++at) { match = fixed_at(g, line, at); }
        }
    } else {
        line[bytes] = 0;
        regmatch_t m;
        /* The leftmost-longest match covers the line if any match does. */
        match =
            !regexec(&g->regex, (const char *)line, 1, &m, 0) && (!g->whole || (!m.rm_so && (size_t)m.rm_eo == bytes));
    }
    return match != g->invert;
}

static bool write_number(uint64_t n)
{
    char digits[21];
    size_t at = sizeof(digits);
    do {
        digits[--at] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    return text_write(digits + at, sizeof(digits) - at);
}

/* Returns 0 when a line was selected, 1 when none was, 2 on an error. */
static int search(const struct grep *g, unsigned path_arg, const char *name)
{
    struct text_reader reader = {.input = text_open_input(path_arg)};
    if (reader.input < 0) {
        if (!g->silent) { printf("grep: %s: cannot open\n", name); }
        return 2;
    }
    unsigned char line[TEXT_LINE_BYTES + 1];
    size_t bytes;
    bool newline;
    uint64_t number = 0, count = 0;
    int status;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        ++number;
        if (!selected(g, line, bytes)) { continue; }
        ++count;
        if (g->quiet) { break; }
        if (g->names_only) {
            if (!text_write(name, strlen(name)) || !text_write("\n", 1)) { status = -1; }
            break;
        }
        if (g->count) { continue; }
        bool ok = true;
        if (g->show_names) { ok = text_write(name, strlen(name)) && text_write(":", 1); }
        if (ok && g->numbers) { ok = write_number(number) && text_write(":", 1); }
        if (!ok || !text_write(line, bytes) || !text_write("\n", 1)) {
            status = -1;
            break;
        }
    }
    if (status < 0) {
        if (!g->silent) { (void)text_line_error("grep", status); }
        return file_input_finish(reader.input, 2);
    }
    if (g->count && !g->quiet) {
        bool ok = (!g->show_names || (text_write(name, strlen(name)) && text_write(":", 1))) && write_number(count) &&
            text_write("\n", 1);
        if (!ok) { return file_input_finish(reader.input, 2); }
    }
    return file_input_finish(reader.input, count ? 0 : 1);
}

static int usage(void)
{
    uos_puts("Usage: grep [-EFivcnlqxs] [-e PATTERN | PATTERN] [FILE...]\n");
    return 2;
}

int app_main(void)
{
    static struct grep g;
    int64_t argc = uos_argc();
    unsigned at = 1;
    bool have_pattern = false;
    char arg[64];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (n == 2 && arg[1] == '-') {
            ++at;
            break;
        }
        if (n >= (int64_t)sizeof(arg)) { return usage(); }
        for (int64_t i = 1; i < n; ++i) {
            switch (arg[i]) {
                case 'E': g.extended = true; break;
                case 'F': g.fixed = true; break;
                case 'i': g.icase = true; break;
                case 'v': g.invert = true; break;
                case 'c': g.count = true; break;
                case 'n': g.numbers = true; break;
                case 'l': g.names_only = true; break;
                case 'q': g.quiet = true; break;
                case 'x': g.whole = true; break;
                case 's': g.silent = true; break;
                case 'e': {
                    if (i != n - 1 || at + 1 >= argc) { return usage(); }
                    int64_t bytes = uos_arg(++at, g.pattern, sizeof(g.pattern));
                    if (bytes < 0 || bytes >= (int64_t)sizeof(g.pattern)) { return usage(); }
                    g.pattern_bytes = (size_t)bytes;
                    have_pattern = true;
                    break;
                }
                default: return usage();
            }
        }
    }
    if (!have_pattern) {
        if (at >= argc) { return usage(); }
        int64_t bytes = uos_arg(at++, g.pattern, sizeof(g.pattern));
        if (bytes < 0 || bytes >= (int64_t)sizeof(g.pattern)) { return usage(); }
        g.pattern_bytes = (size_t)bytes;
    }
    if (!g.fixed) {
        int flags = (g.extended ? REG_EXTENDED : 0) | (g.icase ? REG_ICASE : 0);
        int status = regcomp(&g.regex, g.pattern, flags);
        if (status) {
            char message[64];
            regerror(status, &g.regex, message, sizeof(message));
            printf("grep: %s\n", message);
            return 2;
        }
    }
    g.show_names = argc - at > 1;
    int result = 1;
    if (at >= argc) {
        result = search(&g, 0, "(standard input)");
    } else {
        for (; at < argc; ++at) {
            char name[256];
            if (uos_arg(at, name, sizeof(name)) <= 0) { return usage(); }
            int status = search(&g, at, name);
            if (status == 0 && result != 2) { result = 0; }
            if (status == 2) { result = 2; }
            if (status == 0 && g.quiet) { return 0; }
        }
    }
    if (!g.fixed) { regfree(&g.regex); }
    return result;
}
