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

static const struct ktest_case cases[] = {{"page-single", page_single},   {"page-run", page_run},
                                          {"page-aligned", page_aligned}, {"page-distinct", page_distinct},
                                          {"heap-sizes", heap_sizes},     {"heap-resize", heap_resize}};

KTEST_SUITE(ktest_memory_suite, "memory", cases);
