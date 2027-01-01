/* split and csplit (task 662): pieces as GNU coreutils produces them. */
#include "filesplit.h"
#include <stdio.h>
#include <string.h>

struct memory {
    const char *in;
    char pieces[8][256];
    int current;
};
static int read_line(void *context, char *line, size_t *bytes, bool *newline)
{
    struct memory *m = context;
    if (!*m->in) { return 0; }
    const char *end = strchr(m->in, '\n');
    size_t n = end ? (size_t)(end - m->in) : strlen(m->in);
    memcpy(line, m->in, n);
    *bytes = n;
    *newline = end != NULL;
    m->in += n + (end != NULL);
    return 1;
}
static long read_bytes(void *context, char *data, size_t capacity)
{
    struct memory *m = context;
    size_t n = strlen(m->in) < capacity ? strlen(m->in) : capacity;
    memcpy(data, m->in, n);
    m->in += n;
    return (long)n;
}
static bool open_piece(void *context, unsigned index)
{
    struct memory *m = context;
    if (index >= 8) { return false; }
    m->current = (int)index;
    m->pieces[index][0] = 0;
    return true;
}
static bool write_piece(void *context, const char *data, size_t bytes)
{
    struct memory *m = context;
    size_t used = strlen(m->pieces[m->current]);
    if (used + bytes >= sizeof(m->pieces[0])) { return false; }
    memcpy(m->pieces[m->current] + used, data, bytes);
    m->pieces[m->current][used + bytes] = 0;
    return true;
}

static unsigned failed, total;
static void expect(const char *name, const struct memory *m, int status, int want_status, const char *const *want)
{
    ++total;
    bool ok = status == want_status;
    int n = 0;
    for (; want && want[n]; ++n) { ok = ok && n <= m->current && !strcmp(m->pieces[n], want[n]); }
    ok = ok && (!want || m->current == n - 1);
    if (!ok) {
        printf("FAIL %s: status %d, pieces %d\n", name, status, m->current + 1);
        ++failed;
    }
}

static int csplit(struct memory *m, const char *input, const char *const *operands, unsigned count, bool *parsed)
{
    static struct fs_patterns p;
    *m = (struct memory){.in = input, .current = -1};
    *parsed = fs_csplit_parse(&p, operands, count);
    if (!*parsed) { return -1; }
    struct fs_io io = {read_line, read_bytes, open_piece, write_piece, m};
    int status = fs_csplit(&p, &io);
    fs_csplit_free(&p);
    return status;
}

int main(void)
{
    char suffix[8];
    ++total;
    if (!fs_suffix(0, 2, false, suffix) || strcmp(suffix, "aa") || !fs_suffix(27, 2, false, suffix) ||
        strcmp(suffix, "bb") || !fs_suffix(675, 2, false, suffix) || strcmp(suffix, "zz") ||
        fs_suffix(676, 2, false, suffix) || !fs_suffix(7, 3, true, suffix) || strcmp(suffix, "007")) {
        printf("FAIL suffixes\n");
        ++failed;
    }
    struct memory m = {.in = "1\n2\n3\n4\n5\n", .current = -1};
    struct fs_io io = {read_line, read_bytes, open_piece, write_piece, &m};
    static const char *const lines[] = {"1\n2\n", "3\n4\n", "5\n", NULL};
    expect("split -l 2", &m, fs_split_lines(&io, 2), 0, lines);
    m = (struct memory){.in = "abcdefghij", .current = -1};
    static const char *const bytes[] = {"abcd", "efgh", "ij", NULL};
    expect("split -b 4", &m, fs_split_bytes(&io, 4), 0, bytes);
    m = (struct memory){.in = "x\ny", .current = -1};
    static const char *const unterminated[] = {"x\ny", NULL};
    expect("split keeps a missing final newline", &m, fs_split_lines(&io, 5), 0, unterminated);

    const char *ten = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n";
    bool parsed;
    static const char *const a1[] = {"4", "/8/"}, *const w1[] = {"1\n2\n3\n", "4\n5\n6\n7\n", "8\n9\n10\n", NULL};
    expect("csplit 4 /8/", &m, csplit(&m, ten, a1, 2, &parsed), 0, w1);
    static const char *const a2[] = {"/a/", "{1}"}, *const w2[] = {"", "a\n", "a\na\n", NULL};
    expect("csplit /a/ {1}", &m, csplit(&m, "a\na\na\n", a2, 2, &parsed), 0, w2);
    static const char *const a3[] = {"%b%", "/d/"}, *const w3[] = {"b\nc\n", "d\ne\n", NULL};
    expect("csplit %b% /d/", &m, csplit(&m, "a\nb\nc\nd\ne\n", a3, 2, &parsed), 0, w3);
    static const char *const a4[] = {"/c/+1"}, *const w4[] = {"a\nb\nc\n", "d\ne\n", NULL};
    expect("csplit /c/+1", &m, csplit(&m, "a\nb\nc\nd\ne\n", a4, 1, &parsed), 0, w4);
    static const char *const a5[] = {"3", "{1}"}, *const w5[] = {"1\n2\n", "3\n4\n5\n", "6\n7\n", NULL};
    expect("csplit 3 {1}", &m, csplit(&m, "1\n2\n3\n4\n5\n6\n7\n", a5, 2, &parsed), 0, w5);
    static const char *const a6[] = {"/zz/"};
    expect("csplit no match", &m, csplit(&m, ten, a6, 1, &parsed), 1, NULL);
    static const char *const a7[] = {"20"};
    expect("csplit out of range", &m, csplit(&m, ten, a7, 1, &parsed), 1, NULL);
    static const char *const bad[][1] = {{"{1}"}, {"/a"}, {"/a/-1"}, {"0"}, {"/\\(/"}};
    for (unsigned i = 0; i < 5; ++i) {
        ++total;
        (void)csplit(&m, ten, bad[i], 1, &parsed);
        if (parsed) {
            printf("FAIL csplit accepted %s\n", bad[i][0]);
            ++failed;
        }
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u split and csplit cases.\n", total);
    return 0;
}
