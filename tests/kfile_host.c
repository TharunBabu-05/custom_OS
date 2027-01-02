/* Exercise the public handle/VFS API against real RAMFS, FAT and persistent
 * backends. The delivery image is copied to memory; no host file is written. */
#include "host_assert.h"
#include "io_lock_order.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kfile.h"
#include "ourfs_v7.h"
#include "user_abi.h"
#include "vfs.h"
#include "persist.h"
#include "heap.h"
#include "memory.h"
#include "page_cache.h"
#include "console.h"
#include "cpu.h"

enum { HOST_PAGES = 48 };
_Alignas(4096) static unsigned char page_memory[HOST_PAGES][4096];
static bool used_pages[HOST_PAGES];
static int allocation_budget = -1;
static unsigned live_pages;
static bool enable_page_cache;
static unsigned data_min_sectors = DATA_MIN_SECTORS;
/* These fixtures exercise local filesystems without a scheduled FUSE daemon. */
uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 0; }
/* Reclaim hooks (kernel/memory/pages.c, task 534): no memory pressure on the host. */
page_shrinker page_reclaim_register(page_shrinker shrinker)
{
    (void)shrinker;
    return NULL;
}
struct page_reclaim_stats page_reclaim_stats(void) { return (struct page_reclaim_stats){.free = 1u << 20}; }
struct page_stats pages_stats(void)
{
    return (struct page_stats){
        .ready = true,
        .allocated_pages = live_pages,
        .free_pages = HOST_PAGES - live_pages,
        .managed_pages = enable_page_cache ? HOST_PAGES * 4 : 0};
}
bool page_alloc(uint64_t *physical) { return page_alloc_run(1, physical); }
bool page_free(uint64_t physical) { return page_free_run(physical, 1); }
bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner)
{
    (void)physical;
    (void)count;
    (void)owner;
    return kind == PAGE_KIND_CACHE || kind == PAGE_KIND_HEAP || (enable_page_cache && kind == PAGE_KIND_USER);
}
bool page_alloc_run(unsigned count, uint64_t *physical)
{
    if (!physical || !count || count > HOST_PAGES || (allocation_budget >= 0 && count > (unsigned)allocation_budget)) {
        return false;
    }
    unsigned run = 0;
    for (unsigned i = 0; i < HOST_PAGES; ++i) {
        run = used_pages[i] ? 0 : run + 1;
        if (run != count) { continue; }
        unsigned start = i + 1 - count;
        for (unsigned j = start; j <= i; ++j) { used_pages[j] = true; }
        live_pages += count;
        if (allocation_budget >= 0) { allocation_budget -= (int)count; }
        *physical = (uintptr_t)page_memory[start];
        return true;
    }
    return false;
}
bool page_free_run(uint64_t physical, unsigned count)
{
    uintptr_t offset = physical - (uintptr_t)page_memory;
    if (!count || offset % 4096 || offset >= sizeof(page_memory) || count > (sizeof(page_memory) - offset) / 4096) {
        return false;
    }
    unsigned first = (unsigned)(offset / 4096);
    for (unsigned i = first; i < first + count; ++i) {
        if (!used_pages[i]) { return false; }
    }
    for (unsigned i = first; i < first + count; ++i) { used_pages[i] = false; }
    live_pages -= count;
    return true;
}
void console_write(const char *text) { (void)text; }
void console_u64(uint64_t value) { (void)value; }
void console_hex(uint64_t value) { (void)value; }

static unsigned char *media;
static size_t media_bytes;
static uint64_t reads, writes, flushes;
static bool fail_read, fail_write;
static enum block_result sector_read(void *context, uint64_t lba, unsigned char *out)
{
    (void)context;
    assert(lba < media_bytes / 512);
    ++reads;
    if (fail_read) { return BLOCK_IO; }
    memcpy(out, media + lba * 512, 512);
    return BLOCK_OK;
}
static enum block_result sector_write(void *context, uint64_t lba, const unsigned char *data)
{
    (void)context;
    assert(lba >= 260097 && lba < 260096 + data_min_sectors);
    ++writes;
    if (fail_write) { return BLOCK_IO; }
    memcpy(media + lba * 512, data, 512);
    return BLOCK_OK;
}
static enum block_result flush(void *context)
{
    (void)context;
    ++flushes;
    return BLOCK_OK;
}
static struct block_device disk;

