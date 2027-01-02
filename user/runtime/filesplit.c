/* split and csplit engines (task 662); see filesplit.h. */
#include "filesplit.h"

void *memcpy(void *, const void *, size_t);

static void set_error(struct fs_patterns *p, const char *a, const char *b)
{
    size_t n = 0;
    for (const char *s = a; *s && n + 1 < sizeof(p->error); ++s) { p->error[n++] = *s; }
    for (const char *s = b; s && *s && n + 1 < sizeof(p->error); ++s) { p->error[n++] = *s; }
    p->error[n] = 0;
}

bool fs_suffix(unsigned index, unsigned length, bool numeric, char *out)
{
    unsigned base = numeric ? 10 : 26;
    for (unsigned i = length; i-- > 0;) {
        out[i] = (char)(numeric ? '0' + index % base : 'a' + index % base);
        index /= base;
    }
    out[length] = 0;
    return !index;
}

int fs_split_lines(const struct fs_io *io, unsigned long lines)
{
    char line[FS_LINE_BYTES];
    size_t bytes;
    bool newline, opened = false;
    unsigned piece = 0;
    unsigned long count = 0;
    int r;
    while ((r = io->read_line(io->context, line, &bytes, &newline)) > 0) {
        if (!opened || count == lines) {
            if (!io->open(io->context, opened ? ++piece : piece)) { return 2; }
            opened = true;
            count = 0;
        }
        if (!io->write(io->context, line, bytes) || (newline && !io->write(io->context, "\n", 1))) { return 2; }
        ++count;
    }
    return r < 0 ? 1 : 0;
}

int fs_split_bytes(const struct fs_io *io, unsigned long bytes)
{
    char chunk[512];
    unsigned piece = 0;
    unsigned long used = 0;
    bool opened = false;
    long n;
    while ((n = io->read(io->context, chunk, sizeof(chunk))) > 0) {
        for (long at = 0; at < n;) {
            if (!opened || used == bytes) {
                if (!io->open(io->context, opened ? ++piece : piece)) { return 2; }
                opened = true;
                used = 0;
            }
            unsigned long take = bytes - used < (unsigned long)(n - at) ? bytes - used : (unsigned long)(n - at);
            if (!io->write(io->context, chunk + at, take)) { return 2; }
            at += (long)take;
            used += take;
        }
    }
    return n < 0 ? 1 : 0;
}

/* csplit ------------------------------------------------------------------ */

static bool parse_operands(struct fs_patterns *p, const char *const *operands, unsigned count);

/* On an error, frees the expressions already compiled (LeakSanitizer on the
 * Linux fuzz job found that a later bad operand leaked them). */
bool fs_csplit_parse(struct fs_patterns *p, const char *const *operands, unsigned count)
{
    if (parse_operands(p, operands, count)) { return true; }
    char error[sizeof(p->error)];
    for (size_t i = 0; i < sizeof(error); ++i) { error[i] = p->error[i]; }
    fs_csplit_free(p);
    for (size_t i = 0; i < sizeof(error); ++i) { p->error[i] = error[i]; }
    return false;
}

