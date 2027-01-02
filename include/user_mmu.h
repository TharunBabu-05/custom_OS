#ifndef OS_USER_MMU_H
#define OS_USER_MMU_H
#include "elf_app.h"
#include "memory.h"

#define USER_VA_BASE APP_VA_BASE
#define USER_STACK_TOP (USER_VA_BASE + 0x600000ULL)
#define USER_STACK_BASE (USER_STACK_TOP - 0x4000ULL)
#define USER_STACK_LIMIT (USER_STACK_TOP - 0x10000ULL)
#ifdef OUROS_RV64_SHARED_CORE
#define USER_HEAP_BASE (USER_VA_BASE + APP_LEGACY_IMAGE_PAGES * APP_PAGE_BYTES)
#else
#define USER_HEAP_BASE (USER_VA_BASE + 0x20000ULL)
#endif
#define USER_VM_BASE (USER_VA_BASE + 0x200000ULL)
#define USER_HEAP_ASLR_BASE (USER_VA_BASE + 0x400000ULL)
#define USER_STACK_ASLR_BASE (USER_VA_BASE + 0x800000ULL)
enum { USER_ASLR_SLOTS = 256 };
enum {
    USER_IMAGE_PAGES = APP_LEGACY_IMAGE_PAGES,
    USER_STACK_PAGES = (USER_STACK_TOP - USER_STACK_LIMIT) / PAGE_SIZE,
    USER_STACK_INITIAL_PAGES = (USER_STACK_TOP - USER_STACK_BASE) / PAGE_SIZE,
    USER_HEAP_PAGES = 16,
    USER_VM_REGIONS = 4,
    USER_VM_REGION_PAGES = 32,
    USER_VM_MAPPED_PAGES = 48,
    USER_MAPPING_LIMIT = USER_IMAGE_PAGES + USER_STACK_PAGES + USER_HEAP_PAGES + USER_VM_MAPPED_PAGES,
    USER_LEAF_LIMIT = 8
};
enum user_page_kind { USER_PAGE_RX, USER_PAGE_RO, USER_PAGE_RW, USER_PAGE_COW };
enum user_mmu_result {
    USER_MMU_OK,
    USER_MMU_ARGUMENT,
    USER_MMU_ADDRESS,
    USER_MMU_COLLISION,
    USER_MMU_PERMISSION,
    USER_MMU_MEMORY,
    USER_MMU_RELEASE
};
struct user_mapping {
    uint64_t virtual_address, physical;
    enum user_page_kind kind;
};
struct user_table_page {
    uint64_t physical;
    uint64_t *entries;
};
struct user_table_ops {
    bool (*allocate)(struct user_table_page *);
    bool (*release)(uint64_t physical);
};
struct user_tables {
    struct user_table_page root, directory, middle;
    struct {
        struct user_table_page page;
        unsigned slot;
    } leaves[USER_LEAF_LIMIT];
    struct memory_range writeback;
    unsigned count;
    bool ready;
};
/* The 1 GiB slots live under the hardware root on three-level targets,
 * or in the private PDPT on x86-64. */
static inline uint64_t *user_mmu_directory(const struct user_tables *t)
{ return t->directory.entries ? t->directory.entries : t->root.entries; }
struct user_translation {
    uint64_t physical, descriptor;
    enum user_page_kind kind;
};
static inline bool user_vm_address(uint64_t address)
{ return address >= USER_VM_BASE && address - USER_VM_BASE < USER_VM_REGIONS * USER_VM_REGION_PAGES * PAGE_SIZE; }
/* Build a fresh private subtree under the verified EL1 root. Page callbacks
 * supply newly owned Normal-NC pages. The caller quiesces users, invalidates
 * tagged translations and publishes the root before dropping the old tree. */
enum user_mmu_result user_mmu_build(
    struct user_tables *, const uint64_t kernel_root[512], const struct user_mapping *, unsigned count,
    struct memory_range writeback, const struct user_table_ops *);
bool user_mmu_release(struct user_tables *, const struct user_table_ops *);
/* Lookup only the private user arena. Inherited kernel mappings deliberately
 * do not count as accessible user mappings. Output changes only on success. */
bool user_mmu_lookup(const struct user_tables *, uint64_t virtual_address, struct user_translation *);
const char *user_mmu_result_text(enum user_mmu_result);
/* vmaudit (task 537): walk a TTBR0 root and count what it maps. EL0 pages
 * must lie in [user_first, user_end) and never be writable and executable
 * at once; kernel_pages counts EL1-only mappings still present in TTBR0
 * (they go away when the kernel moves to TTBR1). */
struct user_mmu_audit {
    uint64_t el0_pages, kernel_pages, el0_outside, el0_wx, tables;
};
void user_mmu_audit(uint64_t root_physical, uint64_t user_first, uint64_t user_end, struct user_mmu_audit *out);
#endif
