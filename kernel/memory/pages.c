#include "memory.h"
#include "fault_inject.h"
#include "flight.h"
#include "hardening.h"
#if (defined(__riscv) || defined(__x86_64__)) && !__STDC_HOSTED__
#include <string.h>
unsigned page_zero(uint64_t physical)
{
    memset((void *)(uintptr_t)physical, 0, PAGE_SIZE);
    return 0;
}
#endif
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "cpu.h"
#include "irq.h"
#include "smp_lock.h"
#include "heap.h"
#include "mmu.h"
#include <string.h>

unsigned page_zero(uint64_t physical)
{
    unsigned block = mmu_zero_cacheable_page(physical);
    if (!block) { memset((void *)(uintptr_t)physical, 0, PAGE_SIZE); }
    return block;
}

static bool smp_enabled;
static struct smp_lock page_lock;
struct page_guard {
    uint64_t flags;
    unsigned slot;
};
enum { PCP_CAPACITY = 8, PCP_BATCH = 4 };
#define PCP_CACHED (UINT32_C(1) << 31)
/* The low bits encode PFN+1. A nonzero entry without PCP_CACHED represents
 * a caller-owned page that can be returned locally. A cached page stays
 * marked used in the buddy bitmap until reclaimed under the PMM lock. */
static struct page_magazine {
    uint32_t entries[PCP_CAPACITY];
    uint64_t alloc_hits, free_hits, refills, drained;
    unsigned next;
} __attribute__((aligned(128))) magazines[SMP_LOCK_SLOTS] __attribute__((section(".bss.cpu_only")));
static bool pcp_enabled;

static uint32_t pcp_load(const uint32_t *entry) { return __atomic_load_n(entry, __ATOMIC_ACQUIRE); }

static bool pcp_replace(uint32_t *entry, uint32_t old, uint32_t value)
{ return __atomic_compare_exchange_n(entry, &old, value, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); }

/* Each counter has one writer at a time, on its owning CPU or under the
 * buddy lock. Readers can sample it without touching another CPU's slots. */
static void pcp_count(uint64_t *counter)
{ __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); }

static bool heap_pool_word(const void *word)
{
    struct memory_range heap = page_pool_range(PAGE_POOL_HEAP);
    uint64_t at = (uintptr_t)word;
    return heap.size && at >= heap.base && at - heap.base <= heap.size - sizeof(uint32_t);
}

void pages_enable_smp(void)
{
    /* Set once before the first CPU_ON. Keep early, unmapped boot on the
     * single-owner path. The shared MMU profile is verified by smpstart. */
    if (__atomic_load_n(&smp_enabled, __ATOMIC_RELAXED)) { return; }
    /* With the write-back profile every CPU maps the heap arena Normal-WB
     * inner shareable and runs with its D-cache on (workers that cannot
     * match the boot CPU's cache bits are powered off), so the exclusive
     * monitor is usable there. The word is allocated once and kept. */
    if (mmu_writeback_active()) {
        uint32_t *word = kmalloc(sizeof(*word));
        if (word && (!heap_pool_word(word) || !smp_lock_bind_atomic(&page_lock, word))) { (void)kfree(word); }
    }
    pcp_enabled = mmu_writeback_buffer((uintptr_t)magazines, sizeof(magazines));
    __atomic_store_n(&smp_enabled, true, __ATOMIC_RELEASE);
}

bool pages_lock_atomic(void) { return smp_lock_atomic(&page_lock); }

static struct page_guard page_enter(void)
{
    if (!__atomic_load_n(&smp_enabled, __ATOMIC_RELAXED)) { return (struct page_guard){.slot = SMP_LOCK_SLOTS}; }
    struct page_guard guard = {irq_save(), smp_current_slot()};
    if (!smp_lock_acquire_class(&page_lock, guard.slot, timer_ticks(), timer_frequency(), LOCK_PAGES)) {
        /* A stalled owner can leave a partial allocator update. Never take
         * over its ticket or return a fabricated allocator snapshot. */
        __asm__ volatile("brk #0x42" ::: "memory");
        cpu_halt();
    }
    return guard;
}

static void page_leave(struct page_guard guard)
{
    if (guard.slot == SMP_LOCK_SLOTS) { return; }
    smp_lock_release(&page_lock, guard.slot);
    irq_restore(guard.flags);
}
#else
struct page_guard {
    unsigned unused;
};
static struct page_guard page_enter(void) { return (struct page_guard){0}; }
static void page_leave(struct page_guard guard) { (void)guard; }
#endif

#define BITMAP_WORDS (PMM_ADDRESS_LIMIT / PAGE_SIZE / 64)
static uint64_t *used;
static struct memory_range usable[MEMORY_MAX_USABLE];
static struct memory_range pools[PAGE_POOL_COUNT];
static struct page_stats stats;
static unsigned usable_count;
enum { BUDDY_GENERAL = PAGE_POOL_COUNT, BUDDY_ORDER_SHIFT = 24, BUDDY_PREV_MASK = (1u << BUDDY_ORDER_SHIFT) - 1 };
/* One record per managed page (task 532). Encoded page numbers use zero as
 * the end of a list. The upper byte of previous stores order+1 only at the
 * head of a free buddy block. A free page, or one cached in a per-CPU
 * magazine, has no references and kind PAGE_KIND_FREE. */
struct page_frame {
    uint32_t previous, next;
    uint16_t refs;
    uint8_t kind, flags;
    uint32_t owner;
};
_Static_assert(
    sizeof(struct page_frame) == PMM_FRAME_BYTES && PMM_ADDRESS_LIMIT / PAGE_SIZE <= BUDDY_PREV_MASK,
    "frame workspace and link encoding must cover the physical address cap");
static struct buddy_bank {
    uint32_t first, end;
    struct page_frame *links;
} banks[MEMORY_MAX_RAM];
static unsigned bank_count;
static uint32_t heads[PAGE_POOL_COUNT + 1][PMM_BUDDY_MAX_ORDER + 1];
static unsigned orders[PAGE_POOL_COUNT + 1];
static uint64_t shared_pages, general_free, general_pages;
static uint64_t down(uint64_t n) { return n & ~(PAGE_SIZE - 1); }
static uint64_t up(uint64_t n) { return n > UINT64_MAX - (PAGE_SIZE - 1) ? UINT64_MAX : down(n + PAGE_SIZE - 1); }

static struct page_frame *link_at(uint32_t page)
{
    for (unsigned i = 0; i < bank_count; ++i) {
        if (page >= banks[i].first && page < banks[i].end) { return &banks[i].links[page - banks[i].first]; }
    }
    return NULL;
}

