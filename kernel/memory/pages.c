#include "memory.h"
#define BITMAP_WORDS (PMM_ADDRESS_LIMIT/PAGE_SIZE/64)
static uint64_t *used;
static struct memory_range usable[MEMORY_MAX_USABLE];
static struct memory_range pools[PAGE_POOL_COUNT];
static struct page_stats stats;
static unsigned usable_count;
static size_t next_word;
static uint64_t down(uint64_t n) { return n & ~(PAGE_SIZE-1); }
static uint64_t up(uint64_t n) { return n > UINT64_MAX-(PAGE_SIZE-1) ? UINT64_MAX : down(n+PAGE_SIZE-1); }
static void mark_managed(uint64_t start,uint64_t end)
{
    stats.managed_pages+=(end-start)/PAGE_SIZE;
    for (uint64_t page=start/PAGE_SIZE; page<end/PAGE_SIZE; ++page) {
        used[page/64]&=~(1ULL<<(page%64));
    }
}
static bool add_usable(uint64_t start, uint64_t end)
{
    if (start >= end) { return true; }
    if (usable_count == MEMORY_MAX_USABLE) { return false; }
    usable[usable_count++]=(struct memory_range){start,end-start};
    mark_managed(start,end);
    return true;
}
static bool contains(struct memory_range range,uint64_t base,uint64_t bytes)
{ return base>=range.base && bytes<=range.size && base-range.base<=range.size-bytes; }
static bool admit_pool(const struct memory_map *map,unsigned index)
{
    struct memory_range r=map->pools[index];
    if (!r.size) { return !r.base; }
    if (!r.base || r.base%(PAGE_POOL_ALIGNMENT_PAGES*PAGE_SIZE) || r.size!=PAGE_POOL_PAGES*PAGE_SIZE ||
        r.base>PMM_ADDRESS_LIMIT-r.size || (index && r.base==pools[0].base)) { return false; }
    bool present=false;
    for (unsigned i=0;i<map->ram_count;++i) { present|=contains(map->ram[i],r.base,r.size); }
    if (!present) { return false; }
    unsigned found=0;
    for (unsigned i=0;i<map->reserved_count;++i) {
        struct memory_range reserved=map->reserved[i].range;
        if (reserved.base==r.base && reserved.size==r.size) { ++found; }
        else if (r.base<reserved.base+reserved.size && reserved.base<r.base+r.size) { return false; }
    }
    if (found!=1) { return false; }
    pools[index]=r;
    mark_managed(r.base,r.base+r.size);
    return true;
}
bool pages_init(const struct memory_map *map,void *bitmap,size_t bytes)
{
    stats=(struct page_stats){0}; usable_count=0; next_word=0;used=NULL;
    for (unsigned i=0;i<PAGE_POOL_COUNT;++i) { pools[i]=(struct memory_range){0}; }
    if (!bitmap || ((uintptr_t)bitmap&7) || bytes<PMM_BITMAP_BYTES || !map || !map->ram_count || map->ram_count > MEMORY_MAX_RAM ||
        map->reserved_count > MEMORY_MAX_RESERVED ||
        (!!map->pools[PAGE_POOL_DMA].size!=!!map->pools[PAGE_POOL_HEAP].size)) { return false; }
    /* Input must be normalized; reject overlap instead of double-counting it. */
    uint64_t previous_end=0, total=0;
    for (unsigned i=0; i<map->ram_count; ++i) {
        struct memory_range r=map->ram[i];
        if (!r.size || r.base > UINT64_MAX-r.size || (i && r.base < previous_end) ||
            total > UINT64_MAX-r.size) { return false; }
        previous_end=r.base+r.size; total+=r.size;
    }
    for (unsigned i=0; i<map->reserved_count; ++i) {
        struct memory_range r=map->reserved[i].range;
        if (!r.size || r.base > UINT64_MAX-r.size) { return false; }
    }
    used=bitmap;for (size_t i=0;i<BITMAP_WORDS;++i) { used[i]=UINT64_MAX; }
    for (unsigned i=0; i<map->ram_count; ++i) {
        uint64_t at=up(map->ram[i].base), end=down(map->ram[i].base+map->ram[i].size);
        if (end > PMM_ADDRESS_LIMIT) { end=PMM_ADDRESS_LIMIT; }
        while (at < end) {
            uint64_t blocked_end=at, next=end;
            for (unsigned j=0; j<map->reserved_count; ++j) {
                struct memory_range r=map->reserved[j].range;
                uint64_t start=down(r.base), stop=up(r.base+r.size);
                if (start <= at && stop > blocked_end) { blocked_end=stop; }
                else if (start > at && start < next) { next=start; }
            }
            if (blocked_end > at) { at=blocked_end; continue; }
            if (!add_usable(at,next)) { return false; }
            at=next;
        }
    }
    for (unsigned i=0;i<PAGE_POOL_COUNT;++i) { if (!admit_pool(map,i)) { return false; } }
    stats.ram_bytes=total;
    stats.free_pages=stats.managed_pages;
    stats.usable_ranges=usable_count;
    stats.ready=stats.free_pages != 0;
    return stats.ready;
}
_Static_assert(PAGE_POOL_PAGES%64==0 && PAGE_POOL_ALIGNMENT_PAGES%64==0,"page pools cover whole bitmap words");
static bool reserved_word(size_t word)
{
    uint64_t base=(uint64_t)word*64*PAGE_SIZE;
    return contains(pools[PAGE_POOL_DMA],base,PAGE_SIZE) || contains(pools[PAGE_POOL_HEAP],base,PAGE_SIZE);
}
bool page_alloc(uint64_t *physical)
{
    if (!physical || !stats.ready) { return false; }
    if (!stats.free_pages) { ++stats.exhausted_allocations;return false; }
    size_t word=next_word;
    do {
        if (used[word] != UINT64_MAX && !reserved_word(word)) {
            uint64_t free_bits=~used[word]; unsigned bit=0;
            while (!(free_bits & (1ULL<<bit))) { ++bit; }
            used[word]|=1ULL<<bit;
            *physical=((uint64_t)word*64+bit)*PAGE_SIZE;
            next_word=word; --stats.free_pages; ++stats.allocated_pages;
            if (stats.allocated_pages>stats.peak_allocated_pages) { stats.peak_allocated_pages=stats.allocated_pages; }
            return true;
        }
        if (++word == BITMAP_WORDS) { word=0; }
    } while (word != next_word);
    return false;
}
static bool window_pages(struct memory_range window,struct memory_range range,uint64_t *start,uint64_t *end)
{
    if (!window.size || window.base>=PMM_ADDRESS_LIMIT) { return false; }
    uint64_t limit=PMM_ADDRESS_LIMIT;
    if (window.size<limit-window.base) { limit=window.base+window.size; }
    uint64_t first=range.base,stop=first+range.size;
    *start=up(first>window.base ? first : window.base)/PAGE_SIZE;
    *end=(stop<limit ? stop : limit)/PAGE_SIZE;
    return *start<*end;
}
static void scan_layout(struct page_layout *layout,uint64_t start,uint64_t end)
{
    uint64_t run=0;
    layout->managed+=end-start;
    for (uint64_t page=start;page<end;++page) {
        if (used[page/64]&(1ULL<<(page%64))) { run=0;continue; }
        if (!run) { ++layout->runs; }
        ++layout->free;
        if (++run>layout->largest) { layout->largest=run; }
    }
}
struct page_layout page_window_layout(struct memory_range window)
{
    struct page_layout layout={0};
    for (unsigned i=0;stats.ready && i<usable_count;++i) {
        uint64_t start,end;
        if (window_pages(window,usable[i],&start,&end)) { scan_layout(&layout,start,end); }
    }
    return layout;
}
struct memory_range page_pool_range(enum page_pool pool)
{ return stats.ready && (unsigned)pool<PAGE_POOL_COUNT ? pools[pool] : (struct memory_range){0}; }
struct page_layout page_pool_layout(enum page_pool pool)
{
    struct page_layout layout={0};
    struct memory_range range=page_pool_range(pool);
    if (range.size) { scan_layout(&layout,range.base/PAGE_SIZE,(range.base+range.size)/PAGE_SIZE); }
    return layout;
}
static bool allocate_range(uint64_t start,uint64_t end,unsigned count,unsigned alignment,unsigned boundary,uint64_t *physical)
{
    uint64_t mask=alignment-1;
    for (uint64_t first=(start+mask)&~mask;first<end && count<=end-first;) {
        if (boundary && (first&(boundary-1))+count>boundary) {
            first=(first+boundary)&~((uint64_t)boundary-1);
            continue;
        }
        uint64_t page=first,stop=first+count;
        while (page<stop && !(used[page/64]&(1ULL<<(page%64)))) { ++page; }
        if (page!=stop) {
            first=(page+1+mask)&~mask;
            continue;
        }
        for (page=first;page<stop;++page) { used[page/64]|=1ULL<<(page%64); }
        stats.free_pages-=count;
        stats.allocated_pages+=count;
        if (stats.allocated_pages>stats.peak_allocated_pages) { stats.peak_allocated_pages=stats.allocated_pages; }
        *physical=first*PAGE_SIZE;
        return true;
    }
    return false;
}
bool page_alloc_window(unsigned count,unsigned alignment,unsigned boundary,
                       struct memory_range window,uint64_t *physical)
{
    if (!count || !physical || !alignment || (alignment&(alignment-1)) ||
        (boundary && ((boundary&(boundary-1)) || count>boundary)) ||
        alignment>PMM_ADDRESS_LIMIT/PAGE_SIZE || !stats.ready || count>stats.free_pages) { return false; }
    for (unsigned i=0;i<usable_count;++i) {
        uint64_t start,end;
        if (window_pages(window,usable[i],&start,&end) &&
            allocate_range(start,end,count,alignment,boundary,physical)) { return true; }
    }
    ++stats.exhausted_allocations;
    return false;
}
bool page_pool_alloc(enum page_pool pool,unsigned count,struct memory_range window,uint64_t *physical)
{
    if ((unsigned)pool>=PAGE_POOL_COUNT || !stats.ready || !count || !physical) { return false; }
    struct memory_range range=pools[pool];
    if (!range.size) { return page_alloc_window(count,1,0,window,physical); }
    uint64_t start,end;
    if (window_pages(window,range,&start,&end) && allocate_range(start,end,count,1,0,physical)) { return true; }
    ++stats.exhausted_allocations;
    return false;
}
bool page_alloc_aligned(unsigned count,unsigned alignment,uint64_t *physical)
{ return page_alloc_window(count,alignment,0,(struct memory_range){0,PMM_ADDRESS_LIMIT},physical); }
bool page_alloc_run(unsigned count,uint64_t *physical)
{ return page_alloc_aligned(count,1,physical); }

