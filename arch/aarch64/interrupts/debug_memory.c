#include "debug_rsp.h"
#include "mmu.h"

bool debug_readable(uint64_t va,bool user)
{
    if (!mmu_enabled() || va>=MMU_VA_LIMIT) { return false; }
    uint64_t result,previous;
    __asm__ volatile("mrs %0, par_el1" : "=r"(previous));
    if (user) { __asm__ volatile("at s1e0r, %0" :: "r"(va) : "memory"); }
    else { __asm__ volatile("at s1e1r, %0" :: "r"(va) : "memory"); }
    __asm__ volatile("isb; mrs %0, par_el1; msr par_el1, %1" : "=r"(result) : "r"(previous) : "memory");
    uint64_t attr=result>>56;
    return !(result&1) && attr>=0x44; /* Normal memory, including write-back mappings. */
}
