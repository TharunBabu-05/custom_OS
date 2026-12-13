#ifndef OUROS_STORAGE_CUT_H
#define OUROS_STORAGE_CUT_H
#include "block.h"

/* Explicit monitor test on a marked, dedicated spare device. */
bool storage_cut_test(const struct block_device *,const char *medium,bool recover);

#endif
