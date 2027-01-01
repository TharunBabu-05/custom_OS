#include "page_cache.h"
#include "memory.h"
#include "vfs.h"
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "smp.h"
#endif

/* Entries live in whole PMM pages (not the small kernel heap, which user
 * faults need) and are found through a hash of inode and page index. A slot without a page waits on the empty list. Both
 * replacement and reclaim use one clock: a recently referenced page gets a
 * second chance. The cache grows only while free memory is above the high
 * watermark; the PMM's reclaim calls page_cache_shrink() (task 534). */
struct cache_entry {
    struct cache_entry *next;
    uint64_t revision, physical;
    uint32_t index, bytes;
    unsigned inode;
    bool referenced, live;
};
enum {
    BUCKET_PAGES = 8,
    BUCKETS = BUCKET_PAGES * PAGE_SIZE / sizeof(struct cache_entry *),
    CHUNK_ENTRIES = PAGE_SIZE / sizeof(struct cache_entry),
    LIMIT_MAX = 65536,
    CHUNK_LIMIT = (LIMIT_MAX + CHUNK_ENTRIES - 1) / CHUNK_ENTRIES
};
static struct cache_entry **buckets, *chunks[CHUNK_LIMIT], *empty;
static unsigned entries, hand;
static struct page_cache_stats stats;
static bool busy;

static unsigned bucket(unsigned inode, uint32_t index) { return (inode * 2654435761u ^ index * 40503u) % BUCKETS; }

static struct cache_entry *entry_at(unsigned i) { return &chunks[i / CHUNK_ENTRIES][i % CHUNK_ENTRIES]; }

static bool ready(void)
{
    if (buckets) { return true; }
    struct page_stats pages = pages_stats();
    uint64_t limit = pages.managed_pages / 4 * 3;
    if (limit > LIMIT_MAX) { limit = LIMIT_MAX; }
    if (limit < PAGE_CACHE_READ_AHEAD * 4) { return false; }
    uint64_t physical;
    if (!page_alloc_run(BUCKET_PAGES, &physical)) { return false; }
    buckets = (struct cache_entry **)(uintptr_t)physical;
    __builtin_memset(buckets, 0, BUCKET_PAGES * PAGE_SIZE);
    stats.metadata += BUCKET_PAGES;
    stats.limit = limit;
    (void)page_reclaim_register(page_cache_shrink);
    return true;
}

static void unlink_entry(struct cache_entry *entry)
{
    struct cache_entry **slot = &buckets[bucket(entry->inode, entry->index)];
    while (*slot && *slot != entry) { slot = &(*slot)->next; }
    if (*slot) { *slot = entry->next; }
    entry->live = false;
    entry->next = NULL;
}

static struct cache_entry *find(unsigned inode, uint32_t index)
{
    for (struct cache_entry *entry = buckets[bucket(inode, index)]; entry; entry = entry->next) {
        if (entry->inode == inode && entry->index == index) { return entry; }
    }
    return NULL;
}

static bool may_grow(void)
{
    struct page_reclaim_stats reclaim = page_reclaim_stats();
    return stats.pages < stats.limit && reclaim.free > reclaim.high + PAGE_CACHE_READ_AHEAD;
}

/* The clock's next victim among slots that hold a page, or NULL. A search
 * gives at most CLOCK_SCAN referenced pages a second chance and then takes
 * the next page regardless, so one fault or reclaim never walks the whole
 * cache (the latency budget is 2 ms). */
enum { CLOCK_SCAN = 256 };
static struct cache_entry *victim(void)
{
    uint64_t revision = vfs_v7_revision();
    unsigned spared = 0;
    for (unsigned scanned = 0; entries && scanned < 2 * entries; ++scanned) {
        struct cache_entry *entry = entry_at(hand);
        hand = (hand + 1) % entries;
        if (!entry->physical) { continue; }
        if (entry->live && entry->referenced && entry->revision == revision && spared < CLOCK_SCAN) {
            entry->referenced = false;
            ++spared;
            continue;
        }
        if (entry->live) { unlink_entry(entry); }
        return entry;
    }
    return NULL;
}

