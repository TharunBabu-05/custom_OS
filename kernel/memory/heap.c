/* Slab and page-backed heap. Ownership metadata stays outside client buffers. */
#include "heap.h"
#include "memory.h"
#include "hardening.h"
#include <string.h>
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "cpu.h"
#include "irq.h"
#include "smp_lock.h"
#include "mmu.h"
static struct smp_lock heap_lock;
static bool heap_shared;
struct heap_guard {
    uint64_t flags;
    unsigned slot;
};

#ifndef OUROS_DEBUG_MEMORY
enum { FAST_CLASSES = 5, FAST_SLOTS = 8, FAST_BYTES = FAST_SLOTS * 16 * ((1 << FAST_CLASSES) - 1) };
struct heap_magazine {
    uint32_t live[FAST_CLASSES], claimed[FAST_CLASSES];
    uint64_t allocations, frees;
    _Alignas(16) unsigned char storage[FAST_BYTES];
} __attribute__((aligned(128)));
static struct heap_magazine heap_magazines[SMP_LOCK_SLOTS] __attribute__((section(".bss.cpu_only")));
static bool magazines_enabled;
#endif

void heap_enable_smp(void)
{
#ifndef OUROS_DEBUG_MEMORY
    if (!__atomic_load_n(&heap_shared, __ATOMIC_ACQUIRE)) {
        magazines_enabled = mmu_writeback_buffer((uintptr_t)heap_magazines, sizeof(heap_magazines));
    }
#endif
    __atomic_store_n(&heap_shared, true, __ATOMIC_RELEASE);
}

static struct heap_guard heap_enter(void)
{
    if (!__atomic_load_n(&heap_shared, __ATOMIC_ACQUIRE)) { return (struct heap_guard){.slot = SMP_LOCK_SLOTS}; }
    struct heap_guard guard = {irq_save(), smp_current_slot()};
    if (!smp_lock_acquire_class(&heap_lock, guard.slot, timer_ticks(), timer_frequency(), LOCK_HEAP)) {
        /* The current lock owner may have changed half an allocation. */
        __asm__ volatile("brk #0x43" ::: "memory");
        cpu_halt();
    }
    return guard;
}

static void heap_leave(struct heap_guard guard)
{
    if (guard.slot == SMP_LOCK_SLOTS) { return; }
    smp_lock_release(&heap_lock, guard.slot);
    irq_restore(guard.flags);
}
#else
struct heap_guard {
    unsigned unused;
};
static struct heap_guard heap_enter(void) { return (struct heap_guard){0}; }
static void heap_leave(struct heap_guard guard) { (void)guard; }
#endif

struct heap_page {
    uintptr_t base;
    size_t size;
#ifdef OUROS_DEBUG_MEMORY
    size_t requested;
#endif
    uint64_t bits[4];
    unsigned live;
    bool mapped;
};
enum { DESCRIPTORS = (PAGE_SIZE - 2 * sizeof(uintptr_t)) / sizeof(struct heap_page) };
struct heap_metadata {
    struct heap_metadata *next;
    unsigned used;
    struct heap_page pages[DESCRIPTORS];
};
_Static_assert(sizeof(struct heap_metadata) <= PAGE_SIZE, "slab descriptors fit a PMM page");
static struct heap_metadata *metadata;
static struct heap_stats stats;
static bool (*allocate_backing)(unsigned, uint64_t *);
/* The freestanding build calls the out-of-line kernel memset, including
 * on release. Use its wide stores for large spans of Normal-NC memory. */