static uint32_t position(uint64_t owner, uint64_t handle)
{
    uint32_t offset = UINT32_MAX;
    assert(kfile_seek(owner, handle, 0, KFILE_CUR, &offset) == FS_OK);
    return offset;
}
static void content(const char *path, const char *expected)
{
    unsigned char buffer[4096];
    size_t n = 999;
    assert(
        vfs_read(path, 0, buffer, sizeof(buffer), &n) == FS_OK && n == strlen(expected) &&
        !memcmp(buffer, expected, n));
}
static void cursors_and_modes(void)
{
    uint64_t h, a, b;
    size_t n;
    unsigned char bytes[64];
    uint32_t offset;
    assert(vfs_write("/tmp/base.txt", "abcdef", 6) == FS_OK);
    assert(kfile_open(1, "/", "/tmp/base.txt", KFILE_READ | KFILE_WRITE, &h) == FS_OK);
    assert(kfile_read(2, h, bytes, 1, &n) == FS_BAD_HANDLE && n == 0);
    assert(kfile_close(2, h) == FS_BAD_HANDLE && kfile_count() == 1);
    assert(kfile_read(1, h, bytes, 2, &n) == FS_OK && n == 2 && !memcmp(bytes, "ab", 2) && position(1, h) == 2);
    assert(kfile_write(1, h, "XY", 2, &n) == FS_OK && n == 2 && position(1, h) == 4);
    content("/tmp/base.txt", "abXYef");
    assert(kfile_seek(1, h, -2, KFILE_END, &offset) == FS_OK && offset == 4);
    assert(kfile_read(1, h, bytes, sizeof(bytes), &n) == FS_OK && n == 2 && !memcmp(bytes, "ef", 2));
    assert(kfile_read(1, h, bytes, sizeof(bytes), &n) == FS_OK && !n && position(1, h) == 6);
    assert(kfile_write(1, h, "!", 1, &n) == FS_OK && n == 1 && position(1, h) == 7);
    assert(kfile_write(1, h, NULL, 0, &n) == FS_OK && !n && position(1, h) == 7);
    content("/tmp/base.txt", "abXYef!");
    assert(kfile_seek(1, h, INT64_MIN, KFILE_CUR, &offset) != FS_OK && position(1, h) == 7);
    assert(kfile_seek(1, h, INT64_MAX, KFILE_END, &offset) != FS_OK && position(1, h) == 7);
    assert(kfile_seek(1, h, 8, KFILE_SET, &offset) != FS_OK && position(1, h) == 7);
    assert(kfile_write(1, h, bytes, SIZE_MAX, &n) != FS_OK && !n && position(1, h) == 7);
    assert(kfile_close(1, h) == FS_OK && kfile_close(1, h) == FS_BAD_HANDLE);
    assert(kfile_open(1, "/", "/tmp/base.txt", KFILE_READ, &a) == FS_OK && a != h);
    assert(kfile_open(2, "/tmp", "./base.txt", KFILE_READ, &b) == FS_OK);
    assert(kfile_read(1, h, bytes, 1, &n) == FS_BAD_HANDLE && !n);
    assert(kfile_read(1, a, bytes, 3, &n) == FS_OK && n == 3 && !memcmp(bytes, "abX", 3));
    assert(kfile_read(2, b, bytes, 1, &n) == FS_OK && n == 1 && bytes[0] == 'a');
    assert(position(1, a) == 3 && position(2, b) == 1);
    assert(kfile_write(1, a, "bad", 3, &n) == FS_ACCESS && !n && position(1, a) == 3);
    assert(kfile_close_owner(1) == 1 && kfile_count() == 1);
    assert(kfile_read(1, a, bytes, 1, &n) == FS_BAD_HANDLE && !n);
    assert(kfile_close_owner(1) == 0 && kfile_close_owner(2) == 1 && kfile_count() == 0);
    puts(
        "PASS: independent cursors, tail-preserving writes/extension, EOF, bounded seeks, zero/overflow writes, mode checks, cross-owner/stale tokens and owner cleanup");
}
static void leases(void)
{
    uint64_t a, b, other;
    assert(vfs_mkdir("/tmp/locks") == FS_OK);
    assert(vfs_write("/tmp/locks/x.txt", "locked", 6) == FS_OK);
    assert(kfile_open(11, "/", "/tmp/locks/x.txt", KFILE_READ, &a) == FS_OK);
    assert(kfile_open(12, "/tmp/locks", "../locks//./x.txt", KFILE_READ, &b) == FS_OK);
    assert(kfile_open(13, "/", "/tmp/locks/x.txt", KFILE_WRITE, &other) == FS_BUSY);
    assert(vfs_write("/tmp//locks/./x.txt", "bad", 3) == FS_BUSY);
    assert(vfs_touch("/tmp/locks/../locks/x.txt") == FS_BUSY);
    assert(vfs_remove("/tmp/locks/.", true) == FS_BUSY);
    assert(vfs_mkdir("/tmp/locks-peer") == FS_OK && vfs_remove("/tmp/locks-peer", true) == FS_OK);
    assert(kfile_close(11, a) == FS_OK && vfs_write("/tmp/locks/x.txt", "bad", 3) == FS_BUSY);
    assert(kfile_close(12, b) == FS_OK);
    assert(kfile_open(13, "/", "/tmp/locks/x.txt", KFILE_WRITE, &other) == FS_OK);
    assert(kfile_open(14, "/", "/tmp/locks/x.txt", KFILE_READ, &a) == FS_BUSY);
    assert(kfile_open(13, "/", "/tmp/locks/x.txt", KFILE_WRITE, &a) == FS_BUSY);
    assert(
        kfile_close_owner(13) == 1 && vfs_remove("/tmp/locks/x.txt", false) == FS_OK &&
        vfs_remove("/tmp/locks", true) == FS_OK);
    puts(
        "PASS: shared readers/exclusive writer, canonical alias pins, ancestor/component boundaries and lease release after last close");
}
static void unlink_pinned(void)
{
    const char *path = "/tmp/pinned";
    uint64_t handle;
    size_t read;
    char data[8];
    assert(vfs_write(path, "old", 3) == FS_OK && kfile_open(1, "/", path, KFILE_READ, &handle) == FS_OK);
    assert(vfs_remove(path, false) == FS_OK && vfs_write(path, "new", 3) == FS_OK);
    assert(kfile_read(1, handle, data, sizeof(data), &read) == FS_OK && read == 3 && !memcmp(data, "old", 3));
    content(path, "new");
    assert(kfile_close(1, handle) == FS_OK && vfs_remove(path, false) == FS_OK);
    puts("PASS: unlink and recreate preserve pinned reader identity until close.");
}
static void lock_order(void)
{
    enum io_lock_rank current = IO_UNLOCKED, cursor, namespace;
    assert(io_lock_enter(&current, IO_CURSOR, &cursor));
    assert(io_lock_enter(&current, IO_NAMESPACE, &namespace));
    assert(!io_lock_enter(&current, IO_CURSOR, &cursor));
    assert(!io_lock_leave(&current, IO_CURSOR, IO_UNLOCKED));
    assert(io_lock_leave(&current, IO_NAMESPACE, namespace));
    assert(io_lock_leave(&current, IO_CURSOR, cursor) && current == IO_UNLOCKED);
    puts("PASS: VFS order accepts cursor before namespace and detects inversion.");
}
static void limits_and_rollback(void)
{
    enum { OPEN_COUNT = 64 };
    uint64_t handles[OPEN_COUNT], h;
    unsigned char data[4096];
    size_t n;
    uint32_t offset;
    assert(vfs_write("/tmp/victim.txt", "keep", 4) == FS_OK);
    for (unsigned i = 0; i < OPEN_COUNT; ++i) {
        assert(kfile_open(20, "/", "/tmp/base.txt", KFILE_READ | (i % 2 ? KFILE_CLOEXEC : 0), &handles[i]) == FS_OK);
    }
    assert(kfile_clone_owner(20, 21) == FS_OK && kfile_count() == 2 * OPEN_COUNT);
    unsigned char expected[2];
    assert(kfile_pread(20, handles[63], expected, sizeof(expected), 2, &n) == FS_OK && n == 2);
    assert(kfile_read(21, handles[63], data, 2, &n) == FS_OK && n == 2);
    assert(kfile_read(20, handles[63], data, 2, &n) == FS_OK && n == 2 && !memcmp(data, expected, 2));
    assert(kfile_open(99, "/", "/tmp/never.txt", KFILE_WRITE | KFILE_CREATE, &h) == FS_NO_HANDLES);
    assert(vfs_read("/tmp/never.txt", 0, data, sizeof(data), &n) == FS_NOT_FOUND);
    assert(kfile_open(99, "/", "/tmp/victim.txt", KFILE_WRITE | KFILE_TRUNC, &h) == FS_NO_HANDLES);
    content("/tmp/victim.txt", "keep");
    assert(kfile_close_on_exec(21) == OPEN_COUNT / 2);
    assert(kfile_read(21, handles[63], data, 2, &n) == FS_BAD_HANDLE);
    assert(kfile_close_owner(21) == OPEN_COUNT / 2 && kfile_close_owner(20) == OPEN_COUNT && kfile_count() == 0);
    assert(kfile_open(20, "/", "/tmp/base.txt", KFILE_READ, &h) == FS_OK && h != handles[0]);
    assert(kfile_read(20, handles[0], data, 2, &n) == FS_BAD_HANDLE && kfile_close(20, h) == FS_OK);
    assert(kfile_open(0, "/", "/tmp/invalid.txt", KFILE_WRITE | KFILE_CREATE, &h) != FS_OK);
    assert(kfile_open(99, "/", "/tmp/invalid.txt", 0, &h) != FS_OK);
    assert(kfile_open(99, "/", "/tmp/invalid.txt", KFILE_READ | KFILE_TRUNC, &h) != FS_OK);
    assert(vfs_read("/tmp/invalid.txt", 0, data, sizeof(data), &n) == FS_NOT_FOUND);
    assert(kfile_open(99, "/", "/tmp", KFILE_READ, &h) == FS_IS_DIR);
    assert(kfile_open(99, "/", "/tmp/base.txt/../victim.txt", KFILE_READ, &h) == FS_NOT_DIR);
    assert(kfile_open(99, "/", "/tmp/victim.txt", KFILE_WRITE | KFILE_TRUNC, &h) == FS_OK);
    content("/tmp/victim.txt", "");
    assert(kfile_read(99, h, data, 1, &n) == FS_ACCESS && !n);
    memset(data, 0x5c, sizeof(data));
    assert(kfile_write(99, h, data, sizeof(data), &n) == FS_OK && n == sizeof(data));
    assert(kfile_write(99, h, data, 1, &n) == FS_FILE_TOO_LARGE && !n && position(99, h) == 4096);
    assert(kfile_seek(99, h, 0, KFILE_SET, &offset) == FS_OK && offset == 0);
    assert(kfile_close_owner(99) == 1);
    assert(kfile_open(99, "/", "/tmp/oom.txt", KFILE_READ | KFILE_WRITE | KFILE_CREATE, &h) == FS_OK);
    allocation_budget = 0;
    assert(kfile_write(99, h, data, sizeof(data), &n) == FS_NO_MEMORY && !n && position(99, h) == 0);
    allocation_budget = -1;
    content("/tmp/oom.txt", "");
    assert(kfile_write(99, h, "ok", 2, &n) == FS_OK && n == 2 && kfile_close(99, h) == FS_OK);
    assert(vfs_remove("/tmp/oom.txt", false) == FS_OK && vfs_remove("/tmp/victim.txt", false) == FS_OK);
    puts(
        "PASS: handle exhaustion refuses CREATE/TRUNC without mutation; invalid flags/owners/directories, 4KiB limit and heap-growth failure preserve contents/cursors");
}
static void boot_and_data(void)
{
    uint64_t h;
    unsigned char bytes[64];
    size_t n;
    uint32_t offset;
    assert(kfile_open(30, "/", "/boot/CONFIG.TXT", KFILE_READ, &h) == FS_OK);
    uint64_t cold = reads;
    assert(!kfile_cached_read(30, h, bytes, 7, 0, false, false, &n) && !n && reads == cold && !position(30, h));
    assert(kfile_read(30, h, bytes, 7, &n) == FS_OK && n == 7 && !memcmp(bytes, "# OurOS", 7));
    uint64_t warm = reads, duplicate;
    assert(
        kfile_cached_read(30, h, bytes, 7, 0, true, false, &n) && n == 7 && !memcmp(bytes, "# OurOS", 7) &&
        reads == warm && position(30, h) == 7);
    assert(kfile_dup_to(30, h, 32, KFILE_READ, 0, &duplicate) == FS_OK);
    assert(
        kfile_cached_read(32, duplicate, bytes, 7, 0, false, false, &n) && n == 7 && reads == warm &&
        position(30, h) == 14 && position(32, duplicate) == 14);
    assert(
        kfile_cached_read(32, duplicate, bytes, 7, 0, true, false, &n) && n == 7 && reads == warm &&
        position(30, h) == 14 && kfile_close(32, duplicate) == FS_OK);
    /* /boot reads go through the sector cache: a cached sector is still
     * served while the device fails, and the error surfaces once dropped. */
    fail_read = true;
    assert(kfile_read(30, h, bytes, 7, &n) == FS_OK && n == 7);
    block_cache_reset();
    assert(!kfile_cached_read(30, h, bytes, 7, 0, false, false, &n) && !n && reads == warm && position(30, h) == 21);
    assert(kfile_read(30, h, bytes, 7, &n) == FS_IO && !n);
    fail_read = false;
    struct block_cache_stats cache = block_cache_stats();
    assert(cache.hits >= 1 && cache.misses >= 1 && !cache.valid);
    assert(position(30, h) == 21 && kfile_close(30, h) == FS_OK);
    assert(kfile_open(30, "/", "/boot/CONFIG.TXT", KFILE_WRITE, &h) == FS_READ_ONLY);
    assert(kfile_open(30, "/", "/boot/new.txt", KFILE_WRITE | KFILE_CREATE, &h) == FS_READ_ONLY);
    assert(vfs_exchange_enable_writes() == FS_UNSUPPORTED);
    assert(kfile_open(31, "/", "/data/owned.txt", KFILE_READ | KFILE_WRITE | KFILE_CREATE, &h) == FS_OK);
    assert(kfile_write(31, h, "persisted", 9, &n) == FS_OK && n == 9);
    assert(kfile_seek(31, h, 0, KFILE_SET, &offset) == FS_OK && offset == 0);
    assert(kfile_read(31, h, bytes, 9, &n) == FS_OK && n == 9 && !memcmp(bytes, "persisted", 9));
    if (media[260096 * 512 + 8] == 5) {
        uint64_t warm = reads;
        assert(kfile_pread(31, h, bytes, 9, 0, &n) == FS_OK && n == 9 && reads == warm);
        struct persist_report report;
        assert(vfs_data_check(&report) == FS_OK && report.banks[report.mounted_bank].matches_mounted && reads > warm);
    }
    assert(vfs_write("/data//owned.txt", "bad", 3) == FS_BUSY && vfs_remove("/data/owned.txt", false) == FS_BUSY);
    assert(kfile_close_owner(31) == 1 && !kfile_count());
    content("/data/owned.txt", "persisted");
    static struct persist_volume independently_mounted;
    assert(persist_mount(&independently_mounted, &disk) == FS_OK);
    assert(
        persist_read(&independently_mounted, "/owned.txt", 0, bytes, sizeof(bytes), &n) == FS_OK && n == 9 &&
        !memcmp(bytes, "persisted", 9));
    assert(kfile_open(31, "/", "/data/owned.txt", KFILE_READ | KFILE_WRITE, &h) == FS_OK);
    assert(kfile_seek(31, h, 2, KFILE_SET, &offset) == FS_OK && offset == 2);
    uint64_t before = writes;
    fail_write = true;
    if (media[260096 * 512 + 8] == 5) {
        assert(kfile_truncate(31, h, 10) == FS_IO);
    } else {
        assert(kfile_write(31, h, "changed", 7, &n) == FS_IO && !n);
    }
    fail_write = false;
    assert(writes == before + 1 && position(31, h) == 2);
    content("/data/owned.txt", "persisted");
    before = writes;
    assert(kfile_write(31, h, "retry", 5, &n) == FS_IO && !n && writes == before);
    assert(kfile_close_owner(31) == 1 && kfile_count() == 0);
    assert(
        vfs_data_failed() && vfs_rename("/", "/data/owned.txt", "/data/owned.txt") == FS_IO &&
        vfs_publish("/", "/data/owned.txt", "/data/owned.txt") == FS_IO && writes == before);
    puts(
        "PASS: boot read-only handles/read-error cursor preservation, persistent handle write/read/close and independent remount, aliases pinned; failed commit preserves cursor/old RAM view and cleanup still releases owner");
}