static const struct memory_range *managed_range(uint64_t physical, unsigned count);
static enum page_kind pool_kind(uint32_t page)
{
    const struct memory_range *range = managed_range((uint64_t)page * PAGE_SIZE, 1);
    return range == &pools[PAGE_POOL_DMA] ? PAGE_KIND_DMA
        : range == &pools[PAGE_POOL_HEAP] ? PAGE_KIND_HEAP
        : range == &pools[PAGE_POOL_USER] ? PAGE_KIND_USER
                                          : PAGE_KIND_KERNEL;
}

static void frames_take(uint32_t first, unsigned count)
{
    for (uint32_t page = first; page < first + count; ++page) {
        struct page_frame *frame = link_at(page);
        if (frame) {
            frame->refs = 1;
            frame->kind = (uint8_t)pool_kind(page);
            frame->flags = 0;
            frame->owner = 0;
        }
    }
#ifdef OUROS_KASAN_FULL
    hardening_pages(first, count, true);
#endif
}

static void frames_drop(uint32_t first, unsigned count)
{
    for (uint32_t page = first; page < first + count; ++page) {
        struct page_frame *frame = link_at(page);
        if (frame) {
            frame->refs = 0;
            frame->kind = PAGE_KIND_FREE;
            frame->owner = 0;
        }
    }
#ifdef OUROS_KASAN_FULL
    hardening_pages(first, count, false);
#endif
}

/* A free must hold exactly the one reference of an unshared page. */
static bool frames_releasable(uint64_t physical, unsigned count)
{
    for (uint64_t page = physical / PAGE_SIZE; page < physical / PAGE_SIZE + count; ++page) {
        const struct page_frame *frame = link_at((uint32_t)page);
        if (!frame || frame->refs != 1) {
#ifdef OUROS_KASAN_FULL
            hardening_page_bad_free(page);
#endif
            ++stats.bad_frees;
            stats.last_bad_free = page * PAGE_SIZE;
            return false;
        }
    }
    return true;
}

static void buddy_push(unsigned zone, unsigned order, uint32_t page)
{
    uint32_t *head = &heads[zone][order];
    if (*head) {
        struct page_frame *old = link_at(*head - 1);
        old->previous = (old->previous & ~BUDDY_PREV_MASK) | (page + 1);
    }
    struct page_frame *link = link_at(page);
    link->previous = (order + 1) << BUDDY_ORDER_SHIFT;
    link->next = *head;
    *head = page + 1;
    orders[zone] |= 1u << order;
}

static bool buddy_has(uint32_t page, unsigned order)
{
    const struct page_frame *link = link_at(page);
    return link && (link->previous >> BUDDY_ORDER_SHIFT) == order + 1;
}

static void buddy_remove(unsigned zone, unsigned order, uint32_t page)
{
    struct page_frame *link = link_at(page);
    uint32_t previous = link->previous & BUDDY_PREV_MASK, next = link->next;
    if (previous) {
        link_at(previous - 1)->next = next;
    } else {
        heads[zone][order] = next;
    }
    if (next) {
        struct page_frame *after = link_at(next - 1);
        after->previous = (after->previous & ~BUDDY_PREV_MASK) | previous;
    }
    link->previous = link->next = 0;
    if (!heads[zone][order]) { orders[zone] &= ~(1u << order); }
}

static void buddy_add_span(unsigned zone, uint32_t first, uint32_t end, uint32_t low, uint32_t high)
{
    while (first < end) {
        unsigned order = PMM_BUDDY_MAX_ORDER;
        while ((first & ((1u << order) - 1)) || (1u << order) > end - first) { --order; }
        uint32_t page = first;
        first += 1u << order;
        while (order < PMM_BUDDY_MAX_ORDER) {
            uint32_t other = page ^ (1u << order);
            if (other < low || other + (1u << order) > high || !buddy_has(other, order)) { break; }
            buddy_remove(zone, order, other);
            if (other < page) { page = other; }
            ++order;
        }
        buddy_push(zone, order, page);
    }
}

/* A constrained bitmap search can choose part of one or more buddy blocks.
 * Return the unclaimed prefixes and suffixes to their original zone. */
static void buddy_take_span(unsigned zone, uint32_t first, uint32_t end)
{
    while (first < end) {
        unsigned order = PMM_BUDDY_MAX_ORDER;
        uint32_t block = first & ~((1u << order) - 1);
        while (order && !buddy_has(block, order)) { block = first & ~((1u << --order) - 1); }
        uint32_t limit = block + (1u << order);
        buddy_remove(zone, order, block);
        buddy_add_span(zone, block, first, block, limit);
        buddy_add_span(zone, end, limit, block, limit);
        first = limit;
    }
}

static void change_usage(uint32_t first, uint32_t end, bool allocated)
{
    while (first < end) {
        unsigned shift = first % 64, span = 64 - shift;
        if (span > end - first) { span = end - first; }
        uint64_t mask = (UINT64_MAX >> (64 - span)) << shift;
        if (allocated) {
            used[first / 64] |= mask;
        } else {
            used[first / 64] &= ~mask;
        }
        first += span;
    }
}

