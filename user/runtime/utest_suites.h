#ifndef OUROS_UTEST_SUITES_H
#define OUROS_UTEST_SUITES_H
/* Unit tests of three finished libraries (task 689), run by utest on OurOS
 * and by tests/utest_host.c: checksums.c (task 663), shuffle.c (668) and
 * look.c (669). */
#include "utest.h"

extern const struct ut_suite ut_library_suites[];
extern const size_t ut_library_suite_count;
#endif
