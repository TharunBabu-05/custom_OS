#ifndef OUROS_UTEST_H
#define OUROS_UTEST_H
/* utest (task 689): a unit test library for OurOS programs. Suites hold
 * cases and an optional fixture, set up afresh (zeroed, then setup) before
 * each case and torn down after it. Checks record a failure and go on;
 * UT_REQUIRE also leaves the case. ut_run writes a TAP version 13 stream.
 * ut_tap reads one back and says whether every planned test passed. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { UT_FIXTURE_BYTES = 8192, UT_TAP_LINE_BYTES = 256 };

typedef bool (*ut_write)(void *context, const char *data, size_t bytes);

struct ut_test {
    ut_write write;
    void *context;
    unsigned checks, failures;
    const char *skip;
    bool output_failed;
};

struct ut_case {
    const char *name;
    void (*run)(struct ut_test *, void *fixture);
};

struct ut_suite {
    const char *name;
    size_t fixture_bytes;
    bool (*setup)(void *fixture);
    void (*teardown)(void *fixture);
    const struct ut_case *cases;
    size_t count;
};

struct ut_summary {
    unsigned tests, passed, failed, skipped;
};

bool ut_check(struct ut_test *, bool ok, const char *expression, const char *file, unsigned line);
bool ut_check_uint(
    struct ut_test *, uint64_t got, uint64_t want, const char *expression, const char *file, unsigned line);
bool ut_check_int(struct ut_test *, int64_t got, int64_t want, const char *expression, const char *file, unsigned line);
bool ut_check_str(
    struct ut_test *, const char *got, const char *want, const char *expression, const char *file, unsigned line);
bool ut_check_mem(
    struct ut_test *, const void *got, const void *want, size_t bytes, const char *expression, const char *file,
    unsigned line);
/* Marks the case skipped; its checks still run. */
void ut_skip(struct ut_test *, const char *reason);
/* Writes a "# " diagnostic line. */
void ut_note(struct ut_test *, const char *text);

#define UT_CHECK(t, e) ut_check((t), (e), #e, __FILE__, __LINE__)
#define UT_EQ_UINT(t, got, want) ut_check_uint((t), (got), (want), #got " == " #want, __FILE__, __LINE__)
#define UT_EQ_INT(t, got, want) ut_check_int((t), (got), (want), #got " == " #want, __FILE__, __LINE__)
#define UT_EQ_STR(t, got, want) ut_check_str((t), (got), (want), #got " == " #want, __FILE__, __LINE__)
#define UT_EQ_MEM(t, got, want, n) ut_check_mem((t), (got), (want), (n), #got " == " #want, __FILE__, __LINE__)
#define UT_REQUIRE(t, e) \
    do { \
        if (!UT_CHECK(t, e)) { return; } \
    } while (0)

/* Runs the cases whose "suite.case" name contains filter (all for NULL or
 * ""). False only when output failed. */
bool ut_run(const struct ut_suite *, size_t suites, const char *filter, ut_write, void *context, struct ut_summary *);
/* Writes the matching "suite.case" names, one a line. */
bool ut_list(const struct ut_suite *, size_t suites, const char *filter, ut_write, void *context);

/* A TAP consumer: the plan, ok and not ok lines with SKIP and TODO
 * directives, and Bail out!. */
struct ut_tap {
    unsigned planned, tests, passed, failed, skipped, todo;
    bool plan_seen, bail, numbering_error, plan_error;
    size_t used;
    char line[UT_TAP_LINE_BYTES];
};
void ut_tap_begin(struct ut_tap *);
void ut_tap_feed(struct ut_tap *, const char *data, size_t bytes);
/* True when one plan was seen, the test count matches it, nothing failed
 * outside a TODO, the numbers ran in order and nobody bailed out. */
bool ut_tap_end(struct ut_tap *);
#endif