static void mark_managed(uint64_t start, uint64_t end, unsigned zone)
{
    stats.managed_pages += (end - start) / PAGE_SIZE;
    uint32_t first = (uint32_t)(start / PAGE_SIZE), stop = (uint32_t)(end / PAGE_SIZE);
    change_usage(first, stop, false);
    buddy_add_span(zone, first, stop, first, stop);
}
static bool add_usable(uint64_t start, uint64_t end)
{
    if (start >= end) { return true; }
    if (usable_count == MEMORY_MAX_USABLE) { return false; }
    usable[usable_count++] = (struct memory_range){start, end - start};
    mark_managed(start, end, BUDDY_GENERAL);
    return true;
}
static bool contains(struct memory_range range, uint64_t base, uint64_t bytes)
{ return base >= range.base && bytes <= range.size && base - range.base <= range.size - bytes; }
static const struct memory_range *managed_range(uint64_t physical, unsigned count)
{
    uint64_t bytes = (uint64_t)count * PAGE_SIZE;
    for (unsigned i = 0; i < usable_count; ++i) {
        if (contains(usable[i], physical, bytes)) { return &usable[i]; }
    }
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) {
        if (contains(pools[i], physical, bytes)) { return &pools[i]; }
    }
    return NULL;
}
static bool admit_pool(const struct memory_map *map, unsigned index)
{
    struct memory_range r = map->pools[index];
    if (!r.size) { return !r.base; }
    unsigned pages = index == PAGE_POOL_USER ? PAGE_POOL_USER_PAGES : PAGE_POOL_PAGES;
    if (!r.base || r.base % (PAGE_POOL_ALIGNMENT_PAGES * PAGE_SIZE) || r.size != pages * PAGE_SIZE ||
        r.base > PMM_ADDRESS_LIMIT - r.size || (index && r.base == pools[0].base)) {
        return false;
    }
    bool present = false;
    for (unsigned i = 0; i < map->ram_count; ++i) { present |= contains(map->ram[i], r.base, r.size); }
    if (!present) { return false; }
    unsigned found = 0;
    for (unsigned i = 0; i < map->reserved_count; ++i) {
        struct memory_range reserved = map->reserved[i].range;
        if (reserved.base == r.base && reserved.size == r.size) {
            ++found;
        } else if (r.base < reserved.base + reserved.size && reserved.base < r.base + r.size) {
            return false;
        }
    }
    if (found != 1) { return false; }
    pools[index] = r;
    mark_managed(r.base, r.base + r.size, index);
    return true;
}
bool pages_init(const struct memory_map *map, void *workspace, size_t bytes)
{
    stats = (struct page_stats){0};
    usable_count = 0;
    bank_count = 0;
    used = NULL;
    shared_pages = general_free = general_pages = 0;
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) { pools[i] = (struct memory_range){0}; }
    size_t needed = memory_pmm_workspace_bytes(map);
    if (!workspace || ((uintptr_t)workspace & 7) || !needed || bytes < needed ||
        map->reserved_count > MEMORY_MAX_RESERVED ||
        (!!map->pools[PAGE_POOL_DMA].size != !!map->pools[PAGE_POOL_HEAP].size) ||
        (map->pools[PAGE_POOL_USER].size && !map->pools[PAGE_POOL_HEAP].size)) {
        return false;
    }
    uint64_t total = 0;
    for (unsigned i = 0; i < map->ram_count; ++i) {
        struct memory_range r = map->ram[i];
        if (total > UINT64_MAX - r.size) { return false; }
        total += r.size;
    }
    for (unsigned i = 0; i < map->reserved_count; ++i) {
        struct memory_range r = map->reserved[i].range;
        if (!r.size || r.base > UINT64_MAX - r.size) { return false; }
    }
    for (unsigned zone = 0; zone <= BUDDY_GENERAL; ++zone) {
        orders[zone] = 0;
        for (unsigned order = 0; order <= PMM_BUDDY_MAX_ORDER; ++order) { heads[zone][order] = 0; }
    }
    struct page_frame *links = (void *)((unsigned char *)workspace + PMM_BITMAP_BYTES);
    for (unsigned i = 0; i < map->ram_count; ++i) {
        uint64_t start = up(map->ram[i].base), end = down(map->ram[i].base + map->ram[i].size);
        if (end > PMM_ADDRESS_LIMIT) { end = PMM_ADDRESS_LIMIT; }
        if (start >= end) { continue; }
        uint32_t first = (uint32_t)(start / PAGE_SIZE), stop = (uint32_t)(end / PAGE_SIZE);
        banks[bank_count++] = (struct buddy_bank){first, stop, links};
        for (uint32_t page = first; page < stop; ++page) { *links++ = (struct page_frame){0}; }
    }
    used = workspace;
    for (size_t i = 0; i < BITMAP_WORDS; ++i) { used[i] = UINT64_MAX; }
    for (unsigned i = 0; i < map->ram_count; ++i) {
        uint64_t at = up(map->ram[i].base), end = down(map->ram[i].base + map->ram[i].size);
        if (end > PMM_ADDRESS_LIMIT) { end = PMM_ADDRESS_LIMIT; }
        while (at < end) {
            uint64_t blocked_end = at, next = end;
            for (unsigned j = 0; j < map->reserved_count; ++j) {
                struct memory_range r = map->reserved[j].range;
                uint64_t start = down(r.base), stop = up(r.base + r.size);
                if (start <= at && stop > blocked_end) {
                    blocked_end = stop;
                } else if (start > at && start < next) {
                    next = start;
                }
            }
            if (blocked_end > at) {
                at = blocked_end;
                continue;
            }
            if (!add_usable(at, next)) { return false; }
            at = next;
        }
    }
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) {
        if (!admit_pool(map, i)) { return false; }
    }
    stats.ram_bytes = total;
    stats.free_pages = stats.managed_pages;
    general_pages = stats.managed_pages;
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) { general_pages -= pools[i].size / PAGE_SIZE; }
    general_free = general_pages;
    stats.usable_ranges = usable_count;
    stats.ready = stats.free_pages != 0;
    return stats.ready;
}
static bool account_allocation(uint32_t first, unsigned count, uint64_t *physical)
{
    change_usage(first, first + count, true);
    if (pool_kind(first) == PAGE_KIND_KERNEL) { general_free -= count; }
    frames_take(first, count);
    stats.free_pages -= count;
    stats.allocated_pages += count;
    stats.buddy_pages_allocated += count;
    if (stats.allocated_pages > stats.peak_allocated_pages) { stats.peak_allocated_pages = stats.allocated_pages; }
    *physical = (uint64_t)first * PAGE_SIZE;
    return true;
}

static bool buddy_alloc(unsigned zone, unsigned order, uint64_t *physical)
{
    unsigned available = orders[zone] & (~0u << order);
    if (!available) { return false; }
    unsigned from = (unsigned)__builtin_ctz(available);
    uint32_t page = heads[zone][from] - 1;
    buddy_remove(zone, from, page);
    while (from > order) {
        --from;
        buddy_push(zone, from, page + (1u << from));
    }
    return account_allocation(page, 1u << order, physical);
}

static void buddy_release(const struct memory_range *range, uint64_t physical, unsigned count)
{
    unsigned zone = BUDDY_GENERAL;
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) {
        if (range == &pools[i]) {
            zone = i;
            break;
        }
    }
    uint32_t first = (uint32_t)(physical / PAGE_SIZE);
    if (zone == BUDDY_GENERAL) { general_free += count; }
    frames_drop(first, count);
    change_usage(first, first + count, false);
    buddy_add_span(
        zone, first, first + count, (uint32_t)(range->base / PAGE_SIZE),
        (uint32_t)((range->base + range->size) / PAGE_SIZE));
    stats.free_pages += count;
    stats.allocated_pages -= count;
    stats.buddy_pages_released += count;
}

#if defined(__aarch64__) && !__STDC_HOSTED__
static bool pcp_alloc_local(uint64_t *physical)
{
    uint64_t flags = irq_save();
    struct page_magazine *cache = &magazines[smp_current_slot()];
    bool ok = false;
    for (unsigned i = 0; i < PCP_CAPACITY; ++i) {
        uint32_t *entry = &cache->entries[i], old = pcp_load(entry);
        if ((old & PCP_CACHED) && pcp_replace(entry, old, old & ~PCP_CACHED)) {
            *physical = (uint64_t)((old & ~PCP_CACHED) - 1) * PAGE_SIZE;
            frames_take((old & ~PCP_CACHED) - 1, 1);
            pcp_count(&cache->alloc_hits);
            ok = true;
            break;
        }
    }
    irq_restore(flags);
    return ok;
}

