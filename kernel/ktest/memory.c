/* Page allocator and kernel heap cases for the in-kernel test runner. They
 * run on the live allocators, so each case returns everything it took. */
#include "heap.h"
#include "ktest.h"
#include "memory.h"

/* pages_stats() already counts pages held by per-CPU magazines as free. */
static uint64_t live_pages(void) { return pages_stats().allocated_pages; }

static void page_single(struct ktest *t)
{
    uint64_t before = live_pages(), page = 0;
    if (!KTEST_CHECK(t, page_alloc(&page))) { return; }
    KTEST_CHECK(t, page && !(page & (PAGE_SIZE - 1)));
    KTEST_CHECK(t, live_pages() == before + 1);
    KTEST_CHECK(t, page_free(page));
    KTEST_CHECK(t, live_pages() == before);
}

static void page_run(struct ktest *t)
{
    uint64_t before = live_pages(), first = 0;
    if (!KTEST_CHECK(t, page_alloc_run(8, &first))) { return; }
    KTEST_CHECK(t, !(first & (PAGE_SIZE - 1)));
    KTEST_CHECK(t, live_pages() == before + 8);
    KTEST_CHECK(t, page_free_run(first, 8));
    KTEST_CHECK(t, live_pages() == before);
}

static void page_aligned(struct ktest *t)
{
    uint64_t before = live_pages(), first = 0;
    if (!KTEST_CHECK(t, page_alloc_aligned(16, 16, &first))) { return; }
    KTEST_CHECK(t, !(first % (16 * PAGE_SIZE)));
    KTEST_CHECK(t, page_free_run(first, 16));
    KTEST_CHECK(t, live_pages() == before);
}

static void page_distinct(struct ktest *t)
{
    enum { COUNT = 32 };
    uint64_t pages[COUNT], before = live_pages();
    unsigned got = 0;
    while (got < COUNT && page_alloc(&pages[got])) { ++got; }
    KTEST_CHECK(t, got == COUNT);
    for (unsigned i = 0; i < got; ++i) {
        for (unsigned j = i + 1; j < got; ++j) { KTEST_CHECK(t, pages[i] != pages[j]); }
    }
    for (unsigned i = 0; i < got; ++i) { KTEST_CHECK(t, page_free(pages[i])); }
    KTEST_CHECK(t, live_pages() == before);
    struct page_audit audit;
    KTEST_CHECK(t, pages_audit(&audit));
}

/* Page frame records (task 532): tagging, use after free, double free. */
static void page_frames(struct ktest *t)
{
    uint64_t page = 0, before = live_pages(), bad = pages_stats().bad_frees;
    if (!KTEST_CHECK(t, page_alloc(&page))) { return; }
    struct page_frame_info info;
    KTEST_CHECK(t, page_frame_info(page, &info) && info.refs == 1 && info.kind != PAGE_KIND_FREE);
    KTEST_CHECK(t, page_set_kind(page, 1, PAGE_KIND_TABLE, 7));
    KTEST_CHECK(t, page_frame_info(page, &info) && info.kind == PAGE_KIND_TABLE && info.owner == 7);
    KTEST_CHECK(t, !page_set_kind(page, 1, PAGE_KIND_FREE, 0));
    KTEST_CHECK(t, !page_retain(page) && page_references(page) == 1);
    KTEST_CHECK(t, page_free(page));
    KTEST_CHECK(t, page_frame_info(page, &info) && !info.refs && info.kind == PAGE_KIND_FREE);
    /* Use after free: a freed frame refuses every operation. */
    KTEST_CHECK(t, !page_set_kind(page, 1, PAGE_KIND_USER, 0) && !page_retain(page) && !page_references(page));
    KTEST_CHECK(t, !page_release_user(page));
    KTEST_CHECK(t, !page_free(page));
    KTEST_CHECK(t, pages_stats().bad_frees > bad); /* at least the double free */
    KTEST_CHECK(t, live_pages() == before);
    struct page_audit audit;
    KTEST_CHECK(t, pages_audit(&audit));
}

/* Sharing a user page: retains, release order, overflow, freeing a shared page. */
static void page_sharing(struct ktest *t)
{
    uint64_t page = 0, before = live_pages();
    unsigned shared = page_shared_count();
    if (!KTEST_CHECK(t, page_pool_alloc(PAGE_POOL_USER, 1, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &page))) {
        return;
    }
    if (!page_retain(page)) {
        /* The MMU does not accept this page as a user page in this build. */
        KTEST_CHECK(t, page_free(page));
        return;
    }
    struct page_frame_info info;
    KTEST_CHECK(t, page_references(page) == 2 && page_shared_count() == shared + 1);
    KTEST_CHECK(t, page_frame_info(page, &info) && info.kind == PAGE_KIND_USER);
    KTEST_CHECK(t, !page_free(page) && page_references(page) == 2);
    KTEST_CHECK(t, !page_set_kind(page, 1, PAGE_KIND_HEAP, 0));
    unsigned extra = 1;
    while (page_retain(page)) { ++extra; }
    KTEST_CHECK(t, page_references(page) == UINT16_MAX && extra == UINT16_MAX - 1);
    while (extra--) { KTEST_CHECK(t, page_release_user(page)); }
    KTEST_CHECK(t, page_references(page) == 1 && page_shared_count() == shared);
    KTEST_CHECK(t, page_release_user(page) && !page_references(page));
    KTEST_CHECK(t, live_pages() == before);
    struct page_audit audit;
    KTEST_CHECK(t, pages_audit(&audit) && audit.shared_pages == shared);
}

