#ifndef OUROS_PAC_H
#define OUROS_PAC_H
#include <stdint.h>
/* Pointer authentication (task 564). Once the kernel enables PAC, the
 * return addresses that frame records save carry a code in their top bits.
 * XPACLRI, a HINT that does nothing without FEAT_PAuth, removes it, so
 * backtraces can resolve symbols. */
static inline uintptr_t pac_strip(uintptr_t address)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    register uintptr_t lr __asm__("x30") = address;
    __asm__("hint #7" : "+r"(lr));
    return lr;
#else
    return address;
#endif
}
#endif
