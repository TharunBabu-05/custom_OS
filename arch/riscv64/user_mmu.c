/* Sv39 uses the board's normal RAM memory type for user pages. */
#include "virt.h"
#include "user_mmu.h"

#define PAGE 4096ULL
#define ADDRESS_MASK (ARCH_PTE_ADDRESS_MASK << ARCH_PTE_ADDRESS_SHIFT)

static uint64_t user_leaf_descriptor(uint64_t physical, enum user_page_kind kind, bool writeback)
{
    (void)writeback; /* The pool still restricts which frames the caller can map. */
    return arch_user_pte_map(physical, kind == USER_PAGE_RW, kind == USER_PAGE_RX, false);
}

#include "../shared/user_mmu_tree.inc"

void mmu_switch_context(uint64_t root)
{
    uint64_t physical = root & MMU_OUTPUT_MASK;
    uint64_t asid = root >> 48;
    rv_satp(root ? RV_SATP_SV39 | (asid << 44) | (physical >> 12) : 0);
}

enum { SBI_RFENCE = 0x52464e43, SBI_REMOTE_FENCE_I = 0, SBI_REMOTE_SFENCE_VMA = 1 };

void mmu_tlb_sync(void)
{
    __asm__ volatile("fence rw,rw; sfence.vma" ::: "memory");
    unsigned peers = rv_smp_peer_mask();
    if (peers && rv_sbi_call4(SBI_RFENCE, SBI_REMOTE_SFENCE_VMA, peers, 0, 0, 0)) {
        rv_fail("SBI remote address-space flush");
    }
}

void mmu_invalidate_asid(uint16_t asid)
{
    /* Use a full flush until the platform qualifies hardware ASID widths. */
    (void)asid;
    mmu_tlb_sync();
}

void mmu_clean_user_code(uint64_t physical)
{
    (void)physical;
    __asm__ volatile("fence rw,rw" ::: "memory");
}

void mmu_publish_user_code(void)
{
    __asm__ volatile("fence rw,rw; fence.i" ::: "memory");
    unsigned peers = rv_smp_peer_mask();
    if (peers && rv_sbi(SBI_RFENCE, SBI_REMOTE_FENCE_I, peers, 0, 0)) { rv_fail("SBI remote instruction fence"); }
}

static void audit_level(
    const uint64_t *table, unsigned level, uint64_t base, uint64_t first, uint64_t end, struct user_mmu_audit *out)
{
    ++out->tables;
    const unsigned shift = 12 + level * 9;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table[i], address = base + ((uint64_t)i << shift);
        if (!arch_user_pte_valid(entry)) { continue; }
        if (!arch_user_pte_is_block(entry)) {
            uint64_t child = arch_user_pte_physical(entry);
            if (level && child) {
                audit_level((const uint64_t *)(uintptr_t)child, level - 1, address, first, end, out);
            }
            continue;
        }
        uint64_t pages = UINT64_C(1) << (shift - 12);
        if (!(entry & (UINT64_C(1) << 4))) { /* U */
            out->kernel_pages += pages;
            continue;
        }
        out->el0_pages += pages;
        if (address < first || address + (pages << 12) > end) { out->el0_outside += pages; }
        if (arch_user_pte_writable(entry) && arch_user_pte_executable(entry)) { out->el0_wx += pages; }
    }
}

void user_mmu_audit(uint64_t root_physical, uint64_t user_first, uint64_t user_end, struct user_mmu_audit *out)
{
    *out = (struct user_mmu_audit){0};
    if (root_physical) { audit_level((const uint64_t *)(uintptr_t)root_physical, 2, 0, user_first, user_end, out); }
}
