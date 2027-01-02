/* rgrep (task 707): a recursive grep over a test tree prints what the
 * reference walk of scripts/rgrep-vectors.py (Python's re and fnmatch)
 * prints, and globs match as fnmatch.fnmatchcase does. */
#include "rgrep_engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

enum { FILES = 64, LINES = 2048, TEXT = 1 << 16 };
static struct file {
    char path[128];
    unsigned first, count;
} files[FILES];
static char *lines[LINES];
static unsigned file_count, line_count;

struct sink {
    char data[TEXT];
    size_t used;
    bool fail_after; /* refuse writes once used passes 0 */
};
static bool collect(void *context, const char *data, size_t bytes)
{
    struct sink *s = context;
    if (s->fail_after || bytes > sizeof(s->data) - 1 - s->used) { return false; }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    s->data[s->used] = 0;
    return true;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Runs one case over the tree; returns whether any line was selected. */
static bool run_case(struct rgrep *g, struct sink *out)
{
    static char line[4097];
    for (unsigned f = 0; f < file_count; ++f) {
        if (!rg_wanted(g, base_name(files[f].path))) { continue; }
        rg_file_begin(g, files[f].path);
        for (unsigned i = 0; i < files[f].count; ++i) {
            size_t n = strlen(lines[files[f].first + i]);
            memcpy(line, lines[files[f].first + i], n);
            if (rg_line(g, line, n) <= 0) { break; }
        }
        if (!rg_file_end(g)) { return false; }
    }
    (void)out;
    return g->total > 0;
}

static void copy(char *to, size_t capacity, const char *from)
{
    size_t n = strlen(from) < capacity - 1 ? strlen(from) : capacity - 1;
    memcpy(to, from, n);
    to[n] = 0;
}

static char *chomp(char *s)
{
    size_t n = strlen(s);
    if (n && s[n - 1] == '\n') { s[--n] = 0; }
    return s;
}

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *vectors = fopen(argv[1], "r");
    if (!vectors) { return 2; }
    static char buffer[8192], expected[TEXT];
    static struct sink out;
    static struct rgrep g;
    struct rg_options options;
    char flags[16] = "", pattern[256] = "", includes[256] = "";
    size_t expected_used = 0;
    unsigned cases = 0, globs = 0, glob_failures = 0;
    while (fgets(buffer, sizeof(buffer), vectors)) {
        chomp(buffer);
        char kind = buffer[0], *rest = buffer + 2;
        if (kind == 'F') {
            if (file_count == FILES) { return 2; }
            copy(files[file_count].path, sizeof(files[0].path), rest);
            files[file_count++].first = line_count;
        } else if (kind == 'L') {
            if (line_count == LINES) { return 2; }
            lines[line_count++] = strdup(rest);
            ++files[file_count - 1].count;
        } else if (kind == 'C') {
            char *tab1 = strchr(rest, '\t'), *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
            if (!tab2) { return 2; }
            *tab1 = *tab2 = 0;
            copy(flags, sizeof(flags), rest);
            copy(pattern, sizeof(pattern), tab1 + 1);
            copy(includes, sizeof(includes), tab2 + 1);
            expected_used = 0;
            expected[0] = 0;
        } else if (kind == 'O') {
            expected_used += (size_t)snprintf(expected + expected_used, sizeof(expected) - expected_used, "%s\n", rest);
        } else if (kind == 'X') {
            memset(&options, 0, sizeof(options));
            options.extended = strchr(flags, 'E') != NULL;
            options.icase = strchr(flags, 'i') != NULL;
            options.invert = strchr(flags, 'v') != NULL;
            options.numbers = strchr(flags, 'n') != NULL;
            options.names_only = strchr(flags, 'l') != NULL;
            options.count = strchr(flags, 'c') != NULL;
            static char globs_text[256];
            copy(globs_text, sizeof(globs_text), includes);
            for (char *p = globs_text; *p && options.includes < RG_GLOBS;) {
                options.include[options.includes++] = p;
                char *comma = strchr(p, ',');
                if (!comma) { break; }
                *comma = 0;
                p = comma + 1;
            }
            out.used = 0;
            out.data[0] = 0;
            char name[320];
            snprintf(name, sizeof(name), "case %u: -%s '%s' %s", cases, flags, pattern, includes);
            bool ok = rg_init(&g, pattern, &options, collect, &out) == 0;
            bool any = ok && run_case(&g, &out);
            ok = ok && !strcmp(out.data, expected) && any == (atoi(rest) == 0);
            if (!ok) { printf("got:\n%s\nwanted:\n%s\n", out.data, expected); }
            check(name, ok);
            rg_free(&g);
            ++cases;
        } else if (kind == 'G') {
            char *tab1 = strchr(rest, '\t'), *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
            if (!tab2) { return 2; }
            *tab1 = *tab2 = 0;
            bool want = tab2[1] == '1', got = rg_glob(rest, tab1 + 1);
            if (want != got) {
                printf("glob '%s' on '%s': got %d\n", rest, tab1 + 1, got);
                ++glob_failures;
            }
            ++globs;
        }
    }
    fclose(vectors);
    check("vectors read", file_count > 10 && cases >= 20 && globs > 1000);
    check("globs match fnmatch", !glob_failures);
    printf("%u files, %u cases, %u globs (%u wrong)\n", file_count, cases, globs, glob_failures);

    /* Direct cases: binary detection, a NUL inside a line, a failing write. */
    check("binary", rg_binary("ab\0c", 4) && !rg_binary("abc", 3) && !rg_binary("", 0));
    memset(&options, 0, sizeof(options));
    check("bad pattern", rg_init(&g, "a\\(", &options, collect, &out) == REG_EPAREN);
    check("pattern", rg_init(&g, "b", &options, collect, &out) == 0);
    out.used = 0;
    rg_file_begin(&g, "p");
    char text[8] = "a\0b";
    check("NUL ends the search", rg_line(&g, text, 3) == 1 && out.used == 0);
    memcpy(text, "abc", 4);
    out.fail_after = true;
    check("write failure", rg_line(&g, text, 3) == -1);
    out.fail_after = false;
    rg_free(&g);
    options.names_only = options.count = true;
    check("names only", rg_init(&g, "b", &options, collect, &out) == 0);
    out.used = 0;
    rg_file_begin(&g, "dir/f");
    memcpy(text, "abc", 4);
    check("-l stops at the first line", rg_line(&g, text, 3) == 0 && rg_file_end(&g) && !strcmp(out.data, "dir/f\n"));
    rg_free(&g);

    printf("%u of %u rgrep cases passed\n", total - failed, total);
    return failed ? 1 : 0;
}
