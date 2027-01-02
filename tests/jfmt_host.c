/* jfmt (task 692) against Python 3.12's json module. Numbers and documents
 * come from scripts/jfmt-vectors.py; the error positions below are
 * json.loads's JSONDecodeError fields (msg, lineno, colno, pos), computed
 * with CPython 3.12.10 and embedded here. */
#include "json_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char output[1 << 16];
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

static struct jf_node nodes[1 << 14];
static char text[1 << 16];
static struct jf_doc doc;
static unsigned failed, total;

static void fail(const char *what, const char *input, const char *expect, const char *got)
{
    ++failed;
    if (failed <= 20) {
        printf("FAIL %s: [%.200s]\n  expected [%.300s]\n  got      [%.300s]\n", what, input, expect, got);
    }
}

static struct jf_style style_of(const char *style)
{
    struct jf_style s = {.indent = 4, .ascii = true};
    if (*style == 'c') {
        s.indent = -1;
        ++style;
    } else if (*style == 't') {
        s.tab = true;
        ++style;
    } else {
        s.indent = (int)strtol(style, (char **)&style, 10);
    }
    for (; *style; ++style) {
        if (*style == 's') { s.sort_keys = true; }
        if (*style == 'u') { s.ascii = false; }
    }
    return s;
}

/* Formats input with style; the result is in output, or an error. */
static enum jf_status format(const char *input, size_t bytes, const char *style)
{
    jf_init(&doc, nodes, sizeof(nodes) / sizeof(nodes[0]), text, sizeof(text));
    used = 0;
    output[0] = 0;
    enum jf_status status = jf_parse(&doc, input, bytes);
    if (status == JF_OK) {
        struct jf_style s = style_of(style);
        if (!jf_write(&doc, &s, collect, NULL)) { return JF_FULL; }
    }
    return status;
}

static void check_format(const char *input, const char *style, const char *expect)
{
    ++total;
    enum jf_status status = format(input, strlen(input), style);
    if (status != JF_OK) {
        char message[160];
        snprintf(
            message, sizeof(message), "status %d: %s at %lu:%lu", status, doc.error.message ? doc.error.message : "?",
            doc.error.line, doc.error.column);
        fail(style, input, expect, message);
    } else if (strcmp(output, expect)) {
        fail(style, input, expect, output);
    }
}

struct error_case {
    const char *input, *message;
    unsigned long line, column, offset;
};
/* json.loads(input) raises JSONDecodeError(message) at line, column and pos. */
static const struct error_case errors[] = {
    {"", "Expecting value", 1, 1, 0},
    {"  ", "Expecting value", 1, 3, 2},
    {"[1,]", "Expecting value", 1, 4, 3},
    {"{\"a\":1,}", "Expecting property name enclosed in double quotes", 1, 8, 7},
    {"[1", "Expecting ',' delimiter", 1, 3, 2},
    {"\"\\u004\"", "Invalid \\uXXXX escape", 1, 3, 2},
    {"\"\\u12G4\"", "Invalid \\uXXXX escape", 1, 3, 2},
    {"\"abc", "Unterminated string starting at", 1, 1, 0},
    {"\"\\x\"", "Invalid \\escape", 1, 2, 1},
    {"01", "Extra data", 1, 2, 1},
    {"-", "Expecting value", 1, 1, 0},
    {"1.", "Extra data", 1, 2, 1},
    {"[1 2]", "Expecting ',' delimiter", 1, 4, 3},
    {"{\"a\" 1}", "Expecting ':' delimiter", 1, 6, 5},
    {"\xef\xbb\xbf{}", "Unexpected UTF-8 BOM (decode using utf-8-sig)", 1, 1, 0},
    {"nul", "Expecting value", 1, 1, 0},
    {"truex", "Extra data", 1, 5, 4},
    {"\"a\nb\"", "Invalid control character at", 1, 3, 2},
    {"[\"\\ud83d\\ude0\"]", "Invalid \\uXXXX escape", 1, 10, 9},
    {"{\n  \"a\": [1, 2,\n        3\n  ]\n  \"b\": 2\n}", "Expecting ',' delimiter", 5, 3, 32},
    {"[\n\"caf\xc3\xa9\", \xe2\x82\xac]", "Expecting value", 2, 9, 10},
    {"{\"\xf0\x9f\x98\x80\": tru}", "Expecting value", 1, 7, 6},
    {"1e5x", "Extra data", 1, 4, 3},
    {"1e+", "Extra data", 1, 2, 1},
    {"[1e]", "Expecting ',' delimiter", 1, 3, 2},
    {"-01", "Extra data", 1, 3, 2},
    {"[-]", "Expecting value", 1, 2, 1},
    {"{\"a\":}", "Expecting value", 1, 6, 5},
    {"{,}", "Expecting property name enclosed in double quotes", 1, 2, 1},
    {"{'a': 1}", "Expecting property name enclosed in double quotes", 1, 2, 1},
    {"[1,,2]", "Expecting value", 1, 4, 3},
    {"{\"a\":1 \"b\":2}", "Expecting ',' delimiter", 1, 8, 7},
    {"\"\\", "Unterminated string starting at", 1, 1, 0},
    {"\"\\u0041", "Invalid \\uXXXX escape", 1, 3, 2},
    {"\"tab\there\"", "Invalid control character at", 1, 5, 4},
    {"[\"a\"]]", "Extra data", 1, 6, 5},
    {"{} {}", "Extra data", 1, 4, 3},
    {"[\r\n1,\r\n\r\nx]", "Expecting value", 4, 1, 9},
    {"{\"a\":[}", "Expecting value", 1, 7, 6},
    {"[\"\\ud800\\u12\"]", "Invalid \\uXXXX escape", 1, 10, 9},
    {"]", "Expecting value", 1, 1, 0},
    {"0x10", "Extra data", 1, 2, 1},
    {".5", "Expecting value", 1, 1, 0},
};

