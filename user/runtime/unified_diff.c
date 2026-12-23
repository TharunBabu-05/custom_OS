#include "native_dev.h"
#include "unified_diff.h"

enum { TEXT_LIMIT = 32768, LINE_LIMIT = 4096, PATCH_LIMIT = 2 * (TEXT_LIMIT + LINE_LIMIT) + 1024 };
struct text_file {
    char bytes[TEXT_LIMIT];
    unsigned line[LINE_LIMIT + 1], count;
};
static struct text_file original, changed;
static char patch[PATCH_LIMIT];

static bool index_text(struct text_file *file, size_t size)
{
    if (memchr(file->bytes, 0, size)) { return false; }
    unsigned count = 0;
    for (size_t at = 0; at < size;) {
        if (count == LINE_LIMIT) { return false; }
        file->line[count++] = (unsigned)at;
        const char *end = memchr(file->bytes + at, '\n', size - at);
        at = end ? (size_t)(end - file->bytes) + 1 : size;
    }
    file->line[count] = (unsigned)size;
    file->count = count;
    return true;
}

static size_t line_size(const struct text_file *f, unsigned n) { return f->line[n + 1] - f->line[n]; }

static bool same_line(const struct text_file *a, unsigned i, const struct text_file *b, unsigned j)
{
    size_t n = line_size(a, i);
    return n == line_size(b, j) && !memcmp(a->bytes + a->line[i], b->bytes + b->line[j], n);
}

static bool write_all(const void *bytes, size_t size)
{
    const unsigned char *data = bytes;
    while (size) {
        size_t chunk = size > 256 ? 256 : size;
        int64_t n = uos_write(data, chunk);
        if (n <= 0 || n > (int64_t)chunk) { return false; }
        data += (size_t)n;
        size -= (size_t)n;
    }
    return true;
}

static bool write_lines(char prefix, const struct text_file *file, unsigned first, unsigned end)
{
    static const char marker[] = "\n\\ No newline at end of file\n";
    for (unsigned i = first; i < end; ++i) {
        const char *line = file->bytes + file->line[i];
        size_t n = line_size(file, i);
        if (!write_all(&prefix, 1) || !write_all(line, n) ||
            (line[n - 1] != '\n' && !write_all(marker, sizeof(marker) - 1))) {
            return false;
        }
    }
    return true;
}

static int diff_indexed(const char *old, const char *new)
{
    char header[2 * DEV_PATH + 80];
    unsigned old_count = original.count, new_count = changed.count, prefix = 0, suffix = 0;
    while (prefix < old_count && prefix < new_count && same_line(&original, prefix, &changed, prefix)) { ++prefix; }
    if (prefix == old_count && prefix == new_count) { return 0; }
    while (suffix < old_count - prefix && suffix < new_count - prefix &&
           same_line(&original, old_count - suffix - 1, &changed, new_count - suffix - 1)) {
        ++suffix;
    }
    unsigned first = prefix > 3 ? prefix - 3 : 0, context = suffix > 3 ? 3 : suffix;
    unsigned a_end = old_count - suffix, b_end = new_count - suffix;
    unsigned a_count = a_end - first + context, b_count = b_end - first + context;
    int n = snprintf(
        header, sizeof(header), "--- %s\n+++ %s\n@@ -%u,%u +%u,%u @@\n", old, new, first + (a_count != 0), a_count,
        first + (b_count != 0), b_count);
    if (n <= 0 || (size_t)n >= sizeof(header) || !write_all(header, (size_t)n) ||
        !write_lines(' ', &original, first, prefix) || !write_lines('-', &original, prefix, a_end) ||
        !write_lines('+', &changed, prefix, b_end) || !write_lines(' ', &original, a_end, a_end + context)) {
        return 2;
    }
    return 1;
}

int unified_diff_buffers(
    const char *old, const void *before, size_t before_bytes, const char *new, const void *after, size_t after_bytes)
{
    if (before_bytes > TEXT_LIMIT || after_bytes > TEXT_LIMIT) { return 2; }
    if (before_bytes) { memcpy(original.bytes, before, before_bytes); }
    if (after_bytes) { memcpy(changed.bytes, after, after_bytes); }
    return index_text(&original, before_bytes) && index_text(&changed, after_bytes) ? diff_indexed(old, new) : 2;
}

int unified_diff_main(void)
{
    char old[DEV_PATH], new[DEV_PATH];
    if (uos_argc() != 3 || uos_arg(1, old, sizeof(old)) <= 0 || uos_arg(2, new, sizeof(new)) <= 0 ||
        strcspn(old, "\r\n\t") != strlen(old) || strcspn(new, "\r\n\t") != strlen(new)) {
        uos_puts("Usage: diff OLD NEW\n");
        return 2;
    }
    size_t before, after;
    if (!dev_read(old, original.bytes, sizeof(original.bytes), &before) || !index_text(&original, before) ||
        !dev_read(new, changed.bytes, sizeof(changed.bytes), &after) || !index_text(&changed, after)) {
        uos_puts("diff: cannot read text inputs\n");
        return 2;
    }
    return diff_indexed(old, new);
}

struct patch_state {
    const char *p, *end;
    unsigned old_line, new_line;
    size_t bytes;
};
struct patch_line {
    const char *p;
    size_t n;
};