bool page_free_run(uint64_t physical,unsigned count)
{
    if (!stats.ready || !count || (physical&(PAGE_SIZE-1)) || physical>=PMM_ADDRESS_LIMIT ||
        count>(PMM_ADDRESS_LIMIT-physical)/PAGE_SIZE) { return false; }
    bool managed=false;
    uint64_t bytes=(uint64_t)count*PAGE_SIZE;
    for (unsigned i=0; i<usable_count; ++i) {
        if (contains(usable[i],physical,bytes)) {
            managed=true;break;
        }
    }
    for (unsigned i=0;!managed && i<PAGE_POOL_COUNT;++i) { managed=contains(pools[i],physical,bytes); }
    if (!managed) { return false; }
    uint64_t first=physical/PAGE_SIZE,stop=first+count;
    for (uint64_t page=first;page<stop;++page) {
        if (!(used[page/64]&(1ULL<<(page%64)))) { return false; }
    }
    for (uint64_t page=first;page<stop;++page) { used[page/64]&=~(1ULL<<(page%64)); }
    if (first/64<next_word) { next_word=(size_t)(first/64); }
    stats.free_pages+=count;
    stats.allocated_pages-=count;
    return true;
}
bool page_free(uint64_t physical)
{ return page_free_run(physical,1); }
struct page_stats pages_stats(void) { return stats; }
