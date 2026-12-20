#include "libc.h"

int sample_value(int input);

int sample_report(void)
{
    if (sample_value(12) != 42) { return 1; }
    puts("PASS: CMake SDK static libraries.");
    return 0;
}