static bool get_line(struct patch_state *state, struct patch_line *line)
{
    const char *end = memchr(state->p, '\n', (size_t)(state->end - state->p));
    if (!end) { return false; }
    *line = (struct patch_line){state->p, (size_t)(end - state->p) + 1};
    state->p = end + 1;
    return true;
}

static bool start_is(struct patch_line line, const char *prefix)
{
    size_t n = strlen(prefix);
    return line.n >= n && !memcmp(line.p, prefix, n);
}

static bool decimal(const char **s, const char *end, unsigned *out)
{
    if (*s == end || !isdigit(**s)) { return false; }
    unsigned n = 0;
    while (*s < end && isdigit(**s)) {
        unsigned d = (unsigned)(*(*s)++ - '0');
        if (n > (LINE_LIMIT - d) / 10) { return false; }
        n = n * 10 + d;
    }
    *out = n;
    return true;
}

static bool range(const char **p, const char *end, unsigned *first, unsigned *count)
{
    if (!decimal(p, end, first)) { return false; }
    *count = 1;
    if (*p < end && **p == ',') {
        ++*p;
        if (!decimal(p, end, count)) { return false; }
    }
    if (*count) {
        if (!*first) { return false; }
        --*first;
    }
    return true;
}

static bool hunk_header(struct patch_line line, unsigned *start, unsigned *remove, unsigned *at, unsigned *insert)
{
    if (!start_is(line, "@@ -")) { return false; }
    const char *p = line.p + 4, *end = line.p + line.n;
    if (!range(&p, end, start, remove) || end - p < 2 || p[0] != ' ' || p[1] != '+') { return false; }
    p += 2;
    return range(&p, end, at, insert) && end - p >= 4 && !memcmp(p, " @@", 3);
}

static bool append_line(struct patch_state *s, const char *bytes, size_t size)
{
    if (size > sizeof(changed.bytes) - s->bytes || s->new_line == LINE_LIMIT ||
        (s->bytes && changed.bytes[s->bytes - 1] != '\n')) {
        return false;
    }
    memcpy(changed.bytes + s->bytes, bytes, size);
    s->bytes += size;
    ++s->new_line;
    return true;
}

static bool copy_until(struct patch_state *s, unsigned line)
{
    if (line < s->old_line || line > original.count) { return false; }
    while (s->old_line < line) {
        unsigned i = s->old_line++;
        if (!append_line(s, original.bytes + original.line[i], line_size(&original, i))) { return false; }
    }
    return true;
}

static bool apply_hunk(struct patch_state *s, struct patch_line h)
{
    static const char marker[] = "\\ No newline at end of file\n";
    unsigned start, remove, at, insert;
    if (!hunk_header(h, &start, &remove, &at, &insert) || (!remove && !insert) || !copy_until(s, start) ||
        at != s->new_line || remove > original.count - start) {
        return false;
    }
    while (remove || insert) {
        struct patch_line line;
        if (!get_line(s, &line)) { return false; }
        char type = *line.p;
        if (type != ' ' && type != '-' && type != '+') { return false; }
        ++line.p;
        --line.n;
        if ((size_t)(s->end - s->p) >= sizeof(marker) - 1 && !memcmp(s->p, marker, sizeof(marker) - 1)) {
            --line.n;
            s->p += sizeof(marker) - 1;
            if (!line.n) { return false; }
        }
        if (type != '+') {
            if (!remove || line_size(&original, s->old_line) != line.n ||
                memcmp(original.bytes + original.line[s->old_line], line.p, line.n)) {
                return false;
            }
            --remove;
            ++s->old_line;
        }
        if (type != '-') {
            if (!insert || !append_line(s, line.p, line.n)) { return false; }
            --insert;
        }
    }
    return true;
}

int unified_patch_main(void)
{
    char target[DEV_PATH], file[DEV_PATH];
    if (uos_argc() != 3 || uos_arg(1, target, sizeof(target)) <= 0 || uos_arg(2, file, sizeof(file)) <= 0) {
        uos_puts("Usage: patch TARGET UNIFIED-DIFF\n");
        return 2;
    }
    size_t length, size;
    if (!dev_read(target, original.bytes, sizeof(original.bytes), &length) || !index_text(&original, length) ||
        !dev_read(file, patch, sizeof(patch), &size) || memchr(patch, 0, size)) {
        uos_puts("patch: cannot read text inputs\n");
        return 1;
    }
    if (!size) { return 0; }
    struct patch_state state = {.p = patch, .end = patch + size};
    struct patch_line line;
    bool ok = get_line(&state, &line) && start_is(line, "--- ") && get_line(&state, &line) && start_is(line, "+++ ") &&
        state.p != state.end;
    while (ok && state.p < state.end) { ok = get_line(&state, &line) && apply_hunk(&state, line); }
    if (!ok || !copy_until(&state, original.count)) {
        uos_puts("patch: malformed diff or context mismatch\n");
        return 1;
    }
    if (uos_replace(target, changed.bytes, state.bytes) != (int64_t)state.bytes) {
        uos_puts("patch: could not publish replacement\n");
        return 1;
    }
    return 0;
}
