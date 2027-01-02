#include "arch.h"
#include "host_assert.h"
#include "user_abi.h"
#include <stdio.h>

static void test_register_export(void)
{
    struct exception_frame frame = {0};
#if defined(OUROS_ARCH_X86_64)
    frame = (struct exception_frame){
        .r15 = 1,
        .r14 = 2,
        .r13 = 3,
        .r12 = 4,
        .r11 = 5,
        .r10 = 6,
        .r9 = 7,
        .r8 = 8,
        .rbp = 9,
        .rdi = 10,
        .rsi = 11,
        .rdx = 12,
        .rcx = 13,
        .rbx = 14,
        .rax = 15};
#else
#if defined(OUROS_ARCH_RISCV64)
    uint64_t *registers = frame.regs;
#elif defined(OUROS_ARCH_STUB)
    uint64_t *registers = frame.gpr;
#else
    uint64_t *registers = frame.x;
#endif
    for (unsigned i = 0; i < ARCH_FRAME_REGISTERS; ++i) { registers[i] = i + 1; }
#endif
    struct uos_debug_regs debug = {.pc = 42};
    struct uos_child_core core = {0};
    arch_frame_copy_registers(&frame, debug.x, sizeof(debug.x) / sizeof(debug.x[0]));
    arch_frame_copy_registers(&frame, core.registers, sizeof(core.registers) / sizeof(core.registers[0]));
    for (unsigned i = 0; i < sizeof(debug.x) / sizeof(debug.x[0]); ++i) {
        assert(debug.x[i] == (i < ARCH_FRAME_REGISTERS ? i + 1 : 0));
    }
    for (unsigned i = 0; i < sizeof(core.registers) / sizeof(core.registers[0]); ++i) {
        assert(core.registers[i] == (i < ARCH_FRAME_REGISTERS ? i + 1 : 0));
    }
    assert(debug.pc == 42);
}

int main(void)
{
    test_register_export();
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
    assert(table == physical + 0x27);
    assert(read == (nx | (physical + 0x25)) && write == (nx | (physical + 0x67)));
    assert(execute == physical + 0x25 && huge == (nx | (physical + 0xe7)));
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
