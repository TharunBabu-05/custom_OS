#ifndef OUROS_USER_VM_H
#define OUROS_USER_VM_H
#include "user_mmu.h"
#include "futex_queue.h"

#if defined(OUROS_ARCH_RISCV64)
/* Sv39 slot 2 contains the RV64 kernel's identity-mapped RAM. */
#define USER_MMAP_BASE (USER_VA_BASE + (2ULL << 30))
#ifdef OUROS_RV64_SHARED_CORE
_Static_assert(APP_LARGE_BASE == USER_MMAP_BASE, "RV64 large ELF mappings must use the shared VM arena");
#endif
#elif defined(OUROS_ARCH_X86_64)
/* PDPT slots 5 and 6 contain storage and USB MMIO. */
#define USER_MMAP_BASE (USER_VA_BASE + (3ULL << 30))
#else
#define USER_MMAP_BASE (USER_VA_BASE + (1ULL << 30))
#endif
#define USER_MMAP_SIZE (1ULL << 30)
struct user_vma;
struct user_vm_leaf;
struct user_vm_block;
struct user_vm_io_pins {
    struct user_vm_io_pins *next;
    uint64_t ring_address;
    unsigned count;
    uint64_t pages[34];
};
struct user_vm_usage {
    uint64_t resident, shared, dirty, swapped;
};
struct user_vm_space {
    struct user_vma *areas;
    struct user_vma *index; /* AVL tree of the same areas by start (task 539) */
    struct user_vm_leaf *leaves;
    struct user_vm_block *blocks;
    struct user_vm_block *pending; /* a 2 MiB block still being zeroed */
    struct user_vm_io_pins *io_pins;
    uint64_t *middle;
    unsigned resident, swapped, table_pages;
    unsigned reclaim_leaf, reclaim_offset;
    unsigned pending_bytes;
};
void user_vm_usage(const struct user_vm_space *, struct user_vm_usage *);
/* Bytes of address space the regions cover (RLIMIT_AS, task 551). */
uint64_t user_vm_mapped_bytes(const struct user_vm_space *);
/* Transparent 2 MiB blocks for large private anonymous areas (task 541). */
struct user_vm_thp_stats {
    bool enabled;
    uint64_t blocks, splits, fallbacks, collapses, reclaim_splits;
};
void user_vm_set_thp(bool enabled);
/* Split every transparent block into pages (before fork, task 567). */
bool user_vm_split_transparent(struct user_vm_space *, uint16_t asid);
/* Collapse up to budget fully populated 2 MiB slots into blocks. The address
 * space must be quiesced; returns how many were collapsed. */
unsigned user_vm_collapse(struct user_vm_space *, uint16_t asid, unsigned budget);
struct user_vm_thp_stats user_vm_thp_stats(void);
/* The boot CPU edits quiesced process address spaces. This slot is shared
 * with a replacement root only during publication of that process's tables. */
bool user_vm_install(const struct user_vm_space *, uint64_t root[512]);
bool user_vm_access(const struct user_vm_space *, uint64_t address, bool write);
bool user_vm_executable(const struct user_vm_space *, uint64_t address);
bool user_vm_lookup(const struct user_vm_space *, uint64_t address, struct user_translation *);
bool user_vm_new_anon_page(const struct user_vm_space *, uint64_t address, bool write);
typedef void (*user_vm_emit_range)(uint64_t first, uint64_t end, unsigned protection, bool shared, void *);
void user_vm_ranges(const struct user_vm_space *, user_vm_emit_range, void *);
bool user_vm_shared_word(const struct user_vm_space *, uint64_t address, bool write, struct shared_word *);
bool user_vm_private_word(const struct user_vm_space *, uint64_t address, bool write);
int64_t user_vm_map(
    struct user_vm_space *, uint64_t *root, uint64_t address, uint64_t bytes, uint64_t protection, uint64_t flags,
    uint64_t owner, uint64_t handle, uint64_t offset, bool allow_write);
bool user_vm_load_segment(
    struct user_vm_space *, uint64_t *root, const struct app_segment *, const unsigned char *file, bool share);
bool user_vm_load_cached_segment(
    struct user_vm_space *, uint64_t *root, const struct app_segment *, const unsigned char *file, bool share,
    unsigned inode, uint64_t revision);