static void check_errors(void)
{
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        const struct error_case *e = &errors[i];
        ++total;
        enum jf_status status = format(e->input, strlen(e->input), "4");
        char expect[160], got[160];
        snprintf(
            expect, sizeof(expect), "%s: line %lu column %lu (char %lu)", e->message, e->line, e->column, e->offset);
        snprintf(
            got, sizeof(got), "%s: line %lu column %lu (char %lu)", doc.error.message ? doc.error.message : "(none)",
            doc.error.line, doc.error.column, (unsigned long)doc.error.offset);
        if (status != JF_INVALID || strcmp(expect, got)) { fail("error", e->input, expect, got); }
    }
}

static int hex_value(char c) { return c <= '9' ? c - '0' : c - 'a' + 10; }
static size_t unhex(const char *hex, size_t digits, char *out)
{
    for (size_t i = 0; i + 1 < digits; i += 2) { out[i / 2] = (char)(hex_value(hex[i]) << 4 | hex_value(hex[i + 1])); }
    out[digits / 2] = 0;
    return digits / 2;
}

/* Reads the generated numbers and documents. */
static unsigned check_vectors(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        printf("FAIL cannot open %s\n", path);
        ++failed;
        return 0;
    }
    static char line[1 << 17], a[1 << 15], b[1 << 15], c[1 << 15];
    unsigned count = 0;
    while (fgets(line, sizeof(line), file)) {
        char *fields[4] = {line};
        size_t lengths[4];
        unsigned n = 1;
        for (char *p = line; *p && n < 4; ++p) {
            if (*p == ' ') {
                *p = 0;
                fields[n++] = p + 1;
            }
        }
        for (unsigned i = 0; i < n; ++i) { lengths[i] = strcspn(fields[i], " \n"); }
        ++count;
        if (line[0] == 'F' && n == 3) {
            size_t bytes = unhex(fields[1], lengths[1], a);
            unhex(fields[2], lengths[2], b);
            char got[JF_FLOAT_BYTES + 1];
            size_t length = jf_float(a, bytes, got);
            got[length] = 0;
            ++total;
            if (strcmp(got, b)) { fail("float", a, b, got); }
        } else if (line[0] == 'D' && n == 4) {
            unhex(fields[1], lengths[1], c);
            unhex(fields[2], lengths[2], a);
            unhex(fields[3], lengths[3], b);
            check_format(a, c, b);
        } else {
            printf("FAIL malformed vector line %u\n", count);
            ++failed;
        }
    }
    fclose(file);
    return count;
}

/* Cases Python cannot give: it refuses to encode lone surrogates as UTF-8,
 * and it has no node or depth budget. */
