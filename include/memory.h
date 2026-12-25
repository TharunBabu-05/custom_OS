#ifndef OS_MEMORY_H
#define OS_MEMORY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096ULL
#define PMM_ADDRESS_LIMIT (32ULL * 1024 * 1024 * 1024)
#define PMM_BITMAP_BYTES (PMM_ADDRESS_LIMIT / PAGE_SIZE / 8)
enum { PMM_BUDDY_MAX_ORDER = 10, PMM_FRAME_BYTES = 16 };
enum { MEMORY_MAX_RAM = 16, MEMORY_MAX_RESERVED = 64, MEMORY_MAX_USABLE = 128 };
enum page_pool { PAGE_POOL_DMA, PAGE_POOL_HEAP, PAGE_POOL_USER, PAGE_POOL_COUNT };
enum { PAGE_POOL_PAGES = 128, PAGE_POOL_USER_PAGES = 1024, PAGE_POOL_ALIGNMENT_PAGES = 64 };
struct memory_range {
    uint64_t base, size;
};
struct memory_reservation {
    struct memory_range range;
    const char *reason;
};
struct memory_map {
    struct memory_range ram[MEMORY_MAX_RAM];
    struct memory_reservation reserved[MEMORY_MAX_RESERVED];
    unsigned ram_count, reserved_count;
    uint32_t dtb_size;
    uint64_t ram_bytes;
    struct memory_range framebuffer; /* page-rounded, reserved before allocation */
    struct memory_range pools[PAGE_POOL_COUNT];
};
struct page_stats {
    uint64_t ram_bytes, managed_pages, free_pages, allocated_pages;
    uint64_t peak_allocated_pages, exhausted_allocations;
    uint64_t buddy_pages_allocated, buddy_pages_released;
    unsigned usable_ranges, cached_pages;
    bool ready;
    /* Refused frees: of a free page (double free) or of a shared page. */
    uint64_t bad_frees, last_bad_free;
};
/* A bounded DTB v17 memory/reservation reader. Output changes only on success. */
bool fdt_read_memory(const void *blob, size_t available, struct memory_map *out);
/* The platform handoff additionally refuses overlapping RAM declarations. */
bool fdt_read_boot_memory(const void *blob, size_t available, struct memory_map *out);
bool memory_reserve(struct memory_map *map, uint64_t base, uint64_t size, const char *reason);
bool memory_normalize(struct memory_map *map);
/* Occupancy bitmap followed by links for whole RAM pages below the cap. */
size_t memory_pmm_workspace_bytes(const struct memory_map *);
/* Reserve the workspace in one normalized RAM bank. Map and output change
 * only on success. */
bool memory_claim_pmm(struct memory_map *, uint64_t *physical);
bool memory_claim_cache_pools(struct memory_map *);
bool memory_claim_user_pool(struct memory_map *);
/* Initialize once on the boot CPU, before publishing the allocator. */
bool pages_init(const struct memory_map *map, void *workspace, size_t bytes);
/* Boot CPU only, after the shared MMU profile is active and before CPU_ON.
 * The buddy lists serialize across cores. Local magazine hits bypass that
 * lock. Hard IRQ handlers do not allocate pages. */
void pages_enable_smp(void);
/* True when the shared PMM lock uses the exclusive monitor on a WB word. */
bool pages_lock_atomic(void);
struct page_magazine_stats {
    uint64_t alloc_hits, free_hits, refills, drained;
    unsigned cached;
    bool enabled;
};
struct page_magazine_stats pages_magazine_stats(unsigned slot);
/* Release cached backing in one slot. Offlining also forgets live entries
 * after that CPU is verified off. Live pages keep their normal PMM owners. */
void pages_magazine_drain(unsigned slot, bool offline);
bool page_alloc(uint64_t *physical);
/* Clear one owned RAM page through the kernel identity mapping. */
unsigned page_zero(uint64_t physical);
bool page_alloc_run(unsigned count, uint64_t *physical);
/* Alignment is a power of two in pages. The output changes on success. */
bool page_alloc_aligned(unsigned count, unsigned alignment, uint64_t *physical);
/* A physical byte window. Only whole pages inside it qualify. A nonzero
 * boundary is a power of two in pages that a run must not cross. */
bool page_alloc_window(
    unsigned count, unsigned alignment, unsigned boundary, struct memory_range window, uint64_t *physical);
enum { PAGE_COMPACT_MAX = 64 };
struct page_move_ops {
    bool (*movable)(void *context, uint64_t physical);
    void (*relocate)(void *context, uint64_t source, uint64_t destination);
};
/* Reserve an exact general-RAM run by moving eligible resident pages.
 * Call with owners quiesced. Callbacks run under the PMM lock and cannot
 * allocate, free, or fail relocation after confirming eligibility. */
