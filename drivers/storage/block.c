#include "block.h"
#include "fault_inject.h"

/* The boot CPU owns the cache and transports. EL0 slices may only peek at
 * published clean sectors, with the writer quiesced for the whole round. */
enum { SECTOR_BYTES = 512, SECTORS_PER_PAGE = BLOCK_CACHE_PAGE_BYTES / SECTOR_BYTES };
static struct cache_page {
    enum block_result (*read)(void *, uint64_t, unsigned char *);
    void *context;
    uint64_t first, used;
    unsigned valid;
} cache[BLOCK_CACHE_PAGES];
static unsigned char *backing;
static uint64_t cache_generation;
static uint64_t cache_clock, cache_hits, cache_misses, cache_evictions, read_ahead_batches, read_ahead_sectors;
static uint64_t discard_requests, discard_sectors, discard_errors, syncs;
struct dirty_page {
    uint64_t first;
    unsigned dirty;
};
static struct {
    const struct block_device *device;
    struct dirty_page pages[BLOCK_WRITE_CACHE_PAGES];
    unsigned head, count, peak;
    uint64_t batches, sectors;
} stage;

unsigned block_batch_limit(const struct block_device *device)
{
    unsigned limit = device->batch_sectors ? device->batch_sectors : BLOCK_BATCH_SECTORS;
    return limit > BLOCK_MAX_BATCH_SECTORS ? BLOCK_MAX_BATCH_SECTORS : limit;
}

bool block_cache_init(void *arena, size_t bytes)
{
    if (!arena || ((uintptr_t)arena & (BLOCK_CACHE_PAGE_BYTES - 1)) ||
        bytes != BLOCK_CACHE_PAGE_BYTES * BLOCK_CACHE_BACKING_PAGES || bytes - 1 > UINTPTR_MAX - (uintptr_t)arena) {
        return false;
    }
    if (backing) { return backing == arena; }
    backing = arena;
    return true;
}

static void copy_sector(void *destination, const void *source)
{
    unsigned char *d = destination;
    const unsigned char *s = source;
    for (unsigned i = 0; i < SECTOR_BYTES; ++i) { d[i] = s[i]; }
}

static unsigned sector_slot(uint64_t lba) { return (unsigned)(lba % SECTORS_PER_PAGE); }
static unsigned stage_slot(unsigned offset) { return (stage.head + offset) % BLOCK_WRITE_CACHE_PAGES; }
static struct cache_page *page_find(const struct block_device *device, uint64_t lba)
{
    uint64_t first = lba - sector_slot(lba);
    for (unsigned i = 0; i < BLOCK_CACHE_PAGES; ++i) {
        struct cache_page *p = &cache[i];
        if (p->valid && p->first == first && p->read == device->read && p->context == device->context) { return p; }
    }
    return NULL;
}

static struct cache_page *cache_find(const struct block_device *device, uint64_t lba)
{
    struct cache_page *page = page_find(device, lba);
    return page && (page->valid & (1u << sector_slot(lba))) ? page : NULL;
}

static unsigned char *sector_data(const struct cache_page *page, uint64_t lba)
{ return backing + (size_t)(page - cache) * BLOCK_CACHE_PAGE_BYTES + sector_slot(lba) * SECTOR_BYTES; }
bool block_cache_peek(const struct block_device *device, uint64_t lba, void *buffer)
{
    if (!device || !device->read || !device->cached || device->check_media || !buffer || !backing ||
        lba >= device->sectors) {
        return false;
    }
    const struct cache_page *page = cache_find(device, lba);
    if (!page) { return false; }
    copy_sector(buffer, sector_data(page, lba));
    return true;
}

uint64_t block_cache_generation(void) { return cache_generation; }

void block_cache_reset(void)
{
    ++cache_generation;
    for (unsigned i = 0; i < BLOCK_CACHE_PAGES; ++i) { cache[i].valid = 0; }
}

void block_cache_invalidate(const struct block_device *device, uint64_t first, uint64_t sectors)
{
    for (unsigned i = 0; i < BLOCK_CACHE_PAGES; ++i) {
        struct cache_page *page = &cache[i];
        if (!page->valid || page->read != device->read || page->context != device->context) { continue; }
        for (unsigned bit = 0; bit < SECTORS_PER_PAGE; ++bit) {
            uint64_t lba = page->first + bit;
            if (lba >= first && lba - first < sectors) { page->valid &= ~(1u << bit); }
        }
    }
}

