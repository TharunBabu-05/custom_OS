#include "block.h"

/* A small least-recently-used sector cache for read-only mounts. Entries
 * are keyed by the transport (read callback and context) and LBA, so two
 * device copies over the same disk share entries. Boot CPU only, like the
 * transports underneath it. */
enum { BLOCK_CACHE_SECTORS=64 };
static struct cache_entry {
    enum block_result (*read)(void *,uint64_t,unsigned char *);
    void *context;
    uint64_t lba,used;
    bool valid;
    unsigned char data[512];
} cache[BLOCK_CACHE_SECTORS];
static uint64_t cache_clock,cache_hits,cache_misses,cache_evictions,read_ahead_batches,read_ahead_sectors;

static void copy_sector(void *destination,const void *source)
{ unsigned char *d=destination;const unsigned char *s=source;for (unsigned i=0;i<512;++i) { d[i]=s[i]; } }
static struct cache_entry *cache_find(const struct block_device *device,uint64_t lba)
{
    for (unsigned i=0;i<BLOCK_CACHE_SECTORS;++i) {
        struct cache_entry *e=&cache[i];
        if (e->valid && e->lba==lba && e->read==device->read && e->context==device->context) { return e; }
    }
    return NULL;
}
void block_cache_reset(void)
{
    for (unsigned i=0;i<BLOCK_CACHE_SECTORS;++i) { cache[i].valid=false; }
}
struct block_cache_stats block_cache_stats(void)
{
    struct block_cache_stats s={cache_hits,cache_misses,cache_evictions,read_ahead_batches,read_ahead_sectors,BLOCK_CACHE_SECTORS,0};
    for (unsigned i=0;i<BLOCK_CACHE_SECTORS;++i) { s.valid+=cache[i].valid; }
    return s;
}
static void remember(const struct block_device *device,uint64_t lba,const unsigned char *bytes)
{
    /* Replace an empty slot first, then the least recently used one. */
    struct cache_entry *slot=&cache[0];
    for (unsigned i=0;i<BLOCK_CACHE_SECTORS;++i) {
        if (!cache[i].valid) { slot=&cache[i];break; }
        if (cache[i].used<slot->used) { slot=&cache[i]; }
    }
    if (slot->valid) { ++cache_evictions; }
    copy_sector(slot->data,bytes);
    slot->read=device->read;slot->context=device->context;slot->lba=lba;slot->used=++cache_clock;slot->valid=true;
}
enum block_result block_read_window(const struct block_device *device,uint64_t lba,void *sector,unsigned contiguous)
{
    if (!device || !device->read || !sector || !contiguous) { return BLOCK_ARGUMENT; }
    if (lba>=device->sectors) { return BLOCK_RANGE; }
    if (!device->cached) { return device->read(device->context,lba,sector); }
    struct cache_entry *e=cache_find(device,lba);
    if (e) { ++cache_hits;e->used=++cache_clock;copy_sector(sector,e->data);return BLOCK_OK; }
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
enum block_result block_write(const struct block_device *device,uint64_t lba,const void *sector)
{
    if (!device || !sector) { return BLOCK_ARGUMENT; }
    if (lba>=device->sectors) { return BLOCK_RANGE; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    /* Any write through the same transport makes a cached copy stale. */
    struct cache_entry *e=cache_find(device,lba);
    if (e) { e->valid=false; }
    return device->write(device->context,lba,sector);
}
enum block_result block_flush(const struct block_device *device)
{
    if (!device) { return BLOCK_ARGUMENT; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    return device->flush(device->context);
}
const char *block_error(enum block_result result)
{
    const char *const errors[]={"ok","invalid block argument","sector outside device bounds","controller timeout",
        "controller/card I/O error","unsupported controller/card state","device not ready","USB endpoint stalled"};
    return (unsigned)result<sizeof(errors)/sizeof(errors[0]) ? errors[result] : "unknown block error";
}
