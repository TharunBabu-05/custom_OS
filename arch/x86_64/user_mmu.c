/* Four-level user tables under the PC's identity-mapped kernel root. */
#include "arch.h"
#include "mmu.h"
#include "user_vm.h"
#include "x86_platform.h"

#define PAGE 4096ULL
#define ADDRESS_MASK MMU_OUTPUT_MASK
#define USER_MMU_FOUR_LEVELS

static uint64_t user_leaf_descriptor(uint64_t physical, enum user_page_kind kind, bool writeback)
{
    (void)writeback; /* User RAM retains the platform's normal cache attributes. */
    return arch_user_pte_map(physical, kind == USER_PAGE_RW, kind == USER_PAGE_RX, false);
}

#include "../shared/user_mmu_tree.inc"

void mmu_switch_context(uint64_t root)
{
    /* PCID is disabled at boot. Loading CR3 flushes local translations. */
    uint64_t physical = root & MMU_OUTPUT_MASK;
    __asm__ volatile("mov %0,%%cr3" ::"r"(physical) : "memory");
}

void mmu_tlb_sync(void) { x86_tlb_shootdown(0, 0, 0); }

void mmu_invalidate_asid(uint16_t asid)
{
    /* There are no resident PCID contexts to invalidate individually. */
    (void)asid;
    mmu_tlb_sync();
}

struct audit_permissions {
    bool user, write, execute;
};

static void audit_level(
    const uint64_t *table, unsigned level, uint64_t base, struct audit_permissions parent, uint64_t first, uint64_t end,
    struct user_mmu_audit *out)
{
    ++out->tables;
    unsigned shift = 12 + (level - 1) * 9;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table[i];
        if (!arch_user_pte_valid(entry)) { continue; }
        uint64_t address = base + ((uint64_t)i << shift);
        if (level == 4 && i >= 256) { address |= UINT64_C(0xffff000000000000); }
        struct audit_permissions effective = {
            parent.user && (entry & 4), parent.write && arch_user_pte_writable(entry),
            parent.execute && arch_user_pte_executable(entry)};
        if (level > 1 && !arch_user_pte_is_block(entry)) {
            uint64_t child = arch_user_pte_physical(entry);
            if (child) {
                audit_level((const uint64_t *)(uintptr_t)child, level - 1, address, effective, first, end, out);
            }
            continue;
        }
        if (level == 4) { continue; }
        uint64_t bytes = UINT64_C(1) << shift, pages = bytes / PAGE;
        if (!effective.user) {
            out->kernel_pages += pages;
            continue;
        }
        out->el0_pages += pages;
        if (address < first || address >= end || bytes > end - address) { out->el0_outside += pages; }
        if (effective.write && effective.execute) { out->el0_wx += pages; }
    }
}

void user_mmu_audit(uint64_t root_physical, uint64_t first, uint64_t end, struct user_mmu_audit *out)
{
    *out = (struct user_mmu_audit){0};
    if (root_physical) {
        audit_level(
            (const uint64_t *)(uintptr_t)root_physical, 4, 0, (struct audit_permissions){true, true, true}, first, end,
            out);
    }
}
