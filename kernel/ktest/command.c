/* Monitor command "ktest [SUITE]" for the in-kernel test runner. Only the
 * diagnostic kernel profile runs the suites; the release profile answers
 * without them, and --gc-sections drops the cases. */
#include "console.h"
#include "ktest.h"

bool ktest_command(const char *line)
{
    static const char word[] = "ktest";
    unsigned i = 0;
    while (word[i] && line[i] == word[i]) { ++i; }
    if (word[i] || (line[i] && line[i] != ' ')) { return false; }
    while (line[i] == ' ') { ++i; }
#ifdef OUROS_SELFTESTS
    (void)ktest_run(line + i, console_write);
#else
    console_write("ktest: the release kernel profile has no in-kernel tests.\n");
#endif
    return true;
}
