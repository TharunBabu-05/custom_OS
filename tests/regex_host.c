/* POSIX regular expression conformance table (task 631).
 *
 * Flags: E extended, I icase, N newline, S nosub (compile); B notbol,
 * L noteol (execute). The expectation is NOMATCH, MATCH (for REG_NOSUB), a
 * compile error name, or the offsets of group 0 and each group in order,
 * in the notation of the AT&T regex test data: (so,eo) or (?,?) when unset.
 * Only the listed groups are compared. */
#include "regex.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

struct rcase {
    const char *flags, *pattern, *text, *expect;
};

static const struct rcase cases[] = {
    /* Literals, any character and repetition. */
    {"", "abc", "abc", "(0,3)"},
    {"", "abc", "xabcy", "(1,4)"},
    {"", "abc", "xbc", "NOMATCH"},
    {"", "", "abc", "(0,0)"},
    {"E", "", "abc", "(0,0)"},
    {"", "a.c", "abc", "(0,3)"},
    {"", "a.c", "a\nc", "(0,3)"},
    {"N", "a.c", "a\nc", "NOMATCH"},
    {"", "a*", "aaa", "(0,3)"},
    {"", "a*", "baaa", "(0,0)"},
    {"", "ba*", "baaa", "(0,4)"},
    {"", "*a", "x*a", "(1,3)"},
    {"E", "*a", "x*a", "(1,3)"},
    {"", "a\\{2\\}", "aaa", "(0,2)"},
    {"", "a\\{2,\\}", "aaaa", "(0,4)"},
    {"", "a\\{1,2\\}", "aaaa", "(0,2)"},
    {"", "a\\{0\\}b", "ab", "(1,2)"},
    {"E", "a{2}", "aaa", "(0,2)"},
    {"E", "a{2,3}", "aaaa", "(0,3)"},
    {"E", "a{,2}", "a{,2}", "(0,5)"},
    {"E", "a{3}", "aa", "NOMATCH"},
    {"E", "a+", "baaa", "(1,4)"},
    {"E", "a?b", "ab", "(0,2)"},
    {"E", "a?b", "b", "(0,1)"},
    {"", "a+", "a+", "(0,2)"},
    {"", "a\\+", "aaa", "(0,3)"},
    {"", "a\\?b", "b", "(0,1)"},
    {"", "a?", "a?", "(0,2)"},
    {"E", "a{1,}b", "aaab", "(0,4)"},
    {"E", "a{0,0}", "a", "(0,0)"},
    {"E", "a{1}{2}", "aaa", "(0,2)"},
    {"E", "a**", "aa", "(0,2)"},
    {"E", "ab{2}c", "abbc", "(0,4)"},
    {"", "a\\{3\\}", "aa aaa", "(3,6)"},
    {"E", "x{2}y{0,1}z", "xxz", "(0,3)"},
    {"", "a", "", "NOMATCH"},
    {"", ".*", "", "(0,0)"},
    {"", ".*", "abc", "(0,3)"},
    {"N", ".*", "ab\ncd", "(0,2)"},
    {"E", "a.b", "a\nb", "(0,3)"},
    {"EN", "a.b", "a\nb", "NOMATCH"},
    {"E", "colou?r", "color colour", "(0,5)"},
    /* Alternation and leftmost-longest. */
    {"E", "a|b", "b", "(0,1)"},
    {"E", "a|ab", "ab", "(0,2)"},
    {"E", "ab|a", "ab", "(0,2)"},
    {"E", "(a|ab)(c|bcd)", "abcd", "(0,4)(0,1)(1,4)"},
    {"", "a\\|b", "b", "(0,1)"},
    {"", "a|b", "a|b", "(0,3)"},
    {"E", "a||b", "b", "(0,1)"},
    {"E", "(|a)", "a", "(0,1)(0,1)"},
    {"E", "()", "a", "(0,0)(0,0)"},
    {"E", "a|b|c", "xyzc", "(3,4)"},
    {"E", "a*ab", "aaab", "(0,4)"},
    {"E", "(a|ab|abc)d", "abcd", "(0,4)(0,3)"},
    {"E", "x*|y", "y", "(0,1)"},
    {"E", "(x*|y)z", "yz", "(0,2)(0,1)"},
    {"E", "(a|ab)(bc|c)", "abc", "(0,3)(0,1)(1,3)"},
    {"E", "(ab|a)(bc|c)", "abc", "(0,3)(0,2)(2,3)"},
    {"E", "(a)|b", "b", "(0,1)(?,?)"},
    {"E", "(a)|(b)", "b", "(0,1)(?,?)(0,1)"},
    {"E", "b*$", "abb", "(1,3)"},
    /* Groups, repetition of groups and their last iteration. */
    {"E", "x(a|b)*y", "xababy", "(0,6)(4,5)"},
    {"E", "(a*)*", "b", "(0,0)(0,0)"},
    {"E", "(a*)*", "aa", "(0,2)(0,2)"},
    {"E", "(a*)+", "b", "(0,0)(0,0)"},
    {"E", "(a+|b)*", "ab", "(0,2)(1,2)"},
    {"E", "(a|b)*c", "abc", "(0,3)(1,2)"},
    {"E", "((a)|b)+", "ab", "(0,2)(1,2)(0,1)"},
    {"E", "(a|b)*", "", "(0,0)(?,?)"},
    {"E", "(a*)b", "aab", "(0,3)(0,2)"},
    {"E", "(a*)(a*)", "aa", "(0,2)(0,2)(2,2)"},
    {"E", "(a*)(ab)*b", "ab", "(0,2)(0,1)(?,?)"},
    {"E", "a(b|c)*d", "abcbd", "(0,5)(3,4)"},
    {"", "\\(ab\\)*c", "ababc", "(0,5)(2,4)"},
    {"", "\\(a\\|b\\)\\{3\\}", "abab", "(0,3)(2,3)"},
    {"E", "(a|b){2,3}", "ababa", "(0,3)(2,3)"},
    {"E", "(a|b){0}c", "abc", "(2,3)(?,?)"},
    {"E", "(ab){2}", "ababab", "(0,4)(2,4)"},
    {"E", "[0-9]+(\\.[0-9]+)?", "v1.25x", "(1,5)(2,5)"},
    {"E", "a(b)?c", "ac", "(0,2)(?,?)"},
    {"E", "a(b)?c", "abc", "(0,3)(1,2)"},
    {"E", "(((a)))", "a", "(0,1)(0,1)(0,1)(0,1)"},
    {"E", "(a|b|c|d|e)+f", "abcdef", "(0,6)(4,5)"},
    {"", "\\(\\)", "a", "(0,0)(0,0)"},
    {"E", "^([^:]*):([^:]*)$", "user:pass", "(0,9)(0,4)(5,9)"},
    {"E", "([a-z]+)@([a-z]+)\\.com", "mail bob@example.com", "(5,20)(5,8)(9,16)"},
    {"E", "[[:digit:]]{3}-[[:digit:]]{4}", "call 555-1234 now", "(5,13)"},
    /* Back-references. */
    {"", "\\(a\\)\\1", "aa", "(0,2)(0,1)"},
    {"", "\\(a*\\)\\1", "aaaa", "(0,4)(0,2)"},
    {"", "\\(a*\\)\\1", "aaa", "(0,2)(0,1)"},
    {"E", "(a)\\1", "aa", "(0,2)(0,1)"},
    {"", "\\(.\\)\\1", "abcdde", "(3,5)(3,4)"},
    {"", "\\([a-z]*\\) \\1", "hello hello", "(0,11)(0,5)"},
    {"E", "(.)(.)\\2\\1", "xabbay", "(1,5)(1,2)(2,3)"},
    {"", "\\(a\\)\\(b\\)\\(c\\)\\3\\2\\1", "abccba", "(0,6)(0,1)(1,2)(2,3)"},
    {"E", "(a)(b)(c)(d)(e)(f)(g)(h)(i)\\9", "abcdefghii", "(0,10)(0,1)(1,2)(2,3)(3,4)(4,5)(5,6)(6,7)(7,8)(8,9)"},
    {"", "\\(a*\\)*\\1", "aaa", "(0,3)(1,2)"},
    {"", "\\(ab\\)\\1", "abab abab", "(0,4)(0,2)"},
    {"", "\\(a\\)\\1", "ab", "NOMATCH"},
    {"", "\\1", "a", "ESUBREG"},
    {"", "\\(a\\)\\2", "aa", "ESUBREG"},
    {"", "\\(a\\1\\)", "aa", "ESUBREG"},
    /* Case-insensitive matching. */
    {"I", "abc", "ABC", "(0,3)"},
    {"EI", "[a-c]+", "xABCd", "(1,4)"},
    {"I", "\\(a\\)\\1", "aA", "(0,2)(0,1)"},
    {"I", "[[:lower:]]*", "abC", "(0,3)"},
    {"I", "[^a]", "A", "NOMATCH"},
    {"EI", "(ab)+", "AbaB", "(0,4)(2,4)"},
    {"I", "x", "X", "(0,1)"},
    {"", "x", "X", "NOMATCH"},
    /* Anchors. */
    {"", "^abc", "abc", "(0,3)"},
    {"", "^abc", "xabc", "NOMATCH"},
    {"", "abc$", "xabc", "(1,4)"},
    {"", "abc$", "abcx", "NOMATCH"},
    {"", "a^b", "a^b", "(0,3)"},
    {"", "a$b", "a$b", "(0,3)"},
    {"E", "a^b", "a^b", "NOMATCH"},
    {"E", "a$b", "a$b", "NOMATCH"},
    {"", "^$", "", "(0,0)"},
    {"", "^$", "a", "NOMATCH"},
    {"N", "^b", "a\nb", "(2,3)"},
    {"N", "a$", "a\nb", "(0,1)"},
    {"", "^b", "a\nb", "NOMATCH"},
    {"", "a$", "a\nb", "NOMATCH"},
    {"B", "^a", "a", "NOMATCH"},
    {"L", "a$", "a", "NOMATCH"},
    {"NB", "^b", "a\nb", "(2,3)"},
    {"NL", "a$", "a\nb", "(0,1)"},
    {"", "\\(^a\\)", "a", "(0,1)(0,1)"},
    {"", "\\(a$\\)", "a", "(0,1)(0,1)"},
    {"", "^*a", "*a", "(0,2)"},
    {"", "\\(*a\\)", "*a", "(0,2)(0,2)"},
    {"E", "(^a|b)", "ba", "(0,1)(0,1)"},
    {"E", "(^a|b)", "ca", "NOMATCH"},
    {"E", "^$", "", "(0,0)"},
    {"E", "$", "ab", "(2,2)"},
    {"E", "^", "ab", "(0,0)"},
    {"", "^\\(ab\\)*$", "abab", "(0,4)(2,4)"},
    /* Bracket expressions. */
    {"", "[abc]", "xbz", "(1,2)"},
    {"", "[^abc]", "abcd", "(3,4)"},
    {"", "[a-c]*", "abcd", "(0,3)"},
    {"", "[]a]", "]", "(0,1)"},
    {"", "[^]a]", "]ab", "(2,3)"},
    {"", "[a-]", "-", "(0,1)"},
    {"", "[-a]", "-", "(0,1)"},
    {"", "[]-a]", "^", "(0,1)"},
    {"", "[[:digit:]]\\+", "ab123c", "(2,5)"},
    {"", "[[:alpha:]]*", "abc1", "(0,3)"},
    {"", "[[:space:]]", "a b", "(1,2)"},
    {"", "[[:upper:][:digit:]]\\{2\\}", "aB1c", "(1,3)"},
    {"", "[[:punct:]]", "ab,c", "(2,3)"},
    {"", "[[:xdigit:]]*", "fF0g", "(0,3)"},
    {"", "[[:blank:]]", "a\tb", "(1,2)"},
    {"", "[[:cntrl:]]", "a\001", "(1,2)"},
    {"", "[[:alnum:]_]*", "a_1-", "(0,3)"},
    {"", "[[:lower:]]*", "abC", "(0,2)"},
    {"", "[[:print:]]*", "ab\001", "(0,2)"},
    {"", "[[:graph:]]*", "ab c", "(0,2)"},
    {"", "[[:alpha:]-]*", "a-b1", "(0,3)"},
    {"", "[\\]", "\\", "(0,1)"},
    {"", "[.]", "a.b", "(1,2)"},
    {"", "[*]", "a*", "(1,2)"},
    {"", "[[.a.]-c]", "b", "(0,1)"},
    {"", "[[=a=]]", "a", "(0,1)"},
    {"", "[[.-.]]", "-", "(0,1)"},
    {"N", "[^a]", "\n", "NOMATCH"},
    {"", "[^a]", "\n", "(0,1)"},
    {"EN", "a[^x]b", "a\nb", "NOMATCH"},
    {"EN", "a[\n]b", "a\nb", "(0,3)"},
    {"E", "[a|b]", "|", "(0,1)"},
    {"E", "[(]", "(", "(0,1)"},
    {"E", "[$^]+", "a$^", "(1,3)"},
    {"", "[[:bogus:]]", "a", "ECTYPE"},
    {"", "[abc", "a", "EBRACK"},
    {"E", "[[:alpha:]", "a", "EBRACK"},
    {"", "[z-a]", "a", "ERANGE"},
    {"", "[[.ab.]]", "a", "ECOLLATE"},
    /* Escapes. */
    {"", "a\\.c", "abc a.c", "(4,7)"},
    {"", "a\\*", "a*", "(0,2)"},
    {"", "\\[", "[", "(0,1)"},
    {"E", "a\\|b", "a|b", "(0,3)"},
    {"E", "\\(", "(", "(0,1)"},
    {"E", "\\{", "{", "(0,1)"},
    {"E", "\\.", "a.b", "(1,2)"},
    {"", "a\\nb", "a\nb", "(0,3)"},
    {"", "a\\tb", "a\tb", "(0,3)"},
    {"", "\\/", "/", "(0,1)"},
    {"", "a\\", "a", "EESCAPE"},
    /* Malformed groups and intervals. */
    {"", "\\(a", "a", "EPAREN"},
    {"", "a\\)", "a", "EPAREN"},
    {"E", "(a", "a", "EPAREN"},
    {"E", "a)", "a)", "(0,2)"},
    {"", "a\\{1", "a", "EBRACE"},
    {"E", "a{1", "a", "EBRACE"},
    {"E", "a{1,2,3}", "a", "BADBR"},
    {"", "a\\{2,1\\}", "a", "BADBR"},
    {"", "a\\{256\\}", "a", "BADBR"},
    {"E", "a{256}", "a", "BADBR"},
    {"", "a\\{,2\\}", "a", "BADBR"},
    /* Flags. */
    {"ES", "a(b)", "ab", "MATCH"},
    {"ES", "a(b)", "ac", "NOMATCH"},
    /* Work bounds: these finish quickly because of the visited-state bitmap. */
    {"E", "(a+)+b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", "NOMATCH"},
    {"E", "(a|aa)*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "NOMATCH"},
    {"E", "(x+x+)+y", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", "NOMATCH"},
    {"E", "^(([a-z])+.)+[A-Z]([a-z])+$", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!", "NOMATCH"},
};

static const char *const error_names[] = {"OK",      "NOMATCH", "BADPAT", "ESPACE", "ECOLLATE", "ECTYPE", "EESCAPE",
                                          "ESUBREG", "EBRACK",  "EPAREN", "EBRACE", "BADBR",    "ERANGE", "BADRPT"};

static bool has(const char *flags, char flag) { return strchr(flags, flag) != NULL; }

static void describe(char *out, size_t size, const regmatch_t *m, size_t count)
{
    size_t at = 0;
    out[0] = 0;
    for (size_t i = 0; i < count && at < size; ++i) {
        if (m[i].rm_so < 0) {
            at += (size_t)snprintf(out + at, size - at, "(?,?)");
        } else {
            at += (size_t)snprintf(out + at, size - at, "(%ld,%ld)", (long)m[i].rm_so, (long)m[i].rm_eo);
        }
    }
}

static size_t groups_in(const char *expect)
{
    size_t n = 0;
    for (; *expect; ++expect) { n += *expect == '('; }
    return n;
}

int main(void)
{
    unsigned failed = 0, total = sizeof(cases) / sizeof(cases[0]);
    for (unsigned i = 0; i < total; ++i) {
        const struct rcase *c = &cases[i];
        int cflags = (has(c->flags, 'E') ? REG_EXTENDED : 0) | (has(c->flags, 'I') ? REG_ICASE : 0) |
            (has(c->flags, 'N') ? REG_NEWLINE : 0) | (has(c->flags, 'S') ? REG_NOSUB : 0);
        int eflags = (has(c->flags, 'B') ? REG_NOTBOL : 0) | (has(c->flags, 'L') ? REG_NOTEOL : 0);
        regex_t re;
        char got[512];
        int status = regcomp(&re, c->pattern, cflags);
        if (status) {
            snprintf(got, sizeof(got), "%s", status < 14 ? error_names[status] : "?");
        } else {
            regmatch_t m[16];
            size_t count = groups_in(c->expect);
            if (count > 16) { count = 16; }
            status = regexec(&re, c->text, count, m, eflags);
            if (status == REG_NOMATCH) {
                snprintf(got, sizeof(got), "NOMATCH");
            } else if (status) {
                snprintf(got, sizeof(got), "%s", error_names[status]);
            } else if (cflags & REG_NOSUB) {
                snprintf(got, sizeof(got), "MATCH");
            } else {
                describe(got, sizeof(got), m, count);
            }
            regfree(&re);
        }
        if (strcmp(got, c->expect)) {
            printf(
                "FAIL %u: /%s/ flags \"%s\" on \"%s\": expected %s, got %s\n", i + 1, c->pattern, c->flags, c->text,
                c->expect, got);
            ++failed;
        }
    }
    /* regerror fills and truncates its buffer. */
    char message[8];
    size_t needed = regerror(REG_EBRACK, NULL, message, sizeof(message));
    if (needed != strlen("unmatched [") + 1 || strcmp(message, "unmatch")) {
        printf("FAIL regerror: %zu \"%s\"\n", needed, message);
        ++failed;
    }
    /* A back-reference program that explodes reports REG_ESPACE, not a wrong result. */
    regex_t re;
    if (regcomp(&re, "\\(a*\\)*\\(a*\\)*\\(a*\\)*\\(a*\\)*\\1b", 0)) {
        printf("FAIL budget: compile\n");
        ++failed;
    } else {
        int status = regexec(&re, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", 0, NULL, 0);
        if (status != REG_ESPACE && status != REG_NOMATCH) {
            printf("FAIL budget: status %d\n", status);
            ++failed;
        }
        regfree(&re);
    }
    if (failed) {
        printf("%u of %u regex cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u POSIX regular expression cases, regerror and the work budget.\n", total);
    return 0;
}