struct block_cache_stats block_cache_stats(void)
{
    struct block_cache_stats s = {
        .hits = cache_hits,
        .misses = cache_misses,
        .evictions = cache_evictions,
        .read_ahead_batches = read_ahead_batches,
        .read_ahead_sectors = read_ahead_sectors,
        .write_batches = stage.batches,
        .write_sectors = stage.sectors,
        .dirty_pages = stage.count,
        .peak_dirty_pages = stage.peak,
        .discard_requests = discard_requests,
        .discard_sectors = discard_sectors,
        .discard_errors = discard_errors,
        .syncs = syncs};
    if (backing) { s.capacity = BLOCK_CACHE_PAGES * SECTORS_PER_PAGE; }
    for (unsigned i = 0; i < BLOCK_CACHE_PAGES; ++i) {
        unsigned valid = cache[i].valid;
        if (valid) { ++s.pages; }
        while (valid) {
            ++s.valid;
            valid &= valid - 1;
        }
    }
    for (unsigned i = 0; i < stage.count; ++i) {
        unsigned dirty = stage.pages[stage_slot(i)].dirty;
        while (dirty) {
            ++s.dirty_sectors;
            dirty &= dirty - 1;
        }
    }
    return s;
}

static void remember(const struct block_device *device, uint64_t lba, const unsigned char *bytes)
{
    struct cache_page *slot = page_find(device, lba);
    if (!slot) {
        slot = &cache[0];
        for (unsigned i = 0; i < BLOCK_CACHE_PAGES; ++i) {
            if (!cache[i].valid) {
                slot = &cache[i];
                break;
            }
            if (cache[i].used < slot->used) { slot = &cache[i]; }
        }
        if (slot->valid) { ++cache_evictions; }
        *slot = (struct cache_page){.read = device->read, .context = device->context, .first = lba - sector_slot(lba)};
    }
    copy_sector(sector_data(slot, lba), bytes);
    slot->used = ++cache_clock;
    slot->valid |= 1u << sector_slot(lba);
}

static enum block_result transport_read(const struct block_device *d, uint64_t lba, void *data, unsigned count)
{
    if (d->queue_io) { return d->queue_io(d->queue_context, BLOCK_OP_READ, lba, data, count, 0); }
    return count == 1 ? d->read(d->context, lba, data) : d->read_batch(d->context, lba, data, count);
}

static enum block_result
transport_write(const struct block_device *d, uint64_t lba, const void *data, unsigned count, unsigned flags)
{
    if (d->queue_io) { return d->queue_io(d->queue_context, BLOCK_OP_WRITE, lba, (void *)data, count, flags); }
    return count == 1 ? d->write(d->context, lba, data) : d->write_batch(d->context, lba, data, count);
}

static enum block_result read_window(const struct block_device *device, uint64_t lba, void *sector, unsigned contiguous)
{
    if (!device || !device->read || !sector || !contiguous) { return BLOCK_ARGUMENT; }
    if (lba >= device->sectors) { return BLOCK_RANGE; }
    if (device->check_media) {
        enum block_result state = device->check_media(device->context);
        if (state != BLOCK_OK) {
            block_cache_invalidate(device, 0, device->sectors);
            return state;
        }
    }
    if (!device->cached || !backing) { return transport_read(device, lba, sector, 1); }
    struct cache_page *e = cache_find(device, lba);
    if (e) {
        ++cache_hits;
        e->used = ++cache_clock;
        copy_sector(sector, sector_data(e, lba));
        return BLOCK_OK;
    }
    ++cache_misses;
    unsigned count = 1;
    while (device->read_batch && count < contiguous && count < block_batch_limit(device) &&
           count < device->sectors - lba && !cache_find(device, lba + count)) {
        ++count;
    }
    if (count == 1) {
        enum block_result r = transport_read(device, lba, sector, 1);
        if (r == BLOCK_OK) { remember(device, lba, sector); }
        return r;
    }
    unsigned char data[BLOCK_MAX_BATCH_SECTORS * 512];
    enum block_result r = transport_read(device, lba, data, count);
    if (r != BLOCK_OK) { return r; }
    ++read_ahead_batches;
    read_ahead_sectors += count - 1;
    for (unsigned i = 0; i < count; ++i) { remember(device, lba + i, data + i * 512); }
    copy_sector(sector, data);
    return BLOCK_OK;
}
enum block_result block_read_window(const struct block_device *device, uint64_t lba, void *sector, unsigned contiguous)
{
    if (fault_inject(FAULT_BLOCK_READ)) { return BLOCK_IO; }
    enum block_result r = read_window(device, lba, sector, contiguous);
    if (r == BLOCK_OK && device->io_stats) { ++device->io_stats->read_sectors; }
    return r;
}
enum block_result block_read(const struct block_device *device, uint64_t lba, void *sector)
{ return block_read_window(device, lba, sector, 1); }

