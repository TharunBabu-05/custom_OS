#include "mmu.h"
#include "hardening.h"
#include "ro_after_init.h"
#include <string.h>

enum { TABLE_ENTRIES = 512, ARENA_PAGES = TABLE_ENTRIES * TABLE_ENTRIES };
/* The top MMU_KSTACK_SIZE of the arena holds kernel stacks, mapped only at
 * exact addresses (mmu_heap_map_at); general mappings stay below it. */
enum {
    KSTACK_TABLES = (unsigned)(MMU_KSTACK_SIZE / (TABLE_ENTRIES * PAGE_SIZE)),
    GENERAL_TABLES = TABLE_ENTRIES - KSTACK_TABLES,
    GENERAL_PAGES = GENERAL_TABLES * TABLE_ENTRIES
};
_Static_assert(MMU_HEAP_SIZE - MMU_KSTACK_SIZE == (uint64_t)GENERAL_PAGES * PAGE_SIZE, "kernel stack region");
_Static_assert(
    MMU_HEAP_SLOT_MIN >= 256 && MMU_HEAP_SLOT_MIN <= MMU_HEAP_SLOT_DEFAULT && MMU_HEAP_SLOT_DEFAULT < 512,
    "heap slots keep bit 38 set and stay inside the 39-bit TTBR0 range");
uint64_t mmu_heap_base_va __ro_after_init = (uint64_t)MMU_HEAP_SLOT_DEFAULT << 30;
static const char *heap_entropy = "fixed";
#define HEAP_VA_BASE ((uintptr_t)MMU_HEAP_BASE)
/* Every user root copies this L1 entry. The shared L2 and its lazily
 * allocated L3 tables have writable Normal-NC identity aliases. */
static _Alignas(PAGE_SIZE) uint64_t middle[TABLE_ENTRIES];
static unsigned short used[TABLE_ENTRIES];
static unsigned tables;
static bool prepared, poisoned;
static unsigned guarded_next = 1;

static bool page_address(uint64_t physical) { return physical && !(physical & ~MMU_OUTPUT_MASK); }

bool mmu_heap_prepare(uint64_t root[512])
{
    uintptr_t physical = (uintptr_t)middle;
    if (!root || prepared || !page_address(physical)) { return false; }
    unsigned slot = MMU_HEAP_SLOT_DEFAULT;
#ifdef OUROS_KASLR
    /* Probe from a random slot so the arena and the kernel stacks at its top
     * land at a base EL0 cannot predict; skip slots the boot map already uses. */
    const char *source;
    uint64_t random = hardening_kaslr_entropy(&source);
    unsigned span = MMU_HEAP_SLOT_DEFAULT - MMU_HEAP_SLOT_MIN + 1;
    for (unsigned tries = 0; tries < span; ++tries) {
        unsigned candidate = MMU_HEAP_SLOT_MIN + (unsigned)((random + tries) % span);
        if (!root[candidate]) {
            slot = candidate;
            heap_entropy = source;
            break;
        }
    }
#endif
    if (root[slot]) { return false; }
    root[slot] = physical | 3u;
    mmu_heap_base_va = (uint64_t)slot << 30;
    prepared = true;
    return true;
}

const char *mmu_heap_entropy(void) { return heap_entropy; }

static uint64_t *leaf(unsigned index) { return (uint64_t *)(uintptr_t)(middle[index] & MMU_OUTPUT_MASK); }

static bool find_span(unsigned pages, unsigned *first)
{
    unsigned run = 0;
    for (unsigned i = 0; i < GENERAL_TABLES; ++i) {
        const uint64_t *table = leaf(i);
        if ((middle[i] & 3) == 1) {
            run = 0;
            continue;
        }
        if (!table) {
            run += TABLE_ENTRIES;
            if (run >= pages) {
                *first = (i + 1) * TABLE_ENTRIES - run;
                return true;
            }
            continue;
        }
        if (used[i] == TABLE_ENTRIES) {
            run = 0;
            continue;
        }
        for (unsigned j = 0; j < TABLE_ENTRIES; ++j) {
            if (table[j]) {
                run = 0;
            } else if (++run >= pages) {
                *first = i * TABLE_ENTRIES + j + 1 - run;
                return true;
            }
        }
    }
    return false;
}

static bool map_blocks(unsigned pages, uintptr_t *base)
{
    unsigned blocks = pages / TABLE_ENTRIES, run = 0, first = 0;
    for (unsigned i = 0; i < GENERAL_TABLES; ++i) {
        run = middle[i] ? 0 : run + 1;
        if (run == blocks) {
            first = i + 1 - run;
            break;
        }
    }
    uint64_t physical;
    if (run != blocks || !page_alloc_aligned(pages, TABLE_ENTRIES, &physical)) { return false; }
    (void)page_set_kind(physical, pages, PAGE_KIND_TABLE, 0);
    for (unsigned i = 0; i < blocks; ++i) {
        uint64_t address = physical + (uint64_t)i * TABLE_ENTRIES * PAGE_SIZE;
        middle[first + i] = mmu_page_descriptor(address, MMU_RW) & ~2ULL;
    }
    mmu_tlb_sync();
    *base = HEAP_VA_BASE + (uintptr_t)first * TABLE_ENTRIES * PAGE_SIZE;
    return true;
}

