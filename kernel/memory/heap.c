/* Original bounded page-backed size-class heap. All ownership metadata stays
 * outside client buffers; invalid pointers are compared, never dereferenced. */
#include "heap.h"
#include "memory.h"
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "cpu.h"
#include "irq.h"
#include "smp_lock.h"
static struct smp_lock heap_lock;
static bool heap_shared;
struct heap_guard { uint64_t flags;unsigned slot; };

void heap_enable_smp(void)
{ __atomic_store_n(&heap_shared,true,__ATOMIC_RELEASE); }

static struct heap_guard heap_enter(void)
{
    if (!__atomic_load_n(&heap_shared,__ATOMIC_ACQUIRE)) { return (struct heap_guard){.slot=SMP_LOCK_SLOTS}; }
    struct heap_guard guard={irq_save(),smp_current_slot()};
    if (!smp_lock_acquire(&heap_lock,guard.slot,timer_ticks(),timer_frequency())) {
        /* The current lock owner may have changed half an allocation. */
        __asm__ volatile("brk #0x43" ::: "memory");
        cpu_halt();
    }
    return guard;
}

static void heap_leave(struct heap_guard guard)
{
    if (guard.slot==SMP_LOCK_SLOTS) { return; }
    smp_lock_release(&heap_lock,guard.slot);
    irq_restore(guard.flags);
}
#else
struct heap_guard { unsigned unused; };
static struct heap_guard heap_enter(void) { return (struct heap_guard){0}; }
static void heap_leave(struct heap_guard guard) { (void)guard; }
#endif

