#include "arch.h"
#include "host_assert.h"
#include <stdio.h>

int main(void)
{
    const uint64_t physical = UINT64_C(0x12345600000), new_physical = physical + 4096;
    uint64_t table = arch_user_pte_table(physical);
    uint64_t read = arch_user_pte_map(physical, false, false, false);
    uint64_t write = arch_user_pte_map(physical, true, false, false);
    uint64_t execute = arch_user_pte_map(physical, false, true, false);
    uint64_t huge = arch_user_pte_map(physical, true, false, true);
#if defined(OUROS_ARCH_RISCV64)
    assert(table == (physical >> 2) + 0x1);
    assert(read == (physical >> 2) + 0x53 && write == (physical >> 2) + 0xd7);
    assert(execute == (physical >> 2) + 0x5b && huge == write);
#elif defined(OUROS_ARCH_X86_64)
    const uint64_t nx = UINT64_C(0x8000000000000000);
    assert(table == physical + 0x7);
    assert(read == (nx | (physical + 0x25)) && write == (nx | (physical + 0x27)));
    assert(execute == physical + 0x25 && huge == (nx | (physical + 0xa7)));
#elif !defined(OUROS_ARCH_STUB)
    const uint64_t el0_ng = UINT64_C(0x840), uxn = UINT64_C(1) << 54;
    assert(table == physical + 3);
    assert(read == (mmu_page_descriptor(physical, MMU_RO) | el0_ng));
    assert(write == (mmu_page_descriptor(physical, MMU_RW) | el0_ng));
    assert(execute == (read & ~uxn) && huge == (write & ~UINT64_C(2)));
#endif
    assert(arch_user_pte_valid(table) && !arch_user_pte_valid(0));
    assert(!arch_user_pte_is_block(table) && arch_user_pte_is_block(huge));
    assert(arch_user_pte_physical(table) == physical && arch_user_pte_physical(huge) == physical);
    assert(arch_user_pte_writable(write) && !arch_user_pte_writable(read));
    assert(!arch_user_pte_executable(write) && arch_user_pte_executable(execute));
    assert(!arch_user_pte_writable(arch_user_pte_readonly(write)));
    uint64_t cold = arch_user_pte_set_accessed(write, false);
    assert(arch_user_pte_accessed(write) && !arch_user_pte_accessed(cold));
    assert(arch_user_pte_set_accessed(cold, true) == write);
    assert(
        arch_user_pte_relocate(cold, new_physical) ==
        arch_user_pte_set_accessed(arch_user_pte_map(new_physical, true, false, false), false));
    printf("PASS: architecture %u table, 4 KiB and 2 MiB leaf descriptors and access updates.\n", ARCH_CORE_ID);
    return 0;
}
