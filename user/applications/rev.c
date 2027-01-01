/* rev [FILE...] (task 625): reverses each line, keeping UTF-8 characters whole. */
#include "textcols_app.h"

static bool rev_line(const char *line, size_t bytes, void *context)
{
    (void)context;
    return tc_rev(line, bytes, tc_stdout, NULL);
}

int app_main(void) { return tc_each_line("rev", 1, (unsigned)uos_argc() - 1, rev_line, NULL); }
