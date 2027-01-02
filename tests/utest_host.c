/* utest (task 689): the exact TAP stream of a demonstration suite, filters,
 * fixtures, the TAP reader on the specification's examples, and the
 * library suites of utest_suites.c, which must all pass. */
#include "utest.h"
#include "utest_suites.h"
#include <stdio.h>
#include <string.h>

static char output[16384];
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

static unsigned failed, total;
static void expect(bool ok, const char *name)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

struct counter {
    int value;
};
static unsigned setups, teardowns;
static bool demo_setup(void *fixture)
{
    struct counter *c = fixture;
    ++setups;
    if (c->value) { return false; }
    c->value = 41;
    return true;
}
static void demo_teardown(void *fixture)
{
    (void)fixture;
    ++teardowns;
}
static void passes(struct ut_test *t, void *fixture)
{
    struct counter *c = fixture;
    UT_EQ_INT(t, c->value, 41);
    c->value = 99;
}
static void fails_uint(struct ut_test *t, void *fixture)
{
    (void)fixture;
    UT_EQ_UINT(t, 2 + 2, 5);
}
static void fails_str(struct ut_test *t, void *fixture)
{
    (void)fixture;
    UT_EQ_STR(t, "abc\n", "abd");
}
static void fails_mem(struct ut_test *t, void *fixture)
{
    (void)fixture;
    UT_EQ_MEM(t, "xyz", "xyw", 3);
}
static void
    requires(struct ut_test * t, void * fixture)
{
    (void)fixture;
    UT_REQUIRE(t, 1 == 2);
    UT_CHECK(t, !"not reached");
}
static void skips(struct ut_test *t, void *fixture)
{
    (void)fixture;
    ut_skip(t, "no network");
    UT_CHECK(t, true);
}
static void fresh_fixture(struct ut_test *t, void *fixture) { UT_EQ_INT(t, ((struct counter *)fixture)->value, 41); }
static void fails_int(struct ut_test *t, void *fixture)
{
    (void)fixture;
    UT_EQ_INT(t, -3, 3);
}
static bool broken_setup(void *fixture)
{
    (void)fixture;
    return false;
}
static void never_runs(struct ut_test *t, void *fixture)
{
    (void)fixture;
    UT_CHECK(t, !"not reached");
}

static const struct ut_case demo_cases[] = {
    {"passes", passes},     {"fails_uint", fails_uint}, {"fails_str", fails_str},         {"fails_mem", fails_mem},
    {"requires", requires}, {"skips", skips},           {"fresh_fixture", fresh_fixture}, {"fails_int", fails_int},
};
static const struct ut_case broken_cases[] = {{"never_runs", never_runs}};
static const struct ut_suite demo[] = {
    {"demo", sizeof(struct counter), demo_setup, demo_teardown, demo_cases, 8},
    {"broken", 0, broken_setup, demo_teardown, broken_cases, 1},
};

/* Replaces the line number after each "utest_host.c:" with N. */
static void mask_lines(void)
{
    char *at = output;
    while ((at = strstr(at, "utest_host.c:"))) {
        at += strlen("utest_host.c:");
        char *end = at;
        while (*end >= '0' && *end <= '9') { ++end; }
        *at = 'N';
        memmove(at + 1, end, strlen(end) + 1);
    }
}

static void check_stream(void)
{
    struct ut_summary summary;
    used = 0;
    bool ok = ut_run(demo, 2, NULL, collect, NULL, &summary);
    mask_lines();
    char want[4096];
    const char *f = __FILE__;
    snprintf(
        want, sizeof(want),
        "TAP version 13\n1..9\n"
        "ok 1 - demo.passes\n"
        "# check failed: 2 + 2 == 5 at %s:N\n#   got 4, want 5\n"
        "not ok 2 - demo.fails_uint\n"
        "# check failed: \"abc\\n\" == \"abd\" at %s:N\n#   got \"abc\\x0a\", want \"abd\"\n"
        "not ok 3 - demo.fails_str\n"
        "# check failed: \"xyz\" == \"xyw\" at %s:N\n#   byte 2 of 3: got 0x7a, want 0x77\n"
        "not ok 4 - demo.fails_mem\n"
        "# check failed: 1 == 2 at %s:N\n"
        "not ok 5 - demo.requires\n"
        "ok 6 - demo.skips # SKIP no network\n"
        "ok 7 - demo.fresh_fixture\n"
        "# check failed: -3 == 3 at %s:N\n#   got -3, want 3\n"
        "not ok 8 - demo.fails_int\n"
        "# setup failed\n"
        "not ok 9 - broken.never_runs\n",
        f, f, f, f, f);
    expect(ok && !strcmp(output, want), "TAP stream");
    if (strcmp(output, want)) { printf("  got:\n%s\n  want:\n%s\n", output, want); }
    expect(summary.tests == 9 && summary.passed == 2 && summary.skipped == 1 && summary.failed == 6, "summary");
    expect(setups == 8 && teardowns == 8, "setup before and teardown after each case");
    used = 0;
    ok = ut_run(demo, 2, "fixture", collect, NULL, &summary);
    expect(ok && !strcmp(output, "TAP version 13\n1..1\nok 1 - demo.fresh_fixture\n"), "filter");
    used = 0;
    ok = ut_list(demo, 2, "fail", collect, NULL);
    expect(ok && !strcmp(output, "demo.fails_uint\ndemo.fails_str\ndemo.fails_mem\ndemo.fails_int\n"), "list");
    /* Output that fails stops writing and is reported. */
    used = sizeof(output) - 40;
    expect(!ut_run(demo, 2, NULL, collect, NULL, &summary), "output failure");
}

