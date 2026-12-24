/* The actual heap implementation, with guarded mock PMM pages. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "host_assert.h"
#include "heap.h"
#include "memory.h"
enum {
    SINGLE_PAGES = 224,
    RUN_PAGES = 1024,
    RUN_BYTES = RUN_PAGES * PAGE_SIZE,
    HOST_PAGES = SINGLE_PAGES + 2 * RUN_PAGES,
    ARENA_PAGES = 2 * SINGLE_PAGES + 2 * (RUN_PAGES + 1)
};
static unsigned char *arena;
static bool occupied[HOST_PAGES], pmm_ready, release_fail, duplicate, unaligned;
static unsigned live, acquires;
static int budget = -1;
static unsigned char *page_at(unsigned i)
{
    if (i < SINGLE_PAGES) { return arena + (size_t)i * 2 * PAGE_SIZE; }
    unsigned run_index = i - SINGLE_PAGES;
    return arena + (size_t)(2 * SINGLE_PAGES + run_index + run_index / RUN_PAGES) * PAGE_SIZE;
}
bool page_alloc_run(unsigned count, uint64_t *out)
{
    ++acquires;
    if (!out || !pmm_ready || !count || count > HOST_PAGES || budget == 0) { return false; }
    if (duplicate || unaligned) {
        *out = (uintptr_t)page_at(0) + (unaligned ? 1 : 0);
        return true;
    }
    for (unsigned i = 0; i <= HOST_PAGES - count; ++i) {
        if (page_at(i + count - 1) != page_at(i) + (count - 1) * PAGE_SIZE) { continue; }
        unsigned j = 0;
        while (j < count && !occupied[i + j]) { ++j; }
        if (j != count) { continue; }
        for (j = 0; j < count; ++j) { occupied[i + j] = true; }
        live += count;
        if (budget > 0) { --budget; }
        memset(page_at(i), 0xa5, count * PAGE_SIZE);
        *out = (uintptr_t)page_at(i);
        return true;
    }
    return false;
}
bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner)
{
    (void)physical;
    (void)count;
    (void)owner;
    return kind == PAGE_KIND_HEAP;
}
bool page_free_run(uint64_t physical, unsigned count)
{
    if (release_fail || !count || count > HOST_PAGES) { return false; }
    for (unsigned i = 0; i <= HOST_PAGES - count; ++i) {
        if ((uintptr_t)page_at(i) != physical || page_at(i + count - 1) != page_at(i) + (count - 1) * PAGE_SIZE) {
            continue;
        }
        for (unsigned j = 0; j < count; ++j) { assert(occupied[i + j]); }
        for (unsigned j = 0; j < count * PAGE_SIZE; ++j) { assert(!page_at(i)[j]); }
        for (unsigned j = 0; j < count; ++j) { occupied[i + j] = false; }
        live -= count;
        return true;
    }
    return false;
}
struct page_stats pages_stats(void)
{ return (struct page_stats){.ready = pmm_ready, .free_pages = HOST_PAGES - live, .allocated_pages = live}; }
static void empty(void)
{
    struct heap_stats h = heap_get_stats();
    assert(!live && !h.pages && !h.metadata_pages && !h.objects && !h.capacity_bytes && heap_check());
}
static void boundaries(void)
{
    assert(!kmalloc(1) && !heap_init());
    pmm_ready = true;
    assert(heap_init() && heap_check() && !acquires && kfree(NULL));
    assert(
        !kmalloc(0) && !kmalloc(SIZE_MAX) && !kcalloc(SIZE_MAX, 16) && !kcalloc(16, SIZE_MAX) && !kcalloc(0, 1) &&
        !kcalloc(1, 0));
    for (unsigned size = 1; size <= 4096; ++size) {
        unsigned char *p = kmalloc(size);
        assert(p && !((uintptr_t)p & 15));
        size_t capacity = heap_usable_size(p);
        assert(capacity >= size && capacity <= 4096 && !(capacity & (capacity - 1)));
        assert(heap_init() && heap_usable_size(p) == capacity);
        for (unsigned i = 0; i < capacity; ++i) {
            assert(!p[i]);
            p[i] = (unsigned char)(i + 1);
        }
        assert(!kfree(p + 1) && !heap_usable_size(p + 1));
        for (unsigned i = 0; i < capacity; ++i) { assert(p[i] == (unsigned char)(i + 1)); }
        assert(kfree(p) && !kfree(p) && !heap_usable_size(p));
        empty();
    }
    /* Foreign and completely inaccessible addresses must never be read. */
    assert(!kfree(arena + PAGE_SIZE) && !kfree((void *)(uintptr_t)1) && !kfree((void *)UINTPTR_MAX));
    assert(!krealloc(arena + PAGE_SIZE, 10) && !heap_usable_size(arena + PAGE_SIZE));
    puts(
        "PASS: every size 1..4096, zeroing/alignment/classes, no eager pages, idempotent initialization, overflow/invalid/interior/double/guard-pointer rejection and page wiping/reclamation");
}
static void packing(void)
{
    void *p[257];
    for (unsigned i = 0; i < 257; ++i) {
        p[i] = kmalloc(1);
        assert(p[i]);
        for (unsigned j = 0; j < i; ++j) { assert(p[i] != p[j]); }
        memset(p[i], (unsigned char)i, 16);
    }
    assert(live == 3 && heap_get_stats().objects == 257 && heap_get_stats().capacity_bytes == 257 * 16 && heap_check());
    for (unsigned i = 0; i < 256; i += 2) {
        assert(kfree(p[i]) && !kfree(p[i]));
        p[i] = NULL;
    }
    for (unsigned i = 1; i < 257; i += 2) {
        for (unsigned j = 0; j < 16; ++j) { assert(((unsigned char *)p[i])[j] == (unsigned char)i); }
    }
    for (unsigned i = 0; i < 257; ++i) {
        if (p[i]) { assert(kfree(p[i])); }
    }
    empty();
    for (unsigned cls = 0; cls < HEAP_CLASSES; ++cls) {
        unsigned size = 16u << cls, count = 4096 / size;
        for (unsigned i = 0; i < count; ++i) {
            p[i] = kmalloc(size);
            assert(p[i]);
        }
        assert(live == 2 && heap_check());
        for (unsigned i = 0; i < count; ++i) { assert(kfree(p[i])); }
        empty();
    }
    puts(
        "PASS: all nine classes pack a full page, 256 small objects share a page, freed slots preserve neighbors and empty class pages return to PMM");
}
static void failures(void)
{
    unsigned char *p = kmalloc(17);
    assert(p);
    memset(p, 0x5a, 32);
    unsigned oldlive = live;
    budget = 0;
    struct heap_stats initial = heap_get_stats();
    assert(!krealloc(p, 4096) && heap_usable_size(p) == 32 && live == oldlive);
    for (unsigned i = 0; i < 32; ++i) { assert(p[i] == 0x5a); }
    assert(
        heap_get_stats().backing_failures == initial.backing_failures + 1 &&
        heap_get_stats().metadata_failures == initial.metadata_failures);
    assert(krealloc(p, 1) == p && heap_usable_size(p) == 32 && !krealloc(p, SIZE_MAX));
    budget = -1;
    unsigned char *grown = krealloc(p, 257);
    assert(grown && heap_usable_size(grown) == 512 && !heap_usable_size(p));
    for (unsigned i = 0; i < 512; ++i) { assert(grown[i] == (i < 32 ? 0x5a : 0)); }
    assert(!krealloc(grown, 0));
    empty();
    p = krealloc(NULL, 1);
    assert(p && kfree(p));
    p = kcalloc(7, 9);
    assert(p && heap_usable_size(p) == 64);
    for (unsigned i = 0; i < 64; ++i) { assert(!p[i]); }
    assert(kfree(p));
    empty();
    void *full[200];
    for (unsigned i = 0; i < 200; ++i) {
        full[i] = kmalloc(4096);
        assert(full[i]);
    }
    struct heap_stats snapshot = heap_get_stats();
    assert(
        snapshot.pages == 200 && snapshot.metadata_pages > 1 && live == snapshot.pages + snapshot.metadata_pages &&
        heap_check());
    for (unsigned i = 0; i < 200; ++i) { assert(kfree(full[i])); }
    empty();
    budget = 0;
    assert(!kmalloc(1) && !live && heap_get_stats().metadata_failures == snapshot.metadata_failures + 1);
    budget = 1;
    assert(!kmalloc(1));
    empty();
    budget = -1;
    puts(
        "PASS: dynamic metadata across 200 slabs, metadata and backing failure rollback, overflow rejection and growth atomicity.");
}
static void large_runs(void)
{
    unsigned char *p = kcalloc(3, 1500);
    assert(p && heap_usable_size(p) == 2 * PAGE_SIZE && live == 3);
    struct heap_stats snapshot = heap_get_stats();
    assert(snapshot.run_objects == 1 && snapshot.run_pages == 2);
    for (size_t i = 0; i < 2 * PAGE_SIZE; ++i) {
        assert(!p[i]);
        p[i] = (unsigned char)i;
    }
    assert(!kfree(p + PAGE_SIZE) && heap_usable_size(p + PAGE_SIZE) == 0);
    budget = 0;
    assert(!krealloc(p, RUN_BYTES) && heap_check());
    budget = -1;
    unsigned char *grown = krealloc(p, RUN_BYTES);
    assert(grown && heap_usable_size(grown) == RUN_BYTES && live == RUN_PAGES + 1 && !heap_usable_size(p));
    for (size_t i = 0; i < RUN_BYTES; ++i) { assert(grown[i] == (i < 2 * PAGE_SIZE ? (unsigned char)i : 0)); }
    assert(heap_check() && kfree(grown) && !kfree(grown));
    empty();
    puts(
        "PASS: page-run capacity, zeroing, interior rejection, growth through exhaustion, data preservation and release");
}
static void random_cases(void)
{
    struct object {
        unsigned char *p;
        size_t capacity;
        unsigned char pattern;
    } slots[384] = {0};
    uint32_t random = 0x1278ab34;
    for (unsigned iteration = 0; iteration < 40000; ++iteration) {
        random = random * 1664525u + 1013904223u;
        unsigned index = (random >> 8) % 384;
        struct object *o = &slots[index];
        if (o->p) {
            assert(heap_usable_size(o->p) == o->capacity);
            for (unsigned j = 0; j < o->capacity; ++j) { assert(o->p[j] == o->pattern); }
        }
        random = random * 1664525u + 1013904223u;
        size_t bytes = 1 + (random % 4096);
        if (o->p && (random & 3) == 0) {
            assert(kfree(o->p));
            *o = (struct object){0};
        } else {
            unsigned char *out = o->p ? krealloc(o->p, bytes) : kmalloc(bytes);
            if (out) {
                size_t cap = heap_usable_size(out);
                assert(cap >= bytes);
                for (unsigned j = 0; j < 384; ++j) {
                    if (j != index && slots[j].p) {
                        uintptr_t a = (uintptr_t)out, b = (uintptr_t)slots[j].p;
                        assert(a + cap <= b || b + slots[j].capacity <= a);
                    }
                }
                if (o->p) {
                    for (size_t j = 0; j < o->capacity; ++j) { assert(out[j] == o->pattern); }
                } else {
                    for (size_t j = 0; j < cap; ++j) { assert(!out[j]); }
                }
                *o = (struct object){out, cap, (unsigned char)(iteration + 1)};
                memset(out, o->pattern, cap);
            } else if (o->p) {
                assert(heap_usable_size(o->p) == o->capacity);
                for (size_t j = 0; j < o->capacity; ++j) { assert(o->p[j] == o->pattern); }
            }
        }
        if (!(iteration % 127)) {
            struct heap_stats h = heap_get_stats();
            assert(heap_check() && h.pages + h.metadata_pages == live);
        }
    }
    for (unsigned i = 0; i < 384; ++i) {
        if (slots[i].p) { assert(kfree(slots[i].p)); }
    }
    empty();
    puts(
        "PASS: 40000 mixed allocation/grow/shrink/free operations, independent no-overlap/live-pattern model, bounded capacity and guard pages, no leaks or ownership-counter drift");
}
int main(int argc, char **argv)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    assert(system.dwPageSize == PAGE_SIZE);
    arena = VirtualAlloc(NULL, ARENA_PAGES * PAGE_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(arena);
    for (unsigned i = 0; i < HOST_PAGES; ++i) {
        if (i < SINGLE_PAGES || (i - SINGLE_PAGES + 1) % RUN_PAGES == 0) {
            DWORD previous;
            assert(VirtualProtect(page_at(i) + PAGE_SIZE, PAGE_SIZE, PAGE_NOACCESS, &previous));
        }
    }
    if (argc == 2) {
        pmm_ready = true;
        assert(heap_init());
        unsigned char *p = kmalloc(16);
        assert(p);
        memset(p, 0x6b, 16);
        if (!strcmp(argv[1], "release")) {
            release_fail = true;
            assert(!kfree(p));
        } else {
            if (!strcmp(argv[1], "duplicate")) {
                duplicate = true;
            } else {
                assert(!strcmp(argv[1], "unaligned"));
                unaligned = true;
            }
            assert(!kmalloc(32));
            for (unsigned i = 0; i < 16; ++i) { assert(p[i] == 0x6b); }
        }
        struct heap_stats h = heap_get_stats();
        unsigned calls = acquires;
        assert(
            h.poisoned && h.objects == 1 && h.pages == 1 && !heap_check() && !heap_init() && !kmalloc(16) &&
            acquires == calls && !kfree(p));
        printf(
            "PASS: PMM %s failure stops heap access without clearing foreign/live memory or claiming successful reclamation\n",
            argv[1]);
    } else {
        assert(argc == 1);
        boundaries();
        packing();
        failures();
        large_runs();
        random_cases();
    }
    assert(VirtualFree(arena, 0, MEM_RELEASE));
    return 0;
}
