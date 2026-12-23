#ifndef OS_NOSPEC_H
#define OS_NOSPEC_H
#include <stdint.h>

/* Spectre v1 (bounds check bypass): clamp an index that came from user
 * space after the ordinary bounds check, before it is used to read an
 * array. A mispredicted check then reads element 0, never memory beyond
 * the array. Returns index when index < size, otherwise 0.
 * AArch64 builds compute the mask without a branch and follow it with
 * CSDB, as the Arm guidance for this variant requires. Other builds (host
 * tests, x86_64 and RV64 prototypes) use a plain mask. */
static inline uint64_t nospec_index(uint64_t index, uint64_t size)
{
#if defined(__aarch64__)
    uint64_t mask;
    /* mask = index < size ? ~0 : 0; hint #20 is CSDB. */
    __asm__ volatile("cmp %1, %2\n\tsbc %0, xzr, xzr\n\thint #20" : "=r"(mask) : "r"(index), "r"(size) : "cc");
    return index & mask;
#else
    return index & (0 - (uint64_t)(index < size));
#endif
}
#endif
