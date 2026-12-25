#ifndef OS_MMU_H
#define OS_MMU_H
#include "memory.h"
#define MMU_VA_LIMIT (1ULL << 39)
#define MMU_MAIR 0xff4400ULL /* Device-nGnRnE, Normal NC, Normal WB. */
#define MMU_OUTPUT_MASK 0x0000fffffffff000ULL
/* The heap arena fills one L1 slot. With OUROS_KASLR (task 538) the boot
 * CPU picks a free slot in [MMU_HEAP_SLOT_MIN, MMU_HEAP_SLOT_DEFAULT] from
 * the boot entropy; otherwise, as on Pi images, it stays at the default.
 * Every allowed slot keeps bit 38 set, which vectors.S tests. */
#define MMU_HEAP_SLOT_DEFAULT 509u
#define MMU_HEAP_SLOT_MIN 384u
extern uint64_t mmu_heap_base_va;
#define MMU_HEAP_BASE mmu_heap_base_va
#define MMU_HEAP_SIZE (1ULL << 30)
/* Kernel stacks occupy the top 64 MiB of the heap arena (arch/aarch64/context/kernel_stack.c). */
#define MMU_KSTACK_SIZE (64ULL << 20)
#define MMU_KSTACK_BASE (MMU_HEAP_BASE + MMU_HEAP_SIZE - MMU_KSTACK_SIZE)
enum { MMU_MAX_REGIONS = 64, MMU_TABLE_PAGES = 32 };
enum mmu_kind { MMU_NONE, MMU_RW, MMU_RX, MMU_RO, MMU_DEVICE, MMU_WB, MMU_RX_WB };
enum mmu_profile { MMU_QEMU, MMU_PI5, MMU_BCM283X };
enum mmu_result { MMU_OK, MMU_ARGUMENT, MMU_RAM, MMU_OVERLAP, MMU_LIMIT, MMU_TABLE_FULL, MMU_CPU, MMU_STATE };
struct mmu_region {
    uint64_t base, size;
    enum mmu_kind kind;
};
struct mmu_plan {
    struct mmu_region regions[MMU_MAX_REGIONS];
    unsigned count;
};
struct mmu_layout {
    uint64_t text_start, text_end, rodata_end, kernel_end, guard, stack_bottom, stack_top;
    uint64_t tables, dtb, dtb_bytes;
    uint64_t task_base;
    unsigned task_count;
    uint64_t dma_scratch;
    bool cache_text;
    struct memory_range cpu_bss;
};
struct mmu_tables {
    _Alignas(4096) uint64_t entries[MMU_TABLE_PAGES][512];
    uint64_t physical;
    unsigned used;
    bool ready;
};
struct mmu_translation {
    uint64_t physical, descriptor;
    enum mmu_kind kind;
    unsigned level;
};
struct mmu_fault_expect {
    bool armed, write, execute, translation;
    uintptr_t pc, address, resume;
    unsigned ec; /* Nonzero: match this exception class instead (task 564). */
    bool any_pc;
};
/* Set the GP bit on executable kernel pages built after this (task 564). */
void mmu_guard_text(bool guarded);
/* Branch protection (task 564): CPU support, and the kernel's instruction
 * key A. The boot CPU draws it (boot=true); secondaries read the same key.
 * False when PAC is unsupported or not built in. */
bool branch_pac_supported(void);
bool branch_bti_supported(void);
bool branch_protection_key(uint64_t key[2], bool boot);
void arch_pac_enable(uint64_t key_lo, uint64_t key_hi);
/* Pure bounded identity-map policy and descriptor construction, host-testable.
 * A failed plan preserves output; failed table builds are marked not ready.
 * Tables are built before activation and remain immutable afterward. */
enum mmu_result
mmu_plan_make(const struct memory_map *, enum mmu_profile, const struct mmu_layout *, struct mmu_plan *);
enum mmu_result mmu_tables_build(struct mmu_tables *, uint64_t physical, const struct mmu_plan *);
bool mmu_lookup(const struct mmu_tables *, uint64_t virtual_address, struct mmu_translation *);
uint64_t mmu_page_descriptor(uint64_t physical, enum mmu_kind);
bool mmu_plan_range(const struct mmu_plan *, uint64_t base, size_t bytes, enum mmu_kind);
bool mmu_cpu_config(uint64_t mmfr0, uint64_t largest_end, uint64_t *tcr);
bool mmu_fault_matches(const struct mmu_fault_expect *, uint64_t esr, uintptr_t pc, uintptr_t far);
const char *mmu_result_text(enum mmu_result);
const char *mmu_kind_text(enum mmu_kind);
/* AArch64 runtime with explicit activation via startup or the monitor. */
bool mmu_enabled(void);
bool mmu_test_permissions(void);
bool mmu_ensure_enabled(void);
bool mmu_enable_secondary(void);
bool mmu_writeback_active(void);
bool mmu_writeback_buffer(uint64_t physical, size_t bytes);
/* Install a shared heap subtree before publishing the first TTBR0 root.
 * The runtime map/release operations are serialized by the heap lock. */
