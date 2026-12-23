#ifndef OUROS_STORAGE_CUT_H
#define OUROS_STORAGE_CUT_H
#include "block.h"

/* Explicit monitor test on a marked, dedicated spare device. */
bool storage_cut_test(const struct block_device *, const char *medium, bool recover);
bool storage_spare_roundtrip(const struct block_device *, const char *medium);
enum storage_cut_case {
    STORAGE_CUT_BEFORE,
    STORAGE_CUT_COMMITTED,
    STORAGE_CUT_REPLAY,
    STORAGE_CUT_RECOVER_OLD,
    STORAGE_CUT_RECOVER_NEW
};
bool storage_cut_run(const struct block_device *, const char *medium, enum storage_cut_case);

#endif
