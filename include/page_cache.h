#ifndef OUROS_PAGE_CACHE_H
#define OUROS_PAGE_CACHE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Clean file pages of OurFS v7 regular files (kernel plan task 533), keyed
 * by inode and page index and stamped with the v7 revision they were read
 * at: any v7 mutation advances the revision and retires every page. Boot
 * CPU only. A miss reads up to PAGE_CACHE_READ_AHEAD pages from v7. */
enum { PAGE_CACHE_READ_AHEAD = 16 };
struct page_cache_stats {
    uint64_t pages, limit, hits, misses, filled, evictions, stale, failures, reclaimed, metadata, mapped;
};
/* Copy [offset, offset + bytes) of a file of file_bytes bytes. False when
 * the cache cannot hold the pages; the caller then reads v7 directly. */
bool page_cache_read(unsigned inode, uint64_t file_bytes, uint64_t offset, void *buffer, size_t bytes);
/* Transfer one clean page to the mapped-file cache. The VM becomes its
 * sole owner and publishes the resident page for subsequent buffered I/O. */
bool page_cache_take(unsigned inode, uint64_t file_bytes, uint64_t offset, uint64_t *physical);
/* Transfer an existing clean page only when its full contents match the
 * authenticated segment and zero-filled tail. No disk read on a cache miss. */
bool page_cache_take_image(
    unsigned inode, uint64_t revision, uint64_t offset, const void *bytes, size_t count, uint64_t *physical);
struct page_cache_stats page_cache_stats(void);
/* Reclaim: free up to pages cached pages in clock order. Boot CPU only;
 * returns 0 while the cache is filling. */
unsigned page_cache_shrink(unsigned pages);
#endif