/* 1: returned locally. -1: already cached. 0: shared ownership path. */
static int pcp_free_local(uint64_t physical)
{
    if ((physical & (PAGE_SIZE - 1)) || physical >= PMM_ADDRESS_LIMIT) { return 0; }
    uint32_t id = (uint32_t)(physical / PAGE_SIZE) + 1;
    uint64_t flags = irq_save();
    struct page_magazine *cache = &magazines[smp_current_slot()];
    int result = 0;
    for (unsigned i = 0; i < PCP_CAPACITY; ++i) {
        uint32_t *entry = &cache->entries[i], old = pcp_load(entry);
        if ((old & ~PCP_CACHED) != id) { continue; }
        if (old & PCP_CACHED) {
            result = -1;
        } else if (pcp_replace(entry, old, old | PCP_CACHED)) {
            frames_drop(id - 1, 1);
            pcp_count(&cache->free_hits);
            result = 1;
        }
        break;
    }
    irq_restore(flags);
    return result;
}

/* Only the local CPU can produce cached entries. IRQs are masked and the
 * buddy lock excludes all concurrent detaches and pressure reclaim here. */
static void pcp_refill(unsigned slot, uint64_t physical)
{
    struct page_magazine *cache = &magazines[slot];
    for (unsigned i = 0; i < PCP_BATCH; ++i) {
        if (i && !buddy_alloc(BUDDY_GENERAL, 0, &physical)) { break; }
        unsigned index = cache->next;
        uint32_t id = (uint32_t)(physical / PAGE_SIZE) + 1;
        if (i) { frames_drop(id - 1, 1); }
        /* Replacing a live entry leaves that page with its caller and the
         * normal PMM ownership checks. It releases no physical memory. */
        __atomic_store_n(&cache->entries[index], id | (i ? PCP_CACHED : 0), __ATOMIC_RELEASE);
        cache->next = (index + 1) % PCP_CAPACITY;
    }
    pcp_count(&cache->refills);
}

static unsigned pcp_reclaim(unsigned slot, const struct memory_range *window, bool offline)
{
    if (!pcp_enabled) { return 0; }
    struct page_magazine *cache = &magazines[slot];
    unsigned returned = 0;
    for (unsigned i = 0; i < PCP_CAPACITY; ++i) {
        uint32_t *entry = &cache->entries[i], old = pcp_load(entry);
        if (old & PCP_CACHED) {
            uint64_t address = (uint64_t)((old & ~PCP_CACHED) - 1) * PAGE_SIZE;
            if ((window && !contains(*window, address, PAGE_SIZE)) || !pcp_replace(entry, old, 0)) { continue; }
            buddy_release(managed_range(address, 1), address, 1);
            pcp_count(&cache->drained);
            ++returned;
        } else if (offline && old) {
            __atomic_store_n(entry, 0, __ATOMIC_RELEASE);
        }
    }
    return returned;
}

/* The cache may still reserve a bitmap bit for a free page. Detaching a
 * live entry gives refcounted and cross-CPU callers normal PMM ownership.
 * A failed detach leaves any previously detached pages allocated. */
static bool pcp_check_range(uint64_t physical, unsigned count, bool detach)
{
    if (!pcp_enabled) { return true; }
    uint32_t first = (uint32_t)(physical / PAGE_SIZE) + 1;
    for (unsigned slot = 0; slot < SMP_LOCK_SLOTS; ++slot) {
        for (unsigned i = 0; i < PCP_CAPACITY; ++i) {
            uint32_t *entry = &magazines[slot].entries[i], old = pcp_load(entry), id = old & ~PCP_CACHED;
            if (id < first || id - first >= count) { continue; }
            if ((old & PCP_CACHED) || (detach && !pcp_replace(entry, old, 0))) { return false; }
        }
    }
    return true;
}
#else
static bool pcp_check_range(uint64_t physical, unsigned count, bool detach)
{
    (void)physical;
    (void)count;
    (void)detach;
    return true;
}
#endif

static bool pcp_reclaim_all(const struct memory_range *window)
{
    unsigned returned = 0;
#if defined(__aarch64__) && !__STDC_HOSTED__
    for (unsigned slot = 0; slot < SMP_LOCK_SLOTS; ++slot) { returned += pcp_reclaim(slot, window, false); }
#else
    (void)window;
#endif
    return returned != 0;
}

static page_shrinker shrinker;
static struct page_reclaim_stats reclaim;
enum { DIRECT_BATCH = 64, DIRECT_ROUNDS = 8, BACKGROUND_BATCH = 256 };

page_shrinker page_reclaim_register(page_shrinker shrink)
{
    page_shrinker previous = shrinker;
    shrinker = shrink;
    return previous;
}

static void watermarks(void)
{
    if (reclaim.min || !general_pages) { return; }
    reclaim.min = general_pages / 64;
    reclaim.low = general_pages / 32;
    reclaim.high = general_pages / 16;
    reclaim.lowest_free = general_free;
}

/* Reclaim tracepoints (task 560). Host tests and the RV64 and x86-64
 * runtimes link no flight recorder. */
#if defined(__aarch64__) && !__STDC_HOSTED__
static uint64_t trace_now(void) { return timer_ticks(); }
static void trace_reclaim(unsigned kind, uint64_t begin, uint64_t pages)
{
    if (flight_active()) { flight_record(FLIGHT_RECLAIM, begin, kind, pages, timer_ticks() - begin); }
}
#else
static uint64_t trace_now(void) { return 0; }
static void trace_reclaim(unsigned kind, uint64_t begin, uint64_t pages)
{
    (void)kind;
    (void)begin;
    (void)pages;
}
#endif

/* Outside the PMM lock: an allocation that would cross the min watermark
 * first gives back reclaimable pages, a bounded number of rounds. */
static void direct_reclaim(unsigned wanted)
{
    watermarks();
    if (!shrinker || general_free >= reclaim.min + wanted) { return; }
    ++reclaim.direct_runs;
    uint64_t begin = trace_now(), total = 0;
    for (unsigned round = 0; round < DIRECT_ROUNDS && general_free < reclaim.low + wanted; ++round) {
        unsigned freed = shrinker(DIRECT_BATCH);
        reclaim.direct_pages += freed;
        total += freed;
        if (!freed) {
            ++reclaim.direct_failures;
            break;
        }
    }
    trace_reclaim(0, begin, total);
}

