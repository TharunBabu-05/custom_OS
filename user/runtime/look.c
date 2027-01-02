/* look engine (task 669); see look.h. Self-contained. */
#include "look.h"

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static bool kept(int c, bool dictionary)
{
    return !dictionary || c == ' ' || c == '\t' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z');
}

/* < 0 when line sorts before key, 0 when it begins with key, > 0 after. */
static int compare(const char *line, size_t bytes, const char *key, bool fold, bool dictionary)
{
    size_t i = 0;
    for (const char *k = key;;) {
        while (*k && !kept((unsigned char)*k, dictionary)) { ++k; }
        while (i < bytes && !kept((unsigned char)line[i], dictionary)) { ++i; }
        if (!*k) { return 0; }
        if (i == bytes) { return -1; }
        int a = (unsigned char)line[i], b = (unsigned char)*k;
        if (fold) {
            a = lower(a);
            b = lower(b);
        }
        if (a != b) { return a < b ? -1 : 1; }
        ++i;
        ++k;
    }
}

struct reader {
    lk_read_at read;
    void *context;
    uint64_t size;
    bool failed;
};

/* The line starting at offset, without its newline; returns the offset of
 * the next line. */
static uint64_t line_at(struct reader *r, uint64_t offset, char *line, size_t *bytes)
{
    *bytes = 0;
    while (offset < r->size) {
        char chunk[256];
        long n = r->read(r->context, offset, chunk, sizeof(chunk));
        if (n <= 0) {
            r->failed = n < 0;
            return r->size;
        }
        for (long i = 0; i < n; ++i) {
            ++offset;
            if (chunk[i] == '\n') { return offset; }
            if (*bytes < LK_LINE_BYTES) { line[(*bytes)++] = chunk[i]; }
        }
    }
    return offset;
}

/* The first line start at or after position. */
static uint64_t next_start(struct reader *r, uint64_t position)
{
    if (!position) { return 0; }
    char c;
    if (r->read(r->context, position - 1, &c, 1) == 1 && c == '\n') { return position; }
    static char skipped[LK_LINE_BYTES];
    size_t bytes;
    return line_at(r, position, skipped, &bytes);
}

int lk_look(lk_read_at read, uint64_t size, const char *key, bool fold, bool dictionary, lk_write write, void *context)
{
    struct reader r = {read, context, size, false};
    static char line[LK_LINE_BYTES];
    size_t bytes;
    /* Lines starting before low sort before key; lines starting at or after high do not. */
    uint64_t low = 0, high = size;
    while (high - low > 512 && !r.failed) {
        uint64_t middle = low + (high - low) / 2, start = next_start(&r, middle);
        if (start >= high) {
            high = middle;
            continue;
        }
        (void)line_at(&r, start, line, &bytes);
        if (compare(line, bytes, key, fold, dictionary) < 0) {
            low = start;
        } else {
            high = middle;
        }
    }
    bool matched = false;
    for (uint64_t at = low; at < size && !r.failed;) {
        uint64_t next = line_at(&r, at, line, &bytes);
        int c = compare(line, bytes, key, fold, dictionary);
        if (c > 0) { break; }
        if (!c) {
            matched = true;
            if (!write(context, line, bytes) || !write(context, "\n", 1)) { return 2; }
        }
        at = next;
    }
    return r.failed ? 2 : matched ? 0 : 1;
}