static bool parse_operands(struct fs_patterns *p, const char *const *operands, unsigned count)
{
    p->count = 0;
    p->error[0] = 0;
    for (unsigned i = 0; i < count; ++i) {
        const char *s = operands[i];
        if (s[0] == '{') {
            unsigned long n = 0;
            const char *d = s + 1;
            while (*d >= '0' && *d <= '9' && n <= 100000) { n = n * 10 + (unsigned long)(*d++ - '0'); }
            if (!p->count || d == s + 1 || d[0] != '}' || d[1] || n > 100000) {
                set_error(p, "bad repeat: ", s);
                return false;
            }
            p->items[p->count - 1].repeat = (unsigned)n;
            continue;
        }
        if (p->count == FS_PATTERNS) {
            set_error(p, "too many operands", NULL);
            return false;
        }
        struct fs_pattern *item = &p->items[p->count];
        *item = (struct fs_pattern){0};
        if (s[0] == '/' || s[0] == '%') {
            char delimiter = s[0], pattern[FS_LINE_BYTES];
            size_t n = 0;
            const char *c = s + 1;
            for (; *c && *c != delimiter; ++c) {
                if (*c == '\\' && c[1] == delimiter) { ++c; }
                if (n + 1 < sizeof(pattern)) { pattern[n++] = *c; }
            }
            pattern[n] = 0;
            if (*c != delimiter) {
                set_error(p, "unterminated pattern: ", s);
                return false;
            }
            ++c;
            if (*c == '+') {
                ++c;
                if (*c < '0' || *c > '9') {
                    set_error(p, "bad offset: ", s);
                    return false;
                }
                while (*c >= '0' && *c <= '9' && item->offset <= 100000000) {
                    item->offset = item->offset * 10 + (*c++ - '0');
                }
            }
            if (*c) {
                set_error(p, "bad operand (negative offsets are not supported): ", s);
                return false;
            }
            if (regcomp(&item->re, pattern, 0)) {
                set_error(p, "bad regular expression: ", s);
                return false;
            }
            item->kind = delimiter;
        } else {
            const char *d = s;
            while (*d >= '0' && *d <= '9' && item->line <= 100000000ul) {
                item->line = item->line * 10 + (unsigned long)(*d++ - '0');
            }
            if (d == s || *d || !item->line) {
                set_error(p, "bad operand: ", s);
                return false;
            }
            item->kind = 'l';
        }
        ++p->count;
    }
    return true;
}

void fs_csplit_free(struct fs_patterns *p)
{
    for (unsigned i = 0; i < p->count; ++i) {
        if (p->items[i].kind != 'l') { regfree(&p->items[i].re); }
    }
    p->count = 0;
}

struct cursor {
    const struct fs_io *io;
    char line[FS_LINE_BYTES + 1];
    size_t bytes;
    bool newline, have;
    unsigned long number; /* of the pending line */
    int status;
};

static bool peek(struct cursor *c)
{
    if (c->have) { return true; }
    if (c->status <= 0) { return false; }
    c->status = c->io->read_line(c->io->context, c->line, &c->bytes, &c->newline);
    if (c->status <= 0) { return false; }
    c->line[c->bytes] = 0;
    c->have = true;
    ++c->number;
    return true;
}

/* Consumes the pending line, writing it to the current piece or dropping it. */
static bool take(struct cursor *c, bool keep)
{
    c->have = false;
    return !keep ||
        (c->io->write(c->io->context, c->line, c->bytes) && (!c->newline || c->io->write(c->io->context, "\n", 1)));
}

int fs_csplit(struct fs_patterns *p, const struct fs_io *io)
{
    struct cursor c = {.io = io, .status = 1};
    unsigned piece = 0;
    bool split_line_pending = false;
    if (!io->open(io->context, piece)) { return 2; }
    for (unsigned i = 0; i < p->count; ++i) {
        struct fs_pattern *item = &p->items[i];
        for (unsigned k = 0; k <= item->repeat; ++k) {
            if (item->kind == 'l') {
                unsigned long target = item->line * (k + 1);
                while (peek(&c) && c.number < target) {
                    if (!take(&c, true)) { return 2; }
                }
                if (!peek(&c)) {
                    set_error(p, "line number out of range", NULL);
                    return 1;
                }
                if (!io->open(io->context, ++piece)) { return 2; }
                split_line_pending = false;
                continue;
            }
            bool keep = item->kind == '/';
            /* A piece started by a match keeps that line; search after it. */
            if (split_line_pending && peek(&c) && !take(&c, keep)) { return 2; }
            bool found = false;
            while (peek(&c)) {
                if (!regexec(&item->re, c.line, 0, NULL, 0)) {
                    found = true;
                    break;
                }
                if (!take(&c, keep)) { return 2; }
            }
            if (!found) {
                set_error(p, "no match for a pattern", NULL);
                return 1;
            }
            for (long n = 0; n < item->offset; ++n) {
                if (!peek(&c)) {
                    set_error(p, "offset past the end", NULL);
                    return 1;
                }
                if (!take(&c, keep)) { return 2; }
            }
            if (keep && !io->open(io->context, ++piece)) { return 2; }
            split_line_pending = true;
        }
    }
    while (peek(&c)) {
        if (!take(&c, true)) { return 2; }
    }
    return c.status < 0 ? 1 : 0;
}