static bool same_transport(const struct block_device *a, const struct block_device *b)
{ return a->read == b->read && a->write == b->write && a->flush == b->flush && a->context == b->context; }

static unsigned char *staged_sector(unsigned page, unsigned sector)
{ return backing + (BLOCK_CACHE_PAGES + page) * BLOCK_CACHE_PAGE_BYTES + sector * SECTOR_BYTES; }

static enum block_result drain_oldest(const struct block_device *device)
{
    if (device->check_media) {
        enum block_result state = device->check_media(device->context);
        if (state != BLOCK_OK) { return state; }
    }
    struct dirty_page *page = &stage.pages[stage.head];
    unsigned next_slot = stage_slot(1);
    struct dirty_page *next = stage.count > 1 ? &stage.pages[next_slot] : NULL;
    if (next && (next->first <= page->first || next->first - page->first != SECTORS_PER_PAGE)) { next = NULL; }
    while (page->dirty) {
        unsigned first = (unsigned)__builtin_ctz(page->dirty), count = 1;
        while (count < block_batch_limit(device) && first + count < SECTORS_PER_PAGE &&
               (page->dirty & (1u << (first + count)))) {
            ++count;
        }
        unsigned from_next = 0;
        unsigned char joined[BLOCK_MAX_BATCH_SECTORS * SECTOR_BYTES];
        const unsigned char *bytes = staged_sector(stage.head, first);
        if (next && first + count == SECTORS_PER_PAGE) {
            while (from_next + count < block_batch_limit(device) && (next->dirty & (1u << from_next))) { ++from_next; }
            if (from_next) {
                for (unsigned i = 0; i < count; ++i) {
                    copy_sector(joined + i * SECTOR_BYTES, bytes + i * SECTOR_BYTES);
                }
                for (unsigned i = 0; i < from_next; ++i) {
                    copy_sector(joined + (count + i) * SECTOR_BYTES, staged_sector(next_slot, i));
                }
                bytes = joined;
            }
        }
        unsigned total = count + from_next;
        enum block_result result = device->queue_io
            ? transport_write(device, page->first + first, bytes, total, 0)
            : device->write_batch(device->context, page->first + first, bytes, total);
        if (result != BLOCK_OK) { return result; }
        block_cache_invalidate(device, page->first + first, total);
        page->dirty &= ~(((1u << count) - 1) << first);
        if (from_next) { next->dirty &= ~((1u << from_next) - 1); }
        ++stage.batches;
        stage.sectors += total;
        if (stage.device->io_stats) { ++stage.device->io_stats->write_batches; }
    }
    unsigned drained = next && !next->dirty ? 2 : 1;
    stage.head = stage_slot(drained);
    stage.count -= drained;
    if (stage.device->io_stats) { stage.device->io_stats->dirty_pages = stage.count; }
    if (!stage.count) { stage.device = NULL; }
    return BLOCK_OK;
}

static enum block_result drain_stage(const struct block_device *device)
{
    if (stage.count && stage.device != device) { return BLOCK_NOT_READY; }
    while (stage.count) {
        enum block_result r = drain_oldest(device);
        if (r != BLOCK_OK) { return r; }
    }
    return BLOCK_OK;
}