static void note_free_level(void)
{
    if (reclaim.min && general_free < reclaim.lowest_free) { reclaim.lowest_free = general_free; }
}

bool page_reclaim_wanted(void)
{
    watermarks();
    return shrinker && reclaim.min && general_free < reclaim.low;
}

void page_reclaim_service(void)
{
    if (!page_reclaim_wanted()) { return; }
    ++reclaim.background_runs;
    unsigned budget = BACKGROUND_BATCH;
    uint64_t begin = trace_now(), total = 0;
    while (budget && general_free < reclaim.high) {
        unsigned freed = shrinker(budget < DIRECT_BATCH ? budget : DIRECT_BATCH);
        if (!freed) { break; }
        reclaim.background_pages += freed;
        total += freed;
        budget = freed < budget ? budget - freed : 0;
    }
    trace_reclaim(1, begin, total);
}

struct page_reclaim_stats page_reclaim_stats(void)
{
    watermarks();
    struct page_reclaim_stats out = reclaim;
    out.free = general_free;
    return out;
}

/* After a failed allocation (the general zone can run dry while the DMA
 * and heap pools still hold free pages): reclaim a batch and say whether
 * a retry can succeed. Bounded by DIRECT_ROUNDS per allocation. */
static bool reclaim_after_failure(unsigned *round)
{
    if (!shrinker || *round >= DIRECT_ROUNDS) { return false; }
    if (!*round) { ++reclaim.direct_runs; }
    ++*round;
    unsigned freed = shrinker(DIRECT_BATCH);
    reclaim.direct_pages += freed;
    if (!freed) { ++reclaim.direct_failures; }
    return freed != 0;
}

bool page_alloc_user(uint64_t *physical)
{
    if (!physical || !stats.ready || fault_inject(FAULT_USER_PAGE)) { return false; }
    direct_reclaim(1);
    if (reclaim.min && general_free <= reclaim.min) {
        ++reclaim.user_refusals;
        return false;
    }
    return page_alloc(physical);
}

static bool page_alloc_once(uint64_t *physical);
bool page_alloc(uint64_t *physical)
{
    if (!physical || !stats.ready) { return false; }
    direct_reclaim(1);
    unsigned round = 0;
    do {
        if (page_alloc_once(physical)) { return true; }
    } while (reclaim_after_failure(&round));
    return false;
}

static bool page_alloc_once(uint64_t *physical)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (pcp_enabled && pcp_alloc_local(physical)) { return true; }
#endif
    struct page_guard guard = page_enter();
    bool ok =
        buddy_alloc(BUDDY_GENERAL, 0, physical) || (pcp_reclaim_all(NULL) && buddy_alloc(BUDDY_GENERAL, 0, physical));
    if (!ok) { ++stats.exhausted_allocations; }
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (ok && pcp_enabled) { pcp_refill(guard.slot, *physical); }
#endif
    note_free_level();
    page_leave(guard);
    return ok;
}

struct page_magazine_stats pages_magazine_stats(unsigned slot)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (pcp_enabled && slot < SMP_LOCK_SLOTS) {
        const struct page_magazine *cache = &magazines[slot];
        unsigned cached = 0;
        for (unsigned i = 0; i < PCP_CAPACITY; ++i) { cached += !!(pcp_load(&cache->entries[i]) & PCP_CACHED); }
        return (struct page_magazine_stats){
            .alloc_hits = __atomic_load_n(&cache->alloc_hits, __ATOMIC_RELAXED),
            .free_hits = __atomic_load_n(&cache->free_hits, __ATOMIC_RELAXED),
            .refills = __atomic_load_n(&cache->refills, __ATOMIC_RELAXED),
            .drained = __atomic_load_n(&cache->drained, __ATOMIC_RELAXED),
            .cached = cached,
            .enabled = true};
    }
#else
    (void)slot;
#endif
    return (struct page_magazine_stats){0};
}

void pages_magazine_drain(unsigned slot, bool offline)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (pcp_enabled && slot < SMP_LOCK_SLOTS) {
        struct page_guard guard = page_enter();
        (void)pcp_reclaim(slot, NULL, offline);
        page_leave(guard);
    }
#else
    (void)slot;
    (void)offline;
#endif
}
static bool window_pages(struct memory_range window, struct memory_range range, uint64_t *start, uint64_t *end)
{
    if (!window.size || window.base >= PMM_ADDRESS_LIMIT) { return false; }
    uint64_t limit = PMM_ADDRESS_LIMIT;
    if (window.size < limit - window.base) { limit = window.base + window.size; }
    uint64_t first = range.base, stop = first + range.size;
    *start = up(first > window.base ? first : window.base) / PAGE_SIZE;
    *end = (stop < limit ? stop : limit) / PAGE_SIZE;
    return *start < *end;
}
static void scan_layout(struct page_layout *layout, uint64_t start, uint64_t end)
{
    uint64_t run = 0;
    layout->managed += end - start;
    while (start < end) {
        unsigned bit = start % 64, span = 64 - bit;
        if (span > end - start) { span = (unsigned)(end - start); }
        uint64_t word = used[start / 64];
        if (!word) {
            if (!run) { ++layout->runs; }
            run += span;
            layout->free += span;
            if (run > layout->largest) { layout->largest = run; }
        } else if (word == UINT64_MAX) {
            run = 0;
        } else {
            for (unsigned i = bit; i < bit + span; ++i) {
                if (word & (1ULL << i)) {
                    run = 0;
                    continue;
                }
                if (!run) { ++layout->runs; }
                ++layout->free;
                if (++run > layout->largest) { layout->largest = run; }
            }
        }
        start += span;
    }
}
struct page_layout page_window_layout(struct memory_range window)
{
    struct page_guard guard = page_enter();
    struct page_layout layout = {0};
    for (unsigned i = 0; stats.ready && i < usable_count; ++i) {
        uint64_t start, end;
        if (window_pages(window, usable[i], &start, &end)) { scan_layout(&layout, start, end); }
    }
    page_leave(guard);
    return layout;
}
static struct memory_range zone_window(enum page_zone zone)
{
    const uint64_t split = UINT64_C(1) << 32;
    return zone == PAGE_ZONE_DMA32 ? (struct memory_range){0, split}
                                   : (struct memory_range){split, PMM_ADDRESS_LIMIT - split};
}
bool page_zone_info(enum page_zone zone, struct page_zone_info *out)
{
    if ((unsigned)zone >= PAGE_ZONE_COUNT || !out || !stats.ready) { return false; }
    struct page_guard guard = page_enter();
    struct memory_range window = zone_window(zone);
    struct page_zone_info info = {0};
    struct page_layout layout = {0};
    uint64_t start, end;
    for (unsigned i = 0; i < bank_count; ++i) {
        struct memory_range bank = {
            (uint64_t)banks[i].first * PAGE_SIZE, (uint64_t)(banks[i].end - banks[i].first) * PAGE_SIZE};
        if (window_pages(window, bank, &start, &end)) { info.ram_pages += end - start; }
    }
    for (unsigned i = 0; i < usable_count; ++i) {
        if (window_pages(window, usable[i], &start, &end)) { scan_layout(&layout, start, end); }
    }
    for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) {
        if (window_pages(window, pools[i], &start, &end)) { scan_layout(&layout, start, end); }
    }
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (pcp_enabled) {
        for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) {
            for (unsigned j = 0; j < PCP_CAPACITY; ++j) {
                uint32_t entry = pcp_load(&magazines[i].entries[j]);
                if (!(entry & PCP_CACHED)) { continue; }
                uint64_t physical = (uint64_t)((entry & ~PCP_CACHED) - 1) * PAGE_SIZE;
                if (contains(window, physical, PAGE_SIZE)) { ++info.cached_pages; }
            }
        }
    }
