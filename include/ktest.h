/* In-kernel unit tests (kernel plan task 561).
 *
 * A suite is a table of cases. A case receives a struct ktest and records
 * each condition with KTEST_CHECK, which keeps the first failure's file,
 * line and expression. The same suites run inside the kernel (monitor
 * command "ktest [SUITE]", diagnostic profile only) and natively on the
 * host (tests/ktest_host.c), so a case may use only kernel APIs that both
 * builds provide, and must leave the state it touched as it found it. */
#ifndef OUROS_KTEST_H
#define OUROS_KTEST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ktest {
    unsigned checks, failures;
    const char *file, *expression;
    unsigned line;
};

struct ktest_case {
    const char *name;
    void (*run)(struct ktest *);
};

struct ktest_suite {
    const char *name;
    const struct ktest_case *cases;
    unsigned count;
};

struct ktest_result {
    unsigned suites, cases, checks, failed;
};

typedef void (*ktest_print)(const char *text);

#define KTEST_CHECK(t, condition) ktest_check((t), (condition) != 0, #condition, __FILE__, __LINE__)
#define KTEST_SUITE(variable, label, table) \
    const struct ktest_suite variable = {.name = (label), .cases = (table), .count = sizeof(table) / sizeof(*(table))}

bool ktest_check(struct ktest *, bool ok, const char *expression, const char *file, unsigned line);
/* Run every suite, or only the suite named only (NULL or "" for all). Each
 * case prints one PASS or FAIL line; a summary line ends the run. */
struct ktest_result ktest_run(const char *only, ktest_print print);
/* Monitor command "ktest [SUITE]". Returns false for other lines. */
bool ktest_command(const char *line);

extern const struct ktest_suite ktest_memory_suite, ktest_scheduler_suite, ktest_vfs_suite;
#endif