/* An entry with a page: a new page while the cache may grow, else a
 * reused page chosen by the clock. */
static struct cache_entry *claim(void)
{
    if (may_grow()) {
        struct cache_entry *entry = empty;
        if (entry) {
            empty = entry->next;
        } else if (entries < LIMIT_MAX) {
            uint64_t physical;
            if (!(entries % CHUNK_ENTRIES) && page_alloc(&physical)) {
                chunks[entries / CHUNK_ENTRIES] = (struct cache_entry *)(uintptr_t)physical;
                __builtin_memset(chunks[entries / CHUNK_ENTRIES], 0, PAGE_SIZE);
                ++stats.metadata;
            }
            entry = chunks[entries / CHUNK_ENTRIES] ? entry_at(entries++) : NULL;
        }
        if (entry) {
            *entry = (struct cache_entry){0};
            if (page_alloc(&entry->physical)) {
                (void)page_set_kind(entry->physical, 1, PAGE_KIND_CACHE, 0);
                ++stats.pages;
                return entry;
            }
            entry->physical = 0;
            entry->next = empty;
            empty = entry;
        }
    }
    struct cache_entry *entry = victim();
    if (entry) { ++stats.evictions; }
    return entry;
}

/* One v7 read for the whole read-ahead run, then a copy into each page. */
static unsigned char staging[PAGE_CACHE_READ_AHEAD * PAGE_SIZE];
static bool fill(unsigned inode, uint64_t file_bytes, uint32_t index, uint64_t revision)
{
    uint64_t first = (uint64_t)index * PAGE_SIZE;
    unsigned run = 0;
    while (run < PAGE_CACHE_READ_AHEAD && run <= UINT32_MAX - index && first + (uint64_t)run * PAGE_SIZE < file_bytes) {
        const struct cache_entry *present = find(inode, index + run);
        if (run && present && present->revision == revision) { break; }
        ++run;
    }
    uint64_t span = (uint64_t)run * PAGE_SIZE;
    if (span > file_bytes - first) { span = file_bytes - first; }
    size_t got = 0;
    if (!run || vfs_v7_read_inode(inode, first, staging, (size_t)span, &got) != FS_OK || got != span) {
        ++stats.failures;
        return false;
    }
    for (unsigned i = 0; i < run; ++i) {
        struct cache_entry *entry = find(inode, index + i);
        if (entry) {
            unlink_entry(entry);
            ++stats.stale;
        } else {
            entry = claim();
        }
        if (!entry) { return i != 0; }
        uint64_t offset = (uint64_t)i * PAGE_SIZE;
        uint32_t bytes = span - offset < PAGE_SIZE ? (uint32_t)(span - offset) : PAGE_SIZE;
        unsigned char *page = (unsigned char *)(uintptr_t)entry->physical;
        __builtin_memcpy(page, staging + offset, bytes);
        *entry = (struct cache_entry){
            .next = buckets[bucket(inode, index + i)],
            .revision = revision,
            .physical = entry->physical,
            .index = index + i,
            .bytes = bytes,
            .inode = inode,
            .referenced = true,
            .live = true};
        buckets[bucket(inode, index + i)] = entry;
        ++stats.filled;
    }
    return true;
}

static struct cache_entry *read_page(unsigned inode, uint64_t file_bytes, uint32_t index, uint64_t revision)
{
    struct cache_entry *entry = find(inode, index);
    if (entry && entry->revision == revision) {
        ++stats.hits;
    } else {
        ++stats.misses;
        if (!fill(inode, file_bytes, index, revision)) { return NULL; }
        entry = find(inode, index);
        if (!entry || entry->revision != revision) { return NULL; }
    }
    entry->referenced = true;
    return entry;
}

static bool read_pages(unsigned inode, uint64_t file_bytes, uint64_t offset, void *buffer, size_t bytes);
bool page_cache_read(unsigned inode, uint64_t file_bytes, uint64_t offset, void *buffer, size_t bytes)
{
    if (!inode || offset > file_bytes || bytes > file_bytes - offset || busy || !ready()) { return false; }
    if (bytes && (offset + bytes - 1) / PAGE_SIZE > UINT32_MAX) { return false; }
    /* Allocating a page may run reclaim, which must not shrink a cache
     * that is in the middle of filling. */
    busy = true;
    bool ok = read_pages(inode, file_bytes, offset, buffer, bytes);
    busy = false;
    return ok;
}