bool mmu_heap_prepare(uint64_t root[512]);
/* Where the boot entropy for the heap slot came from: fixed, rndr, rng-seed or timer. */
const char *mmu_heap_entropy(void);
enum mmu_heap_result { MMU_HEAP_OK, MMU_HEAP_UNAVAILABLE, MMU_HEAP_CORRUPT };
enum mmu_heap_result mmu_heap_map(unsigned pages, uintptr_t *base);
enum mmu_heap_result mmu_heap_map_guarded(unsigned pages, uintptr_t *base);
/* Map fresh pages at an exact address in the kernel stack region. */
enum mmu_heap_result mmu_heap_map_at(uintptr_t base, unsigned pages);
bool mmu_heap_unmap(uintptr_t base, unsigned pages);
/* A writable arena alias of one existing physical page, which unaliasing
 * never frees: the boot rewrites read-only kernel table pages through it
 * when it seals ro_after_init data (task 564). */
enum mmu_heap_result mmu_heap_alias(uint64_t physical, uintptr_t *base);
bool mmu_heap_unalias(uintptr_t base);
/* Map the ro_after_init section read-only (task 564); pages sealed, or -1
 * when the MMU is off or a descriptor is not a 4 KiB page. */
int mmu_seal_ro_after_init(void);
unsigned mmu_heap_table_pages(void);
/* Global-map changes still require the flushing root switch. */
void mmu_switch_root(uint64_t ttbr0);
/* TCR.AS=0 and TCR.A1=0. Kernel uses tag 0, private mappings use nG. */
static inline uint64_t mmu_tagged_root(uint64_t physical, uint16_t asid) { return physical | ((uint64_t)asid << 48); }
/* 16 when TCR_EL1.AS is set (task 541), else 8. */
unsigned mmu_asid_bits(void);
void mmu_switch_context(uint64_t ttbr0);
void mmu_invalidate_asid(uint16_t asid);
/* Invalidate stage-1 translations for the shared EL1 regime on all cores. */
void mmu_tlb_sync(void);
bool mmu_dma_compatible(void);
bool mmu_dma_buffer(uint64_t physical, size_t bytes);
bool mmu_device_mapped(uint64_t base, size_t bytes);
/* PSTATE for a synthetic exception return to the EL1h scheduler. */
uint64_t mmu_kernel_return_pstate(void);
/* Boot CPU only. The callback may access a verified MMIO span until it returns.
 * IRQs are masked and the callback must not schedule or change translation roots. */
bool mmu_device_window(uint64_t physical, size_t bytes, void (*access)(uintptr_t, void *), void *context);
bool mmu_user_page(uint64_t physical);
/* Zero one exclusively owned Normal-WB page with DC ZVA when supported.
 * Returns the block length used, or zero without modifying memory. */
unsigned mmu_zero_cacheable_page(uint64_t physical);
/* Only the exclusively owned WB scratch page is eligible. While active,
 * callers must serialize device ownership and keep boot-CPU IRQs masked. */
unsigned mmu_dma_cache_begin(uint64_t physical);
void mmu_dma_cache_handoff(uint64_t physical, unsigned stride);
void mmu_dma_cache_receive(uint64_t physical, unsigned stride);
void mmu_dma_cache_end(uint64_t physical, unsigned stride, bool quiesced);
/* Clean a loaded WB executable page, then publish the image before dispatch. */
void mmu_clean_user_code(uint64_t physical);
void mmu_publish_user_code(void);
void mmu_setup(const char *board, uintptr_t dtb, bool cache_text);
bool mmu_command(const char *line);
uintptr_t mmu_handle_probe_abort(uint64_t esr, uintptr_t pc, uintptr_t far);

/* The boot CPU owns allocation and PTE writes. Every attached CPU
 * must acknowledge restoring its root or be off before release. */
enum mmu_smp_check { MMU_SMP_FIRST, MMU_SMP_UNMAPPED, MMU_SMP_SECOND, MMU_SMP_RESTORE };
bool mmu_smp_prepare(void);
void mmu_smp_publish(bool second);
bool mmu_smp_observe(enum mmu_smp_check);
bool mmu_smp_restore(void);
bool mmu_smp_release(void);
#endif