static void wipe(void *p, size_t bytes)
{
#ifdef OUROS_DEBUG_MEMORY
    volatile unsigned char *out = p;
    while (bytes--) { *out++ = 0; }
#else
    memset(p, 0, bytes);
#endif
}
static size_t allocation_size(size_t n)
{
    if (!n || n > PMM_ADDRESS_LIMIT || n > SIZE_MAX - (PAGE_SIZE - 1)) { return 0; }
    if (n > PAGE_SIZE) { return (n + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }
    unsigned size = HEAP_ALIGNMENT;
    while (size < n) { size *= 2; }
    return size;
}
static size_t backing_size(size_t size) { return size > PAGE_SIZE ? size : (unsigned)PAGE_SIZE; }
static bool overlaps(uintptr_t a, size_t a_bytes, uintptr_t b, size_t b_bytes)
{ return a <= b ? b - a < a_bytes : a - b < b_bytes; }
static unsigned class_index(size_t size)
{
    unsigned i = 0;
    while (size > HEAP_ALIGNMENT) {
        size /= 2;
        ++i;
    }
    return i;
}
static struct heap_page *owner(const void *p, unsigned *slot)
{
    uintptr_t address = (uintptr_t)p;
    if (!stats.ready || stats.poisoned || !address) { return NULL; }
    for (struct heap_metadata *group = metadata; group; group = group->next) {
        for (unsigned i = 0; i < DESCRIPTORS; ++i) {
            struct heap_page *page = &group->pages[i];
            if (!page->base || address < page->base || address - page->base >= backing_size(page->size)) { continue; }
            if (page->size < HEAP_ALIGNMENT || allocation_size(page->size) != page->size) {
                stats.poisoned = true;
                return NULL;
            }
            uintptr_t offset = address - page->base;
            if (offset % page->size) { return NULL; }
            unsigned bit = (unsigned)(offset / page->size);
            if (!(page->bits[bit / 64] & (1ULL << (bit % 64)))) { return NULL; }
            *slot = bit;
            return page;
        }
    }
    return NULL;
}
static bool init_locked(bool (*allocate)(unsigned, uint64_t *))
{
    if (stats.ready) { return !stats.poisoned; }
    if (!allocate || !pages_stats().ready) { return false; }
    allocate_backing = allocate;
    for (unsigned i = 0; i < HEAP_CLASSES; ++i) { stats.classes[i].size = HEAP_ALIGNMENT << i; }
    stats.ready = true;
    return true;
}
bool heap_init_with_pages(bool (*allocate)(unsigned, uint64_t *))
{
    struct heap_guard guard = heap_enter();
    bool result = init_locked(allocate);
    heap_leave(guard);
    return result;
}
bool heap_init(void) { return heap_init_with_pages(page_alloc_run); }

/* Check kernel-visible ownership before touching newly acquired backing. */
static bool valid_backing(uintptr_t base, size_t bytes, const struct heap_page *self)
{
    if (!base || (base & (PAGE_SIZE - 1)) || base > UINTPTR_MAX - (bytes - 1)) { return false; }
    for (const struct heap_metadata *group = metadata; group; group = group->next) {
        if (overlaps(base, bytes, (uintptr_t)group, PAGE_SIZE)) { return false; }
        for (unsigned i = 0; i < DESCRIPTORS; ++i) {
            const struct heap_page *page = &group->pages[i];
            if (page != self && page->base && overlaps(base, bytes, page->base, backing_size(page->size))) {
                return false;
            }
        }
    }
    return true;
}

static struct heap_metadata *add_metadata(void)
{
    uint64_t physical;
    if (!page_alloc_run(1, &physical)) {
        ++stats.metadata_failures;
        return NULL;
    }
    (void)page_set_kind(physical, 1, PAGE_KIND_HEAP, 0);
    if (!valid_backing(physical, PAGE_SIZE, NULL)) {
        stats.poisoned = true;
        ++stats.metadata_failures;
        return NULL;
    }
    struct heap_metadata *group = (void *)(uintptr_t)physical;
    memset(group, 0, PAGE_SIZE);
    group->next = metadata;
    metadata = group;
    ++stats.metadata_pages;
    return group;
}

static bool release_empty_metadata(struct heap_metadata *group)
{
    if (group->used) { return true; }
    struct heap_metadata **link = &metadata;
    while (*link != group) { link = &(*link)->next; }
    *link = group->next;
    wipe(group, PAGE_SIZE);
    if (!page_free_run((uintptr_t)group, 1)) {
        stats.poisoned = true;
        return false;
    }
    --stats.metadata_pages;
    return true;
}

static struct heap_metadata *metadata_of(const struct heap_page *page)
{ return (struct heap_metadata *)((uintptr_t)page & ~(PAGE_SIZE - 1)); }

#ifndef OUROS_DEBUG_MEMORY
static bool map_backing(unsigned pages, uintptr_t *base)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    enum mmu_heap_result result = mmu_heap_map(pages, base);
    if (result == MMU_HEAP_CORRUPT) { stats.poisoned = true; }
    return result == MMU_HEAP_OK;
#else
    (void)pages;
    (void)base;
    return false;
#endif
}
#endif

