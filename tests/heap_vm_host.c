#include "host_assert.h"
#include "mmu.h"

enum { MOCK_PAGES = 1050, SHARED_SLOT = 509 };
static _Alignas(PAGE_SIZE) unsigned char ram[MOCK_PAGES][2 * PAGE_SIZE];
static bool occupied[MOCK_PAGES], enabled;
static unsigned live, invalidations;
static int budget = -1;
static uint64_t root[512];

bool page_alloc(uint64_t *physical)
{
    if (!budget) { return false; }
    for (unsigned i = 0; i < MOCK_PAGES; ++i) {
        if (occupied[i]) { continue; }
        occupied[i] = true;
        ++live;
        if (budget > 0) { --budget; }
        *physical = (uintptr_t)ram[i];
        return true;
    }
    return false;
}

bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner)
{
    (void)physical;
    (void)count;
    (void)owner;
    return kind == PAGE_KIND_TABLE || kind == PAGE_KIND_HEAP;
}
bool page_free(uint64_t physical)
{
    uintptr_t base = (uintptr_t)ram;
    assert(physical >= base && physical - base < sizeof(ram) && (physical - base) % (2 * PAGE_SIZE) == 0);
    unsigned i = (unsigned)((physical - base) / (2 * PAGE_SIZE));
    assert(occupied[i]);
    occupied[i] = false;
    --live;
    return true;
}
bool page_alloc_aligned(unsigned count, unsigned alignment, uint64_t *physical)
{
    (void)count;
    (void)alignment;
    (void)physical;
    return false;
}
bool page_free_run(uint64_t physical, unsigned count)
{
    (void)physical;
    (void)count;
    return false;
}

bool mmu_enabled(void) { return enabled; }
void mmu_tlb_sync(void) { ++invalidations; }
struct page_stats pages_stats(void) { return (struct page_stats){.free_pages = MOCK_PAGES - live}; }

static uint64_t translation(uintptr_t va)
{
    const uint64_t *middle = (const void *)(uintptr_t)(root[SHARED_SLOT] & MMU_OUTPUT_MASK);
    uint64_t entry = middle[(va >> 21) & 511];
    if ((entry & 3) != 3) { return 0; }
    const uint64_t *table = (const void *)(uintptr_t)(entry & MMU_OUTPUT_MASK);
    return table[(va >> 12) & 511];
}

int main(void)
{
    uintptr_t first = UINTPTR_MAX, other = 0;
    assert(mmu_heap_map(1, &first) == MMU_HEAP_UNAVAILABLE && first == UINTPTR_MAX);
    root[SHARED_SLOT] = 3;
    assert(!mmu_heap_prepare(root) && root[SHARED_SLOT] == 3);
    root[SHARED_SLOT] = 0;
    assert(mmu_heap_prepare(root) && !mmu_heap_prepare(root));
    assert(mmu_heap_map(2, &first) == MMU_HEAP_UNAVAILABLE && !live);
    enabled = true;
    assert(mmu_heap_map(1, &first) == MMU_HEAP_OK && first == ((uintptr_t)SHARED_SLOT << 30) && live == 2);
    uint64_t first_pte = translation(first);

    /* Inject backing exhaustion and a failed second-table allocation
     * after mapping nearly two megabytes next to a live buffer. */
    const int limits[] = {0, 1, 510, 512};
    for (unsigned i = 0; i < sizeof(limits) / sizeof(*limits); ++i) {
        budget = limits[i];
        other = UINTPTR_MAX;
        assert(mmu_heap_map(514, &other) == MMU_HEAP_UNAVAILABLE && other == UINTPTR_MAX);
        assert(live == 2 && translation(first) == first_pte && !translation(first + PAGE_SIZE));
    }
    budget = -1;
    assert(
        mmu_heap_map(769, &other) == MMU_HEAP_OK && other == first + PAGE_SIZE && live == 772 &&
        mmu_heap_table_pages() == 2);
    uint64_t previous = 0;
    for (unsigned page = 0; page < 769; ++page) {
        uint64_t pte = translation(other + (uintptr_t)page * PAGE_SIZE);
        assert((pte & 3) == 3 && (pte & (3ULL << 53)) == (3ULL << 53) && !(pte & (3ULL << 6)));
        uint64_t physical = pte & MMU_OUTPUT_MASK;
        assert(physical && (!page || physical != previous + PAGE_SIZE));
        previous = physical;
    }
    assert(!mmu_heap_unmap(other, 770) && live == 772 && translation(other));
    unsigned sync = invalidations;
    assert(mmu_heap_unmap(other, 769) && invalidations == sync + 1 && live == 2);
    assert(!translation(other) && translation(first) == first_pte && !mmu_heap_unmap(other, 769));
    assert(mmu_heap_unmap(first, 1) && !live && !mmu_heap_table_pages());
    assert(mmu_heap_map(769, &other) == MMU_HEAP_OK && other == first);
    assert(mmu_heap_unmap(other, 769) && !live);
    puts(
        "PASS: shared kernel VM arena, scattered backing, permission descriptors, partial-map rollback, table reclaim and virtual address reuse.");
    return 0;
}