static void extended_handles(void)
{
    uint64_t file, other;
    size_t n;
    unsigned char bytes[16];
    const unsigned create = KFILE_WRITE | KFILE_CREATE | KFILE_EXCL;
    const unsigned flags = KFILE_READ | KFILE_WRITE | KFILE_APPEND;
    for (unsigned mount = 0; mount < 2; ++mount) {
        const char *path = mount ? "/data/extended.txt" : "/tmp/extended.txt";
        const char *alias = mount ? "/data//./extended.txt" : "/tmp//./extended.txt";
        assert(kfile_open(1, "/", path, KFILE_WRITE | KFILE_EXCL, &file) == FS_BAD_ARGUMENT && !file);
        assert(kfile_open(1, "/", path, KFILE_READ | KFILE_APPEND, &file) == FS_BAD_ARGUMENT && !file);
        assert(kfile_open(1, "/", path, create | flags, &file) == FS_OK);
        assert(kfile_write(1, file, "abcdef", 6, &n) == FS_OK && n == 6);
        uint32_t offset;
        assert(kfile_seek(1, file, 2, KFILE_SET, &offset) == FS_OK && offset == 2);
        assert(kfile_open(2, "/", alias, create | KFILE_TRUNC, &other) == FS_EXISTS && !other);
        assert(kfile_open(2, "/", alias, KFILE_WRITE | KFILE_APPEND, &other) == FS_BUSY && !other);
        assert(kfile_pread(1, file, bytes, sizeof(bytes), 4, &n) == FS_OK && n == 2 && !memcmp(bytes, "ef", 2));
        assert(kfile_pread(1, file, bytes, sizeof(bytes), UINT64_MAX, &n) == FS_OK && !n);
        assert(kfile_pread(2, file, bytes, 1, 0, &n) == FS_BAD_HANDLE && !n);
        struct kfile_status info = {.bytes = 99, .offset = 9, .flags = 7};
        assert(kfile_stat(2, file, &info) == FS_BAD_HANDLE && info.bytes == 99 && info.offset == 9 && info.flags == 7);
        assert(kfile_stat(1, file, &info) == FS_OK && info.bytes == 6 && info.offset == 2 && info.flags == flags);
        assert(kfile_pwrite(1, file, "XY", 2, 1, &n) == FS_OK && n == 2 && position(1, file) == 2);
        assert(kfile_pwrite(1, file, "!", 1, 6, &n) == FS_OK && n == 1 && position(1, file) == 2);
        assert(kfile_pwrite(1, file, "!", 1, 8, &n) == FS_BAD_ARGUMENT && !n && position(1, file) == 2);
        assert(kfile_write(1, file, "Z", 1, &n) == FS_OK && n == 1 && position(1, file) == 8);
        assert(kfile_write(1, file, NULL, 0, &n) == FS_OK && !n && position(1, file) == 8);
        content(path, "aXYdef!Z");
        if (!mount) {
            allocation_budget = 0;
            assert(kfile_truncate(1, file, 4096) == FS_NO_MEMORY && position(1, file) == 8);
            allocation_budget = -1;
            content(path, "aXYdef!Z");
        }
        assert(kfile_truncate(1, file, 3) == FS_OK && position(1, file) == 3);
        assert(kfile_truncate(1, file, 8) == FS_OK && position(1, file) == 3);
        assert(kfile_pread(1, file, bytes, 8, 0, &n) == FS_OK && n == 8 && !memcmp(bytes, "aXY\0\0\0\0\0", 8));
        uint64_t before = writes;
        assert(kfile_truncate(1, file, 8) == FS_OK && writes == before);
        assert(kfile_truncate(1, file, UINT64_MAX) == FS_FILE_TOO_LARGE && position(1, file) == 3);
        assert(kfile_close(1, file) == FS_OK && kfile_stat(1, file, &info) == FS_BAD_HANDLE);
        assert(kfile_open(1, "/", path, KFILE_READ, &file) == FS_OK);
        assert(kfile_truncate(1, file, 0) == FS_ACCESS && kfile_pwrite(1, file, "x", 1, 0, &n) == FS_ACCESS && !n);
        assert(kfile_close(1, file) == FS_OK && vfs_remove(path, false) == FS_OK);
    }
    puts(
        "PASS: exclusive create, append, metadata and positioned I/O preserve ownership/cursors; truncate clamps, zero-fills and rolls back on allocation failure.");
}
static void descriptor_lifecycle(void)
{
    const char *path = "/tmp/descriptor";
    uint64_t base, reader, peer, aliases[KFILE_LIMIT - 3], refused;
    unsigned flags = KFILE_READ | KFILE_WRITE | KFILE_CREATE | KFILE_EXCL | KFILE_CLOEXEC;
    assert(kfile_open(41, "/", path, flags, &base) == FS_OK);
    assert(kfile_open(42, "/", "/tmp/base.txt", KFILE_READ | KFILE_CLOEXEC, &peer) == FS_OK);
    assert(kfile_dup(42, base, 0, 0, &refused) == FS_BAD_HANDLE && !refused);
    assert(kfile_dup(41, base, KFILE_READ, 0, &reader) == FS_OK && reader != base);
    assert(kfile_dup(41, reader, KFILE_WRITE, 0, &refused) == FS_ACCESS && !refused);
    assert(kfile_set_append(41, reader, true) == FS_ACCESS);
    assert(kfile_set_append(42, base, true) == FS_BAD_HANDLE);
    size_t n;
    assert(kfile_write(41, base, "abc", 3, &n) == FS_OK && n == 3);
    uint32_t offset;
    assert(kfile_seek(41, reader, 0, KFILE_SET, &offset) == FS_OK && !offset && !position(41, base));
    assert(kfile_set_append(41, base, true) == FS_OK);
    assert(kfile_write(41, base, "z", 1, &n) == FS_OK && n == 1 && position(41, reader) == 4);
    for (unsigned i = 0; i < KFILE_LIMIT - 3; ++i) {
        assert(kfile_dup(41, base, 0, KFILE_CLOEXEC, &aliases[i]) == FS_OK);
    }
    assert(kfile_dup(41, base, 0, 0, &refused) == FS_OK && kfile_close(41, refused) == FS_OK);
    struct kfile_entry entries[KFILE_LIMIT];
    assert(kfile_list_owner(41, base, reader, entries) == KFILE_LIMIT - 3);
    assert(kfile_list_owner(42, 0, 0, entries) == 1 && entries[0].token == peer);
    assert(kfile_close_on_exec(41) == KFILE_LIMIT - 2 && kfile_count() == 2);
    assert(kfile_close(41, base) == FS_BAD_HANDLE);
    assert(kfile_close(41, aliases[0]) == FS_BAD_HANDLE);
    assert(kfile_list_owner(41, 0, 0, entries) == 1 && entries[0].token == reader);
    assert(
        entries[0].status.offset == 4 && entries[0].status.flags == (KFILE_READ | KFILE_APPEND) &&
        !entries[0].descriptor_flags);
    assert(vfs_write(path, "x", 1) == FS_BUSY && vfs_remove(path, false) == FS_BUSY);
    assert(kfile_close_owner(41) == 1 && kfile_close_owner(42) == 1 && !kfile_count());
    content(path, "abcz");
    assert(vfs_remove(path, false) == FS_OK);
    puts("PASS: shared descriptors, restricted rights, append, exec cleanup, owner visibility and slot exhaustion.");
}
static void rename_leases(void)
{
    assert(vfs_mkdir("/tmp/mv-dir") == FS_OK && vfs_write("/tmp/mv-src", "unchanged", 9) == FS_OK);
    const char *pointer;
    size_t length;
    assert(ramfs_read(0, "/tmp/mv-src", &pointer, &length) == FS_OK);
    struct heap_stats before = heap_get_stats();
    uint64_t h;
    assert(kfile_open(1, "/", "/tmp/mv-src", KFILE_READ, &h) == FS_OK);
    assert(vfs_rename("/tmp", "./mv-src", "mv-dir/dest") == FS_BUSY);
    assert(vfs_rename("/tmp", "./mv-src", "../tmp//mv-src") == FS_OK);
    assert(kfile_close(1, h) == FS_OK && vfs_rename("/tmp", "mv-src", "mv-dir/dest") == FS_OK);
    const char *after;
    assert(ramfs_read(0, "/tmp/mv-dir/dest", &after, &length) == FS_OK && pointer == after && length == 9);
    content("/tmp/mv-dir/dest", "unchanged");
    struct heap_stats now = heap_get_stats();
    assert(before.objects == now.objects && before.pages == now.pages && before.capacity_bytes == now.capacity_bytes);
    assert(
        vfs_write("/tmp/mv-src", "keep", 4) == FS_OK &&
        vfs_rename("/", "/tmp/mv-dir/dest", "/tmp/mv-src") == FS_EXISTS);
    content("/tmp/mv-src", "keep");
    assert(vfs_rename("/", "/tmp/mv-dir", "/tmp/other") == FS_IS_DIR);
    assert(vfs_rename("/", "/tmp/mv-src", "/data/mv-dest") == FS_CROSS_DEVICE);
    assert(vfs_rename("/", "/tmp/mv-src", "/boot/MOVED.TXT") == FS_READ_ONLY);
    assert(vfs_rename("/", "/boot/CONFIG.TXT", "/boot/MOVED.TXT") == FS_READ_ONLY);
    assert(vfs_rename("/", "/tmp/mv-src", "/tmp/missing/dest") == FS_NOT_FOUND);
    assert(vfs_rename("/", "/tmp/mv-src", "/tmp/next/") == FS_NOT_DIR);
    assert(
        vfs_remove("/tmp/mv-dir/dest", false) == FS_OK && vfs_remove("/tmp/mv-src", false) == FS_OK &&
        vfs_remove("/tmp/mv-dir", true) == FS_OK);
    assert(
        vfs_write("/data/mv-src", "persistent", 10) == FS_OK &&
        kfile_open(1, "/", "/data/mv-src", KFILE_READ, &h) == FS_OK);
    assert(vfs_rename("/data", "./mv-src", "next") == FS_BUSY && kfile_close(1, h) == FS_OK);
    assert(vfs_rename("/data", "./mv-src", "next") == FS_OK);
    content("/data/next", "persistent");
    assert(vfs_rename("/data", "next", "/tmp/next") == FS_CROSS_DEVICE && vfs_remove("/data/next", false) == FS_OK);
    assert(!kfile_count() && heap_check());
    puts(
        "PASS: RAM rename preserves buffer/allocation; canonical source leases, same-path no-op, no overwrite, directory/readonly/cross-mount/missing-parent refusal and persistent leases.");
}
static void directory_leases(void)
{
    if (media[260096 * 512 + 8] < 3) { return; }
    assert(
        vfs_mkdir("/data/dir-a") == FS_OK && vfs_mkdir("/data/dir-b") == FS_OK &&
        vfs_write("/data/dir-a/file", "nested", 6) == FS_OK);
    uint64_t h;
    assert(kfile_open(1, "/data/dir-a", "./file", KFILE_READ, &h) == FS_OK);
    assert(
        vfs_rename("/", "/data/dir-a/../dir-a/file", "/data/dir-b/file") == FS_BUSY &&
        vfs_remove("/data/dir-a", true) == FS_BUSY);
    assert(
        kfile_close(1, h) == FS_OK && vfs_rename("/data/dir-a", "file", "../dir-b/file") == FS_OK &&
        vfs_remove("/data/dir-a", true) == FS_OK);
    content("/data/dir-b/file", "nested");
    assert(kfile_open(1, "/", "/data/dir-b/file", KFILE_READ, &h) == FS_OK);
    assert(vfs_remove("/data/dir-b/file", false) == FS_BUSY && vfs_mkdir("/data/dir-b/file/child") == FS_NOT_DIR);
    assert(
        kfile_close(1, h) == FS_OK && vfs_remove("/data/dir-b/file", false) == FS_OK &&
        vfs_remove("/data/dir-b", true) == FS_OK);
    assert(!kfile_count());
    puts(
        "PASS: persistent directory ancestor leases, nested canonical aliases, cross-directory file moves and type checks; all temporary nodes/handles removed.");
}
static void replacement_leases(void)
{
    struct heap_stats base = heap_get_stats();
    uint64_t h;
    bool dir;
    char canonical[256];
    for (unsigned mount = 0; mount < 2; ++mount) {
        const char *a = mount ? "/data/.pub-src" : "/tmp/.pub-src", *b = mount ? "/data/.pub-dst" : "/tmp/.pub-dst";
        assert(vfs_write(a, "new\0body", 8) == FS_OK && vfs_write(b, "old body", 8) == FS_OK);
        assert(
            kfile_open(1, "/", a, KFILE_READ, &h) == FS_OK && vfs_publish("/", a, b) == FS_BUSY &&
            kfile_close(1, h) == FS_OK);
        assert(kfile_open(2, "/", b, KFILE_READ | KFILE_WRITE, &h) == FS_OK && vfs_publish("/", a, b) == FS_BUSY);
        assert(vfs_publish("/", b, b) == FS_OK && kfile_close(2, h) == FS_OK);
        assert(vfs_rename("/", a, b) == FS_EXISTS);
        content(b, "old body");
        const char *pointer = NULL;
        size_t n = 0;
        if (!mount) { assert(ramfs_read(0, a, &pointer, &n) == FS_OK); }
        assert(vfs_publish("/", a, b) == FS_OK && vfs_resolve("/", a, canonical, &dir) == FS_NOT_FOUND);
        unsigned char out[16];
        assert(vfs_read(b, 0, out, sizeof(out), &n) == FS_OK && n == 8 && !memcmp(out, "new\0body", 8));
        if (!mount) {
            const char *after;
            assert(ramfs_read(0, b, &after, &n) == FS_OK && after == pointer);
        }
        assert(vfs_write(a, NULL, 0) == FS_OK && vfs_publish("/", a, b) == FS_OK);
        content(b, "");
        assert(vfs_remove(b, false) == FS_OK);
    }
    assert(vfs_write("/tmp/.pub-src", "keep", 4) == FS_OK);
    assert(vfs_publish("/", "/tmp/.pub-src", "/data/new") == FS_CROSS_DEVICE);
    assert(vfs_publish("/", "/tmp/.pub-src", "/boot/CONFIG.TXT") == FS_READ_ONLY);
    assert(vfs_publish("/", "/boot/CONFIG.TXT", "/tmp/.pub-src") == FS_READ_ONLY);
    assert(vfs_publish("/", "/tmp/.pub-src", "/tmp") == FS_IS_DIR);
    assert(vfs_publish("/", "/tmp", "/tmp/.pub-src") == FS_IS_DIR);
    assert(vfs_publish("/", "/tmp/.pub-src", "/tmp/missing/target") == FS_NOT_FOUND);
    assert(vfs_publish("/", "/tmp/.pub-src", "/tmp/target/") == FS_NOT_DIR);
    content("/tmp/.pub-src", "keep");
    assert(vfs_write("/tmp/.pub-dst", "old", 3) == FS_OK);
    unsigned filled = 0;
    for (; filled < RAMFS_NODES; ++filled) {
        char path[40];
        snprintf(path, sizeof(path), "/tmp/.pub-fill%u", filled);
        enum fs_result r = vfs_touch(path);
        if (r == FS_NO_NODES) { break; }
        assert(r == FS_OK);
    }
    assert(filled < RAMFS_NODES && vfs_publish("/tmp", "./.pub-src", "../tmp//.pub-dst") == FS_OK);
    content("/tmp/.pub-dst", "keep");
    for (unsigned i = 0; i < filled; ++i) {
        char path[40];
        snprintf(path, sizeof(path), "/tmp/.pub-fill%u", i);
        assert(vfs_remove(path, false) == FS_OK);
    }
    assert(vfs_remove("/tmp/.pub-dst", false) == FS_OK && !kfile_count() && heap_check());
    struct heap_stats end = heap_get_stats();
    assert(base.objects == end.objects && base.pages == end.pages && base.capacity_bytes == end.capacity_bytes);
    puts(
        "PASS: atomic replacement retains RAM buffer, frees old target, refuses both source/target leases and readonly/cross-mount/directory/bad paths; no handle or heap leak.");
}
static void mounted_capacity(void)
{
    struct vfs_volume_info info, unchanged;
    assert(vfs_volume_info("/data", &info) == FS_OK);
    unsigned version = media[260096 * 512 + 8],
             limit = version == 5 ? DATA_V5_FILE_BYTES
        : version == 4            ? 16384
        : version == 1            ? 4096
                                  : 8192;
    assert(
        info.type == VFS_SNAPSHOT && info.version == version && info.max_write_bytes == limit && !info.flags &&
        !info.used);
    unchanged = info;
    assert(vfs_volume_info("/missing", &info) == FS_NOT_FOUND && !memcmp(&info, &unchanged, sizeof(info)));
    assert(
        vfs_volume_info("/tmp", &info) == FS_OK && info.type == VFS_RAM && info.flags == VFS_VOLATILE &&
        info.max_write_bytes == 4096);
    assert(
        vfs_volume_info("/boot/CONFIG.TXT", &info) == FS_OK && info.type == VFS_FAT && info.flags == VFS_READONLY &&
        !info.max_write_bytes);
    static unsigned char bytes[VFS_FILE_MAX + 1], actual[VFS_FILE_MAX];
    for (unsigned i = 0; i < limit; ++i) { bytes[i] = (unsigned char)(i * 29 + 7); }
    assert(
        vfs_write("/data/capacity", bytes, limit) == FS_OK &&
        vfs_write("/data/capacity", bytes, limit + 1) == FS_FILE_TOO_LARGE);
    size_t n;
    assert(
        vfs_read("/data/capacity", 0, actual, sizeof(actual), &n) == FS_OK && n == limit && !memcmp(actual, bytes, n));
    uint64_t h;
    uint32_t offset;
    assert(kfile_open(1, "/", "/data/capacity", KFILE_READ | KFILE_WRITE, &h) == FS_OK);
    assert(
        kfile_seek(1, h, limit - 4, KFILE_SET, &offset) == FS_OK && offset == limit - 4 &&
        kfile_write(1, h, "tail", 4, &n) == FS_OK && n == 4);
    assert(kfile_write(1, h, "x", 1, &n) == FS_FILE_TOO_LARGE && !n && position(1, h) == limit);
    if (limit == 16384) {
        assert(
            kfile_seek(1, h, 8188, KFILE_SET, &offset) == FS_OK && kfile_write(1, h, "boundary", 8, &n) == FS_OK &&
            n == 8);
        assert(
            kfile_seek(1, h, 8188, KFILE_SET, &offset) == FS_OK && kfile_read(1, h, actual, 8, &n) == FS_OK && n == 8 &&
            !memcmp(actual, "boundary", 8));
    }
    assert(kfile_close(1, h) == FS_OK && vfs_remove("/data/capacity", false) == FS_OK);
    assert(vfs_volume_info("/data", &info) == FS_OK && !info.used && !kfile_count());
    puts(
        "PASS: mount query/output preservation, per-format whole-file bounds, owned-handle tail/boundary writes and overflow cursor preservation.");
}
static void mapping_pin(void)
{
    const char *path = "/data/mapped";
    uint64_t h, pin;
    const void *identity = NULL;
    char bytes[9];
    size_t n;
    assert(kfile_open(1, "/", path, KFILE_READ | KFILE_WRITE | KFILE_CREATE, &h) == FS_OK);
    assert(kfile_write(1, h, "original", 8, &n) == FS_OK && n == 8);
    assert(kfile_pin_mapping(1, h, 2, KFILE_READ | KFILE_WRITE, &pin, &identity) == FS_OK && identity);
    uint64_t dup_pin = 0;
    assert(kfile_dup_to(2, pin, 3, KFILE_READ, 0, &dup_pin) == FS_BAD_HANDLE && !dup_pin);
    assert(
        kfile_truncate(2, pin, 1) == FS_BAD_HANDLE && kfile_set_cloexec(2, pin, true) == FS_BAD_HANDLE &&
        kfile_set_append(2, pin, true) == FS_BAD_HANDLE);
    assert(kfile_clone_owner(2, 4) == FS_OK && kfile_close(4, pin) == FS_OK);
    assert(kfile_pwrite(1, h, "no", 2, 0, &n) == FS_BUSY && !n && kfile_truncate(1, h, 5) == FS_BUSY);
    assert(kfile_write_mapping(1, h, "no", 2, 0) == FS_BUSY);
    assert(kfile_write_mapping(2, pin, "ok", 2, 0) == FS_OK && position(1, h) == 8);
    assert(kfile_close(1, h) == FS_OK && kfile_sync_mapping(2, pin) == FS_OK);
    assert(kfile_close(2, pin) == FS_OK);
    static struct persist_volume remounted;
    assert(persist_mount(&remounted, &disk) == FS_OK);
    assert(
        persist_read(&remounted, "/mapped", 0, bytes, sizeof(bytes), &n) == FS_OK && n == 8 &&
        !memcmp(bytes, "okiginal", 8));
    assert(vfs_remove(path, false) == FS_OK && !kfile_count());
    puts("PASS: mapped writeback pins a writable descriptor, preserves its cursor and survives a data remount.");
}