static bool take_backing(unsigned pages, bool prefer_virtual, uintptr_t *base, bool *mapped)
{
#ifdef OUROS_DEBUG_MEMORY
    (void)prefer_virtual;
    *mapped = true;
    return mmu_heap_map_guarded(pages, base) == MMU_HEAP_OK;
#else
    if (pages > 1 && prefer_virtual && map_backing(pages, base)) {
        *mapped = true;
        return true;
    }
    if (stats.poisoned) { return false; }
    uint64_t physical;
    if (allocate_backing(pages, &physical) ||
        (allocate_backing != page_alloc_run && page_alloc_run(pages, &physical))) {
        (void)page_set_kind(physical, pages, PAGE_KIND_HEAP, 0);
        *base = (uintptr_t)physical;
        return true;
    }
    if (pages > 1 && !prefer_virtual && map_backing(pages, base)) {
        *mapped = true;
        return true;
    }
    return false;
#endif
}

static void *malloc_locked(size_t bytes, bool prefer_virtual)
{
    size_t size = allocation_size(bytes);
    if (!stats.ready || stats.poisoned || !size) {
        ++stats.failures;
        return NULL;
    }
#ifdef OUROS_DEBUG_MEMORY
    if (size < PAGE_SIZE) { size = PAGE_SIZE; }
#endif
    bool run = size > PAGE_SIZE;
    size_t backing = backing_size(size);
    unsigned pages = (unsigned)(backing / PAGE_SIZE);
    unsigned slots = run ? 1 : (unsigned)PAGE_SIZE / size;
    struct heap_page *page = NULL, *empty = NULL;
    for (struct heap_metadata *group = metadata; group && !page; group = group->next) {
        for (unsigned i = 0; i < DESCRIPTORS; ++i) {
            struct heap_page *item = &group->pages[i];
            if (!item->base && !empty) { empty = item; }
            if (!run && item->base && item->size == size && item->live < slots) {
                page = item;
                break;
            }
        }
    }
    unsigned cls = run ? HEAP_CLASSES : class_index(size);
    if (!page) {
        if (!empty) {
            struct heap_metadata *group = add_metadata();
            if (!group) {
                ++stats.failures;
                return NULL;
            }
            empty = &group->pages[0];
        }
        struct heap_metadata *group = metadata_of(empty);
        uintptr_t base = 0;
        bool mapped = false;
        if (!take_backing(pages, prefer_virtual, &base, &mapped)) {
            if (!stats.poisoned) { (void)release_empty_metadata(group); }
            ++stats.failures;
            ++stats.backing_failures;
            return NULL;
        }
        /* A broken PMM must not let us clear a foreign/live page or release
         * it twice. Retain diagnostics and stop subsequent heap operations. */
        if (!valid_backing(base, backing, NULL)) {
            stats.poisoned = true;
            ++stats.failures;
            return NULL;
        }
        page = empty;
        *page = (struct heap_page){.base = base, .size = size, .mapped = mapped};
        ++group->used;
        if (!run) { wipe((void *)page->base, PAGE_SIZE); }
        stats.pages += pages;
        if (run) {
            stats.run_pages += pages;
        } else {
            ++stats.classes[cls].pages;
        }
        if (mapped) {
            stats.virtual_pages += pages;
            ++stats.virtual_objects;
        }
        if (stats.pages > stats.peak_pages) { stats.peak_pages = stats.pages; }
    }
    unsigned slot = 0;
    while (slot < slots && (page->bits[slot / 64] & (1ULL << (slot % 64)))) { ++slot; }
    if (slot == slots) {
        stats.poisoned = true;
        ++stats.failures;
        return NULL;
    }
    void *out = (void *)(page->base + (uintptr_t)slot * size);
    wipe(out, size);
    page->bits[slot / 64] |= 1ULL << (slot % 64);
    ++page->live;
#ifdef OUROS_DEBUG_MEMORY
    page->requested = bytes;
    hardening_shadow((uintptr_t)out, pages, bytes);
#endif
#ifdef OUROS_KASAN_FULL
    hardening_heap_object((uintptr_t)out, true);
#endif
    ++stats.objects;
    if (run) {
        ++stats.run_objects;
    } else {
        ++stats.classes[cls].objects;
    }
    stats.capacity_bytes += size;
    ++stats.allocations;
    if (stats.objects > stats.peak_objects) { stats.peak_objects = stats.objects; }
    return out;
}
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
static bool magazine_active(void) { return __atomic_load_n(&heap_shared, __ATOMIC_ACQUIRE) && magazines_enabled; }

