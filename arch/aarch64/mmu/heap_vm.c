#include "mmu.h"
#include <string.h>

enum { HEAP_ROOT_SLOT=509, TABLE_ENTRIES=512, ARENA_PAGES=TABLE_ENTRIES*TABLE_ENTRIES };
#define HEAP_VA_BASE ((uintptr_t)HEAP_ROOT_SLOT<<30)
/* Every user root copies this L1 entry. The shared L2 and its lazily
 * allocated L3 tables have writable Normal-NC identity aliases. */
static _Alignas(PAGE_SIZE) uint64_t middle[TABLE_ENTRIES];
static unsigned short used[TABLE_ENTRIES];
static unsigned tables;
static bool prepared,poisoned;

static bool page_address(uint64_t physical)
{ return physical && !(physical&~MMU_OUTPUT_MASK); }

bool mmu_heap_prepare(uint64_t root[512])
{
    uintptr_t physical=(uintptr_t)middle;
    if (!root || prepared || root[HEAP_ROOT_SLOT] || !page_address(physical)) { return false; }
    root[HEAP_ROOT_SLOT]=physical|3u;
    prepared=true;
    return true;
}

static uint64_t *leaf(unsigned index)
{ return (uint64_t *)(uintptr_t)(middle[index]&MMU_OUTPUT_MASK); }

static bool find_span(unsigned pages,unsigned *first)
{
    unsigned run=0;
    for (unsigned i=0;i<TABLE_ENTRIES;++i) {
        const uint64_t *table=leaf(i);
        if (!table) {
            run+=TABLE_ENTRIES;
            if (run>=pages) { *first=(i+1)*TABLE_ENTRIES-run;return true; }
            continue;
        }
        if (used[i]==TABLE_ENTRIES) { run=0;continue; }
        for (unsigned j=0;j<TABLE_ENTRIES;++j) {
            if (table[j]) { run=0; }
            else if (++run>=pages) { *first=i*TABLE_ENTRIES+j+1-run;return true; }
        }
    }
    return false;
}

/* PA bits in invalid descriptors retain the pages' ownership until the
 * broadcast invalidation completes. Empty tables retire in the same pass. */
static bool retire(unsigned first,unsigned pages)
{
    unsigned end=first+pages;
    for (unsigned i=first;i<end;++i) {
        unsigned index=i/TABLE_ENTRIES;
        leaf(index)[i%TABLE_ENTRIES]&=MMU_OUTPUT_MASK;
        if (!--used[index]) { middle[index]&=MMU_OUTPUT_MASK; }
    }
    mmu_tlb_sync();
    bool clean=true;
    for (unsigned i=first;i<end;) {
        unsigned index=i/TABLE_ENTRIES,limit=(index+1)*TABLE_ENTRIES;
        if (limit>end) { limit=end; }
        uint64_t *table=leaf(index);
        for (;i<limit;++i) {
            uint64_t *entry=&table[i%TABLE_ENTRIES];
            if (page_free(*entry)) { *entry=0; }
            else { clean=false; }
        }
        if (!used[index] && clean) {
            if (page_free((uintptr_t)table)) { middle[index]=0;--tables; }
            else { clean=false; }
        }
    }
    poisoned=!clean;
    return clean;
}

enum mmu_heap_result mmu_heap_map(unsigned pages,uintptr_t *base)
{
    if (poisoned) { return MMU_HEAP_CORRUPT; }
    unsigned first;
    if (!prepared || !mmu_enabled() || !base || !pages || pages>ARENA_PAGES ||
        pages>pages_stats().free_pages || !find_span(pages,&first)) {
        return MMU_HEAP_UNAVAILABLE;
    }
    unsigned mapped=0;
    bool clean=true;
    for (;mapped<pages;++mapped) {
        uint64_t data;
        if (!page_alloc(&data)) { break; }
        uint64_t descriptor=mmu_page_descriptor(data,MMU_RW);
        if (!page_address(data) || !descriptor) { clean=false;break; }
        unsigned position=first+mapped,index=position/TABLE_ENTRIES;
        uint64_t *table=leaf(index);
        if (!table) {
            uint64_t physical;
            if (!page_alloc(&physical)) { clean=page_free(data);break; }
            if (!page_address(physical) || physical==data) { clean=false;break; }
            table=(void *)(uintptr_t)physical;
            memset(table,0,PAGE_SIZE);
            middle[index]=physical|3u;
            ++tables;
        }
        table[position%TABLE_ENTRIES]=descriptor;
        ++used[index];
    }
    if (mapped!=pages) {
        if (mapped) { clean=retire(first,mapped) && clean; }
        poisoned=!clean;
        return clean ? MMU_HEAP_UNAVAILABLE : MMU_HEAP_CORRUPT;
    }
    mmu_tlb_sync();
    *base=HEAP_VA_BASE+(uintptr_t)first*PAGE_SIZE;
    return MMU_HEAP_OK;
}

bool mmu_heap_unmap(uintptr_t base,unsigned pages)
{
    if (poisoned || !prepared || !mmu_enabled() || base<HEAP_VA_BASE ||
        (base&(PAGE_SIZE-1)) || base-HEAP_VA_BASE>=ARENA_PAGES*PAGE_SIZE || !pages) { return false; }
    unsigned first=(unsigned)((base-HEAP_VA_BASE)/PAGE_SIZE);
    if (pages>ARENA_PAGES-first) { return false; }
    for (unsigned i=first;i<first+pages;++i) {
        unsigned index=i/TABLE_ENTRIES;
        if ((middle[index]&3)!=3 || (leaf(index)[i%TABLE_ENTRIES]&3)!=3) { return false; }
    }
    return retire(first,pages);
}

unsigned mmu_heap_table_pages(void) { return tables; }