static void locking_and_watch(void)
{
    uint64_t first, second, inherited;
    assert(kfile_open(501, "/", "/tmp/base.txt", KFILE_READ, &first) == FS_OK);
    assert(kfile_open(502, "/", "/tmp/base.txt", KFILE_READ, &second) == FS_OK);
    struct uos_file_lock shared = {.mode = UOS_LOCK_WHOLE | UOS_LOCK_SHARED};
    struct uos_file_lock exclusive = {.mode = UOS_LOCK_WHOLE | UOS_LOCK_EXCLUSIVE, .timeout_ms = 20};
    struct uos_file_lock unlock = {.mode = UOS_LOCK_WHOLE};
    assert(!kfile_lock_begin(501, first, &shared) && !kfile_lock_begin(502, second, &shared));
    assert(kfile_lock_begin(501, first, &exclusive) == UOS_EAGAIN);
    assert(kfile_lock_begin(502, second, &exclusive) == UOS_EDEADLK);
    assert(!kfile_lock_begin(502, second, &unlock));
    assert(!kfile_lock_retry(501));
    kfile_lock_cancel(501);
    assert(kfile_dup_to(501, first, 503, 0, 0, &inherited) == FS_OK);
    assert(kfile_close(501, first) == FS_OK);
    assert(kfile_lock_begin(502, second, &shared) == UOS_EAGAIN);
    assert(!kfile_lock_begin(503, inherited, &unlock));
    assert(!kfile_lock_begin(502, second, &shared) && !kfile_lock_begin(502, second, &unlock));
    struct uos_file_lock whole_range = {.length = 20, .mode = UOS_LOCK_EXCLUSIVE};
    struct uos_file_lock middle = {.first = 5, .length = 10};
    assert(!kfile_lock_begin(503, inherited, &whole_range));
    assert(!kfile_lock_begin(503, inherited, &middle));
    middle.mode = UOS_LOCK_EXCLUSIVE;
    assert(!kfile_lock_begin(502, second, &middle));
    assert(kfile_lock_begin(502, second, &whole_range) == UOS_EAGAIN);
    assert(kfile_close(503, inherited) == FS_OK && !kfile_lock_begin(502, second, &whole_range));
    assert(kfile_close(502, second) == FS_OK);

    /* Fill more than 32 wait slots to verify the 64-bit deadlock visited mask. */
    enum { WAITERS = 40 };
    uint64_t wh[WAITERS];
    for (unsigned i = 0; i < WAITERS; ++i) {
        assert(kfile_open(600 + i, "/", "/tmp/base.txt", KFILE_READ, &wh[i]) == FS_OK);
        struct uos_file_lock own = {.first = i, .length = 1, .mode = UOS_LOCK_EXCLUSIVE};
        assert(!kfile_lock_begin(600 + i, wh[i], &own));
    }
    for (unsigned i = 0; i + 1 < WAITERS; ++i) {
        struct uos_file_lock next = {.first = i + 1, .length = 1, .mode = UOS_LOCK_EXCLUSIVE, .timeout_ms = 20};
        assert(kfile_lock_begin(600 + i, wh[i], &next) == UOS_EAGAIN);
    }
    struct uos_file_lock close_cycle = {.first = 0, .length = 1, .mode = UOS_LOCK_EXCLUSIVE, .timeout_ms = 20};
    assert(kfile_lock_begin(600 + WAITERS - 1, wh[WAITERS - 1], &close_cycle) == UOS_EDEADLK);
    for (unsigned i = 0; i < WAITERS; ++i) {
        kfile_lock_cancel(600 + i);
        assert(kfile_close(600 + i, wh[i]) == FS_OK);
    }

    struct fs_watch *watch;
    assert(vfs_watch_open("/", "/tmp/base.txt", UOS_FS_MODIFY, &watch) == FS_OK);
    unsigned char bytes[] = "watch";
    for (unsigned i = 0; i < 9; ++i) { assert(vfs_write("/tmp/base.txt", bytes, sizeof(bytes) - 1) == FS_OK); }
    struct uos_fs_event event;
    assert(vfs_watch_ready(watch) && vfs_watch_read(watch, &event) && event.kind == UOS_FS_OVERFLOW);
    assert(!vfs_watch_ready(watch));
    vfs_watch_close(watch);
    puts("PASS: flock lifetime, contention cycles, interval unlock, close release and watch overflow.");
}
static void scaled_watches(void)
{
    struct fs_watch *watches[64], *shallow;
    struct uos_fs_event event;
    assert(vfs_mkdir("/tmp/watch") == FS_OK && vfs_mkdir("/tmp/watch/sub") == FS_OK);
    assert(vfs_watch_open("/", "/tmp/watch", UOS_FS_CREATE, &shallow) == FS_OK);
    for (unsigned i = 0; i < 63; ++i) {
        assert(vfs_watch_open("/", "/tmp/watch", UOS_FS_CREATE | UOS_FS_RECURSIVE, &watches[i]) == FS_OK);
    }
    assert(vfs_watch_open("/", "/tmp/watch", UOS_FS_CREATE, &watches[63]) == FS_NO_HANDLES);
    assert(vfs_write("/tmp/watch/sub/leaf", "x", 1) == FS_OK && !vfs_watch_ready(shallow));
    for (unsigned i = 0; i < 63; ++i) {
        assert(vfs_watch_read(watches[i], &event) && event.kind == UOS_FS_CREATE);
        assert(!strcmp(event.path, "/tmp/watch/sub/leaf") && !vfs_watch_ready(watches[i]));
        vfs_watch_close(watches[i]);
    }
    vfs_watch_close(shallow);
    struct fs_watch *removal;
    struct block_device spare = disk;
    spare.context = &spare;
    spare.write = NULL;
    spare.flush = NULL;
    assert(vfs_removable_mount(&spare, false) == FS_OK);
    assert(vfs_watch_open("/", "/removable", UOS_FS_CREATE | UOS_FS_RECURSIVE, &removal) == FS_OK);
    assert(vfs_removable_lost() == FS_OK && vfs_watch_disconnected(removal));
    assert(!vfs_watch_ready(removal) && !vfs_watch_read(removal, &event));
    vfs_watch_close(removal);
    assert(vfs_remove("/tmp/watch/sub/leaf", false) == FS_OK);
    assert(vfs_remove("/tmp/watch/sub", true) == FS_OK && vfs_remove("/tmp/watch", true) == FS_OK);
}

