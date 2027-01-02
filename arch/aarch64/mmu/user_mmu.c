/* AArch64 4 KiB stage-1 user leaves, Normal-NC AttrIndx 1 or WB AttrIndx 2. See Arm DDI0487
 * stage-1 table descriptors: AP=01 EL0 RW, AP=11 EL0 RO; PXN denies EL1
 * execution of user pages, UXN denies EL0 execution of data/stack pages. */
#include "user_mmu.h"
#include "arch.h"
#define PAGE 4096ULL
#define ADDRESS_MASK 0x0000fffffffff000ULL
#define AF (1ULL << 10)
#define NG (1ULL << 11)
#define PXN (1ULL << 53)
#define UXN (1ULL << 54)
static uint64_t user_leaf_descriptor(uint64_t physical, enum user_page_kind kind, bool writeback)
{
    return physical | 3ULL | AF | NG | PXN | (3ULL << 8) | ((writeback ? 2ULL : 1ULL) << 2) | (1ULL << 6) |
        (kind == USER_PAGE_RW ? UXN : (1ULL << 7) | (kind == USER_PAGE_RX ? 0 : UXN));
}
#include "../../shared/user_mmu_tree.inc"

/* Stage 1, 4 KiB granule, 39-bit TTBR0: L1 1 GiB, L2 2 MiB, L3 4 KiB. A
 * table's APTable[0] (bit 61) denies EL0 below it; AP[1] (bit 6) grants EL0
 * access to a block or page, AP[2] (bit 7) makes it read-only, and UXN
 * (bit 54) or UXNTable (bit 60) forbids EL0 execution. */
static void audit_level(
    const uint64_t *table, unsigned level, uint64_t base, bool el0_denied, bool uxn_table, uint64_t user_first,
    uint64_t user_end, struct user_mmu_audit *out)
{
    ++out->tables;
    unsigned shift = level == 1 ? 30 : level == 2 ? 21 : 12;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table[i], address = base + ((uint64_t)i << shift);
        if (!(entry & 1)) { continue; }
        if (level < 3 && (entry & 2)) {
            audit_level(
                (const uint64_t *)(uintptr_t)(entry & 0x0000fffffffff000ULL), level + 1, address,
                el0_denied || (entry >> 61 & 1), uxn_table || (entry >> 60 & 1), user_first, user_end, out);
            continue;
        }
        if (level == 3 && !(entry & 2)) { continue; }
        uint64_t pages = 1ULL << (shift - 12);
        bool el0 = !el0_denied && (entry >> 6 & 1), writable = !(entry >> 7 & 1);
        bool executable = !uxn_table && !(entry >> 54 & 1);
        if (!el0) {
            out->kernel_pages += pages;
            continue;
        }
        out->el0_pages += pages;
        if (address < user_first || address + (pages << 12) > user_end) { out->el0_outside += pages; }
        if (writable && executable) { out->el0_wx += pages; }
    }
}

void user_mmu_audit(uint64_t root_physical, uint64_t user_first, uint64_t user_end, struct user_mmu_audit *out)
{
    *out = (struct user_mmu_audit){0};
    if (root_physical) {
        audit_level((const uint64_t *)(uintptr_t)root_physical, 1, 0, false, false, user_first, user_end, out);
    }
}