static bool read_pages(unsigned inode, uint64_t file_bytes, uint64_t offset, void *buffer, size_t bytes)
{
    uint64_t revision = vfs_v7_revision();
    unsigned char *out = buffer;
    while (bytes) {
        uint32_t index = (uint32_t)(offset / PAGE_SIZE), within = (uint32_t)(offset % PAGE_SIZE);
        struct cache_entry *entry = read_page(inode, file_bytes, index, revision);
        if (!entry || within >= entry->bytes) { return false; }
        size_t part = entry->bytes - within;
        if (part > bytes) { part = bytes; }
        const unsigned char *page = (const unsigned char *)(uintptr_t)entry->physical;
        __builtin_memcpy(out, page + within, part);
        out += part;
        offset += part;
        bytes -= part;
    }
    return true;
}

static void transfer(struct cache_entry *entry, uint64_t *physical)
{
    *physical = entry->physical;
    unlink_entry(entry);
    entry->physical = 0;
    entry->next = empty;
    empty = entry;
    --stats.pages;
    ++stats.mapped;
}

bool page_cache_take(unsigned inode, uint64_t file_bytes, uint64_t offset, uint64_t *physical)
{
    if (!physical || !inode || offset >= file_bytes || (offset & (PAGE_SIZE - 1)) || offset > UINT32_MAX || busy ||
        !ready()) {
        return false;
    }
    busy = true;
    struct cache_entry *entry = read_page(inode, file_bytes, (uint32_t)(offset / PAGE_SIZE), vfs_v7_revision());
    if (!entry || !page_set_kind(entry->physical, 1, PAGE_KIND_USER, 0)) {
        busy = false;
        return false;
    }
    __builtin_memset((unsigned char *)(uintptr_t)entry->physical + entry->bytes, 0, PAGE_SIZE - entry->bytes);
    transfer(entry, physical);
    busy = false;
    return true;
}

bool page_cache_take_image(
    unsigned inode, uint64_t revision, uint64_t offset, const void *bytes, size_t count, uint64_t *physical)
{
    if (!physical || !inode || !bytes || !count || count > PAGE_SIZE || offset > UINT32_MAX ||
        (offset & (PAGE_SIZE - 1)) || !buckets || busy || revision != vfs_v7_revision()) {
        return false;
    }
    busy = true;
    struct cache_entry *entry = find(inode, (uint32_t)(offset / PAGE_SIZE));
    bool match = entry && entry->revision == revision && entry->bytes >= count;
    if (match) {
        const unsigned char *data = (const void *)(uintptr_t)entry->physical;
        const unsigned char *expected = bytes;
        for (unsigned i = 0; match && i < count; ++i) { match = data[i] == expected[i]; }
        /* Never allow optional ELF padding or unrelated section bytes to
         * become visible in the zero-filled part of the virtual page. */
        for (unsigned i = (unsigned)count; match && i < entry->bytes; ++i) { match = data[i] == 0; }
    }
    if (match && page_set_kind(entry->physical, 1, PAGE_KIND_USER, 0)) {
        __builtin_memset((unsigned char *)(uintptr_t)entry->physical + entry->bytes, 0, PAGE_SIZE - entry->bytes);
        transfer(entry, physical);
    } else {
        match = false;
    }
    busy = false;
    return match;
}

struct page_cache_stats page_cache_stats(void) { return stats; }

unsigned page_cache_shrink(unsigned pages)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    if (smp_current_worker()) { return 0; } /* boot CPU only */
#endif
    if (busy || !buckets) { return 0; }
    unsigned freed = 0;
    while (freed < pages && stats.pages) {
        struct cache_entry *entry = victim();
        if (!entry) { break; }
        uint64_t physical = entry->physical;
        entry->physical = 0;
        entry->next = empty;
        empty = entry;
        --stats.pages;
        ++stats.reclaimed;
        if (page_free(physical)) { ++freed; }
    }
    return freed;
}
