/* sed engine cases (task 622). Each case is a script, options (E for -E,
 * n for -n), the input and the expected output as GNU sed gives it, or
 * COMPILE when the script must be refused and RUN when running must fail. */
#include "sed_engine.h"
#include <stdio.h>
#include <string.h>

struct scase {
    const char *options, *script, *input, *expect;
};

static const struct scase cases[] = {
    /* Substitution. */
    {"", "s/a/b/", "aaa\n", "baa\n"},
    {"", "s/a/b/g", "aaa\n", "bbb\n"},
    {"", "s/a/b/2", "aaa\n", "aba\n"},
    {"", "s/a/b/2g", "aaaa\n", "abbb\n"},
    {"", "s/x*/-/g", "abc\n", "-a-b-c-\n"},
    {"", "s/a*/x/g", "baaac\n", "xbxcx\n"},
    {"", "s/\\(.*\\)-\\(.*\\)/\\2-\\1/", "left-right\n", "right-left\n"},
    {"E", "s/([a-z]+) ([a-z]+)/\\2 \\1/", "hello world\n", "world hello\n"},
    {"", "s/o/[&]/g", "foo\n", "f[o][o]\n"},
    {"", "s/o/\\&/", "foo\n", "f&o\n"},
    {"", "s|/|:|g", "/usr/bin\n", ":usr:bin\n"},
    {"", "s/a/\\n/", "bab\n", "b\nb\n"},
    {"n", "s/b/B/p", "abc\nxyz\n", "aBc\n"},
    {"E", "s/(ab)+/<&>/", "xababy\n", "x<abab>y\n"},
    {"", "s/a/b/I", "cAt\n", "cbt\n"},
    {"", "/a/s//X/g", "banana\n", "bXnXnX\n"},
    {"", "s/\\//|/g", "a/b\n", "a|b\n"},
    {"", "s/[/]/|/", "a/b\n", "a|b\n"},
    {"", "s/.*/[&]/", "\n", "[]\n"},
    {"", "s/^/> /", "a\nb\n", "> a\n> b\n"},
    {"", "s/$/!/", "a\n", "a!\n"},
    {"", "s/b*$//", "abbb\n", "a\n"},
    {"", "s/x/y/;#comment\ns/a/b/", "xa\n", "yb\n"},
    /* Addresses and ranges. */
    {"n", "2p", "1\n2\n3\n", "2\n"},
    {"n", "$p", "1\n2\n3\n", "3\n"},
    {"", "2d", "1\n2\n3\n", "1\n3\n"},
    {"", "2,3d", "1\n2\n3\n4\n", "1\n4\n"},
    {"", "/b/,/d/d", "a\nb\nc\nd\ne\n", "a\ne\n"},
    {"", "2!d", "1\n2\n3\n", "2\n"},
    {"", "/x/!s/^/> /", "a\nx\n", "> a\nx\n"},
    {"", "3,1d", "1\n2\n3\n4\n", "1\n2\n4\n"},
    {"", "/2/,$d", "1\n2\n3\n", "1\n"},
    {"", "1d;2d", "1\n2\n3\n", "3\n"},
    {"", "\\,x,d", "a\nx\n", "a\n"},
    {"n", "/b/=", "a\nb\nc\nb\n", "2\n4\n"},
    {"", "/a/,/a/d", "a\nb\na\nc\n", "c\n"},
    /* Other commands. */
    {"", "2q", "1\n2\n3\n", "1\n2\n"},
    {"n", "=", "a\nb\n", "1\n2\n"},
    {"", "1i\\\nheader", "x\n", "header\nx\n"},
    {"", "1i header", "x\n", "header\nx\n"},
    {"", "$a footer", "x\ny\n", "x\ny\nfooter\n"},
    {"", "a\\\none\\\ntwo", "x\n", "x\none\ntwo\n"},
    {"", "2c changed", "1\n2\n3\n", "1\nchanged\n3\n"},
    {"", "2,3c gone", "1\n2\n3\n4\n", "1\ngone\n4\n"},
    {"", "y/abc/xyz/", "aabbcc\n", "xxyyzz\n"},
    {"", "y/a\\/b/x\\ny/", "a/b\n", "x\ny\n"},
    {"", "n;d", "1\n2\n3\n4\n5\n", "1\n3\n5\n"},
    {"", "N;s/\\n/ /", "1\n2\n3\n4\n", "1 2\n3 4\n"},
    {"", "N;s/\\n/ /", "1\n2\n3\n", "1 2\n3\n"},
    {"", ":a;N;$!ba;s/\\n/,/g", "a\nb\nc\n", "a,b,c\n"},
    {"n", "1!G;h;$p", "1\n2\n3\n", "3\n2\n1\n"},
    {"", "$!N;P;D", "1\n2\n3\n", "1\n2\n3\n"},
    {"n", "h;s/a/b/;p;g;p", "a\n", "b\na\n"},
    {"", "s/a/b/;ta;s/$/ no/;b;:a;s/$/ yes/", "a\nc\n", "b yes\nc no\n"},
    {"", "/start/,/end/{s/^/# /}", "x\nstart\ny\nend\nz\n", "x\n# start\n# y\n# end\nz\n"},
    {"", "1{h;d};G", "a\nb\n", "b\na\n"},
    {"", "D", "a\nb\n", ""},
    {"", "x;G", "a\nb\n", "\na\na\nb\n"},
    {"", "p", "a\n", "a\na\n"},
    {"n", "P", "a\n", "a\n"},
    /* Errors. */
    {"", "k", "", "COMPILE"},
    {"", "s/a/b", "", "COMPILE"},
    {"", "b nowhere", "", "COMPILE"},
    {"", "{p", "", "COMPILE"},
    {"", "}", "", "COMPILE"},
    {"", "y/ab/c/", "", "COMPILE"},
    {"", "s/\\(/x/", "", "COMPILE"},
    {"", "pq", "", "COMPILE"},
    {"", "0,/x/d", "", "COMPILE"},
    {"", "s/a/b/w out", "", "COMPILE"},
    {"", "s//x/", "abc\n", "RUN"},
};

