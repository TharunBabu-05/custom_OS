/* column and tsort (task 666). */
#include "tabulate.h"
#include <stdio.h>
#include <string.h>

static char output[1024], errors[256];
static size_t used, error_used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}
static bool diagnose(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(errors) - 1 - error_used) { return false; }
    memcpy(errors + error_used, data, bytes);
    error_used += bytes;
    errors[error_used] = 0;
    return true;
}

static unsigned failed, total;
static void expect(const char *name, bool ok, const char *want)
{
    ++total;
    if (!ok || strcmp(output, want)) {
        printf("FAIL %s: [%s]\n", name, output);
        ++failed;
    }
    used = 0;
    output[0] = 0;
}

static struct tb_table table;
static struct tb_graph graph;
static void lines(const char *const *text, unsigned count)
{
    table.used = 0;
    table.lines = 0;
    for (unsigned i = 0; i < count; ++i) { tb_add_line(&table, text[i], strlen(text[i])); }
}
static int tsort(const char *const *pairs, unsigned count)
{
    tb_graph_init(&graph);
    for (unsigned i = 0; i + 1 < count; i += 2) {
        tb_graph_pair(&graph, pairs[i], strlen(pairs[i]), pairs[i + 1], strlen(pairs[i + 1]));
    }
    error_used = 0;
    errors[0] = 0;
    return tb_tsort(&graph, collect, diagnose, NULL);
}

int main(void)
{
    static const char *const t1[] = {"a bb ccc", "dddd e f"};
    lines(t1, 2);
    expect("column -t", tb_table(&table, NULL, NULL, collect, NULL), "a     bb  ccc\ndddd  e   f\n");
    static const char *const t2[] = {"x,yy", "zzz,w"};
    lines(t2, 2);
    expect("column -t -s , -o |", tb_table(&table, ",", "|", collect, NULL), "x  |yy\nzzz|w\n");
    static const char *const t3[] = {"one   two", "", "three"};
    lines(t3, 3);
    expect("column -t blank runs", tb_table(&table, NULL, NULL, collect, NULL), "one    two\n\nthree\n");
    static const char *const f[] = {"a", "bb", "ccc", "dddd", "e"};
    lines(f, 5);
    expect("column fill", tb_fill(&table, 20, false, collect, NULL), "a\tdddd\nbb\te\nccc\n");
    expect("column -x", tb_fill(&table, 20, true, collect, NULL), "a\tbb\nccc\tdddd\ne\n");
    expect("column narrow", tb_fill(&table, 4, false, collect, NULL), "a\nbb\nccc\ndddd\ne\n");

    static const char *const p1[] = {"a", "b", "b", "c", "a", "d"};
    ++total;
    if (tsort(p1, 6) || strcmp(output, "a\nb\nc\nd\n")) { printf("FAIL tsort: [%s]\n", output), ++failed; }
    used = 0;
    static const char *const p2[] = {"a", "b", "b", "a", "c", "c"};
    ++total;
    if (tsort(p2, 6) != 1 || strcmp(output, "c\na\nb\n") ||
        strcmp(errors, "tsort: input contains a loop:\ntsort: a\ntsort: b\n")) {
        printf("FAIL tsort loop: [%s] [%s]\n", output, errors);
        ++failed;
    }
    used = 0;
    /* A loop is broken at one of its own nodes: c, which only follows a, must not come first. */
    static const char *const p4[] = {"a", "b", "b", "a", "a", "c"};
    ++total;
    if (tsort(p4, 6) != 1 || strcmp(output, "a\nb\nc\n") ||
        strcmp(errors, "tsort: input contains a loop:\ntsort: a\ntsort: b\n")) {
        printf("FAIL tsort loop exit: [%s] [%s]\n", output, errors);
        ++failed;
    }
    used = 0;
    /* A longer loop is reported in edge order. */
    static const char *const p5[] = {"x", "a", "a", "b", "b", "c", "c", "a"};
    ++total;
    if (tsort(p5, 8) != 1 || strcmp(output, "x\na\nb\nc\n") ||
        strcmp(errors, "tsort: input contains a loop:\ntsort: a\ntsort: b\ntsort: c\n")) {
        printf("FAIL tsort three-loop: [%s] [%s]\n", output, errors);
        ++failed;
    }
    used = 0;
    /* Every edge of a larger graph is respected. */
    static const char *const p3[] = {"shirt", "tie",  "tie",  "jacket", "socks", "shoes", "pants",       "shoes",
                                     "pants", "belt", "belt", "jacket", "shirt", "belt",  "undershorts", "pants"};
    ++total;
    bool ordered = !tsort(p3, 16);
    for (unsigned i = 0; ordered && i < 16; i += 2) {
        const char *a = strstr(output, p3[i]), *b = strstr(output, p3[i + 1]);
        ordered = a && b && a < b;
    }
    if (!ordered) { printf("FAIL tsort order: [%s]\n", output), ++failed; }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u column and tsort cases.\n", total);
    return 0;
}
