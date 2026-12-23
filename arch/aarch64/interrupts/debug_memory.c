#include "debug_rsp.h"
#include "mmu.h"

bool debug_readable(uint64_t va, bool user)
{
    uint8_t byte;
    return debug_read_byte(va, user, &byte);
}

bool debug_read_byte(uint64_t va, bool user, uint8_t *out)
{
    if (!mmu_enabled() || va >= MMU_VA_LIMIT || !out) { return false; }
    uint64_t result, previous;
    __asm__ volatile("mrs %0, par_el1" : "=r"(previous));
    if (user) {
        __asm__ volatile("at s1e0r, %0" ::"r"(va) : "memory");
    } else {
        __asm__ volatile("at s1e1r, %0" ::"r"(va) : "memory");
    }
    __asm__ volatile("isb; mrs %0, par_el1; msr par_el1, %1" : "=r"(result) : "r"(previous) : "memory");
    uint64_t attr = result >> 56;
    if ((result & 1) || attr < 0x44) { return false; } /* Normal memory, including write-back mappings. */
    /* Read user memory via EL1-only physical identity mapping so PSTATE.PAN stays enabled. */
    uint64_t address = user ? ((result & 0x0000fffffffff000ULL) | (va & 4095ULL)) : va;
    *out = *(const volatile uint8_t *)(uintptr_t)address;
    return true;
}