static void mount_inventory(void *context, const char *path, unsigned type, unsigned refs)
{
    unsigned *seen = context;
    if (!strcmp(path, "/mnt/iso")) {
        assert(type == VFS_ISO && refs == 1);
        *seen |= 1;
    }
    if (!strcmp(path, "/mnt/fuse")) {
        assert(type == VFS_FUSE && refs == 0);
        *seen |= 2;
    }
    if (!strcmp(path, "/mnt/iso/nested")) {
        assert(type == VFS_FUSE && refs == 0);
        *seen |= 16;
    }
    if (!strcmp(path, "/boot")) {
        assert(type == VFS_FAT && refs == 0);
        *seen |= 4;
    }
    if (!strcmp(path, "/data")) {
        assert(type == VFS_SNAPSHOT && refs == 0);
        *seen |= 8;
    }
}
static void mount_references(void)
{
    static const struct vfs_virtual_ops iso_ops = {0}, fuse_ops = {0};
    assert(vfs_mount_aux(VFS_ISO, &iso_ops) == FS_OK);
    assert(vfs_mount_aux(VFS_FUSE, &fuse_ops) == FS_OK);
    assert(vfs_mount_aux(VFS_ISO, &iso_ops) == FS_BUSY);
    assert(vfs_mount_aux_at("/mnt/iso/nested", VFS_FUSE, &fuse_ops) == FS_OK);
    assert(vfs_mount_aux_at("/mnt/iso/../escape", VFS_FUSE, &fuse_ops) == FS_BAD_ARGUMENT);
    assert(vfs_virtual("/mnt/iso/nested/file") == &fuse_ops);
    assert(
        vfs_virtual("/mnt/iso/dir/file") == &iso_ops && vfs_virtual("/mnt/fuse/dir/file") == &fuse_ops &&
        !vfs_virtual("/mnt/iso-other"));
    struct vfs_mount_ref *reference = vfs_mount_hold("/mnt/iso/dir/file");
    unsigned seen = 0;
    vfs_visit_mounts(mount_inventory, &seen);
    assert(seen == 31 && vfs_unmount_aux(VFS_ISO) == FS_BUSY);
    vfs_mount_drop(reference);
    assert(vfs_unmount_aux(VFS_ISO) == FS_BUSY && vfs_unmount_aux_at("/mnt/iso/nested") == FS_OK);
    assert(vfs_virtual("/mnt/iso/nested/file") == &iso_ops);
    assert(vfs_unmount_aux(VFS_ISO) == FS_OK && !vfs_virtual("/mnt/iso/dir/file"));
    assert(vfs_unmount_aux(VFS_FUSE) == FS_OK);
    assert(vfs_mkdir("/tmp/media") == FS_OK);
    assert(vfs_write("/tmp/media/retained", "original", 8) == FS_OK);
    assert(vfs_mount_aux_at("/tmp/media", VFS_ISO, &iso_ops) == FS_OK);
    assert(vfs_mounted_aux(VFS_ISO) && vfs_virtual("/tmp/media/other") == &iso_ops);
    reference = vfs_mount_hold("/tmp/media/other");
    assert(reference && vfs_unmount_aux_at("/tmp/media") == FS_BUSY);
    vfs_mount_drop(reference);
    assert(vfs_unmount_aux_at("/tmp/media") == FS_OK && !vfs_mounted_aux(VFS_ISO));
    content("/tmp/media/retained", "original");
    assert(vfs_remove("/tmp/media/retained", false) == FS_OK && vfs_remove("/tmp/media", true) == FS_OK);
    char path[32];
    struct vfs_mount_ref *many[32];
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < 32; ++i) {
            snprintf(path, sizeof(path), "/mnt/scaled-%u", i);
            assert(vfs_mount_aux_at(path, VFS_FUSE, &fuse_ops) == FS_OK);
            many[i] = vfs_mount_hold(path);
            assert(many[i] && vfs_unmount_aux_at(path) == FS_BUSY);
        }
        for (unsigned i = 0; i < 32; ++i) {
            snprintf(path, sizeof(path), "/mnt/scaled-%u", i);
            vfs_mount_drop(many[i]);
            assert(vfs_unmount_aux_at(path) == FS_OK && !vfs_virtual(path));
        }
    }
    puts("PASS: mount inventory, component boundaries, busy mount references and teardown.");
}
static void v7_name_cache(void)
{
    struct fs_metadata info;
    uint64_t hits, misses, warm_hits, warm_misses;
    bool enabled;
    assert(vfs_data_enable_writes(false) == FS_OK);
    vfs_name_cache_set(true);
    assert(vfs_mkdir("/data/cache") == FS_OK);
    assert(vfs_metadata("/data/cache/old", &info) == FS_NOT_FOUND);
    vfs_name_cache_stats(&enabled, &hits, &misses);
    assert(vfs_metadata("/data/cache/old", &info) == FS_NOT_FOUND);
    vfs_name_cache_stats(&enabled, &warm_hits, &warm_misses);
    assert(enabled && warm_hits == hits + 1 && warm_misses == misses);
    assert(vfs_write("/data/cache/old", "hello", 5) == FS_OK);
    assert(vfs_metadata("/data/cache/old", &info) == FS_OK && info.bytes == 5);
    uint64_t before = reads;
    assert(vfs_metadata("/data/cache/old", &info) == FS_OK && reads == before);
    assert(vfs_write("/data/cache/old", "longer", 6) == FS_OK);
    assert(vfs_metadata("/data/cache/old", &info) == FS_OK && info.bytes == 6);
    assert(vfs_metadata("/data/cache/new", &info) == FS_NOT_FOUND);
    assert(vfs_rename("/", "/data/cache/old", "/data/cache/new") == FS_OK);
    assert(vfs_metadata("/data/cache/old", &info) == FS_NOT_FOUND);
    assert(vfs_metadata("/data/cache/new", &info) == FS_OK && info.bytes == 6);
    vfs_identity(1000, 1000);
    assert(vfs_metadata("/data/cache/new", &info) == FS_OK);
    vfs_identity(0, 0);
    assert(vfs_chmod("/data/cache", 0700) == FS_OK);
    assert(vfs_metadata("/data/cache/new", &info) == FS_OK);
    vfs_identity(1000, 1000);
    assert(vfs_metadata("/data/cache/new", &info) == FS_ACCESS);
    vfs_identity(0, 0);
    assert(vfs_remove("/data/cache/new", false) == FS_OK);
    assert(vfs_metadata("/data/cache/new", &info) == FS_NOT_FOUND);
    assert(vfs_remove("/data/cache", true) == FS_OK);
    assert(vfs_data_v7_check() == FS_OK && !kfile_count() && heap_check());
    puts(
        "PASS: V7 positive/negative name cache, write size refresh, rename, unlink, credential and permission isolation.");
}

