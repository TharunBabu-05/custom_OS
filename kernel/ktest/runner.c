/* In-kernel unit test runner (include/ktest.h), shared by the kernel and
 * the native host build. */
#include "ktest.h"

static const struct ktest_suite *const suites[] = {&ktest_memory_suite, &ktest_scheduler_suite, &ktest_vfs_suite};

bool ktest_check(struct ktest *t, bool ok, const char *expression, const char *file, unsigned line)
{
    ++t->checks;
    if (!ok && !t->failures++) {
        t->file = file;
        t->expression = expression;
        t->line = line;
    }
    return ok;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void print_number(ktest_print print, uint64_t value)
{
    char digits[21];
    unsigned at = sizeof(digits) - 1;
    digits[at] = 0;
    do {
        digits[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    print(digits + at);
}

struct ktest_result ktest_run(const char *only, ktest_print print)
{
    struct ktest_result result = {0};
    for (unsigned s = 0; s < sizeof(suites) / sizeof(*suites); ++s) {
        const struct ktest_suite *suite = suites[s];
        if (only && *only && !same(only, suite->name)) { continue; }
        ++result.suites;
        for (unsigned c = 0; c < suite->count; ++c) {
            struct ktest t = {0};
            suite->cases[c].run(&t);
            ++result.cases;
            result.checks += t.checks;
            print(t.failures ? "KTEST FAIL " : "KTEST PASS ");
            print(suite->name);
            print(".");
            print(suite->cases[c].name);
            if (t.failures) {
                ++result.failed;
                print(" at ");
                print(t.file);
                print(":");
                print_number(print, t.line);
                print(": ");
                print(t.expression);
            } else {
                print(" (");
                print_number(print, t.checks);
                print(" checks)");
            }
            print("\n");
        }
    }
    print("ktest: ");
    print_number(print, result.suites);
    print(" suites, ");
    print_number(print, result.cases);
    print(" cases, ");
    print_number(print, result.checks);
    print(" checks, ");
    print_number(print, result.failed);
    print(" failed\n");
    return result;
}
