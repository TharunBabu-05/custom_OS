#include "block.h"

/* Boot CPU only, like the transports underneath it. One backing page can
 * remember any subset of its eight sectors without reading outside the
 * requested contiguous window. */
enum { SECTOR_BYTES=512, SECTORS_PER_PAGE=BLOCK_CACHE_PAGE_BYTES/SECTOR_BYTES };
static struct cache_page {
    enum block_result (*read)(void *,uint64_t,unsigned char *);
    void *context;
    uint64_t first,used;
    unsigned valid;
} cache[BLOCK_CACHE_PAGES];
static unsigned char *backing;
static uint64_t cache_clock,cache_hits,cache_misses,cache_evictions,read_ahead_batches,read_ahead_sectors;
static struct {
    const struct block_device *device;
    uint64_t first;
    unsigned dirty;
    uint64_t batches,sectors;
} stage;

bool block_cache_init(void *arena,size_t bytes)
{
    if (!arena || ((uintptr_t)arena&(BLOCK_CACHE_PAGE_BYTES-1)) ||
        bytes!=BLOCK_CACHE_PAGE_BYTES*BLOCK_CACHE_BACKING_PAGES || bytes-1>UINTPTR_MAX-(uintptr_t)arena) { return false; }
    if (backing) { return backing==arena; }
    backing=arena;
    return true;
}

static void copy_sector(void *destination,const void *source)
{ unsigned char *d=destination;const unsigned char *s=source;for (unsigned i=0;i<SECTOR_BYTES;++i) { d[i]=s[i]; } }

static unsigned sector_slot(uint64_t lba) { return (unsigned)(lba%SECTORS_PER_PAGE); }
static struct cache_page *page_find(const struct block_device *device,uint64_t lba)
{
    uint64_t first=lba-sector_slot(lba);
    for (unsigned i=0;i<BLOCK_CACHE_PAGES;++i) {
        struct cache_page *p=&cache[i];
        if (p->valid && p->first==first && p->read==device->read && p->context==device->context) { return p; }
    }
    return NULL;
}

static struct cache_page *cache_find(const struct block_device *device,uint64_t lba)
{
    struct cache_page *page=page_find(device,lba);
    return page && (page->valid&(1u<<sector_slot(lba))) ? page : NULL;
}

static unsigned char *sector_data(const struct cache_page *page,uint64_t lba)
{ return backing+(size_t)(page-cache)*BLOCK_CACHE_PAGE_BYTES+sector_slot(lba)*SECTOR_BYTES; }

void block_cache_reset(void)
{
    for (unsigned i=0;i<BLOCK_CACHE_PAGES;++i) { cache[i].valid=0; }
}

void block_cache_invalidate(const struct block_device *device,uint64_t first,uint64_t sectors)
{
    for (unsigned i=0;i<BLOCK_CACHE_PAGES;++i) {
        struct cache_page *page=&cache[i];
        if (!page->valid || page->read!=device->read || page->context!=device->context) { continue; }
        for (unsigned bit=0;bit<SECTORS_PER_PAGE;++bit) {
            uint64_t lba=page->first+bit;
            if (lba>=first && lba-first<sectors) { page->valid&=~(1u<<bit); }
        }
    }
}

struct block_cache_stats block_cache_stats(void)
{
    struct block_cache_stats s={.hits=cache_hits,.misses=cache_misses,.evictions=cache_evictions,
        .read_ahead_batches=read_ahead_batches,.read_ahead_sectors=read_ahead_sectors,
        .write_batches=stage.batches,.write_sectors=stage.sectors};
    if (backing) { s.capacity=BLOCK_CACHE_PAGES*SECTORS_PER_PAGE; }
    for (unsigned i=0;i<BLOCK_CACHE_PAGES;++i) {
        unsigned valid=cache[i].valid;
        if (valid) { ++s.pages; }
        while (valid) { ++s.valid;valid&=valid-1; }
    }
    return s;
}

static void remember(const struct block_device *device,uint64_t lba,const unsigned char *bytes)
{
    struct cache_page *slot=page_find(device,lba);
    if (!slot) {
        slot=&cache[0];
        for (unsigned i=0;i<BLOCK_CACHE_PAGES;++i) {
            if (!cache[i].valid) { slot=&cache[i];break; }
            if (cache[i].used<slot->used) { slot=&cache[i]; }
        }
        if (slot->valid) { ++cache_evictions; }
        *slot=(struct cache_page){.read=device->read,.context=device->context,.first=lba-sector_slot(lba)};
    }
    copy_sector(sector_data(slot,lba),bytes);
    slot->used=++cache_clock;
    slot->valid|=1u<<sector_slot(lba);
}