static void v7_staged_output(void)
{
    const char *path = "/data/pipe-output";
    uint64_t handle;
    size_t count;
    char bytes[16];
    unsigned flags = KFILE_WRITE | KFILE_CREATE | KFILE_STAGE;
    assert(kfile_open(1, "/", path, flags | KFILE_EXCL, &handle) == FS_OK);
    assert(kfile_write(1, handle, "discard", 7, &count) == FS_OK && count == 7);
    assert(vfs_read(path, 0, bytes, sizeof(bytes), &count) == FS_NOT_FOUND);
    assert(kfile_close(1, handle) == FS_OK);
    assert(vfs_read(path, 0, bytes, sizeof(bytes), &count) == FS_NOT_FOUND);

    assert(vfs_write(path, "old", 3) == FS_OK);
    assert(kfile_open(1, "/", path, flags | KFILE_APPEND, &handle) == FS_OK);
    assert(kfile_write(1, handle, "+new", 4, &count) == FS_OK && count == 4);
    assert(vfs_read(path, 0, bytes, sizeof(bytes), &count) == FS_OK && count == 3 && !memcmp(bytes, "old", count));
    assert(kfile_publish_stage(1, handle) == FS_OK);
    assert(kfile_close(1, handle) == FS_OK);
    assert(vfs_read(path, 0, bytes, sizeof(bytes), &count) == FS_OK && count == 7 && !memcmp(bytes, "old+new", count));

    assert(kfile_open(1, "/", path, flags | KFILE_APPEND, &handle) == FS_OK);
    assert(kfile_write(1, handle, "+stale", 6, &count) == FS_OK && count == 6);
    assert(vfs_write(path, "updated", 7) == FS_OK);
    assert(kfile_publish_stage(1, handle) == FS_BUSY);
    assert(kfile_close(1, handle) == FS_OK);
    assert(vfs_read(path, 0, bytes, sizeof(bytes), &count) == FS_OK && count == 7 && !memcmp(bytes, "updated", count));
    assert(vfs_remove(path, false) == FS_OK && vfs_data_v7_check() == FS_OK);
    assert(!kfile_count() && heap_check());
    puts("PASS: staged output keeps failed writes private, appends on success and refuses stale publication.");
}