struct tap_case {
    const char *text;
    bool ok;
    unsigned planned, tests, passed, failed, skipped, todo;
};

static void check_reader(void)
{
    static const struct tap_case cases[] = {
        /* The TAP 13 specification's example with a YAML block and a TODO. */
        {"TAP version 13\n1..4\nok 1 - Input file opened\nnot ok 2 - First line of the input valid\n  ---\n"
         "  message: 'First line invalid'\n  ...\nok 3 - Read the rest of the file\n"
         "not ok 4 - Summarized correctly # TODO Not written yet\n",
         false, 4, 4, 2, 1, 0, 1},
        {"ok 1\nok 2\n1..2\n", true, 2, 2, 2, 0, 0, 0},
        {"1..0 # Skipped: WWW::Mechanize not installed\n", true, 0, 0, 0, 0, 0, 0},
        {"1..3\nok 1\nok 2\n", false, 3, 2, 2, 0, 0, 0},
        {"1..2\nok 1\nok 3\n", false, 2, 2, 2, 0, 0, 0},
        {"1..2\nok 1\nBail out! MySQL is not running.\n", false, 2, 1, 1, 0, 0, 0},
        {"1..2\r\nnot ok 1 # skip no display\r\nok - unnumbered # TODO later\r\n", true, 2, 2, 0, 0, 1, 1},
        {"1..1\nnot ok 1 - hash \\# TODO in the name\n", false, 1, 1, 0, 1, 0, 0},
        {"1..1\n1..1\nok 1\n", false, 1, 1, 1, 0, 0, 0},
        {"1..1\nokay 1\nok 1 - final line without newline", true, 1, 1, 1, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const struct tap_case *c = &cases[i];
        for (size_t piece = 1; piece <= 512; piece *= 8) {
            struct ut_tap tap;
            ut_tap_begin(&tap);
            size_t n = strlen(c->text);
            for (size_t at = 0; at < n; at += piece) {
                ut_tap_feed(&tap, c->text + at, n - at < piece ? n - at : piece);
            }
            bool ok = ut_tap_end(&tap);
            if (ok != c->ok || tap.planned != c->planned || tap.tests != c->tests || tap.passed != c->passed ||
                tap.failed != c->failed || tap.skipped != c->skipped || tap.todo != c->todo) {
                printf(
                    "  TAP case %zu piece %zu: ok %d plan %u tests %u pass %u fail %u skip %u todo %u\n", i, piece, ok,
                    tap.planned, tap.tests, tap.passed, tap.failed, tap.skipped, tap.todo);
                expect(false, "TAP reader");
            }
        }
    }
    expect(true, "TAP reader");
}

static void check_library_suites(void)
{
    struct ut_summary summary;
    used = 0;
    bool ok = ut_run(ut_library_suites, ut_library_suite_count, NULL, collect, NULL, &summary);
    struct ut_tap tap;
    ut_tap_begin(&tap);
    ut_tap_feed(&tap, output, used);
    bool read = ut_tap_end(&tap);
    expect(ok && summary.tests == 11 && summary.passed == 11 && read && tap.passed == 11, "library suites pass");
    if (summary.failed) { printf("%s", output); }
    /* Its own demonstration stream reads back as failing. */
    used = 0;
    (void)ut_run(demo, 2, NULL, collect, NULL, &summary);
    ut_tap_begin(&tap);
    ut_tap_feed(&tap, output, used);
    expect(!ut_tap_end(&tap) && tap.tests == 9 && tap.failed == 6 && tap.skipped == 1, "own failing stream");
}

int main(void)
{
    check_stream();
    check_reader();
    check_library_suites();
    printf("%u of %u utest cases passed\n", total - failed, total);
    return failed != 0;
}
