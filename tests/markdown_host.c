/* umd (task 672): examples from the CommonMark 0.30 specification. */
#include "markdown.h"
#include <stdio.h>
#include <string.h>

static char output[8192];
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

static const char *const cases[][2] = {
    {"# foo\n", "<h1>foo</h1>\n"},
    {"## foo ##\n", "<h2>foo</h2>\n"},
    {"#5 bolt\n", "<p>#5 bolt</p>\n"},
    {"####### foo\n", "<p>####### foo</p>\n"},
    {"  # foo\n", "<h1>foo</h1>\n"},
    {"Foo *bar*\n=========\n", "<h1>Foo <em>bar</em></h1>\n"},
    {"Foo\n---\n", "<h2>Foo</h2>\n"},
    {"***\n---\n___\n", "<hr />\n<hr />\n<hr />\n"},
    {" - - -\n", "<hr />\n"},
    {"* * *\n", "<hr />\n"},
    {"Foo\n***\nbar\n", "<p>Foo</p>\n<hr />\n<p>bar</p>\n"},
    {"aaa\n\nbbb\n", "<p>aaa</p>\n<p>bbb</p>\n"},
    {"aaa\nbbb\n", "<p>aaa\nbbb</p>\n"},
    {"    a simple\n      indented code block\n", "<pre><code>a simple\n  indented code block\n</code></pre>\n"},
    {"```\n<\n >\n```\n", "<pre><code>&lt;\n &gt;\n</code></pre>\n"},
    {"```ruby\ndef foo(x)\n  return 3\nend\n```\n",
     "<pre><code class=\"language-ruby\">def foo(x)\n  return 3\nend\n</code></pre>\n"},
    {"> # Foo\n> bar\n> baz\n", "<blockquote>\n<h1>Foo</h1>\n<p>bar\nbaz</p>\n</blockquote>\n"},
    {"> bar\nbaz\n", "<blockquote>\n<p>bar\nbaz</p>\n</blockquote>\n"},
    {"> - a\n> - b\n", "<blockquote>\n<ul>\n<li>a</li>\n<li>b</li>\n</ul>\n</blockquote>\n"},
    {"- one\n- two\n", "<ul>\n<li>one</li>\n<li>two</li>\n</ul>\n"},
    {"- a\n\n- b\n", "<ul>\n<li>\n<p>a</p>\n</li>\n<li>\n<p>b</p>\n</li>\n</ul>\n"},
    {"1. a\n2. b\n", "<ol>\n<li>a</li>\n<li>b</li>\n</ol>\n"},
    {"3. a\n4. b\n", "<ol start=\"3\">\n<li>a</li>\n<li>b</li>\n</ol>\n"},
    {"- a\n  - b\n", "<ul>\n<li>a\n<ul>\n<li>b</li>\n</ul>\n</li>\n</ul>\n"},
    {"- foo\n- bar\n+ baz\n", "<ul>\n<li>foo</li>\n<li>bar</li>\n</ul>\n<ul>\n<li>baz</li>\n</ul>\n"},
    {"- `code`\n- **b**\n", "<ul>\n<li><code>code</code></li>\n<li><strong>b</strong></li>\n</ul>\n"},
    {"`foo`\n", "<p><code>foo</code></p>\n"},
    {"`` foo ` bar ``\n", "<p><code>foo ` bar</code></p>\n"},
    {"*foo bar*\n", "<p><em>foo bar</em></p>\n"},
    {"a * foo bar*\n", "<p>a * foo bar*</p>\n"},
    {"foo*bar*\n", "<p>foo<em>bar</em></p>\n"},
    {"_foo bar_\n", "<p><em>foo bar</em></p>\n"},
    {"foo_bar_\n", "<p>foo_bar_</p>\n"},
    {"**foo bar**\n", "<p><strong>foo bar</strong></p>\n"},
    {"*foo **bar** baz*\n", "<p><em>foo <strong>bar</strong> baz</em></p>\n"},
    {"***foo***\n", "<p><em><strong>foo</strong></em></p>\n"},
    {"**foo*\n", "<p>*<em>foo</em></p>\n"},
    {"*foo**\n", "<p><em>foo</em>*</p>\n"},
    {"[link](/uri \"title\")\n", "<p><a href=\"/uri\" title=\"title\">link</a></p>\n"},
    {"[link](/uri)\n", "<p><a href=\"/uri\">link</a></p>\n"},
    {"<http://foo.bar.baz>\n", "<p><a href=\"http://foo.bar.baz\">http://foo.bar.baz</a></p>\n"},
    {"\\*not emphasized*\n", "<p>*not emphasized*</p>\n"},
    {"foo  \nbaz\n", "<p>foo<br />\nbaz</p>\n"},
    {"foo\\\nbaz\n", "<p>foo<br />\nbaz</p>\n"},
    {"a < b & c\n", "<p>a &lt; b &amp; c</p>\n"},
};

int main(void)
{
    unsigned failed = 0, total = sizeof(cases) / sizeof(cases[0]);
    for (unsigned i = 0; i < total; ++i) {
        used = 0;
        output[0] = 0;
        bool ok = md_render(cases[i][0], strlen(cases[i][0]), MD_HTML, collect, NULL);
        if (!ok || strcmp(output, cases[i][1])) {
            printf("FAIL %u [%s]\n got [%s]\n", i + 1, cases[i][0], output);
            ++failed;
        }
    }
    used = 0;
    const char *doc = "# Title\n\nSome *text* and `code`.\n\n- one\n- two\n";
    if (!md_render(doc, strlen(doc), MD_TEXT, collect, NULL) ||
        strcmp(output, "Title\n=====\n\nSome text and code.\n\n* one\n* two\n\n")) {
        printf("FAIL text rendering: [%s]\n", output);
        ++failed;
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total + 1);
        return 1;
    }
    printf("PASS: %u CommonMark examples and the terminal rendering.\n", total);
    return 0;
}