static void *magazine_alloc(size_t bytes)
{
    if (!bytes || bytes > (16u << (FAST_CLASSES - 1)) || !magazine_active()) { return NULL; }
    size_t size = allocation_size(bytes);
    unsigned cls = class_index(size);
    struct heap_magazine *local = &heap_magazines[smp_current_slot()];
    uint32_t current = __atomic_load_n(&local->claimed[cls], __ATOMIC_RELAXED);
    for (;;) {
        uint32_t available = ((1u << FAST_SLOTS) - 1) & ~current;
        if (!available) { return NULL; }
        uint32_t bit = available & (0u - available);
        if (__atomic_compare_exchange_n(
                &local->claimed[cls], &current, current | bit, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            unsigned slot = (unsigned)__builtin_ctz(bit);
            unsigned char *object = local->storage + FAST_SLOTS * (size - 16) + slot * size;
            wipe(object, size);
            __atomic_fetch_or(&local->live[cls], bit, __ATOMIC_RELEASE);
            __atomic_fetch_add(&local->allocations, 1, __ATOMIC_RELAXED);
            return object;
        }
    }
}

static struct heap_magazine *magazine_lookup(const void *p, unsigned *cls, uint32_t *bit)
{
    if (!magazine_active()) { return NULL; }
    for (unsigned cpu = 0; cpu < SMP_LOCK_SLOTS; ++cpu) {
        struct heap_magazine *cache = &heap_magazines[cpu];
        uintptr_t delta = (uintptr_t)p - (uintptr_t)cache->storage;
        if (delta >= sizeof(cache->storage)) { continue; }
        unsigned size = 16;
        for (*cls = 0; delta >= size * FAST_SLOTS; ++*cls, size *= 2) { delta -= size * FAST_SLOTS; }
        *bit = delta % size ? 0 : 1u << (delta / size);
        return cache;
    }
    return NULL;
}

static bool magazine_release(struct heap_magazine *cache, unsigned cls, uint32_t bit, void *p)
{
    if (!bit || !(__atomic_fetch_and(&cache->live[cls], ~bit, __ATOMIC_ACQ_REL) & bit)) { return false; }
    wipe(p, 16u << cls);
    __atomic_fetch_add(&cache->frees, 1, __ATOMIC_RELAXED);
    __atomic_fetch_and(&cache->claimed[cls], ~bit, __ATOMIC_RELEASE);
    return true;
}
#endif

void *kmalloc(size_t bytes)
{
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
    void *fast = magazine_alloc(bytes);
    if (fast) { return fast; }
#endif
    struct heap_guard guard = heap_enter();
    void *result = malloc_locked(bytes, false);
    heap_leave(guard);
    return result;
}
void *kvmalloc(size_t bytes)
{
    struct heap_guard guard = heap_enter();
    void *result = malloc_locked(bytes, true);
    heap_leave(guard);
    return result;
}
void *kcalloc(size_t count, size_t bytes)
{
    if (count && bytes && bytes <= SIZE_MAX / count) { return kmalloc(count * bytes); }
    struct heap_guard guard = heap_enter();
    ++stats.failures;
    heap_leave(guard);
    return NULL;
}
size_t heap_usable_size(const void *p)
{
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
    unsigned cls;
    uint32_t bit;
    struct heap_magazine *cache = magazine_lookup(p, &cls, &bit);
    if (cache) { return __atomic_load_n(&cache->live[cls], __ATOMIC_ACQUIRE) & bit ? 16u << cls : 0; }
#endif
    struct heap_guard guard = heap_enter();
    unsigned slot;
    struct heap_page *page = owner(p, &slot);
#ifdef OUROS_DEBUG_MEMORY
    size_t result = page ? page->requested : 0;
#else
    size_t result = page ? page->size : 0;
#endif
    heap_leave(guard);
    return result;
}
static bool free_locked(void *p)
{
    if (!p) { return true; }
    unsigned slot;
    struct heap_page *page = owner(p, &slot);
    if (!page) {
#ifdef OUROS_KASAN_FULL
        hardening_heap_bad_free((uintptr_t)p);
#endif
        ++stats.rejected_frees;
        return false;
    }
#ifdef OUROS_KASAN_FULL
    hardening_heap_object((uintptr_t)p, false);
#endif
    size_t size = page->size, backing = backing_size(size);
    unsigned pages = (unsigned)(backing / PAGE_SIZE);
    bool run = pages > 1;
    unsigned cls = run ? HEAP_CLASSES : class_index(size);
    bool clean = true;
    if (page->live == 1) {
#ifdef OUROS_DEBUG_MEMORY
        hardening_shadow(page->base, pages, 0);
#endif
        wipe((void *)page->base, backing);
        bool released;
#if defined(__aarch64__) && !__STDC_HOSTED__
        if (page->mapped) {
            released = mmu_heap_unmap(page->base, pages);
        } else
#endif
        {
            released = page_free_run(page->base, pages);
        }
        if (!released) {
            stats.poisoned = true;
            ++stats.rejected_frees;
            return false;
        }
        if (page->mapped) {
            stats.virtual_pages -= pages;
            --stats.virtual_objects;
        }
        struct heap_metadata *group = metadata_of(page);
        *page = (struct heap_page){0};
        stats.pages -= pages;
        if (run) {
            stats.run_pages -= pages;
        } else {
            --stats.classes[cls].pages;
        }
        --group->used;
        clean = release_empty_metadata(group);
    } else {
        wipe(p, size);
        page->bits[slot / 64] &= ~(1ULL << (slot % 64));
        --page->live;
    }
    --stats.objects;
    if (run) {
        --stats.run_objects;
    } else {
        --stats.classes[cls].objects;
    }
    stats.capacity_bytes -= size;
    if (clean) {
        ++stats.frees;
    } else {
        ++stats.rejected_frees;
    }
    return clean;
}
bool kfree(void *p)
{
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
    unsigned cls;
    uint32_t bit;
    struct heap_magazine *cache = magazine_lookup(p, &cls, &bit);
    if (cache && magazine_release(cache, cls, bit, p)) { return true; }
#endif
    struct heap_guard guard = heap_enter();
    bool result = free_locked(p);
    heap_leave(guard);
    return result;
}
static void *realloc_locked(void *p, size_t bytes)
{
    if (!p) { return malloc_locked(bytes, false); }
    unsigned slot;
    struct heap_page *page = owner(p, &slot);
    if (!page) {
        ++stats.failures;
        return NULL;
    }
    if (!bytes) {
        (void)free_locked(p);
        return NULL;
    }
#ifdef OUROS_DEBUG_MEMORY
    if (bytes <= page->requested) {
        page->requested = bytes;
        hardening_shadow(page->base, (unsigned)(backing_size(page->size) / PAGE_SIZE), bytes);
        return p;
    }
    size_t old = page->requested;
#else
    if (bytes <= page->size) { return p; }
    size_t old = page->size;
#endif
    void *out = malloc_locked(bytes, page->mapped);
    if (!out) { return NULL; }
    memcpy(out, p, old);
    /* A PMM release error poisons the entire heap; no recovery/ownership
     * transfer is claimed in that internal-corruption case. */
    if (!free_locked(p)) { return NULL; }
    return out;
}
void *krealloc(void *p, size_t bytes)
{
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
    unsigned cls;
    uint32_t bit;
    struct heap_magazine *cache = magazine_lookup(p, &cls, &bit);
    if (cache && (__atomic_load_n(&cache->live[cls], __ATOMIC_ACQUIRE) & bit)) {
        if (!bytes) {
            (void)kfree(p);
            return NULL;
        }
        size_t old = 16u << cls;
        if (bytes <= old) { return p; }
        void *out = kmalloc(bytes);
        if (!out) { return NULL; }
        memcpy(out, p, old);
        if (!kfree(p)) {
            (void)kfree(out);
            return NULL;
        }
        return out;
    }
#endif
    struct heap_guard guard = heap_enter();
    void *result = realloc_locked(p, bytes);
    heap_leave(guard);
    return result;
}
struct heap_stats heap_get_stats(void)
{
    struct heap_guard guard = heap_enter();
    struct heap_stats result = stats;
#if defined(__aarch64__) && !__STDC_HOSTED__ && !defined(OUROS_DEBUG_MEMORY)
    if (magazine_active()) {
        for (unsigned cpu = 0; cpu < SMP_LOCK_SLOTS; ++cpu) {
            const struct heap_magazine *cache = &heap_magazines[cpu];
            result.allocations += __atomic_load_n(&cache->allocations, __ATOMIC_RELAXED);
            result.frees += __atomic_load_n(&cache->frees, __ATOMIC_RELAXED);
            for (unsigned cls = 0; cls < FAST_CLASSES; ++cls) {
                uint32_t bits = __atomic_load_n(&cache->live[cls], __ATOMIC_ACQUIRE);
                unsigned live = 0;
                for (; bits; bits &= bits - 1) { ++live; }
                result.classes[cls].objects += live;
                result.objects += live;
                result.capacity_bytes += (size_t)live * (16u << cls);
            }
        }
        if (result.peak_objects < result.objects) { result.peak_objects = result.objects; }
    }
#endif
#if defined(__aarch64__) && !__STDC_HOSTED__
    result.virtual_table_pages = mmu_heap_table_pages();
#endif
    heap_leave(guard);
    return result;
}
static bool check_locked(void)
{
    if (!stats.ready || stats.poisoned) { return false; }
    unsigned pages = 0, objects = 0, run_pages = 0, run_objects = 0, groups = 0, virtual_pages = 0, virtual_objects = 0;
    size_t bytes = 0;
    struct heap_class_stats cls[HEAP_CLASSES] = {0};
    for (const struct heap_metadata *group = metadata; group; group = group->next) {
        if (++groups > stats.metadata_pages || ((uintptr_t)group & (PAGE_SIZE - 1))) { return false; }
        unsigned occupied = 0;
        for (unsigned i = 0; i < DESCRIPTORS; ++i) {
            const struct heap_page *page = &group->pages[i];
            if (!page->base) {
                if (page->size || page->live || page->mapped || page->bits[0] || page->bits[1] || page->bits[2] ||
                    page->bits[3]) {
                    return false;
                }
                continue;
            }
            ++occupied;
            size_t backing = backing_size(page->size);
            if (page->size < HEAP_ALIGNMENT || allocation_size(page->size) != page->size ||
                !valid_backing(page->base, backing, page)) {
                return false;
            }
            bool run = backing > PAGE_SIZE;
            unsigned live = 0, slots = run ? 1 : (unsigned)(PAGE_SIZE / page->size);
            for (unsigned bit = 0; bit < 256; ++bit) {
                if (page->bits[bit / 64] & (1ULL << (bit % 64))) {
                    if (bit >= slots) { return false; }
                    ++live;
                }
            }
            if (!live || live != page->live) { return false; }
#ifdef OUROS_DEBUG_MEMORY
            if (!page->mapped || !page->requested || page->requested > page->size || live != 1) { return false; }
#else
            if (page->mapped && !run) { return false; }
#endif
            unsigned count = (unsigned)(backing / PAGE_SIZE);
            pages += count;
            objects += live;
            bytes += (size_t)live * page->size;
            if (page->mapped) {
                virtual_pages += count;
                ++virtual_objects;
            }
            if (run) {
                run_pages += count;
                ++run_objects;
            } else {
                unsigned c = class_index(page->size);
                ++cls[c].pages;
                cls[c].objects += live;
            }
        }
        if (!occupied || occupied != group->used) { return false; }
    }
    for (unsigned i = 0; i < HEAP_CLASSES; ++i) {
        if (stats.classes[i].size != (unsigned)(HEAP_ALIGNMENT << i) || cls[i].pages != stats.classes[i].pages ||
            cls[i].objects != stats.classes[i].objects) {
            return false;
        }
    }
    return pages == stats.pages && objects == stats.objects && run_pages == stats.run_pages &&
        run_objects == stats.run_objects && groups == stats.metadata_pages && virtual_pages == stats.virtual_pages &&
        virtual_objects == stats.virtual_objects && bytes == stats.capacity_bytes &&
        stats.allocations - stats.frees == objects;
}
bool heap_check(void)
{
    struct heap_guard guard = heap_enter();
    bool result = check_locked();
    heap_leave(guard);
    return result;
}
