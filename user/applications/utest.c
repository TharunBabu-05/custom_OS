/* utest [-l] [FILTER] | utest -s [FILE] (task 689): runs the unit tests of
 * checksums.c, shuffle.c and look.c as a TAP version 13 stream, the cases
 * whose "suite.case" name contains FILTER. -l lists the cases. -s reads a
 * TAP stream from FILE (standard input without one) and summarizes it. */
#include "libc.h"
#include "text_io.h"
#include "utest_suites.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static int summarize(unsigned arg)
{
    int64_t input = text_open_input(arg);
    if (input < 0) {
        uos_puts("utest: cannot open input\n");
        return 2;
    }
    static struct ut_tap tap;
    ut_tap_begin(&tap);
    char buffer[TEXT_IO_BYTES];
    int64_t n;
    while ((n = file_input_read(input, buffer, sizeof(buffer))) > 0) { ut_tap_feed(&tap, buffer, (size_t)n); }
    if (file_input_finish(input, n < 0 ? 2 : 0)) {
        uos_puts("utest: read failed\n");
        return 2;
    }
    bool ok = ut_tap_end(&tap);
    printf(
        "planned %u tests %u passed %u failed %u skipped %u todo %u\n", tap.planned, tap.tests, tap.passed, tap.failed,
        tap.skipped, tap.todo);
    if (!tap.plan_seen || tap.plan_error) { uos_puts("utest: missing or repeated plan\n"); }
    if (tap.numbering_error) { uos_puts("utest: tests out of order\n"); }
    if (tap.bail) { uos_puts("utest: bailed out\n"); }
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char arg[128];
    const char *filter = NULL;
    bool list = false;
    unsigned at = 1;
    if (argc > 1 && uos_arg(1, arg, sizeof(arg)) > 0 && !strcmp(arg, "-s")) {
        if (argc > 3) { goto usage; }
        return summarize(argc == 3 ? 2 : 0);
    }
    if (argc > at && uos_arg(at, arg, sizeof(arg)) > 0 && !strcmp(arg, "-l")) {
        list = true;
        ++at;
    }
    if (argc > at + 1) { goto usage; }
    if (argc == at + 1) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0 || arg[0] == '-') { goto usage; }
        filter = arg;
    }
    if (list) { return ut_list(ut_library_suites, ut_library_suite_count, filter, write_out, NULL) ? 0 : 1; }
    struct ut_summary summary;
    if (!ut_run(ut_library_suites, ut_library_suite_count, filter, write_out, NULL, &summary)) { return 1; }
    printf(
        "# %u tests, %u passed, %u failed, %u skipped\n", summary.tests, summary.passed, summary.failed,
        summary.skipped);
    return summary.failed ? 1 : 0;
usage:
    uos_puts("Usage: utest [-l] [FILTER] | utest -s [FILE]\n");
    return 2;
}