static void v7_image_cache(void)
{
    static unsigned char expected[PAGE_SIZE], readback[PAGE_SIZE];
    memset(expected, 0x5a, sizeof(expected));
    enable_page_cache = true;
    assert(vfs_write("/data/exec-cache", expected, sizeof(expected)) == FS_OK);
    unsigned inode = vfs_v7_file_id("/data/exec-cache");
    uint64_t revision = vfs_v7_revision(), physical = 0;
    assert(inode && page_cache_read(inode, sizeof(expected), 0, readback, sizeof(readback)));
    assert(!memcmp(expected, readback, sizeof(expected)));
    assert(!page_cache_take_image(inode, revision + 1, 0, expected, PAGE_SIZE, &physical));
    assert(!page_cache_take_image(inode, revision, 0, expected, PAGE_SIZE - 1, &physical));
    expected[0] ^= 1;
    assert(!page_cache_take_image(inode, revision, 0, expected, PAGE_SIZE, &physical));
    expected[0] ^= 1;
    uint64_t before = reads;
    assert(page_cache_take_image(inode, revision, 0, expected, PAGE_SIZE, &physical));
    assert(
        reads == before && page_cache_stats().mapped == 1 &&
        !memcmp(expected, (const void *)(uintptr_t)physical, PAGE_SIZE));
    assert(!page_cache_take_image(inode, revision, 0, expected, PAGE_SIZE, &physical));
    assert(page_free(physical));
    assert(vfs_remove("/data/exec-cache", false) == FS_OK);
    puts("PASS: V7 executable cache transfer verifies source revision, bytes and segment tail without rereading disk.");
}

static void put_v7_field(unsigned char *field, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) { field[i] = (unsigned char)(value >> (i * 8)); }
}