struct buffer {
    const char *in;
    char out[65536];
    size_t used;
};

static int read_line(void *context, char *line, size_t *bytes)
{
    struct buffer *b = context;
    if (!*b->in) { return 0; }
    const char *end = strchr(b->in, '\n');
    size_t n = end ? (size_t)(end - b->in) : strlen(b->in);
    memcpy(line, b->in, n);
    *bytes = n;
    b->in += n + (end != NULL);
    return 1;
}

static bool write_out(void *context, const char *data, size_t bytes)
{
    struct buffer *b = context;
    if (bytes > sizeof(b->out) - 1 - b->used) { return false; }
    memcpy(b->out + b->used, data, bytes);
    b->used += bytes;
    b->out[b->used] = 0;
    return true;
}

static struct sed editor;
static struct buffer buffer;

int main(void)
{
    unsigned failed = 0, total = sizeof(cases) / sizeof(cases[0]);
    for (unsigned i = 0; i < total; ++i) {
        const struct scase *c = &cases[i];
        int flags = (strchr(c->options, 'E') ? SED_EXTENDED : 0) | (strchr(c->options, 'n') ? SED_QUIET : 0);
        buffer.in = c->input;
        buffer.used = 0;
        buffer.out[0] = 0;
        const char *got;
        if (!sed_compile(&editor, c->script, flags)) {
            got = "COMPILE";
        } else {
            got = sed_run(&editor, read_line, write_out, &buffer) ? "RUN" : buffer.out;
        }
        if (strcmp(got, c->expect)) {
            printf(
                "FAIL %u: sed %s '%s': expected [%s], got [%s] %s\n", i + 1, c->options, c->script, c->expect, got,
                editor.error);
            ++failed;
        }
        sed_free(&editor);
    }
    if (failed) {
        printf("%u of %u sed cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u sed cases (substitution, addresses and ranges, hold space, branches, text, errors).\n", total);
    return 0;
}
