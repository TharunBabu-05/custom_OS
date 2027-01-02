/* rgrep (task 707); see rgrep_engine.h. Globs match as fnmatch does with
 * no flags, backtracking only to the last '*'. Lines go to regexec as
 * terminated strings. */
#include "rgrep_engine.h"

int rg_init(struct rgrep *g, const char *pattern, const struct rg_options *options, rg_write write, void *context)
{
    g->options = *options;
    g->write = write;
    g->context = context;
    g->path = "";
    g->line = g->selected = g->total = 0;
    g->files_selected = 0;
    int flags = REG_NOSUB | (options->extended ? REG_EXTENDED : 0) | (options->icase ? REG_ICASE : 0);
    return regcomp(&g->regex, pattern, flags);
}

void rg_free(struct rgrep *g) { regfree(&g->regex); }

/* The set at p (just after '['): whether c is in it, and where it ends.
 * NULL when the set is not closed, so the '[' is literal. */
static const char *set_end(const char *p)
{
    if (*p == '!') { ++p; }
    if (*p == ']') { ++p; }
    while (*p && *p != ']') { ++p; }
    return *p ? p : 0;
}

static bool in_set(const char *p, const char *end, unsigned char c)
{
    bool negate = *p == '!', found = false;
    if (negate) { ++p; }
    for (; p < end; ++p) {
        unsigned char lo = (unsigned char)*p;
        if (p + 2 < end && p[1] == '-') {
            unsigned char hi = (unsigned char)p[2];
            found = found || (lo <= c && c <= hi);
            p += 2;
        } else {
            found = found || lo == c;
        }
    }
    return found != negate;
}

bool rg_glob(const char *pattern, const char *name)
{
    const char *star = 0, *retry = 0;
    while (*name) {
        const char *next = 0;
        if (*pattern == '*') {
            star = ++pattern;
            retry = name;
            continue;
        }
        if (*pattern == '?') {
            next = pattern + 1;
        } else if (*pattern == '[') {
            const char *end = set_end(pattern + 1);
            if (end) {
                if (in_set(pattern + 1, end, (unsigned char)*name)) { next = end + 1; }
            } else if (*name == '[') {
                next = pattern + 1;
            }
        } else if (*pattern && *pattern == *name) {
            next = pattern + 1;
        }
        if (next) {
            pattern = next;
            ++name;
        } else {
            if (!star) { return false; }
            pattern = star;
            name = ++retry;
        }
    }
    while (*pattern == '*') { ++pattern; }
    return !*pattern;
}

bool rg_wanted(const struct rgrep *g, const char *name)
{
    if (!g->options.includes) { return true; }
    for (unsigned i = 0; i < g->options.includes && i < RG_GLOBS; ++i) {
        if (rg_glob(g->options.include[i], name)) { return true; }
    }
    return false;
}

bool rg_binary(const void *data, size_t bytes)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes; ++i) {
        if (!p[i]) { return true; }
    }
    return false;
}

void rg_file_begin(struct rgrep *g, const char *path)
{
    g->path = path;
    g->line = g->selected = 0;
}

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static bool put_number(struct rgrep *g, uint64_t n)
{
    char digits[21];
    size_t at = sizeof(digits);
    do {
        digits[--at] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    return g->write(g->context, digits + at, sizeof(digits) - at);
}

int rg_line(struct rgrep *g, char *line, size_t bytes)
{
    ++g->line;
    line[bytes] = 0;
    bool match = regexec(&g->regex, line, 0, 0, 0) == 0;
    if (match == g->options.invert) { return 1; }
    if (!g->selected++) { ++g->files_selected; }
    ++g->total;
    const struct rg_options *o = &g->options;
    if (o->names_only) {
        return g->write(g->context, g->path, length_of(g->path)) && g->write(g->context, "\n", 1) ? 0 : -1;
    }
    if (o->count) { return 1; }
    bool ok = g->write(g->context, g->path, length_of(g->path)) && g->write(g->context, ":", 1);
    if (ok && o->numbers) { ok = put_number(g, g->line) && g->write(g->context, ":", 1); }
    ok = ok && g->write(g->context, line, bytes) && g->write(g->context, "\n", 1);
    return ok ? 1 : -1;
}

bool rg_file_end(struct rgrep *g)
{
    if (!g->options.count || g->options.names_only) { return true; }
    return g->write(g->context, g->path, length_of(g->path)) && g->write(g->context, ":", 1) &&
        put_number(g, g->selected) && g->write(g->context, "\n", 1);
}