bool page_compact_run(uint64_t base, unsigned count, const struct page_move_ops *, void *context, unsigned *moved);
/* With dedicated pools, allocations may only use the requested pool.
 * The default profile uses general pages within the requested window. */
bool page_pool_alloc(enum page_pool, unsigned count, struct memory_range window, uint64_t *physical);
struct memory_range page_pool_range(enum page_pool);
struct page_layout {
    uint64_t managed, free, runs, largest;
};
/* Physical address zones are independent of the cache-policy pools. */
enum page_zone { PAGE_ZONE_DMA32, PAGE_ZONE_HIGH, PAGE_ZONE_COUNT };
struct page_zone_info {
    uint64_t ram_pages, reserved_pages, managed_pages, free_pages, cached_pages;
};
bool page_zone_info(enum page_zone, struct page_zone_info *);
bool page_zone_alloc(enum page_zone, unsigned count, unsigned alignment, uint64_t *physical);
struct page_layout page_window_layout(struct memory_range window);
struct page_layout page_pool_layout(enum page_pool);
bool page_monitor_command(const char *line);
bool page_free(uint64_t physical);
/* Every managed page has a frame record (task 532): reference count, kind
 * and owner, next to its buddy links. Allocation sets one reference and the
 * kind of the page's pool; callers that know better retag the pages. */
enum page_kind {
    PAGE_KIND_FREE,
    PAGE_KIND_KERNEL,
    PAGE_KIND_USER,
    PAGE_KIND_TABLE,
    PAGE_KIND_HEAP,
    PAGE_KIND_DMA,
    PAGE_KIND_CACHE,
    PAGE_KIND_COUNT
};
struct page_frame_info {
    unsigned refs;
    enum page_kind kind;
    uint32_t owner;
};
bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner);
/* Reclaim (task 534). Watermarks apply to the general zone (managed pages
 * outside the DMA, heap and user pools, which have their own reserves):
 * min 1/64, low 1/32, high 1/16 of its pages. A shrinker frees up to the given number of
 * reclaimable pages and returns how many it freed; it must not be called
 * with the PMM lock held. An allocation that would take free memory below
 * the min watermark first reclaims (direct reclaim, bounded); the kernel
 * loop calls page_reclaim_service(), which reclaims from below the low
 * watermark back up to the high one. */
typedef unsigned (*page_shrinker)(unsigned pages);
/* Returns the shrinker it replaces. */
page_shrinker page_reclaim_register(page_shrinker);
struct page_reclaim_stats {
    uint64_t min, low, high, lowest_free, free;
    uint64_t direct_runs, direct_pages, background_runs, background_pages, direct_failures, user_refusals;
};
struct page_reclaim_stats page_reclaim_stats(void);
/* A page for user memory: like page_alloc(), but the general zone's last
 * min-watermark pages stay with the kernel, so swapping user pages out
 * (which needs kernel memory) can always make progress (task 535). */
bool page_alloc_user(uint64_t *physical);
void page_reclaim_service(void);
bool page_reclaim_wanted(void);
bool page_frame_info(uint64_t physical, struct page_frame_info *out);
/* Reference-counted user backing. The allocation owns the initial reference.
 * Retain/release run from the kernel root. The last release clears the page. */
bool page_retain(uint64_t physical);
unsigned page_references(uint64_t physical);
bool page_release_user(uint64_t physical);
unsigned page_shared_count(void);
/* The caller owns the entire run. Validate all pages before freeing any. */
bool page_free_run(uint64_t physical, unsigned count);
struct page_stats pages_stats(void);
/* Audit buddy lists and backing bitmap under the PMM lock. Cached magazine
 * pages remain allocated in this view. Order counts exclude magazines. */
struct page_audit {
    uint64_t free_blocks[PAGE_POOL_COUNT + 1][PMM_BUDDY_MAX_ORDER + 1];
    uint64_t buddy_free_pages, bitmap_free_pages;
    unsigned largest_order;
    uint64_t kind_pages[PAGE_KIND_COUNT], shared_pages, cached_frames, general_free;
};
bool pages_audit(struct page_audit *out);
void memory_boot_init(uintptr_t dtb, const char *board, uint64_t console, bool cache_requested, bool cache_user);
bool memory_boot_map(struct memory_map *out);
void memory_print_info(void);
void memory_print_map(void);
void memory_print_zones(void);
bool memory_page_test(void);
#endif