/* PA bits in invalid descriptors retain the pages' ownership until the
 * broadcast invalidation completes. Empty tables retire in the same pass. */
static bool retire(unsigned first, unsigned pages)
{
    unsigned end = first + pages;
    for (unsigned i = first; i < end; ++i) {
        unsigned index = i / TABLE_ENTRIES;
        leaf(index)[i % TABLE_ENTRIES] &= MMU_OUTPUT_MASK;
        if (!--used[index]) { middle[index] &= MMU_OUTPUT_MASK; }
    }
    mmu_tlb_sync();
    bool clean = true;
    for (unsigned i = first; i < end;) {
        unsigned index = i / TABLE_ENTRIES, limit = (index + 1) * TABLE_ENTRIES;
        if (limit > end) { limit = end; }
        uint64_t *table = leaf(index);
        for (; i < limit; ++i) {
            uint64_t *entry = &table[i % TABLE_ENTRIES];
            if (page_free(*entry)) {
                *entry = 0;
            } else {
                clean = false;
            }
        }
        if (!used[index] && clean) {
            if (page_free((uintptr_t)table)) {
                middle[index] = 0;
                --tables;
            } else {
                clean = false;
            }
        }
    }
    poisoned = !clean;
    return clean;
}

enum map_mode { MAP_ANYWHERE, MAP_GUARDED, MAP_EXACT };

/* Every page from first to first + pages is unmapped and lies in the
 * kernel stack region. */
static bool exact_span_free(unsigned first, unsigned pages)
{
    if (first < GENERAL_PAGES || first >= ARENA_PAGES || pages > ARENA_PAGES - first) { return false; }
    for (unsigned i = first; i < first + pages; ++i) {
        unsigned index = i / TABLE_ENTRIES;
        if ((middle[index] & 3) == 1 || (leaf(index) && leaf(index)[i % TABLE_ENTRIES])) { return false; }
    }
    return true;
}

static enum mmu_heap_result map_heap(unsigned pages, uintptr_t *base, enum map_mode mode)
{
    if (poisoned) { return MMU_HEAP_CORRUPT; }
    unsigned first;
    if (!prepared || !mmu_enabled() || !base || !pages || pages > ARENA_PAGES || pages > pages_stats().free_pages) {
        return MMU_HEAP_UNAVAILABLE;
    }
    if (mode == MAP_EXACT) {
        if (*base < HEAP_VA_BASE || (*base & (PAGE_SIZE - 1))) { return MMU_HEAP_UNAVAILABLE; }
        first = (unsigned)((*base - HEAP_VA_BASE) / PAGE_SIZE);
        if (!exact_span_free(first, pages)) { return MMU_HEAP_UNAVAILABLE; }
    } else if (mode == MAP_GUARDED) {
        if (guarded_next >= GENERAL_PAGES || pages >= GENERAL_PAGES - guarded_next) { return MMU_HEAP_UNAVAILABLE; }
        first = guarded_next;
    } else {
        if (!(pages % TABLE_ENTRIES) && map_blocks(pages, base)) { return MMU_HEAP_OK; }
        if (!find_span(pages, &first)) { return MMU_HEAP_UNAVAILABLE; }
    }
    unsigned mapped = 0;
    bool clean = true;
    for (; mapped < pages; ++mapped) {
        uint64_t data;
        if (!page_alloc(&data)) { break; }
        (void)page_set_kind(data, 1, PAGE_KIND_HEAP, 0);
        uint64_t descriptor = mmu_page_descriptor(data, MMU_RW);
        if (!page_address(data) || !descriptor) {
            clean = false;
            break;
        }
        unsigned position = first + mapped, index = position / TABLE_ENTRIES;
        uint64_t *table = leaf(index);
        if (!table) {
            uint64_t physical;
            if (!page_alloc(&physical)) {
                clean = page_free(data);
                break;
            }
            (void)page_set_kind(physical, 1, PAGE_KIND_TABLE, 0);
            if (!page_address(physical) || physical == data) {
                clean = false;
                break;
            }
            table = (void *)(uintptr_t)physical;
            memset(table, 0, PAGE_SIZE);
            middle[index] = physical | 3u;
            ++tables;
        }
        table[position % TABLE_ENTRIES] = descriptor;
        ++used[index];
    }
    if (mapped != pages) {
        if (mapped) { clean = retire(first, mapped) && clean; }
        poisoned = !clean;
        return clean ? MMU_HEAP_UNAVAILABLE : MMU_HEAP_CORRUPT;
    }
    mmu_tlb_sync();
    *base = HEAP_VA_BASE + (uintptr_t)first * PAGE_SIZE;
    if (mode == MAP_GUARDED) { guarded_next = first + pages + 1; }
    return MMU_HEAP_OK;
}