#endif
    info.managed_pages = layout.managed;
    info.reserved_pages = info.ram_pages - layout.managed;
    info.free_pages = layout.free + info.cached_pages;
    *out = info;
    page_leave(guard);
    return true;
}
bool page_zone_alloc(enum page_zone zone, unsigned count, unsigned alignment, uint64_t *physical)
{ return (unsigned)zone < PAGE_ZONE_COUNT && page_alloc_window(count, alignment, 0, zone_window(zone), physical); }
struct memory_range page_pool_range(enum page_pool pool)
{ return stats.ready && (unsigned)pool < PAGE_POOL_COUNT ? pools[pool] : (struct memory_range){0}; }
struct page_layout page_pool_layout(enum page_pool pool)
{
    struct page_layout layout = {0};
    struct memory_range range = page_pool_range(pool);
    if (range.size) {
        struct page_guard guard = page_enter();
        scan_layout(&layout, range.base / PAGE_SIZE, (range.base + range.size) / PAGE_SIZE);
        page_leave(guard);
    }
    return layout;
}
static bool allocate_range(
    unsigned zone, uint64_t start, uint64_t end, unsigned count, unsigned alignment, unsigned boundary,
    uint64_t *physical)
{
    uint64_t mask = alignment - 1;
    for (uint64_t first = (start + mask) & ~mask; first < end && count <= end - first;) {
        if (used[first / 64] == UINT64_MAX) {
            first = (((first / 64) + 1) * 64 + mask) & ~mask;
            continue;
        }
        if (boundary && (first & (boundary - 1)) + count > boundary) {
            first = (first + boundary) & ~((uint64_t)boundary - 1);
            continue;
        }
        uint64_t page = first, stop = first + count;
        while (page < stop && !(used[page / 64] & (1ULL << (page % 64)))) { ++page; }
        if (page != stop) {
            first = (page + 1 + mask) & ~mask;
            continue;
        }
        buddy_take_span(zone, (uint32_t)first, (uint32_t)stop);
        return account_allocation((uint32_t)first, count, physical);
    }
    return false;
}
static bool
search_window(unsigned count, unsigned alignment, unsigned boundary, struct memory_range window, uint64_t *physical)
{
    if (count > stats.free_pages) { return false; }
    if (!window.base && window.size >= PMM_ADDRESS_LIMIT && alignment <= count && !(count & (count - 1)) &&
        count <= (1u << PMM_BUDDY_MAX_ORDER)) {
        if (buddy_alloc(BUDDY_GENERAL, (unsigned)__builtin_ctz(count), physical)) { return true; }
        /* Exact unaligned runs may span smaller buddy blocks. Aligned
         * power-of-two requests cannot, so their failure is also bounded. */
        if (alignment == count) { return false; }
    }
    for (unsigned i = 0; i < usable_count; ++i) {
        uint64_t start, end;
        if (window_pages(window, usable[i], &start, &end) &&
            allocate_range(BUDDY_GENERAL, start, end, count, alignment, boundary, physical)) {
            return true;
        }
    }
    return false;
}
bool page_alloc_window(
    unsigned count, unsigned alignment, unsigned boundary, struct memory_range window, uint64_t *physical)
{
    if (!count || !physical || !alignment || (alignment & (alignment - 1)) ||
        (boundary && ((boundary & (boundary - 1)) || count > boundary)) || alignment > PMM_ADDRESS_LIMIT / PAGE_SIZE ||
        !stats.ready || count > stats.managed_pages) {
        return false;
    }
    if (count == 1 && alignment == 1 && !window.base && window.size >= PMM_ADDRESS_LIMIT) {
        return page_alloc(physical);
    }
    direct_reclaim(count);
    unsigned round = 0;
    bool ok;
    do {
        struct page_guard guard = page_enter();
        ok = search_window(count, alignment, boundary, window, physical) ||
            (window.size && window.base < PMM_ADDRESS_LIMIT && pcp_reclaim_all(&window) &&
             search_window(count, alignment, boundary, window, physical));
        if (!ok && count <= stats.free_pages) { ++stats.exhausted_allocations; }
        page_leave(guard);
    } while (!ok && reclaim_after_failure(&round));
    return ok;
}
bool page_pool_alloc(enum page_pool pool, unsigned count, struct memory_range window, uint64_t *physical)
{
    if ((unsigned)pool >= PAGE_POOL_COUNT || !stats.ready || !count || !physical) { return false; }
    struct memory_range range = pools[pool];
    if (!range.size) { return page_alloc_window(count, 1, 0, window, physical); }
    struct page_guard guard = page_enter();
    uint64_t start, end;
    bool ok = window_pages(window, range, &start, &end);
    if (ok) {
        bool whole_pool = start * PAGE_SIZE == range.base && (end - start) * PAGE_SIZE == range.size;
        ok = (whole_pool && !(count & (count - 1)) && count <= (1u << PMM_BUDDY_MAX_ORDER) &&
              buddy_alloc((unsigned)pool, (unsigned)__builtin_ctz(count), physical)) ||
            allocate_range((unsigned)pool, start, end, count, 1, 0, physical);
    }
    if (!ok) { ++stats.exhausted_allocations; }
    page_leave(guard);
    return ok;
}
bool page_alloc_aligned(unsigned count, unsigned alignment, uint64_t *physical)
{ return page_alloc_window(count, alignment, 0, (struct memory_range){0, PMM_ADDRESS_LIMIT}, physical); }
bool page_alloc_run(unsigned count, uint64_t *physical) { return page_alloc_aligned(count, 1, physical); }

