/* uloc (task 688): labelled fixtures for every language, fed in pieces of
 * many sizes, and OurOS's own Python and PowerShell scripts against counts
 * from Python's tokenize and PowerShell's PSParser (scripts/test-uloc.ps1). */
#include "sloc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failed, total;
static void expect(bool ok, const char *name)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static struct sl_counts count(enum sl_language language, const char *text, size_t bytes, size_t piece)
{
    static struct sl_file file;
    struct sl_counts counts = {0};
    sl_begin(&file, language);
    for (size_t at = 0; at < bytes; at += piece) { sl_feed(&file, text + at, bytes - at < piece ? bytes - at : piece); }
    sl_end(&file, &counts);
    return counts;
}

/* Each line starts with its class: b blank, c comment, k code. */
static void check_fixture(const char *name, enum sl_language language, const char *const *lines, size_t n)
{
    static char text[8192];
    size_t used = 0;
    uint64_t want[3] = {0};
    for (size_t i = 0; i < n; ++i) {
        want[lines[i][0] == 'b' ? 0 : lines[i][0] == 'c' ? 1 : 2] += 1;
        used += (size_t)snprintf(text + used, sizeof(text) - used, "%s\n", lines[i] + 1);
    }
    static const size_t pieces[] = {1, 2, 3, 5, 7, 64, 512, 8192};
    bool ok = true;
    for (size_t p = 0; p < sizeof(pieces) / sizeof(pieces[0]); ++p) {
        struct sl_counts c = count(language, text, used, pieces[p]);
        if (c.files != 1 || c.blank != want[0] || c.comment != want[1] || c.code != want[2]) {
            printf(
                "  %s pieces of %zu: blank %llu comment %llu code %llu, want %llu %llu %llu\n", name, pieces[p],
                (unsigned long long)c.blank, (unsigned long long)c.comment, (unsigned long long)c.code,
                (unsigned long long)want[0], (unsigned long long)want[1], (unsigned long long)want[2]);
            ok = false;
        }
    }
    expect(ok, name);
}

#define FIXTURE(name, language, ...) \
    do { \
        static const char *const lines[] = {__VA_ARGS__}; \
        check_fixture(name, language, lines, sizeof(lines) / sizeof(lines[0])); \
    } while (0)

static void check_fixtures(void)
{
    FIXTURE(
        "C", SL_C, "k#include <stdio.h>", "b", "b   \t", "c/* block comment", "c   still comment */",
        "k int x; /* trailing */", "c// line comment", "k char *s = \"/* not a comment */\";",
        "k char c = '\"'; // a quote", "c/* one */ /* two */", "k/* before */ int y;", "c   /*", "b", "c   */",
        "k const char *t = \"a\\", "k b // still the string\";", "k#define X 1 /* comment", "c   continues */", "k}",
        "c/* don't */");
    FIXTURE(
        "assembly", SL_ASSEMBLY, "c/* header */", "k#include \"asm.h\"", "k.global _start",
        "k_start: mov x0, #1  // an immediate, then a comment", "c// comment line", "c# GAS comment", "c#",
        "k    .ascii \"#not a comment\"", "b", "k    ret /* done */");
    FIXTURE(
        "Python", SL_PYTHON, "c#!/usr/bin/env python3", "c\"\"\"Module docstring", "b", "c   spans lines.\"\"\"",
        "kimport os", "b", "kdef f(x):", "c    '''Function docstring.'''", "k    s = \"\"\"not a docstring",
        "k    # inside a string\"\"\"", "k    t = ('a'  # a comment after code", "k         '''inside brackets''')",
        "k    u = r\"\\d+#\"", "c    # comment", "k    return x + \\", "k        '''continued line'''",
        "c    r'''raw docstring'''", "k\"\"\"doc\"\"\".strip()", "k    v = \"abc\\", "k    def\"", "k    w = f'{x}#'");
    FIXTURE(
        "PowerShell", SL_POWERSHELL, "c# comment", "c<# block", "b", "c   comment #>", "k$x = 1 # trailing",
        "k$s = 'it''s # not a comment'", "k$t = \"a `\" # still a string\"", "k$h = @'", "k# in a here-string", "b",
        "k'@", "kWrite-Output a#b", "k$m = \"multi", "k# line string\"", "c<# one #> <# two #>",
        "k<# before #> Get-Item .", "k@{a=1}");
    FIXTURE(
        "shell", SL_SHELL, "c#!/bin/sh", "c# comment", "kecho hi # trailing", "kecho $# ${#x} a#b", "kcat <<EOF",
        "k# not a comment in a here-document", "b", "kEOF", "kcat <<-'END'", "k\t# indented", "k\tEND", "kx='multi",
        "k# line'", "kecho \\# escaped", "b   ", "c  # indented comment", "kcat <<< '# here-string'");
    FIXTURE(
        "Markdown", SL_MARKDOWN, "k# Title", "b", "kSome text.", "c<!-- a comment -->", "c<!-- spans", "b",
        "c   lines -->", "kText <!-- inline --> more", "k<!-- before --> text");
}