enum mmu_heap_result mmu_heap_map(unsigned pages, uintptr_t *base) { return map_heap(pages, base, MAP_ANYWHERE); }

enum mmu_heap_result mmu_heap_alias(uint64_t physical, uintptr_t *base)
{
    unsigned first;
    if (poisoned) { return MMU_HEAP_CORRUPT; }
    if (!prepared || !mmu_enabled() || !base || !page_address(physical) || (physical & (PAGE_SIZE - 1)) ||
        !find_span(1, &first)) {
        return MMU_HEAP_UNAVAILABLE;
    }
    unsigned index = first / TABLE_ENTRIES;
    uint64_t *table = leaf(index);
    if (!table) {
        uint64_t page;
        if (!page_alloc(&page)) { return MMU_HEAP_UNAVAILABLE; }
        (void)page_set_kind(page, 1, PAGE_KIND_TABLE, 0);
        table = (void *)(uintptr_t)page;
        memset(table, 0, PAGE_SIZE);
        middle[index] = page | 3u;
        ++tables;
    }
    table[first % TABLE_ENTRIES] = mmu_page_descriptor(physical, MMU_RW);
    ++used[index];
    mmu_tlb_sync();
    *base = HEAP_VA_BASE + (uintptr_t)first * PAGE_SIZE;
#ifdef OUROS_DEBUG_MEMORY
    hardening_shadow(*base, 1, PAGE_SIZE); /* -DebugMemory checks every arena access. */
#endif
    return MMU_HEAP_OK;
}

bool mmu_heap_unalias(uintptr_t base)
{
    if (base < HEAP_VA_BASE || (base & (PAGE_SIZE - 1)) || (base - HEAP_VA_BASE) / PAGE_SIZE >= GENERAL_PAGES) {
        return false;
    }
    unsigned page = (unsigned)((base - HEAP_VA_BASE) / PAGE_SIZE), index = page / TABLE_ENTRIES;
    uint64_t *table = leaf(index);
    if ((middle[index] & 3) != 3 || !table || !(table[page % TABLE_ENTRIES] & 1)) { return false; }
#ifdef OUROS_DEBUG_MEMORY
    hardening_shadow(base, 1, 0);
#endif
    table[page % TABLE_ENTRIES] = 0;
    bool empty = !--used[index];
    if (empty) { middle[index] &= MMU_OUTPUT_MASK; }
    mmu_tlb_sync();
    if (empty) {
        /* Free an empty table as retire() does, so no caller sees its page count move later. */
        if (!page_free((uintptr_t)table)) {
            poisoned = true;
            return false;
        }
        middle[index] = 0;
        --tables;
    }
    return true;
}

enum mmu_heap_result mmu_heap_map_guarded(unsigned pages, uintptr_t *base)
{ return map_heap(pages, base, MAP_GUARDED); }

enum mmu_heap_result mmu_heap_map_at(uintptr_t base, unsigned pages) { return map_heap(pages, &base, MAP_EXACT); }

bool mmu_heap_unmap(uintptr_t base, unsigned pages)
{
    if (poisoned || !prepared || !mmu_enabled() || base < HEAP_VA_BASE || (base & (PAGE_SIZE - 1)) ||
        base - HEAP_VA_BASE >= ARENA_PAGES * PAGE_SIZE || !pages) {
        return false;
    }
    unsigned first = (unsigned)((base - HEAP_VA_BASE) / PAGE_SIZE);
    if (pages > ARENA_PAGES - first) { return false; }
    if ((middle[first / TABLE_ENTRIES] & 3) == 1) {
        if (first % TABLE_ENTRIES || pages % TABLE_ENTRIES) { return false; }
        unsigned index = first / TABLE_ENTRIES, blocks = pages / TABLE_ENTRIES;
        uint64_t physical = middle[index] & MMU_OUTPUT_MASK;
        for (unsigned i = 0; i < blocks; ++i) {
            uint64_t expected = physical + (uint64_t)i * TABLE_ENTRIES * PAGE_SIZE;
            if ((middle[index + i] & (MMU_OUTPUT_MASK | 3)) != (expected | 1)) { return false; }
        }
        for (unsigned i = 0; i < blocks; ++i) { middle[index + i] = 0; }
        mmu_tlb_sync();
        poisoned = !page_free_run(physical, pages);
        return !poisoned;
    }
    for (unsigned i = first; i < first + pages; ++i) {
        unsigned index = i / TABLE_ENTRIES;
        if ((middle[index] & 3) != 3 || (leaf(index)[i % TABLE_ENTRIES] & 3) != 3) { return false; }
    }
    return retire(first, pages);
}

unsigned mmu_heap_table_pages(void) { return tables; }