unsigned user_vm_image_shared(unsigned *references);
/* PARTIAL: part of a new 2 MiB block was zeroed and nothing was mapped yet;
 * the access must be retried (a user access simply faults again).
 * user_vm_fault() retries until the page is mapped. */
enum user_vm_fault_result {
    USER_VM_FAULT_DENIED,
    USER_VM_FAULT_OK,
    USER_VM_FAULT_NO_PAGES,
    USER_VM_FAULT_QUOTA,
    USER_VM_FAULT_PARTIAL
};
enum user_vm_fault_result user_vm_fault_accounted(
    struct user_vm_space *, uint64_t *root, uint16_t asid, uint64_t address, bool write, unsigned available);
enum user_vm_fault_result user_vm_fault(
    struct user_vm_space *, uint64_t *root, uint16_t asid, uint64_t page, bool write, unsigned available_pages);
bool user_vm_reclaim(struct user_vm_space *, uint16_t asid, uint64_t skip, bool age);
void user_vm_touch(struct user_vm_space *, uint16_t asid, uint64_t address);
bool user_vm_restore_disk(struct user_vm_space *, uint16_t asid);
bool user_vm_discardable(const struct user_vm_space *);
/* Both address spaces and physical page ownership must be stable. A zero
 * destination only checks eligibility. The PMM owns the destination frame. */
bool user_vm_move_page(struct user_vm_space *, uint16_t asid, uint64_t source, uint64_t destination);
int64_t user_vm_protect(struct user_vm_space *, uint16_t asid, uint64_t address, uint64_t bytes, uint64_t protection);
int64_t user_vm_unmap(struct user_vm_space *, uint64_t *root, uint16_t asid, uint64_t address, uint64_t bytes);
int64_t user_vm_sync(const struct user_vm_space *, uint64_t address, uint64_t bytes);
bool user_vm_sync_files(const struct user_vm_space *);
/* Call after retiring the ASID. A staged space that has never run can
 * drop its references without writing back pages owned by the parent. */
bool user_vm_destroy(struct user_vm_space *, bool writeback);
bool user_vm_restrict(struct user_vm_space *, uint16_t asid);
bool user_vm_clone(struct user_vm_space *, uint64_t *root, const struct user_vm_space *source);
bool user_vm_external(const struct user_vm_space *);
/* Task 579: only private anonymous areas, none of them swapped out. */
bool user_vm_plain_anonymous(const struct user_vm_space *);
void user_vm_cow_parent(struct user_vm_space *, uint16_t asid);
unsigned user_vm_merge(struct user_vm_space *, uint16_t, struct user_vm_space *, uint16_t);
unsigned user_vm_owned_pages(const struct user_vm_space *const *, unsigned count);
/* Mark every space in the accounting group, then clear the marks. */
unsigned user_vm_mark_owned(const struct user_vm_space *, bool mark);
/* Check every resident page against its page frame (task 532): it must be a
 * live user frame. Returns the pages checked and adds mismatches to *bad. */
unsigned user_vm_audit_frames(const struct user_vm_space *, unsigned *bad);

/* Shared memory objects (task 578). An object starts empty with one
 * reference; every mapping takes another. Shrinking a mapped object is
 * refused with EBUSY. The release hook hears each object's destruction. */
struct user_shm;
#define USER_SHM_MAX_BYTES (64ULL << 20)
struct user_shm *user_shm_create(void);
bool user_shm_get(struct user_shm *);
bool user_shm_put(struct user_shm *);
uint64_t user_shm_bytes(const struct user_shm *);
int64_t user_shm_resize(struct user_shm *, uint64_t bytes);
void user_shm_set_release(void (*)(const void *identity));
int64_t user_vm_map_shm(
    struct user_vm_space *, uint64_t *root, uint64_t address, uint64_t bytes, uint64_t protection, uint64_t flags,
    struct user_shm *, uint64_t offset, bool writable);
/* As user_vm_shared_word, but only inside a shared memory object. */
bool user_vm_shm_word(const struct user_vm_space *, uint64_t address, bool write, struct shared_word *);

static inline bool user_mmap_address(uint64_t va)
{ return va >= USER_MMAP_BASE && va - USER_MMAP_BASE < USER_MMAP_SIZE; }
#endif