/* Direct reclaim (task 534): with memory exhausted, an allocation succeeds
 * by having the registered shrinker give back reclaimable pages. Only on
 * a small machine (the host test), where exhausting memory is harmless. */
enum { RECLAIM_TAKEN = 16384, RECLAIMABLE = 256 };
static uint64_t taken[RECLAIM_TAKEN], reclaimable[RECLAIMABLE];
static unsigned reclaimable_count;
static unsigned test_shrinker(unsigned pages)
{
    unsigned freed = 0;
    while (freed < pages && reclaimable_count) { freed += page_free(reclaimable[--reclaimable_count]); }
    return freed;
}

static void page_reclaim_direct(struct ktest *t)
{
    if (page_reclaim_stats().free > RECLAIM_TAKEN / 2) { return; }
    uint64_t before = live_pages();
    struct page_reclaim_stats start = page_reclaim_stats();
    page_shrinker previous = page_reclaim_register(test_shrinker);
    unsigned count = 0;
    while (count < RECLAIM_TAKEN && page_alloc(&taken[count])) { ++count; }
    KTEST_CHECK(t, count < RECLAIM_TAKEN && count > RECLAIMABLE);
    uint64_t spare;
    KTEST_CHECK(t, !page_alloc(&spare));
    /* Hand some pages to the shrinker: allocations now succeed through it. */
    while (reclaimable_count < RECLAIMABLE) { reclaimable[reclaimable_count++] = taken[--count]; }
    unsigned extra = 0;
    while (extra < RECLAIMABLE / 2 && page_alloc(&taken[count])) {
        ++count;
        ++extra;
    }
    struct page_reclaim_stats after = page_reclaim_stats();
    KTEST_CHECK(t, extra == RECLAIMABLE / 2 && after.direct_pages >= start.direct_pages + extra);
    KTEST_CHECK(t, after.direct_runs > start.direct_runs && after.lowest_free <= start.min);
    while (count) { KTEST_CHECK(t, page_free(taken[--count])); }
    (void)test_shrinker(RECLAIMABLE);
    KTEST_CHECK(t, page_reclaim_register(previous) == test_shrinker);
    KTEST_CHECK(t, live_pages() == before);
    struct page_audit audit;
    KTEST_CHECK(t, pages_audit(&audit));
}

static void heap_sizes(struct ktest *t)
{
    static const size_t sizes[] = {1, 15, 16, 100, 1000, 4000, 5000, 20000};
    unsigned objects = heap_get_stats().objects;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        unsigned char *p = kmalloc(sizes[i]);
        if (!KTEST_CHECK(t, p)) { continue; }
        KTEST_CHECK(t, !((uintptr_t)p & 15));
        KTEST_CHECK(t, heap_usable_size(p) >= sizes[i]);
        for (size_t b = 0; b < sizes[i]; ++b) { p[b] = (unsigned char)(b * 7 + i); }
        bool intact = true;
        for (size_t b = 0; b < sizes[i]; ++b) { intact &= p[b] == (unsigned char)(b * 7 + i); }
        KTEST_CHECK(t, intact);
        KTEST_CHECK(t, kfree(p));
    }
    KTEST_CHECK(t, heap_get_stats().objects == objects);
    KTEST_CHECK(t, heap_check());
}

static void heap_resize(struct ktest *t)
{
    unsigned objects = heap_get_stats().objects;
    unsigned char *p = kmalloc(24);
    if (!KTEST_CHECK(t, p)) { return; }
    for (unsigned b = 0; b < 24; ++b) { p[b] = (unsigned char)(0xa0 + b); }
    unsigned char *q = krealloc(p, 3000);
    if (KTEST_CHECK(t, q)) {
        bool kept = true;
        for (unsigned b = 0; b < 24; ++b) { kept &= q[b] == (unsigned char)(0xa0 + b); }
        KTEST_CHECK(t, kept);
        KTEST_CHECK(t, heap_usable_size(q) >= 3000);
        KTEST_CHECK(t, kfree(q));
    } else {
        kfree(p);
    }
    unsigned *zeroed = kcalloc(64, sizeof(unsigned));
    if (KTEST_CHECK(t, zeroed)) {
        bool clear = true;
        for (unsigned i = 0; i < 64; ++i) { clear &= !zeroed[i]; }
        KTEST_CHECK(t, clear);
        KTEST_CHECK(t, kfree(zeroed));
    }
    KTEST_CHECK(t, heap_get_stats().objects == objects);
    KTEST_CHECK(t, heap_check());
}

static const struct ktest_case cases[] = {
    {"page-single", page_single},          {"page-run", page_run},       {"page-aligned", page_aligned},
    {"page-distinct", page_distinct},      {"page-frames", page_frames}, {"page-sharing", page_sharing},
    {"page-reclaim", page_reclaim_direct}, {"heap-sizes", heap_sizes},   {"heap-resize", heap_resize}};

KTEST_SUITE(ktest_memory_suite, "memory", cases);