static void v7_large_read(void)
{
    const uint64_t first = 260096, high = UINT64_C(1) << 32;
    struct ourfs_v7_volume volume;
    assert(ourfs_v7_volume_open(&volume, &disk, first) == FS_OK);
    if (volume.features & OURFS_V7_PATH_COW) { return; }
    const char path[] = "/data/sparse-large";
    static struct ourfs_v7_mutation work;
    unsigned id;
    assert(ourfs_v7_replace(&volume, &work, path + 5, 6, 0, "DEEP4G", 6, false) == FS_OK);
    assert(ourfs_v7_file_id(&volume, path + 5, &id) == FS_OK && id > 1 && id <= volume.inode_count);

    /* The legacy checked leaf can already describe a high sparse coordinate. */
    unsigned char *inode = media + (first + (volume.inodes + id - 1) * OURFS_V7_BLOCK_SECTORS) * OURFS_V7_SECTOR;
    uint64_t root = 0;
    for (unsigned i = 0; i < 8; ++i) { root |= (uint64_t)inode[24 + i] << (i * 8); }
    assert(root >= volume.data && root < volume.blocks);
    unsigned char *leaf = media + (first + root * OURFS_V7_BLOCK_SECTORS) * OURFS_V7_SECTOR;
    put_v7_field(inode + 16, high + 6);
    put_v7_field(inode + 144, 0); /* Standalone leaf, no radix parent. */
    put_v7_field(leaf + 16, high / PAGE_SIZE);
    assert(vfs_data_v7_check() == FS_OK);

    const unsigned modes[] = {0, KFILE_DIRECT};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        uint64_t file, offset;
        uint32_t short_offset = 91;
        struct kfile_status status;
        unsigned char bytes[16];
        size_t got = 0;
        assert(kfile_open(1, "/", path, KFILE_READ | modes[i], &file) == FS_OK);
        assert(kfile_stat(1, file, &status) == FS_OK && status.bytes == high + 6 && !status.offset);
        assert(kfile_pread(1, file, bytes, sizeof(bytes), high - 2, &got) == FS_OK && got == 8);
        assert(!memcmp(bytes, "\0\0DEEP4G", 8));
        if (!modes[i]) {
            assert(kfile_cached_read(1, file, bytes, sizeof(bytes), high, true, false, &got) && got == 6);
            assert(!memcmp(bytes, "DEEP4G", got));
        }
        assert(kfile_seek(1, file, 0, KFILE_END, &short_offset) == FS_FILE_TOO_LARGE && short_offset == 91);
        assert(kfile_stat(1, file, &status) == FS_OK && !status.offset);
        assert(kfile_seek64(1, file, -6, KFILE_END, &offset) == FS_OK && offset == high);
        assert(kfile_read(1, file, bytes, sizeof(bytes), &got) == FS_OK && got == 6 && !memcmp(bytes, "DEEP4G", got));
        assert(kfile_seek64(1, file, 0, KFILE_CUR, &offset) == FS_OK && offset == high + 6);
        assert(kfile_read(1, file, bytes, sizeof(bytes), &got) == FS_OK && !got);
        assert(kfile_close(1, file) == FS_OK);
    }
    uint64_t file;
    assert(kfile_open(1, "/", path, KFILE_WRITE, &file) == FS_FILE_TOO_LARGE && !kfile_count());
    puts("PASS: checked v7 reads, seeks, cache hits, and EOF retain offsets across 4 GiB.");
}

static void v7_wide_write(void)
{
    const uint64_t high = UINT64_C(1) << 32;
    struct ourfs_v7_volume volume;
    assert(ourfs_v7_volume_open(&volume, &disk, 260096) == FS_OK);
    if (!(volume.features & OURFS_V7_WIDE_FILES)) { return; }
    const char path[] = "/data/wide-write";
    char bytes[8];
    uint64_t file, offset;
    size_t got;
    assert(kfile_open(1, "/", path, KFILE_READ | KFILE_WRITE | KFILE_CREATE, &file) == FS_OK);
    assert(kfile_pwrite(1, file, "wide", 4, high - 1, &got) == FS_OK && got == 4);
    assert(kfile_seek64(1, file, 1, KFILE_END, &offset) == FS_OK && offset == high + 4);
    assert(kfile_write(1, file, "!", 1, &got) == FS_OK && got == 1);
    assert(kfile_truncate(1, file, high + 4) == FS_OK && kfile_close(1, file) == FS_OK);
    assert(vfs_data_sync() == FS_OK && vfs_data_v7_check() == FS_OK);
    assert(kfile_open(1, "/", path, KFILE_READ, &file) == FS_OK);
    assert(kfile_pread(1, file, bytes, sizeof(bytes), high - 2, &got) == FS_OK && got == 6);
    assert(!memcmp(bytes, "\0wide\0", 6) && kfile_close(1, file) == FS_OK);
    assert(vfs_remove(path, false) == FS_OK && vfs_data_v7_check() == FS_OK);
    puts("PASS: opt-in v7 descriptor writes, seek gaps, and truncate preserve offsets across 4 GiB.");
}

int main(int argc, char **argv)
{
    static _Alignas(
        BLOCK_CACHE_PAGE_BYTES) unsigned char block_arena[BLOCK_CACHE_BACKING_PAGES * BLOCK_CACHE_PAGE_BYTES];
    assert(block_cache_init(block_arena, sizeof(block_arena)));
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long bytes = ftell(f);
    assert(bytes == 134217728);
    rewind(f);
    media_bytes = (size_t)bytes;
    media = malloc(media_bytes);
    assert(media && fread(media, 1, media_bytes, f) == media_bytes);
    fclose(f);
    const unsigned char *super = media + 260096 * 512;
    bool is_v7 = !memcmp(super, "OUROSFV7", 8);
    unsigned bank =
        (unsigned)super[20] | (unsigned)super[21] << 8 | (unsigned)super[22] << 16 | (unsigned)super[23] << 24;
    if (is_v7) {
        data_min_sectors = (unsigned)(media_bytes / 512 - 260096);
    } else if (super[8] == 5) {
        assert(bank == DATA_V5_BANK_SECTORS);
        data_min_sectors = DATA_V5_SECTORS;
    } else {
        assert(bank == DATA_BANK_SECTORS || bank == DATA_V2_BANK_SECTORS || bank == DATA_V4_BANK_SECTORS);
        data_min_sectors = 1 + 2 * bank;
    }
    disk = (struct block_device){
        .name = "memory-copy",
        .sectors = media_bytes / 512,
        .capacity_known = true,
        .read = sector_read,
        .write = sector_write,
        .flush = flush};
    assert(
        heap_init() && ramfs_init("host-test") == FS_OK && vfs_mount_boot(&disk) == FS_OK &&
        vfs_mount_data(&disk) == FS_OK);
    if (is_v7) {
        v7_name_cache();
        v7_staged_output();
        v7_image_cache();
        v7_large_read();
        v7_wide_write();
        free(media);
        return 0;
    }
    mounted_capacity();
    cursors_and_modes();
    leases();
    unlink_pinned();
    lock_order();
    limits_and_rollback();
    rename_leases();
    directory_leases();
    replacement_leases();
    extended_handles();
    descriptor_lifecycle();
    mapping_pin();
    boot_and_data();
    assert(vfs_symlink("/", "/tmp/loop-b", "/tmp/loop-a") == FS_OK);
    assert(vfs_symlink("/", "/tmp/loop-a", "/tmp/loop-b") == FS_OK);
    char canonical[RAMFS_PATH_MAX];
    bool directory;
    assert(vfs_resolve("/", "/tmp/loop-a", canonical, &directory) == FS_LOOP);
    assert(vfs_remove("/tmp/loop-a", false) == FS_OK && vfs_remove("/tmp/loop-b", false) == FS_OK);
    /* The last permitted link resolves; one more must fail with ELOOP. */
    char link[32], target[32];
    for (unsigned i = 0; i <= 40; ++i) {
        snprintf(link, sizeof(link), "/tmp/link%u", i);
        if (i) {
            snprintf(target, sizeof(target), "/tmp/link%u", i - 1);
        } else {
            strcpy(target, "/tmp/base.txt");
        }
        assert(vfs_symlink("/", target, link) == FS_OK);
    }
    assert(vfs_resolve("/", "/tmp/link39", canonical, &directory) == FS_OK && !strcmp(canonical, "/tmp/base.txt"));
    assert(vfs_resolve("/", "/tmp/link40", canonical, &directory) == FS_LOOP);
    for (unsigned i = 0; i <= 40; ++i) {
        snprintf(link, sizeof(link), "/tmp/link%u", i);
        assert(vfs_remove(link, false) == FS_OK);
    }
    scaled_watches();
    locking_and_watch();
    mount_references();
    assert(vfs_remove("/tmp/base.txt", false) == FS_OK && !kfile_count() && heap_check());
    struct heap_stats heap = heap_get_stats();
    assert(
        heap.objects == 3 && heap.pages == 2 && heap.metadata_pages == 1 && heap.capacity_bytes == 544 &&
        live_pages == 3);
    printf(
        "PASS: final handle/lease count zero, RAMFS/heap/page baseline restored; reads=%llu writes=%llu flushes=%llu; only in-memory data-bank sectors changed\n",
        (unsigned long long)reads, (unsigned long long)writes, (unsigned long long)flushes);
    free(media);
    return 0;
}
