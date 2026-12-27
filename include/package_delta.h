#ifndef OUROS_PACKAGE_DELTA_H
#define OUROS_PACKAGE_DELTA_H
/* Package deltas (task 607): a member can ship as operations against the
 * installed member it replaces. A delta is a sequence of
 *   0x01 COPY  u32 offset, u32 length   (bytes from the base)
 *   0x02 ADD   u32 length, length bytes (bytes carried in the delta)
 * little-endian, that must produce exactly the expected size. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { PACKAGE_DELTA_COPY = 1, PACKAGE_DELTA_ADD = 2 };
bool package_delta_apply(
    const unsigned char *base, size_t base_bytes, const unsigned char *delta, size_t delta_bytes, unsigned char *out,
    size_t out_bytes);
#endif