enum block_result block_read_window(const struct block_device *device,uint64_t lba,void *sector,unsigned contiguous)
{
    if (!device || !device->read || !sector || !contiguous) { return BLOCK_ARGUMENT; }
    if (lba>=device->sectors) { return BLOCK_RANGE; }
    if (device->check_media) {
        enum block_result state=device->check_media(device->context);
        if (state!=BLOCK_OK) {
            block_cache_invalidate(device,0,device->sectors);
            return state;
        }
    }
    if (!device->cached || !backing) { return device->read(device->context,lba,sector); }
    struct cache_page *e=cache_find(device,lba);
    if (e) { ++cache_hits;e->used=++cache_clock;copy_sector(sector,sector_data(e,lba));return BLOCK_OK; }
    ++cache_misses;
    unsigned count=1;
    while (device->read_batch && count<contiguous && count<BLOCK_BATCH_SECTORS &&
           count<device->sectors-lba && !cache_find(device,lba+count)) { ++count; }
    if (count==1) {
        enum block_result r=device->read(device->context,lba,sector);
        if (r==BLOCK_OK) { remember(device,lba,sector); }
        return r;
    }
    unsigned char data[BLOCK_BATCH_SECTORS*512];
    enum block_result r=device->read_batch(device->context,lba,data,count);
    if (r!=BLOCK_OK) { return r; }
    ++read_ahead_batches;read_ahead_sectors+=count-1;
    for (unsigned i=0;i<count;++i) { remember(device,lba+i,data+i*512); }
    copy_sector(sector,data);
    return BLOCK_OK;
}
enum block_result block_read(const struct block_device *device,uint64_t lba,void *sector)
{ return block_read_window(device,lba,sector,1); }

static bool same_transport(const struct block_device *a,const struct block_device *b)
{ return a->read==b->read && a->write==b->write && a->flush==b->flush && a->context==b->context; }

static unsigned char *staged_sector(unsigned slot)
{ return backing+BLOCK_CACHE_PAGE_BYTES*BLOCK_CACHE_PAGES+slot*SECTOR_BYTES; }

static enum block_result drain_stage(const struct block_device *device)
{
    if (!stage.dirty) { return BLOCK_OK; }
    if (stage.device!=device) { return BLOCK_NOT_READY; }
    if (device->check_media) {
        enum block_result state=device->check_media(device->context);
        if (state!=BLOCK_OK) { return state; }
    }
    while (stage.dirty) {
        unsigned first=(unsigned)__builtin_ctz(stage.dirty),count=1;
        while (count<BLOCK_BATCH_SECTORS && first+count<SECTORS_PER_PAGE && (stage.dirty&(1u<<(first+count)))) { ++count; }
        enum block_result result=device->write_batch(device->context,stage.first+first,staged_sector(first),count);
        if (result!=BLOCK_OK) { return result; }
        block_cache_invalidate(device,stage.first+first,count);
        stage.dirty&=~(((1u<<count)-1)<<first);
        ++stage.batches;stage.sectors+=count;
    }
    stage.device=NULL;
    return BLOCK_OK;
}

enum block_result block_stage_write(const struct block_device *device,uint64_t lba,const void *sector)
{
    if (!device || !sector) { return BLOCK_ARGUMENT; }
    if (lba>=device->sectors) { return BLOCK_RANGE; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (!backing || !device->write_batch) { return block_write(device,lba,sector); }
    unsigned slot=sector_slot(lba);
    uint64_t first=lba-slot;
    if (stage.dirty && (stage.first!=first || stage.device!=device)) {
        enum block_result result=drain_stage(device);
        if (result!=BLOCK_OK) { return result; }
    }
    stage.device=device;stage.first=first;
    copy_sector(staged_sector(slot),sector);
    stage.dirty|=1u<<slot;
    block_cache_invalidate(device,lba,1);
    return BLOCK_OK;
}

void block_discard_staged(const struct block_device *device)
{
    if (stage.device==device) { stage.dirty=0;stage.device=NULL; }
}

enum block_result block_write(const struct block_device *device,uint64_t lba,const void *sector)
{
    if (!device || !sector) { return BLOCK_ARGUMENT; }
    if (lba>=device->sectors) { return BLOCK_RANGE; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (stage.dirty && same_transport(device,stage.device)) {
        enum block_result result=drain_stage(device);
        if (result!=BLOCK_OK) { return result; }
    }
    /* Any write through the same transport makes a cached copy stale. */
    struct cache_page *e=cache_find(device,lba);
    if (e) { e->valid&=~(1u<<sector_slot(lba)); }
    return device->write(device->context,lba,sector);
}
enum block_result block_flush(const struct block_device *device)
{
    if (!device) { return BLOCK_ARGUMENT; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (stage.dirty && same_transport(device,stage.device)) {
        enum block_result result=drain_stage(device);
        if (result!=BLOCK_OK) { return result; }
    }
    return device->flush(device->context);
}
const char *block_error(enum block_result result)
{
    const char *const errors[]={"ok","invalid block argument","sector outside device bounds","controller timeout",
        "controller/card I/O error","unsupported controller/card state","device not ready","USB endpoint stalled"};
    return (unsigned)result<sizeof(errors)/sizeof(errors[0]) ? errors[result] : "unknown block error";
}