static const struct memory_range *allocated_range(uint64_t physical, unsigned count)
{
    if (!stats.ready || !count || (physical & (PAGE_SIZE - 1)) || physical >= PMM_ADDRESS_LIMIT ||
        count > (PMM_ADDRESS_LIMIT - physical) / PAGE_SIZE) {
        return NULL;
    }
    const struct memory_range *range = managed_range(physical, count);
    if (!range) { return NULL; }
    uint64_t first = physical / PAGE_SIZE, stop = first + count;
    for (uint64_t page = first; page < stop; ++page) {
        if (!(used[page / 64] & (1ULL << (page % 64)))) { return NULL; }
    }
    return pcp_check_range(physical, count, false) ? range : NULL;
}
static bool has_extra_references(uint64_t physical, unsigned count)
{
    for (uint64_t page = physical / PAGE_SIZE; page < physical / PAGE_SIZE + count; ++page) {
        const struct page_frame *frame = link_at((uint32_t)page);
        if (frame && frame->refs > 1) { return true; }
    }
    return false;
}
static bool free_range(uint64_t physical, unsigned count)
{
    const struct memory_range *range = allocated_range(physical, count);
    if (!range) {
#ifdef OUROS_KASAN_FULL
        hardening_page_bad_free(physical / PAGE_SIZE);
#endif
        ++stats.bad_frees;
        stats.last_bad_free = physical;
        return false;
    }
    if (!frames_releasable(physical, count)) { return false; }
    if (!pcp_check_range(physical, count, true)) { return false; }
    buddy_release(range, physical, count);
    return true;
}
bool page_compact_run(uint64_t base, unsigned count, const struct page_move_ops *ops, void *context, unsigned *moved)
{
    if (!stats.ready || !count || count > PAGE_COMPACT_MAX || (base & (PAGE_SIZE - 1)) || base >= PMM_ADDRESS_LIMIT ||
        count > (PMM_ADDRESS_LIMIT - base) / PAGE_SIZE || !ops || !ops->movable || !ops->relocate || !moved) {
        return false;
    }
    uint64_t bytes = count * PAGE_SIZE, end = base + bytes;
    struct page_guard guard = page_enter();
    const struct memory_range *range = NULL;
    for (unsigned i = 0; i < usable_count; ++i) {
        if (contains(usable[i], base, bytes)) {
            range = &usable[i];
            break;
        }
    }
    struct {
        uint64_t source, destination;
    } moves[PAGE_COMPACT_MAX];
    unsigned needed = 0, reserved = 0;
    bool ok = range && !has_extra_references(base, count);
    if (ok) {
        (void)pcp_reclaim_all(NULL);
        for (uint64_t at = base; at < end; at += PAGE_SIZE) {
            uint64_t page = at / PAGE_SIZE;
            if (!(used[page / 64] & (1ULL << (page % 64)))) { continue; }
            if (!ops->movable(context, at) || !pcp_check_range(at, 1, true)) {
                ok = false;
                break;
            }
            moves[needed++].source = at;
        }
    }
    while (ok && reserved < needed) {
        uint64_t *destination = &moves[reserved].destination;
        ok = search_window(1, 1, 0, (struct memory_range){0, base}, destination) ||
            search_window(1, 1, 0, (struct memory_range){end, PMM_ADDRESS_LIMIT - end}, destination);
        if (ok) { ++reserved; }
    }
    if (ok) {
        for (unsigned i = 0; i < needed; ++i) {
            ops->relocate(context, moves[i].source, moves[i].destination);
            const struct page_frame *from = link_at((uint32_t)(moves[i].source / PAGE_SIZE));
            struct page_frame *to = link_at((uint32_t)(moves[i].destination / PAGE_SIZE));
            if (from && to) {
                to->kind = from->kind;
                to->flags = from->flags;
                to->owner = from->owner;
            }
            buddy_release(range, moves[i].source, 1);
        }
        buddy_take_span(BUDDY_GENERAL, (uint32_t)(base / PAGE_SIZE), (uint32_t)(end / PAGE_SIZE));
        uint64_t physical;
        (void)account_allocation((uint32_t)(base / PAGE_SIZE), count, &physical);
        *moved = needed;
    } else {
        while (reserved) {
            uint64_t destination = moves[--reserved].destination;
            buddy_release(managed_range(destination, 1), destination, 1);
        }
    }
    page_leave(guard);
    return ok;
}
bool page_free_run(uint64_t physical, unsigned count)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (pcp_enabled && count == 1) {
        const struct page_frame *frame = !(physical & (PAGE_SIZE - 1)) && physical < PMM_ADDRESS_LIMIT
            ? link_at((uint32_t)(physical / PAGE_SIZE))
            : NULL;
        if (frame && frame->refs == 1) {
            int result = pcp_free_local(physical);
            if (result) { return result > 0; }
        }
    }
#endif
    struct page_guard guard = page_enter();
    bool ok = free_range(physical, count);
    page_leave(guard);
    return ok;
}
bool page_free(uint64_t physical) { return page_free_run(physical, 1); }
/* Shared user pages (copy-on-write, shared ELF text, guest memory) hold one
 * reference per holder. The last release frees the page. */
static bool user_frame(uint64_t physical)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    return mmu_user_page(physical);
#else
    (void)physical;
    return true;