static void check_limits(void)
{
    check_format("[\"\\ud800x\", \"\\udc00\"]", "cu", "[\"\\ud800x\",\"\\udc00\"]\n");
    check_format("[\"\\ud800x\", \"\\udc00\"]", "c", "[\"\\ud800x\",\"\\udc00\"]\n");
    check_format("\"\\u00e9\\u0000\\u007f\"", "cu", "\"\xc3\xa9\\u0000\x7f\"\n");
    /* Invalid UTF-8 is refused before parsing, as Python's decoder does. */
    static const struct error_case utf8[] = {
        {"[\"ok\", \"\xff\"]", "Invalid UTF-8", 1, 9, 8},
        {"\"\xed\xa0\x80\"", "Invalid UTF-8", 1, 2, 1},
        {"\"\xc0\xaf\"", "Invalid UTF-8", 1, 2, 1},
        {"\"\xe2\x82\"", "Invalid UTF-8", 1, 2, 1},
        {"[1,\n\"\xc3\xa9\xf4\x90\x80\x80\"]", "Invalid UTF-8", 2, 3, 6},
        /* Python accepts NaN and Infinity; strict RFC 8259 does not. */
        {"NaN", "Expecting value", 1, 1, 0},
        {"[-Infinity]", "Expecting value", 1, 2, 1},
    };
    for (size_t i = 0; i < sizeof(utf8) / sizeof(utf8[0]); ++i) {
        ++total;
        enum jf_status status = format(utf8[i].input, strlen(utf8[i].input), "4");
        if (status != JF_INVALID || strcmp(doc.error.message, utf8[i].message) || doc.error.line != utf8[i].line ||
            doc.error.column != utf8[i].column || doc.error.offset != utf8[i].offset) {
            char got[120];
            snprintf(
                got, sizeof(got), "%d %s %lu:%lu (%lu)", status, doc.error.message ? doc.error.message : "-",
                doc.error.line, doc.error.column, (unsigned long)doc.error.offset);
            fail("utf8", utf8[i].input, utf8[i].message, got);
        }
    }
    /* JF_DEPTH levels nest; one more is refused at its bracket. */
    static char deep[JF_DEPTH + 2 + JF_DEPTH + 1];
    memset(deep, '[', JF_DEPTH);
    memset(deep + JF_DEPTH, ']', JF_DEPTH);
    ++total;
    if (format(deep, 2 * JF_DEPTH, "c") != JF_OK || strlen(output) != 2 * JF_DEPTH + 1) {
        fail("depth", "256 levels", "ok", doc.error.message ? doc.error.message : output);
    }
    memset(deep, '[', JF_DEPTH + 1);
    memset(deep + JF_DEPTH + 1, ']', JF_DEPTH + 1);
    ++total;
    if (format(deep, 2 * JF_DEPTH + 2, "c") != JF_INVALID || doc.error.offset != JF_DEPTH) {
        fail("depth", "257 levels", "refused at 256", doc.error.message ? doc.error.message : output);
    }
    /* A full node arena is reported, not overrun. */
    static struct jf_node few[3];
    static char small[64];
    jf_init(&doc, few, 3, small, sizeof(small));
    ++total;
    if (jf_parse(&doc, "[1,2,3]", 7) != JF_FULL || jf_parse(&doc, "[1,2]", 5) != JF_OK) {
        fail("full", "[1,2,3] in 3 nodes", "JF_FULL then JF_OK", doc.error.message ? doc.error.message : "-");
    }
    /* The writer reports a failing sink. */
    ++total;
    used = sizeof(output) - 1;
    struct jf_style s = {.indent = 4};
    if (jf_write(&doc, &s, collect, NULL)) { fail("sink", "[1,2]", "false", "true"); }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        puts("usage: test-jfmt VECTORS");
        return 2;
    }
    unsigned vectors = check_vectors(argv[1]);
    check_errors();
    check_limits();
    if (failed) {
        printf("%u of %u jfmt cases failed\n", failed, total);
        return 1;
    }
    printf(
        "PASS: %u jfmt cases (%u generated by Python, %u error positions)\n", total, vectors,
        (unsigned)(sizeof(errors) / sizeof(errors[0])));
    return 0;
}