struct heap_page { uintptr_t base;uint64_t bits[4];unsigned size,live; };
static struct heap_page pool[HEAP_MAX_PAGES];
static struct heap_stats stats;
static bool (*allocate_backing)(unsigned,uint64_t *);
static void wipe(void *p,size_t bytes) { volatile unsigned char *v=p;while (bytes--) { *v++=0; } }
static unsigned allocation_size(size_t n)
{
    if (!n || n>HEAP_MAX_ALLOCATION) { return 0; }
    if (n>PAGE_SIZE) { return (unsigned)((n+PAGE_SIZE-1)&~(PAGE_SIZE-1)); }
    unsigned size=HEAP_ALIGNMENT;
    while (size<n) { size*=2; }
    return size;
}
static unsigned backing_size(unsigned size)
{ return size>PAGE_SIZE ? size : (unsigned)PAGE_SIZE; }
static bool overlaps(uintptr_t a,unsigned a_bytes,uintptr_t b,unsigned b_bytes)
{ return a<=b ? b-a<a_bytes : a-b<b_bytes; }
static unsigned class_index(unsigned size)
{ unsigned i=0;while (size>HEAP_ALIGNMENT) { size/=2;++i; }return i; }
static struct heap_page *owner(const void *p,unsigned *slot)
{
    uintptr_t address=(uintptr_t)p;
    if (!stats.ready || stats.poisoned || !address) { return NULL; }
    for (unsigned i=0;i<HEAP_MAX_PAGES;++i) {
        struct heap_page *page=&pool[i];
        if (page->base && address>=page->base && address-page->base<backing_size(page->size)) {
            if (page->size<HEAP_ALIGNMENT || allocation_size(page->size)!=page->size) { stats.poisoned=true;return NULL; }
            uintptr_t offset=address-page->base;if (offset%page->size) { return NULL; }unsigned bit=(unsigned)(offset/page->size);
            if (!(page->bits[bit/64]&(1ULL<<(bit%64)))) { return NULL; }*slot=bit;return page;
        }
    }return NULL;
}
static bool init_locked(bool (*allocate)(unsigned,uint64_t *))
{
    if (stats.ready) { return !stats.poisoned; }
    if (!allocate || !pages_stats().ready) { return false; }
    allocate_backing=allocate;
    for (unsigned i=0;i<HEAP_CLASSES;++i) { stats.classes[i].size=HEAP_ALIGNMENT<<i; }stats.ready=true;return true;
}
bool heap_init_with_pages(bool (*allocate)(unsigned,uint64_t *))
{
    struct heap_guard guard=heap_enter();
    bool result=init_locked(allocate);
    heap_leave(guard);
    return result;
}
bool heap_init(void) { return heap_init_with_pages(page_alloc_run); }
static void *malloc_locked(size_t bytes)
{
    unsigned size=allocation_size(bytes);
    if (!stats.ready || stats.poisoned || !size) { ++stats.failures;return NULL; }
    bool run=size>PAGE_SIZE;
    unsigned pages=backing_size(size)/PAGE_SIZE;
    unsigned slots=run ? 1 : (unsigned)PAGE_SIZE/size;
    struct heap_page *page=NULL,*empty=NULL;
    for (unsigned i=0;i<HEAP_MAX_PAGES;++i) {
        if (!pool[i].base && !empty) { empty=&pool[i]; }
        if (!run && pool[i].base && pool[i].size==size && pool[i].live<slots) { page=&pool[i];break; }
    }
    unsigned cls=run ? HEAP_CLASSES : class_index(size);
    if (!page) {
        uint64_t physical=0;
        if (!empty || pages>HEAP_MAX_PAGES-stats.pages) { ++stats.failures;++stats.page_limit_failures;return NULL; }
        if (!allocate_backing(pages,&physical)) { ++stats.failures;++stats.backing_failures;return NULL; }
        bool valid=physical && physical<=UINTPTR_MAX-(backing_size(size)-1) && !(physical&(PAGE_SIZE-1));
        for (unsigned i=0;valid && i<HEAP_MAX_PAGES;++i) {
            if (pool[i].base && overlaps((uintptr_t)physical,backing_size(size),pool[i].base,backing_size(pool[i].size))) { valid=false; }
        }
        /* A broken PMM must not let us clear a foreign/live page or release
         * it twice. Retain diagnostics and stop subsequent heap operations. */
        if (!valid) { stats.poisoned=true;++stats.failures;return NULL; }
        page=empty;*page=(struct heap_page){.base=(uintptr_t)physical,.size=size};
        if (!run) { wipe((void *)page->base,PAGE_SIZE); }
        stats.pages+=pages;
        if (run) { stats.run_pages+=pages; }else { ++stats.classes[cls].pages; }
        if (stats.pages>stats.peak_pages) { stats.peak_pages=stats.pages; }
    }
    unsigned slot=0;
    while (slot<slots && (page->bits[slot/64]&(1ULL<<(slot%64)))) { ++slot; }
    if (slot==slots) { stats.poisoned=true;++stats.failures;return NULL; }
    void *out=(void *)(page->base+(uintptr_t)slot*size);wipe(out,size);page->bits[slot/64]|=1ULL<<(slot%64);++page->live;
    ++stats.objects;
    if (run) { ++stats.run_objects; }else { ++stats.classes[cls].objects; }
    stats.capacity_bytes+=size;++stats.allocations;
    if (stats.objects>stats.peak_objects) { stats.peak_objects=stats.objects; }return out;
}
void *kmalloc(size_t bytes)
{
    struct heap_guard guard=heap_enter();
    void *result=malloc_locked(bytes);
    heap_leave(guard);
    return result;
}
void *kcalloc(size_t count,size_t bytes)
{
    if (count && count<=HEAP_MAX_ALLOCATION && bytes && bytes<=HEAP_MAX_ALLOCATION/count) { return kmalloc(count*bytes); }
    struct heap_guard guard=heap_enter();
    ++stats.failures;
    heap_leave(guard);
    return NULL;
}
size_t heap_usable_size(const void *p)
{
    struct heap_guard guard=heap_enter();
    unsigned slot;struct heap_page *page=owner(p,&slot);
    size_t result=page ? page->size : 0;
    heap_leave(guard);
    return result;
}
static bool free_locked(void *p)
{
    if (!p) { return true; }unsigned slot;struct heap_page *page=owner(p,&slot);
    if (!page) { ++stats.rejected_frees;return false; }
    unsigned size=page->size,backing=backing_size(size),pages=backing/PAGE_SIZE;
    bool run=pages>1;
    unsigned cls=run ? HEAP_CLASSES : class_index(size);
    if (page->live==1) {
        wipe((void *)page->base,backing);
        if (!page_free_run(page->base,pages)) { stats.poisoned=true;++stats.rejected_frees;return false; }
        *page=(struct heap_page){0};stats.pages-=pages;
        if (run) { stats.run_pages-=pages; }else { --stats.classes[cls].pages; }
    }else { wipe(p,size);page->bits[slot/64]&=~(1ULL<<(slot%64));--page->live; }
    --stats.objects;
    if (run) { --stats.run_objects; }else { --stats.classes[cls].objects; }
    stats.capacity_bytes-=size;++stats.frees;return true;
}
bool kfree(void *p)
{
    struct heap_guard guard=heap_enter();
    bool result=free_locked(p);
    heap_leave(guard);
    return result;
}
static void *realloc_locked(void *p,size_t bytes)
{
    if (!p) { return malloc_locked(bytes); }
    unsigned slot;struct heap_page *page=owner(p,&slot);
    if (!page) { ++stats.failures;return NULL; }
    if (!bytes) { (void)free_locked(p);return NULL; }
    if (bytes<=page->size) { return p; }
    size_t old=page->size;void *out=malloc_locked(bytes);if (!out) { return NULL; }
    for (size_t i=0;i<old;++i) { ((unsigned char *)out)[i]=((const unsigned char *)p)[i]; }
    /* A PMM release error poisons the entire heap; no recovery/ownership
     * transfer is claimed in that internal-corruption case. */
    if (!free_locked(p)) { return NULL; }return out;
}
void *krealloc(void *p,size_t bytes)
{
    struct heap_guard guard=heap_enter();
    void *result=realloc_locked(p,bytes);
    heap_leave(guard);
    return result;
}
struct heap_stats heap_get_stats(void)
{
    struct heap_guard guard=heap_enter();
    struct heap_stats result=stats;
    heap_leave(guard);
    return result;
}
static bool check_locked(void)
{
    if (!stats.ready || stats.poisoned) { return false; }
    unsigned pages=0,objects=0,run_pages=0,run_objects=0;
    size_t bytes=0;struct heap_class_stats cls[HEAP_CLASSES]={0};
    for (unsigned i=0;i<HEAP_MAX_PAGES;++i) {
        const struct heap_page *page=&pool[i];
        if (!page->base) { if (page->size || page->live || page->bits[0] || page->bits[1] || page->bits[2] || page->bits[3]) { return false; }continue; }
        unsigned backing=backing_size(page->size);
        if ((page->base&(PAGE_SIZE-1)) || page->base>UINTPTR_MAX-(backing-1) || page->size<HEAP_ALIGNMENT || allocation_size(page->size)!=page->size) { return false; }
        for (unsigned j=0;j<i;++j) {
            if (pool[j].base && overlaps(page->base,backing,pool[j].base,backing_size(pool[j].size))) { return false; }
        }
        bool run=backing>PAGE_SIZE;
        unsigned live=0,slots=run ? 1 : (unsigned)PAGE_SIZE/page->size;
        for (unsigned bit=0;bit<256;++bit) { if (page->bits[bit/64]&(1ULL<<(bit%64))) { if (bit>=slots) { return false; }++live; } }
        if (!live || live!=page->live) { return false; }
        pages+=backing/PAGE_SIZE;objects+=live;bytes+=(size_t)live*page->size;
        if (run) { run_pages+=backing/PAGE_SIZE;++run_objects; }
        else { unsigned c=class_index(page->size);++cls[c].pages;cls[c].objects+=live; }
    }
    for (unsigned i=0;i<HEAP_CLASSES;++i) { if (stats.classes[i].size!=(unsigned)(HEAP_ALIGNMENT<<i) || cls[i].pages!=stats.classes[i].pages || cls[i].objects!=stats.classes[i].objects) { return false; } }
    return pages==stats.pages && objects==stats.objects && run_pages==stats.run_pages && run_objects==stats.run_objects &&
           bytes==stats.capacity_bytes && stats.allocations-stats.frees==objects;
}
bool heap_check(void)
{
    struct heap_guard guard=heap_enter();
    bool result=check_locked();
    heap_leave(guard);
    return result;
}
