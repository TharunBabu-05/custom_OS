/* paste, join, comm, fold, expand, rev and nl (task 625) against the output
 * of GNU coreutils. */
#include "textcols.h"
#include <stdio.h>
#include <string.h>

static char output[4096];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

struct sources {
    const char *text[TC_SOURCES];
};
static int read_source(void *context, unsigned source, char *line, size_t *bytes)
{
    struct sources *s = context;
    const char *at = s->text[source];
    if (!at || !*at) { return 0; }
    const char *end = strchr(at, '\n');
    size_t n = end ? (size_t)(end - at) : strlen(at);
    memcpy(line, at, n);
    *bytes = n;
    s->text[source] = at + n + (end != NULL);
    return 1;
}

static unsigned failed, total;
static void check(const char *name, const char *expect, int status)
{
    ++total;
    if (status || strcmp(output, expect)) {
        printf("FAIL %s: expected [%s], got [%s] status %d\n", name, expect, output, status);
        ++failed;
    }
    used = 0;
    output[0] = 0;
}

static int paste(const char *delimiters, bool serial, const char *a, const char *b, const char *c)
{
    struct sources s = {{a, b, c}};
    struct tc_io io = {read_source, collect, &s};
    return tc_paste(&io, c ? 3 : 2, delimiters, serial);
}
static int join(unsigned f1, unsigned f2, char separator, unsigned unpaired, const char *a, const char *b)
{
    struct sources s = {{a, b}};
    struct tc_io io = {read_source, collect, &s};
    return tc_join(&io, f1, f2, separator, unpaired);
}
static int comm(unsigned suppress, const char *a, const char *b)
{
    struct sources s = {{a, b}};
    struct tc_io io = {read_source, collect, &s};
    return tc_comm(&io, suppress);
}
static int fold(const char *line, unsigned width, bool spaces)
{ return !tc_fold(line, strlen(line), width, spaces, collect, NULL); }
static int expand(const char *line, const unsigned *stops, unsigned count)
{ return !tc_expand(line, strlen(line), stops, count, collect, NULL); }
static int rev(const char *line) { return !tc_rev(line, strlen(line), collect, NULL); }
static int nl(struct tc_nl settings, const char *const *lines, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        if (!tc_nl_line(&settings, lines[i], strlen(lines[i]), collect, NULL)) { return 1; }
    }
    return 0;
}

int main(void)
{
    check("paste", "1\ta\n2\tb\n3\t\n", paste("\\t", false, "1\n2\n3\n", "a\nb\n", NULL));
    check("paste -d ,", "1,a\n2,b\n3,\n", paste(",", false, "1\n2\n3\n", "a\nb\n", NULL));
    check("paste -s", "1,2,3\na,b\n", paste(",", true, "1\n2\n3\n", "a\nb\n", NULL));
    check("paste cycle", "x,y;z\n", paste(",;", false, "x\n", "y\n", "z\n"));
    check("paste \\0", "1a\n2b\n3\n", paste("\\0", false, "1\n2\n3\n", "a\nb\n", NULL));

    const char *fruit = "1 apple\n2 banana\n3 cherry\n", *colour = "1 red\n3 dark\n4 green\n";
    check("join", "1 apple red\n3 cherry dark\n", join(1, 1, 0, 0, fruit, colour));
    check("join -a 1", "1 apple red\n2 banana\n3 cherry dark\n", join(1, 1, 0, 1, fruit, colour));
    check("join -a 2", "1 apple red\n3 cherry dark\n4 green\n", join(1, 1, 0, 2, fruit, colour));
    check("join -t , -2 2", "a,1,x\nb,2,y\n", join(1, 2, ',', 0, "a,1\nb,2\n", "x,a\ny,b\n"));
    check("join many", "k 1 x\nk 1 y\nk 2 x\nk 2 y\n", join(1, 1, 0, 0, "k 1\nk 2\n", "k x\nk y\n"));
    check("join blanks", "a b c\n", join(1, 1, 0, 0, "  a   b\n", "a\tc\n"));

    const char *left = "a\nb\nd\n", *right = "b\nc\nd\n";
    check("comm", "a\n\t\tb\n\tc\n\t\td\n", comm(0, left, right));
    check("comm -12", "b\nd\n", comm(3, left, right));
    check("comm -3", "a\n\tc\n", comm(4, left, right));
    check("comm -1", "\tb\nc\n\td\n", comm(1, left, right));

    check("fold", "abcde\nfghij\n", fold("abcdefghij", 5, false));
    check("fold -s", "hello \nworld foo\n", fold("hello world foo", 11, true));
    check("fold tab", "a\tb\n", fold("a\tb", 10, false));
    check("fold empty", "\n", fold("", 5, false));
    check("fold 3", "abc\ndef\ngh\n", fold("abcdefgh", 3, false));

    static const unsigned eight[] = {8}, four[] = {4}, list[] = {2, 5}, three[] = {3}, pair[] = {2, 4};
    check("expand", "a       b\n", expand("a\tb", eight, 1));
    check("expand -t 4", "    x\n", expand("\tx", four, 1));
    check("expand -t 2,5", "a b  c\n", expand("a\tb\tc", list, 2));
    check("expand -t 3", "ab    x\n", expand("ab\t\tx", three, 1));
    check("expand past list", "abcde f\n", expand("abcde\tf", pair, 2));

    check("rev", "cba\n", rev("abc"));
    check("rev UTF-8", "oll\xc3\xa9h\n", rev("h\xc3\xa9llo"));
    check("rev empty", "\n", rev(""));

    static const char *const text[] = {"a", "", "b"};
    check("nl", "     1\ta\n       \n     2\tb\n", nl((struct tc_nl){'t', "rn", 6, "\t", 1, 1}, text, 3));
    check("nl -b a", "     1\ta\n     2\t\n     3\tb\n", nl((struct tc_nl){'a', "rn", 6, "\t", 1, 1}, text, 3));
    check("nl -n ln", "1  :a\n", nl((struct tc_nl){'t', "ln", 3, ":", 1, 1}, text, 1));
    check("nl -n rz", "001\ta\n", nl((struct tc_nl){'t', "rz", 3, "\t", 1, 1}, text, 1));
    check("nl -v -i", "    10\ta\n       \n    15\tb\n", nl((struct tc_nl){'t', "rn", 6, "\t", 10, 5}, text, 3));
    check("nl -b n", "       a\n", nl((struct tc_nl){'n', "rn", 6, "\t", 1, 1}, text, 1));

    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u paste, join, comm, fold, expand, rev and nl cases.\n", total);
    return 0;
}