enum block_result block_stage_write(const struct block_device *device, uint64_t lba, const void *sector)
{
    if (!device || !sector) { return BLOCK_ARGUMENT; }
    if (lba >= device->sectors) { return BLOCK_RANGE; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (!backing || !device->write_batch) { return block_write(device, lba, sector); }
    if (stage.count && stage.device != device) { return BLOCK_NOT_READY; }
    unsigned sector_index = sector_slot(lba);
    uint64_t first = lba - sector_index;
    unsigned offset = 0;
    while (offset < stage.count && stage.pages[stage_slot(offset)].first != first) { ++offset; }
    if (offset == BLOCK_WRITE_CACHE_PAGES) {
        enum block_result result = drain_oldest(device);
        if (result != BLOCK_OK) { return result; }
        offset = stage.count;
    }
    unsigned page = stage_slot(offset);
    if (offset == stage.count) {
        stage.pages[page] = (struct dirty_page){.first = first};
        ++stage.count;
        if (stage.count > stage.peak) { stage.peak = stage.count; }
    }
    stage.device = device;
    if (device->io_stats) {
        ++device->io_stats->write_sectors;
        device->io_stats->dirty_pages = stage.count;
    }
    copy_sector(staged_sector(page, sector_index), sector);
    stage.pages[page].dirty |= 1u << sector_index;
    block_cache_invalidate(device, lba, 1);
    return BLOCK_OK;
}

void block_discard_staged(const struct block_device *device)
{
    if (device && stage.device == device) {
        stage.count = 0;
        stage.device = NULL;
        if (device->io_stats) { device->io_stats->dirty_pages = 0; }
    }
}

static enum block_result
write_sector(const struct block_device *device, uint64_t lba, const void *sector, unsigned flags)
{
    if (!device || !sector) { return BLOCK_ARGUMENT; }
    if (lba >= device->sectors) { return BLOCK_RANGE; }
    if (fault_inject(FAULT_BLOCK_WRITE)) { return BLOCK_IO; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (stage.count && same_transport(device, stage.device)) {
        enum block_result result = drain_stage(device);
        if (result != BLOCK_OK) { return result; }
    }
    /* Any write through the same transport makes a cached copy stale. */
    struct cache_page *e = cache_find(device, lba);
    if (e) { e->valid &= ~(1u << sector_slot(lba)); }
    enum block_result r = transport_write(device, lba, sector, 1, flags);
    if (r == BLOCK_OK && device->io_stats) { ++device->io_stats->write_sectors; }
    return r;
}
enum block_result block_write(const struct block_device *device, uint64_t lba, const void *sector)
{ return write_sector(device, lba, sector, 0); }

enum block_result block_write_fua(const struct block_device *device, uint64_t lba, const void *sector)
{
    bool queued = device && device->queue_io;
    enum block_result result = write_sector(device, lba, sector, queued ? BLOCK_REQ_FUA : 0);
    if (result != BLOCK_OK) { return result; }
    if (!queued) { return block_flush(device); }
    ++syncs;
    if (device->io_stats) { ++device->io_stats->flushes; }
    return BLOCK_OK;
}
enum block_result block_flush(const struct block_device *device)
{
    if (!device) { return BLOCK_ARGUMENT; }
    if (!device->capacity_known || !device->write || !device->flush) { return BLOCK_UNSUPPORTED; }
    if (stage.count && same_transport(device, stage.device)) {
        enum block_result result = drain_stage(device);
        if (result != BLOCK_OK) { return result; }
    }
    enum block_result result = device->queue_io ? device->queue_io(device->queue_context, BLOCK_OP_FLUSH, 0, NULL, 0, 0)
                                                : device->flush(device->context);
    if (result == BLOCK_OK) {
        ++syncs;
        if (device->io_stats) { ++device->io_stats->flushes; }
    }
    return result;
}
enum block_result block_discard(const struct block_device *device, uint64_t lba, unsigned sectors)
{
    if (!device || !sectors) { return BLOCK_ARGUMENT; }
    if (lba >= device->sectors || sectors > device->sectors - lba) { return BLOCK_RANGE; }
    if (!device->discard || !device->capacity_known) { return BLOCK_UNSUPPORTED; }
    enum block_result r = block_flush(device);
    if (r != BLOCK_OK) { return r; }
    block_cache_invalidate(device, lba, sectors);
    ++discard_requests;
    r = device->discard(device->context, lba, sectors);
    if (r == BLOCK_OK) {
        discard_sectors += sectors;
    } else {
        ++discard_errors;
    }
    return r;
}
const char *block_error(enum block_result result)
{
    const char *const errors[] = {
        "ok",
        "invalid block argument",
        "sector outside device bounds",
        "controller timeout",
        "controller/card I/O error",
        "unsupported controller/card state",
        "device not ready",
        "USB endpoint stalled"};
    return (unsigned)result < sizeof(errors) / sizeof(errors[0]) ? errors[result] : "unknown block error";
}