#endif
}
/* Host tests use synthetic physical addresses that are not memory. */
static void zero_released(uint64_t physical)
{
#if !__STDC_HOSTED__
    (void)page_zero(physical);
#else
    (void)physical;
#endif
}
static struct page_frame *live_frame(uint64_t physical)
{
    if (!allocated_range(physical, 1)) { return NULL; }
    struct page_frame *frame = link_at((uint32_t)(physical / PAGE_SIZE));
    return frame && frame->refs ? frame : NULL;
}
bool page_retain(uint64_t physical)
{
    if (!user_frame(physical)) { return false; }
    struct page_guard guard = page_enter();
    struct page_frame *frame = live_frame(physical);
    /* An untagged single page that the MMU accepts as a user page becomes
     * one when it is first shared. Page tables, heap and DMA never do. */
    bool ok = frame && (frame->kind == PAGE_KIND_USER || (frame->kind == PAGE_KIND_KERNEL && frame->refs == 1)) &&
        frame->refs != UINT16_MAX && pcp_check_range(physical, 1, true);
    if (ok) {
        frame->kind = PAGE_KIND_USER;
        if (frame->refs++ == 1) { ++shared_pages; }
    }
    page_leave(guard);
    return ok;
}
unsigned page_references(uint64_t physical)
{
    struct page_guard guard = page_enter();
    const struct page_frame *frame = live_frame(physical);
    unsigned refs = frame ? frame->refs : 0;
    page_leave(guard);
    return refs;
}
bool page_release_user(uint64_t physical)
{
    if (!user_frame(physical)) { return false; }
    struct page_guard guard = page_enter();
    const struct memory_range *range = allocated_range(physical, 1);
    struct page_frame *frame = range ? live_frame(physical) : NULL;
    bool ok = frame && (frame->kind == PAGE_KIND_USER || frame->kind == PAGE_KIND_KERNEL);
    if (ok && frame->refs > 1) {
        if (--frame->refs == 1) { --shared_pages; }
    } else if (ok && pcp_check_range(physical, 1, true)) {
        zero_released(physical);
        buddy_release(range, physical, 1);
    } else {
        ok = false;
        ++stats.bad_frees;
        stats.last_bad_free = physical;
    }
    page_leave(guard);
    return ok;
}
unsigned page_shared_count(void)
{
    struct page_guard guard = page_enter();
    unsigned count = (unsigned)shared_pages;
    page_leave(guard);
    return count;
}
bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner)
{
    if (kind == PAGE_KIND_FREE || (unsigned)kind >= PAGE_KIND_COUNT) { return false; }
    struct page_guard guard = page_enter();
    bool ok = allocated_range(physical, count) != NULL;
    for (uint64_t page = physical / PAGE_SIZE; ok && page < physical / PAGE_SIZE + count; ++page) {
        const struct page_frame *frame = link_at((uint32_t)page);
        /* Shared pages are user pages; their kind cannot change. */
        ok = frame && frame->refs == 1;
    }
    for (uint64_t page = physical / PAGE_SIZE; ok && page < physical / PAGE_SIZE + count; ++page) {
        struct page_frame *frame = link_at((uint32_t)page);
        frame->kind = (uint8_t)kind;
        frame->owner = owner;
    }
    page_leave(guard);
    return ok;
}
bool page_frame_info(uint64_t physical, struct page_frame_info *out)
{
    if (!out || (physical & (PAGE_SIZE - 1)) || physical >= PMM_ADDRESS_LIMIT) { return false; }
    struct page_guard guard = page_enter();
    const struct page_frame *frame = link_at((uint32_t)(physical / PAGE_SIZE));
    if (frame) { *out = (struct page_frame_info){frame->refs, (enum page_kind)frame->kind, frame->owner}; }
    page_leave(guard);
    return frame != NULL;
}
struct page_stats pages_stats(void)
{
    struct page_guard guard = page_enter();
    struct page_stats snapshot = stats;
#if defined(__aarch64__) && !__STDC_HOSTED__
    for (unsigned slot = 0; pcp_enabled && slot < SMP_LOCK_SLOTS; ++slot) {
        snapshot.cached_pages += pages_magazine_stats(slot).cached;
    }
    snapshot.free_pages += snapshot.cached_pages;
    snapshot.allocated_pages -= snapshot.cached_pages;
#endif
    page_leave(guard);
    return snapshot;
}

/* A free span must agree with the bitmap and must contain no nested buddy
 * heads. Each list has a bounded walk and mutually consistent back links. */
bool pages_audit(struct page_audit *out)
{
    if (!out) { return false; }
    struct page_guard guard = page_enter();
    struct page_audit audit = {0};
    bool ok = stats.ready && used && stats.free_pages <= stats.managed_pages &&
        stats.allocated_pages == stats.managed_pages - stats.free_pages;
    for (unsigned zone = 0; ok && zone <= BUDDY_GENERAL; ++zone) {
        unsigned seen_orders = 0;
        for (unsigned order = 0; ok && order <= PMM_BUDDY_MAX_ORDER; ++order) {
            uint32_t encoded = heads[zone][order], previous = 0;
            unsigned count = 1u << order;
            if (encoded) {
                seen_orders |= 1u << order;
                audit.largest_order = order > audit.largest_order ? order : audit.largest_order;
            }
            while (encoded) {
                uint32_t page = encoded - 1;
                const struct page_frame *link = link_at(page);
                const struct memory_range *range = managed_range((uint64_t)page * PAGE_SIZE, count);
                unsigned actual = BUDDY_GENERAL;
                for (unsigned i = 0; i < PAGE_POOL_COUNT; ++i) {
                    if (range == &pools[i]) {
                        actual = i;
                        break;
                    }
                }
                if (!link || !range || actual != zone || (page & (count - 1)) ||
                    link->previous != ((order + 1) << BUDDY_ORDER_SHIFT | previous) ||
                    count > stats.free_pages - audit.buddy_free_pages) {
                    ok = false;
                    break;
                }
                for (uint32_t i = page; i < page + count; ++i) {
                    const struct page_frame *part = link_at(i);
                    if (!part || (used[i / 64] & (UINT64_C(1) << (i % 64))) ||
                        (i != page && part->previous >> BUDDY_ORDER_SHIFT)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) { break; }
                ++audit.free_blocks[zone][order];
                audit.buddy_free_pages += count;
                previous = encoded;
                encoded = link->next;
            }
        }
        if (seen_orders != orders[zone]) { ok = false; }
    }
    /* Every frame must agree with the bitmap: free pages have no references,
     * pages marked used either hold references and a kind or sit unused in a
     * per-CPU magazine, and only user pages are shared. */
    for (unsigned i = 0; ok && i < usable_count + PAGE_POOL_COUNT; ++i) {
        struct memory_range range = i < usable_count ? usable[i] : pools[i - usable_count];
        uint64_t first = range.base / PAGE_SIZE, end = first + range.size / PAGE_SIZE;
        for (uint64_t page = first; ok && page < end; ++page) {
            bool in_use = (used[page / 64] & (UINT64_C(1) << (page % 64))) != 0;
            const struct page_frame *frame = link_at((uint32_t)page);
            audit.bitmap_free_pages += !in_use;
            audit.general_free += !in_use && i < usable_count;
            if (!frame || frame->kind >= PAGE_KIND_COUNT || (!frame->refs) != (frame->kind == PAGE_KIND_FREE) ||
                (!in_use && frame->refs) || (frame->refs > 1 && frame->kind != PAGE_KIND_USER)) {
                ok = false;
                break;
            }
            ++audit.kind_pages[frame->kind];
            audit.shared_pages += frame->refs > 1;
            audit.cached_frames += in_use && !frame->refs;
        }
    }
    uint64_t cached = 0;
#if defined(__aarch64__) && !__STDC_HOSTED__
    for (unsigned slot = 0; pcp_enabled && slot < SMP_LOCK_SLOTS; ++slot) {
        cached += pages_magazine_stats(slot).cached;
    }
#endif
    ok = ok && audit.buddy_free_pages == stats.free_pages && audit.bitmap_free_pages == stats.free_pages &&
        audit.shared_pages == shared_pages && audit.cached_frames == cached && audit.general_free == general_free;
    if (ok) { *out = audit; }
    page_leave(guard);
    return ok;
}
