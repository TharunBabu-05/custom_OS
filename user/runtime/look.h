#ifndef OUROS_LOOK_H
#define OUROS_LOOK_H
/* look (task 669): binary search of a sorted file for lines beginning
 * with a key. fold compares letters without case; dictionary compares only
 * letters, digits and blanks. The file must be sorted the same way. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { LK_LINE_BYTES = 4096 };
/* Reads up to bytes at offset: the count, 0 at the end, -1 on an error. */
typedef long (*lk_read_at)(void *context, uint64_t offset, char *data, size_t bytes);
typedef bool (*lk_write)(void *context, const char *data, size_t bytes);

/* Returns 0 when some line matched, 1 when none did, 2 on an error. */
int lk_look(lk_read_at, uint64_t size, const char *key, bool fold, bool dictionary, lk_write, void *context);
#endif
