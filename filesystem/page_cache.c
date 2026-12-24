#include "page_cache.h"
#include "heap.h"
#include "memory.h"
#include "vfs.h"

/* Entries live in kmalloc'd chunks and are found through a hash of inode
 * and page index. Replacement is a clock over all entries. */
enum { BUCKETS = 4096, CHUNK_ENTRIES = 256, CHUNK_LIMIT = 256, LIMIT_MAX = CHUNK_ENTRIES * CHUNK_LIMIT };
struct cache_entry {
    struct cache_entry *next;
    uint64_t revision, physical;
    uint32_t index, bytes;
    unsigned inode;
    bool referenced, live;
};
static struct cache_entry **buckets, *chunks[CHUNK_LIMIT];
static unsigned entries, hand;
static struct page_cache_stats stats;
static uint64_t reserve_pages;

static unsigned bucket(unsigned inode, uint32_t index) { return (inode * 2654435761u ^ index * 40503u) % BUCKETS; }

static struct cache_entry *entry_at(unsigned i) { return &chunks[i / CHUNK_ENTRIES][i % CHUNK_ENTRIES]; }

static bool ready(void)
{
    if (buckets) { return true; }
    struct page_stats pages = pages_stats();
    uint64_t limit = pages.managed_pages / 4;
    if (limit > LIMIT_MAX) { limit = LIMIT_MAX; }
    if (limit < PAGE_CACHE_READ_AHEAD * 4) { return false; }
    buckets = kcalloc(BUCKETS, sizeof(*buckets));
    stats.limit = limit;
    reserve_pages = pages.managed_pages / 8;
    return buckets != NULL;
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

/* An entry with a page: a new one below the limit while an eighth of RAM
 * stays free, else the clock's choice. Reclaim under pressure is task 534. */
static struct cache_entry *claim(void)
{
    if (entries < stats.limit && (!entries || pages_stats().free_pages > reserve_pages)) {
        if (!(entries % CHUNK_ENTRIES)) {
            chunks[entries / CHUNK_ENTRIES] = kcalloc(CHUNK_ENTRIES, sizeof(struct cache_entry));
            if (!chunks[entries / CHUNK_ENTRIES]) { return NULL; }
        }
        struct cache_entry *entry = entry_at(entries);
        if (!page_alloc(&entry->physical)) { return NULL; }
        (void)page_set_kind(entry->physical, 1, PAGE_KIND_CACHE, 0);
        ++entries;
        ++stats.pages;
        return entry;
    }
    for (unsigned scanned = 0; entries && scanned < 2 * entries; ++scanned) {
        struct cache_entry *entry = entry_at(hand);
        hand = (hand + 1) % entries;
        if (!entry->physical) { continue; }
        if (entry->live && entry->referenced && entry->revision == vfs_v7_revision()) {
            entry->referenced = false;
            continue;
        }
        if (entry->live) {
            unlink_entry(entry);
            ++stats.evictions;
        }
        return entry;
    }
    return NULL;
}

/* One v7 read for the whole read-ahead run, then a copy into each page. */
static unsigned char staging[PAGE_CACHE_READ_AHEAD * PAGE_SIZE];
static bool fill(unsigned inode, uint64_t file_bytes, uint32_t index, uint64_t revision)
{
    uint64_t first = (uint64_t)index * PAGE_SIZE;
    unsigned run = 0;
    while (run < PAGE_CACHE_READ_AHEAD && first + (uint64_t)run * PAGE_SIZE < file_bytes) {
        const struct cache_entry *present = find(inode, index + run);
        if (run && present && present->revision == revision) { break; }
        ++run;
    }
    uint64_t span = (uint64_t)run * PAGE_SIZE;
    if (span > file_bytes - first) { span = file_bytes - first; }
    size_t got = 0;
    if (!run || vfs_v7_read_inode(inode, (uint32_t)first, staging, (size_t)span, &got) != FS_OK || got != span) {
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

bool page_cache_read(unsigned inode, uint64_t file_bytes, uint64_t offset, void *buffer, size_t bytes)
{
    if (!inode || offset > file_bytes || bytes > file_bytes - offset || !ready()) { return false; }
    uint64_t revision = vfs_v7_revision();
    unsigned char *out = buffer;
    while (bytes) {
        uint32_t index = (uint32_t)(offset / PAGE_SIZE), within = (uint32_t)(offset % PAGE_SIZE);
        struct cache_entry *entry = find(inode, index);
        if (entry && entry->revision == revision) {
            ++stats.hits;
        } else {
            ++stats.misses;
            if (!fill(inode, file_bytes, index, revision)) { return false; }
            entry = find(inode, index);
            if (!entry || entry->revision != revision) { return false; }
        }
        entry->referenced = true;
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

struct page_cache_stats page_cache_stats(void) { return stats; }

unsigned page_cache_shrink(unsigned pages)
{
    unsigned freed = 0;
    while (freed < pages && entries) {
        struct cache_entry *entry = entry_at(entries - 1);
        if (entry->live) { unlink_entry(entry); }
        if (entry->physical && page_free(entry->physical)) { ++freed; }
        *entry = (struct cache_entry){0};
        --entries;
        --stats.pages;
        if (hand >= entries) { hand = 0; }
    }
    return freed;
}