static void check_long_lines(void)
{
    static char text[16384];
    bool ok = true;
    /* Comment and quote sequences at every offset around a piece boundary. */
    for (size_t offset = SL_LINE_BYTES - 12; offset <= SL_LINE_BYTES + 4; ++offset) {
        memset(text, ' ', offset);
        size_t n = offset + (size_t)sprintf(text + offset, "/* c */\n");
        struct sl_counts c = count(SL_C, text, n, 100);
        ok &= c.comment == 1 && c.code == 0;
        memset(text, ' ', offset);
        n = offset + (size_t)sprintf(text + offset, "\"\"\"doc\"\"\"\n");
        c = count(SL_PYTHON, text, n, 512);
        ok &= c.comment == 1 && c.code == 0;
        memset(text, ' ', offset);
        n = offset + (size_t)sprintf(text + offset, "<!-- x -->\n");
        c = count(SL_MARKDOWN, text, n, 7);
        ok &= c.comment == 1 && c.code == 0;
    }
    expect(ok, "sequences across pieces");
    /* 5,000 blanks, a long comment, and a long code line without a newline. */
    memset(text, ' ', 5000);
    text[5000] = '\n';
    size_t n = 5001 + (size_t)sprintf(text + 5001, "// ");
    memset(text + n, 'c', 3000);
    n += 3000;
    text[n++] = '\n';
    memset(text + n, 'x', 4000);
    n += 4000;
    struct sl_counts c = count(SL_C, text, n, 512);
    expect(c.blank == 1 && c.comment == 1 && c.code == 1, "long lines and a final line without newline");
    c = count(SL_C, "", 0, 1);
    expect(c.files == 1 && !c.blank && !c.comment && !c.code, "empty file");
}

static void check_names(void)
{
    static const struct {
        const char *name;
        enum sl_language language;
    } cases[] = {
        {"a.c", SL_C},
        {"KERNEL.H", SL_C},
        {"boot.S", SL_ASSEMBLY},
        {"x.asm", SL_ASSEMBLY},
        {"TOOL.PY", SL_PYTHON},
        {"run.ps1", SL_POWERSHELL},
        {"m.psd1", SL_POWERSHELL},
        {"b.sh", SL_SHELL},
        {"README.md", SL_MARKDOWN},
        {"Makefile", SL_LANGUAGES},
        {".c", SL_LANGUAGES},
        {"a.cpp", SL_LANGUAGES},
        {"a.c.txt", SL_LANGUAGES}};
    bool ok = true;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (sl_language(cases[i].name) != cases[i].language) {
            printf("  %s: %s\n", cases[i].name, sl_name(sl_language(cases[i].name)));
            ok = false;
        }
    }
    expect(ok && !strcmp(sl_name(SL_POWERSHELL), "PowerShell"), "languages by extension");
}

/* Lines "PATH BLANK COMMENT CODE" from the reference tokenizers. */
static void check_vectors(const char *path)
{
    FILE *list = fopen(path, "r");
    if (!list) {
        expect(false, path);
        return;
    }
    char name[512];
    unsigned long long want[3];
    unsigned files = 0, wrong = 0;
    static char text[1 << 20];
    while (fscanf(list, "%511s %llu %llu %llu", name, &want[0], &want[1], &want[2]) == 4) {
        FILE *source = fopen(name, "rb");
        size_t bytes = source ? fread(text, 1, sizeof(text), source) : 0;
        if (source) { fclose(source); }
        struct sl_counts c = count(sl_language(name), text, bytes, 512);
        ++files;
        if (!source || c.blank != want[0] || c.comment != want[1] || c.code != want[2]) {
            printf(
                "  %s: blank %llu comment %llu code %llu, want %llu %llu %llu\n", name, (unsigned long long)c.blank,
                (unsigned long long)c.comment, (unsigned long long)c.code, want[0], want[1], want[2]);
            ++wrong;
        }
    }
    fclose(list);
    printf("%u reference files, %u differ\n", files, wrong);
    expect(files >= 50 && !wrong, "reference tokenizer counts");
}

int main(int argc, char **argv)
{
    check_fixtures();
    check_long_lines();
    check_names();
    if (argc > 1) { check_vectors(argv[1]); }
    printf("%u of %u uloc cases passed\n", total - failed, total);
    return failed != 0;
}
