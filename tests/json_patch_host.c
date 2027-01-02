/* JSON Pointer, Patch and Merge Patch (task 675): the examples of RFC 6901
 * section 5, RFC 6902 appendix A and RFC 7386 appendix A. */
#include "json_patch.h"
#include <stdio.h>
#include <string.h>

static struct jp_doc doc;
static unsigned failed, total;

static int parse(const char *text) { return jp_parse(&doc, text, strlen(text)); }

static void patch(const char *name, const char *target, const char *operations, const char *want)
{
    jp_init(&doc);
    int root = parse(target), ops = parse(operations);
    bool ok = root >= 0 && ops >= 0 && jp_patch(&doc, &root, ops);
    bool pass = want ? ok && jp_equal(&doc, root, parse(want)) : !ok;
    ++total;
    if (!pass) {
        printf("FAIL %s: %s\n", name, doc.error);
        ++failed;
    }
}

static void merge(const char *target, const char *change, const char *want)
{
    jp_init(&doc);
    int root = parse(target), p = parse(change), result = jp_merge(&doc, root, p);
    ++total;
    if (result < 0 || !jp_equal(&doc, result, parse(want))) {
        printf("FAIL merge %s + %s\n", target, change);
        ++failed;
    }
}

static char output[256];
static size_t used;
static bool collect(void *context, const void *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

int main(void)
{
    /* RFC 6901 section 5. */
    jp_init(&doc);
    int root = parse(
        "{\"foo\":[\"bar\",\"baz\"],\"\":0,\"a/b\":1,\"c%d\":2,\"e^f\":3,\"g|h\":4,\"i\\\\j\":5,"
        "\"k\\\"l\":6,\" \":7,\"m~n\":8}");
    static const struct {
        const char *pointer, *value;
    } pointers[] = {
        {"", NULL},
        {"/foo", "[\"bar\",\"baz\"]"},
        {"/foo/0", "\"bar\""},
        {"/", "0"},
        {"/a~1b", "1"},
        {"/c%d", "2"},
        {"/e^f", "3"},
        {"/g|h", "4"},
        {"/i\\j", "5"},
        {"/k\"l", "6"},
        {"/ ", "7"},
        {"/m~0n", "8"}};
    for (size_t i = 0; i < sizeof(pointers) / sizeof(*pointers); ++i) {
        int node = jp_resolve(&doc, root, pointers[i].pointer, strlen(pointers[i].pointer));
        ++total;
        if (node < 0 || (pointers[i].value && !jp_equal(&doc, node, parse(pointers[i].value))) ||
            (!pointers[i].value && node != root)) {
            printf("FAIL pointer %s\n", pointers[i].pointer);
            ++failed;
        }
    }
    ++total;
    if (jp_resolve(&doc, root, "/foo/2", 6) >= 0 || jp_resolve(&doc, root, "/foo/01", 7) >= 0 ||
        jp_resolve(&doc, root, "/m~2n", 5) >= 0 || jp_resolve(&doc, root, "foo", 3) >= 0) {
        printf("FAIL bad pointers resolved\n");
        ++failed;
    }
    /* RFC 6902 appendix A. */
    patch(
        "A.1", "{\"foo\":\"bar\"}", "[{\"op\":\"add\",\"path\":\"/baz\",\"value\":\"qux\"}]",
        "{\"baz\":\"qux\",\"foo\":\"bar\"}");
    patch(
        "A.2", "{\"foo\":[\"bar\",\"baz\"]}", "[{\"op\":\"add\",\"path\":\"/foo/1\",\"value\":\"qux\"}]",
        "{\"foo\":[\"bar\",\"qux\",\"baz\"]}");
    patch("A.3", "{\"baz\":\"qux\",\"foo\":\"bar\"}", "[{\"op\":\"remove\",\"path\":\"/baz\"}]", "{\"foo\":\"bar\"}");
    patch(
        "A.4", "{\"foo\":[\"bar\",\"qux\",\"baz\"]}", "[{\"op\":\"remove\",\"path\":\"/foo/1\"}]",
        "{\"foo\":[\"bar\",\"baz\"]}");
    patch(
        "A.5", "{\"baz\":\"qux\",\"foo\":\"bar\"}", "[{\"op\":\"replace\",\"path\":\"/baz\",\"value\":\"boo\"}]",
        "{\"baz\":\"boo\",\"foo\":\"bar\"}");
    patch(
        "A.6", "{\"foo\":{\"bar\":\"baz\",\"waldo\":\"fred\"},\"qux\":{\"corge\":\"grault\"}}",
        "[{\"op\":\"move\",\"from\":\"/foo/waldo\",\"path\":\"/qux/thud\"}]",
        "{\"foo\":{\"bar\":\"baz\"},\"qux\":{\"corge\":\"grault\",\"thud\":\"fred\"}}");
    patch(
        "A.7", "{\"foo\":[\"all\",\"grass\",\"cows\",\"eat\"]}",
        "[{\"op\":\"move\",\"from\":\"/foo/1\",\"path\":\"/foo/3\"}]",
        "{\"foo\":[\"all\",\"cows\",\"eat\",\"grass\"]}");
    patch(
        "A.8", "{\"baz\":\"qux\",\"foo\":[\"a\",2,\"c\"]}",
        "[{\"op\":\"test\",\"path\":\"/baz\",\"value\":\"qux\"},{\"op\":\"test\",\"path\":\"/foo/1\",\"value\":2}]",
        "{\"baz\":\"qux\",\"foo\":[\"a\",2,\"c\"]}");
    patch("A.9", "{\"baz\":\"qux\"}", "[{\"op\":\"test\",\"path\":\"/baz\",\"value\":\"bar\"}]", NULL);
    patch(
        "A.10", "{\"foo\":\"bar\"}", "[{\"op\":\"add\",\"path\":\"/child\",\"value\":{\"grandchild\":{}}}]",
        "{\"foo\":\"bar\",\"child\":{\"grandchild\":{}}}");
    patch(
        "A.11", "{\"foo\":\"bar\"}", "[{\"op\":\"add\",\"path\":\"/baz\",\"value\":\"qux\",\"xyz\":123}]",
        "{\"foo\":\"bar\",\"baz\":\"qux\"}");
    patch("A.12", "{\"foo\":\"bar\"}", "[{\"op\":\"add\",\"path\":\"/baz/bat\",\"value\":\"qux\"}]", NULL);
    patch("A.14", "{\"/\":9,\"~1\":10}", "[{\"op\":\"test\",\"path\":\"/~01\",\"value\":10}]", "{\"/\":9,\"~1\":10}");
    patch("A.15", "{\"/\":9,\"~1\":10}", "[{\"op\":\"test\",\"path\":\"/~01\",\"value\":\"10\"}]", NULL);
    patch(
        "A.16", "{\"foo\":[\"bar\"]}", "[{\"op\":\"add\",\"path\":\"/foo/-\",\"value\":[\"abc\",\"def\"]}]",
        "{\"foo\":[\"bar\",[\"abc\",\"def\"]]}");
    patch(
        "copy", "{\"a\":{\"b\":1}}", "[{\"op\":\"copy\",\"from\":\"/a\",\"path\":\"/c\"}]",
        "{\"a\":{\"b\":1},\"c\":{\"b\":1}}");
    patch("atomic", "{\"a\":1}", "[{\"op\":\"remove\",\"path\":\"/a\"},{\"op\":\"remove\",\"path\":\"/a\"}]", NULL);
    patch("move into child", "{\"a\":{\"b\":1}}", "[{\"op\":\"move\",\"from\":\"/a\",\"path\":\"/a/b/c\"}]", NULL);
    /* RFC 7386 appendix A. */
    merge("{\"a\":\"b\"}", "{\"a\":\"c\"}", "{\"a\":\"c\"}");
    merge("{\"a\":\"b\"}", "{\"b\":\"c\"}", "{\"a\":\"b\",\"b\":\"c\"}");
    merge("{\"a\":\"b\"}", "{\"a\":null}", "{}");
    merge("{\"a\":\"b\",\"b\":\"c\"}", "{\"a\":null}", "{\"b\":\"c\"}");
    merge("{\"a\":[\"b\"]}", "{\"a\":\"c\"}", "{\"a\":\"c\"}");
    merge("{\"a\":\"c\"}", "{\"a\":[\"b\"]}", "{\"a\":[\"b\"]}");
    merge("{\"a\":{\"b\":\"c\"}}", "{\"a\":{\"b\":\"d\",\"c\":null}}", "{\"a\":{\"b\":\"d\"}}");
    merge("{\"a\":[{\"b\":\"c\"}]}", "{\"a\":[1]}", "{\"a\":[1]}");
    merge("[\"a\",\"b\"]", "[\"c\",\"d\"]", "[\"c\",\"d\"]");
    merge("{\"a\":\"b\"}", "[\"c\"]", "[\"c\"]");
    merge("{\"a\":\"foo\"}", "null", "null");
    merge("{\"a\":\"foo\"}", "\"bar\"", "\"bar\"");
    merge("{\"e\":null}", "{\"a\":1}", "{\"e\":null,\"a\":1}");
    merge("[1,2]", "{\"a\":\"b\",\"c\":null}", "{\"a\":\"b\"}");
    merge("{}", "{\"a\":{\"bb\":{\"ccc\":null}}}", "{\"a\":{\"bb\":{}}}");
    /* Compact output keeps member order; json_quote writes control bytes as \\u escapes. */
    jp_init(&doc);
    root = parse("{ \"b\" : [1, true, null], \"a\\\"\" : \"x\\ny\" }");
    ++total;
    if (!jp_write_json(&doc, root, collect, NULL) || strcmp(output, "{\"b\":[1,true,null],\"a\\\"\":\"x\\u000ay\"}")) {
        printf("FAIL output: %s\n", output);
        ++failed;
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u JSON Pointer, Patch and Merge Patch cases from RFC 6901, 6902 and 7386.\n", total);
    return 0;
}
