/* Shared by the kernel and EL0 runtime. All wide accesses are aligned. */
#include <stdint.h>
#include <string.h>
#include "hardening.h"

#ifdef OUROS_MEMORY_NEON
#include "user.h"
extern void uos_neon_copy(void *destination, const void *source, size_t bytes);
extern void uos_neon_fill(void *destination, unsigned byte, size_t bytes);

/* The segmented runtime keeps one capability result per process image. */
static bool memory_has_neon(void)
{
    enum { UNKNOWN = 0, SCALAR, VECTOR };
    static unsigned char mode;
    if (mode == UNKNOWN) {
        struct uos_system_stats stats;
        if (uos_system_stats(&stats) || stats.version != UOS_SYSTEM_STATS_VERSION) { return false; }
        mode = (stats.flags & UOS_SYSTEM_FPSIMD) ? VECTOR : SCALAR;
    }
    return mode == VECTOR;
}
#endif

typedef uint64_t __attribute__((__may_alias__)) memory_word;

void *memcpy(void *destination, const void *source, size_t count)
{
#ifdef OUROS_DEBUG_MEMORY
    hardening_check(source, count, false);
    hardening_check(destination, count, true);
#endif
    unsigned char *out = destination;
    const unsigned char *in = source;
#ifdef OUROS_MEMORY_NEON
    if (count >= 128 && !(((uintptr_t)out | (uintptr_t)in) & 15) && memory_has_neon()) {
        size_t bulk = count & ~(size_t)63;
        uos_neon_copy(out, in, bulk);
        out += bulk;
        in += bulk;
        count -= bulk;
    }
#endif
    if ((((uintptr_t)out | (uintptr_t)in) & (sizeof(memory_word) - 1)) == 0) {
#ifdef OUROS_MEMORY_PAIRS
        while (count >= 32) {
            __asm__ volatile("ldp x9, x10, [%1]\n\t"
                             "ldp x11, x12, [%1, #16]\n\t"
                             "stp x9, x10, [%0]\n\t"
                             "stp x11, x12, [%0, #16]" ::"r"(out),
                             "r"(in)
                             : "x9", "x10", "x11", "x12", "memory");
            out += 32;
            in += 32;
            count -= 32;
        }
#endif
        while (count >= sizeof(memory_word)) {
            *(memory_word *)out = *(const memory_word *)in;
            out += sizeof(memory_word);
            in += sizeof(memory_word);
            count -= sizeof(memory_word);
        }
    }
    while (count) {
        *out++ = *in++;
        --count;
    }
    return destination;
}

void *memmove(void *destination, const void *source, size_t count)
{
#ifdef OUROS_DEBUG_MEMORY
    hardening_check(source, count, false);
    hardening_check(destination, count, true);
#endif
    unsigned char *out = destination;
    const unsigned char *in = source;
    if (out == in || !count) { return destination; }
    uintptr_t a = (uintptr_t)out, b = (uintptr_t)in;
    if (a > b && a - b < count) {
        while (count) {
            --count;
            out[count] = in[count];
        }
    } else {
        while (count) {
            *out++ = *in++;
            --count;
        }
    }
    return destination;
}

void *memset(void *destination, int value, size_t count)
{
#ifdef OUROS_DEBUG_MEMORY
    hardening_check(destination, count, true);
#endif
    unsigned char *out = destination;
    const unsigned char byte = (unsigned char)value;

#ifdef OUROS_MEMORY_NEON
    if (count >= 128 && !((uintptr_t)out & 15) && memory_has_neon()) {
        size_t bulk = count & ~(size_t)63;
        uos_neon_fill(out, byte, bulk);
        out += bulk;
        count -= bulk;
    }
#endif
    if (((uintptr_t)out & (sizeof(memory_word) - 1)) == 0 && count >= sizeof(memory_word)) {
        const memory_word pattern = (memory_word)byte * UINT64_C(0x0101010101010101);
#ifdef OUROS_MEMORY_PAIRS
        while (count >= 32) {
            __asm__ volatile("stp %1, %1, [%0]; stp %1, %1, [%0, #16]" ::"r"(out), "r"(pattern) : "memory");
            out += 32;
            count -= 32;
        }
#endif
        while (count >= sizeof(memory_word)) {
            *(memory_word *)out = pattern;
            out += sizeof(memory_word);
            count -= sizeof(memory_word);
        }
    }
    while (count) {
        *out++ = byte;
        --count;
    }
    return destination;
}
