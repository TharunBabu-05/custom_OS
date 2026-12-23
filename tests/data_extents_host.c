#include "data_extents.h"
#include "heap.h"
#include "memory.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "block_fault_model.h"

enum { SECTOR = 512, BLOCK = 4096, MEDIA_BYTES = 12 * 1024 * 1024, START = 2048, SECTORS = 4194304 };
enum fault { DROP, TEAR, COMPLETED };
static unsigned char original[MEDIA_BYTES], stable[MEDIA_BYTES], cache[MEDIA_BYTES], mbr[SECTOR];
static bool dirty[MEDIA_BYTES / SECTOR];
static _Alignas(BLOCK) unsigned char arena[12 * 1024 * 1024];
static bool allocated[sizeof(arena) / BLOCK];
static unsigned heap_objects;
static unsigned events, writes, flushes, fail_at, fail_read_after;
static enum fault fault_mode;
static uint64_t first_write, last_write, observe_payload;
static unsigned payload_writes;

bool page_alloc_run(unsigned count, uint64_t *out)
{
    unsigned available = 0;
    for (unsigned i = 0; i < sizeof(allocated) / sizeof(*allocated); ++i) {
        available = allocated[i] ? 0 : available + 1;
        if (available != count) { continue; }
        unsigned first = i + 1 - count;
        for (unsigned j = first; j <= i; ++j) { allocated[j] = true; }
        *out = (uintptr_t)(arena + first * BLOCK);
        return true;
    }
    return false;
}
bool page_free_run(uint64_t address, unsigned count)
{
    uintptr_t offset = (uintptr_t)address - (uintptr_t)arena;
    assert(!(offset % BLOCK) && offset < sizeof(arena) && count <= (sizeof(arena) - offset) / BLOCK);
    unsigned first = (unsigned)(offset / BLOCK);
    for (unsigned i = first; i < first + count; ++i) {
        assert(allocated[i]);
        allocated[i] = false;
    }
    return true;
}
void *kcalloc(size_t nodes, size_t size)
{
    void *p = calloc(nodes, size);
    if (p) { ++heap_objects; }
    return p;
}
bool kfree(void *p)
{
    if (p) {
        assert(heap_objects);
        --heap_objects;
        free(p);
    }
    return true;
}
static void release(struct data_extents *v)
{
    if (v->index_pages) { assert(page_free_run((uintptr_t)v->index, v->index_pages)); }
    assert(kfree(v->entries));
    *v = (struct data_extents){0};
    for (unsigned i = 0; i < sizeof(allocated) / sizeof(*allocated); ++i) { assert(!allocated[i]); }
    assert(!heap_objects);
}
static unsigned offset(uint64_t lba)
{
    assert(lba >= START && lba < START + MEDIA_BYTES / SECTOR);
    return (unsigned)(lba - START) * SECTOR;
}
static enum block_result read_disk(void *ctx, uint64_t lba, unsigned char *bytes)
{
    (void)ctx;
    if (fail_read_after && flushes >= fail_read_after) { return BLOCK_IO; }
    memcpy(bytes, lba ? cache + offset(lba) : mbr, SECTOR);
    return BLOCK_OK;
}
static enum block_result write_disk(void *ctx, uint64_t lba, const unsigned char *bytes)
{
    (void)ctx;
    unsigned at = offset(lba);
    /* Neither superblock belongs to a transaction. */
    assert(at >= 2 * BLOCK);
    if (!writes++) { first_write = lba; }
    if (observe_payload && lba >= observe_payload) { ++payload_writes; }
    last_write = lba;
    if (++events == fail_at) {
        unsigned n = fault_mode == DROP ? 0 : fault_mode == TEAR ? 43 : SECTOR;
        memcpy(stable + at, bytes, n);
        memcpy(cache + at, bytes, n);
        return BLOCK_IO;
    }
    memcpy(cache + at, bytes, SECTOR);
    dirty[at / SECTOR] = true;
    return BLOCK_OK;
}
static enum block_result flush_disk(void *ctx)
{
    (void)ctx;
    ++flushes;
    bool fail = ++events == fail_at;
    if (!fail || fault_mode == COMPLETED) {
        for (unsigned i = 0; i < sizeof(dirty) / sizeof(*dirty); ++i) {
            if (dirty[i]) {
                memcpy(stable + i * SECTOR, cache + i * SECTOR, SECTOR);
                dirty[i] = false;
            }
        }
    }
    return fail ? BLOCK_IO : BLOCK_OK;
}
static enum block_result write_batch(void *ctx, uint64_t lba, const unsigned char *bytes, unsigned count)
{
    assert(count > 0 && count <= BLOCK_BATCH_SECTORS);
    for (unsigned i = 0; i < count; ++i) {
        enum block_result r = write_disk(ctx, lba + i, bytes + i * SECTOR);
        if (r != BLOCK_OK) { return r; }
    }
    return BLOCK_OK;
}
static struct block_device disk = {
    .sectors = START + SECTORS, .capacity_known = true, .read = read_disk, .write = write_disk, .flush = flush_disk};
static void counters(void)
{
    events = writes = flushes = fail_at = fail_read_after = 0;
    first_write = last_write = 0;
}
static void restart(void)
{
    memcpy(cache, stable, sizeof(cache));
    memset(dirty, 0, sizeof(dirty));
    counters();
}
static void reset(void)
{
    memcpy(stable, original, sizeof(stable));
    restart();
}
static void put32(unsigned char *p, uint32_t word)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(word >> (8 * i)); }
}
static uint32_t u32(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void open_device(struct data_extents *v, bool write)
{
    assert(data_extents_mount(v, &disk) == FS_OK);
    assert(!v->writable && !v->failed && !writes && !flushes);
    if (write) { assert(data_extents_enable_writes(v) == FS_OK); }
    counters();
}
static void equals(struct data_extents *v, const char *path, const void *expected, size_t bytes)
{
    static unsigned char actual[DATA_EXTENT_WRITE_MAX];
    size_t n;
    assert(bytes <= sizeof(actual));
    assert(data_extents_read(v, path, 0, actual, sizeof(actual), &n) == FS_OK && n == bytes);
    assert(!memcmp(actual, expected, n));
}
static void missing(struct data_extents *v, const char *path)
{
    bool dir;
    uint64_t n;
    assert(data_extents_stat(v, path, &dir, &n) == FS_NOT_FOUND);
}
static const char old[] = "before-cut", updated[] = "replacement";

static void fault_tests(void)
{
    struct data_extents v = {0};
    reset();
    open_device(&v, true);
    assert(data_extents_write(&v, "/cut32.txt", updated, sizeof(updated) - 1, false) == FS_OK);
    unsigned steps = events, target_lba = START + (2 + u32(original + 24)) * 8;
    assert(flushes == 4 && first_write == target_lba && last_write == target_lba + 7);
    assert(v.generation == 2);
    equals(&v, "/cut32.txt", updated, sizeof(updated) - 1);
    release(&v);

    for (unsigned fault = DROP; fault <= COMPLETED; ++fault) {
        fault_mode = (enum fault)fault;
        for (unsigned cut = 1; cut <= steps; ++cut) {
            reset();
            open_device(&v, true);
            fail_at = cut;
            assert(data_extents_write(&v, "/cut32.txt", updated, sizeof(updated) - 1, false) == FS_IO);
            assert(v.failed && v.generation == 1 && data_extents_sync(&v) == FS_IO);
            unsigned finished = events;
            assert(data_extents_write(&v, "/new", "x", 1, false) == FS_IO && events == finished);
            equals(&v, "/cut32.txt", old, sizeof(old) - 1);
            release(&v);
            restart();
            open_device(&v, false);
            assert(v.generation == 1 || v.generation == 2);
            if (v.generation == 1) {
                equals(&v, "/cut32.txt", old, sizeof(old) - 1);
            } else {
                equals(&v, "/cut32.txt", updated, sizeof(updated) - 1);
            }
            equals(&v, "/keep", "unchanged", 9);
            missing(&v, "/new");
            release(&v);
        }
    }
    printf("PASS: %u v6 sector/flush interruption outcomes preserved the old or complete new checkpoint.\n", 3 * steps);

    reset();
    open_device(&v, true);
    fail_read_after = 4;
    assert(data_extents_write(&v, "/cut32.txt", updated, sizeof(updated) - 1, false) == FS_IO);
    assert(v.failed && v.generation == 1);
    release(&v);
    restart();
    open_device(&v, false);
    assert(v.generation == 2);
    equals(&v, "/cut32.txt", updated, sizeof(updated) - 1);
    release(&v);

    reset();
    open_device(&v, true);
    assert(data_extents_interruption_test(&v) == FS_OK && v.generation == 1 && v.failed);
    assert(flushes == 3 && last_write > target_lba + 7);
    release(&v);
    restart();
    open_device(&v, true);
    assert(v.generation == 1);
    equals(&v, "/cut32.txt", old, sizeof(old) - 1);
    assert(data_extents_write(&v, "/after-cut", "recovered", 9, false) == FS_OK);
    equals(&v, "/after-cut", "recovered", 9);
    release(&v);

    reset();
    open_device(&v, true);
    /* The generated fixture places cut32.txt in its first payload block. */
    cache[u32(original + 32) * BLOCK] ^= 1;
    assert(data_extents_patch(&v, "/cut32.txt", 10, 1, "y", 1) == FS_CORRUPT);
    assert(v.failed && v.generation == 1 && !writes && !flushes);
    release(&v);
    puts(
        "PASS: final readback failure, deliberate prepublication interruption, retry after remount, and rejection of a damaged patch source.");
}

static void mutation_tests(void)
{
    enum { LENGTH = 65539, PATCH_AT = 4094 };
    static unsigned char content[LENGTH + 256];
    static const char overlay[] = "crosses-block-boundary";
    struct data_extents v = {0};
    reset();
    open_device(&v, false);
    assert(data_extents_write(&v, "/file", NULL, 0, true) == FS_READ_ONLY && !writes && !flushes);
    assert(data_extents_enable_writes(&v) == FS_OK && flushes == 1);
    assert(data_extents_mkdir(&v, "/work") == FS_OK && v.generation == 2);
    assert(data_extents_mkdir(&v, "/work") == FS_EXISTS);
    assert(data_extents_write(&v, "/missing/file", NULL, 0, true) == FS_NOT_FOUND);
    assert(data_extents_write(&v, "/work/.", NULL, 0, true) == FS_INVALID_PATH);
    for (unsigned i = 0; i < LENGTH; ++i) { content[i] = (unsigned char)(i * 17 + 3); }
    assert(data_extents_write(&v, "/work/file", content, LENGTH, false) == FS_OK && v.generation == 3);
    assert(data_extents_write(&v, "/work/file", NULL, 0, true) == FS_OK && v.generation == 3);
    assert(data_extents_remove(&v, "/work", true) == FS_NOT_EMPTY);
    assert(data_extents_patch(&v, "/work/file", sizeof(content), PATCH_AT, overlay, sizeof(overlay) - 1) == FS_OK);
    memcpy(content + PATCH_AT, overlay, sizeof(overlay) - 1);
    equals(&v, "/work/file", content, sizeof(content));
    assert(data_extents_patch(&v, "/work/file", LENGTH, 0, NULL, 0) == FS_OK);
    equals(&v, "/work/file", content, LENGTH);
    assert(data_extents_write(&v, "/work/target", "prior", 5, false) == FS_OK);
    assert(data_extents_move(&v, "/work/file", "/work/target", false) == FS_EXISTS);
    assert(data_extents_move(&v, "/work/file", "/work/target", true) == FS_OK);
    assert(data_extents_move(&v, "/work/target", "/work/renamed", false) == FS_OK);
    assert(data_extents_move(&v, "/work/renamed", "/work/renamed", false) == FS_OK && v.generation == 8);
    missing(&v, "/work/file");
    missing(&v, "/work/target");
    equals(&v, "/work/renamed", content, LENGTH);
    assert(data_extents_sync(&v) == FS_OK);
    release(&v);
    restart();
    open_device(&v, true);
    struct data_extent_report report;
    assert(v.generation == 8 && data_extents_check(&v, &report) == FS_OK);
    for (unsigned i = 0; i < DATA_EXTENT_SLOTS; ++i) { assert(report.slots[i].state == DATA_EXTENT_VALID); }
    assert(report.slots[3].matches_mounted && report.mounted_generation == 8);
    equals(&v, "/work/renamed", content, LENGTH);
    assert(data_extents_remove(&v, "/work/renamed", false) == FS_OK);
    assert(data_extents_remove(&v, "/work", true) == FS_OK);
    missing(&v, "/work");
    equals(&v, "/keep", "unchanged", 9);
    release(&v);
    restart();
    open_device(&v, false);
    assert(v.generation == 10);
    missing(&v, "/work");
    release(&v);
    puts(
        "PASS: v6 nested mutations, multi-block replacement, positioned patch, zero-filled growth, atomic rename, deletion, sync and ring wrap.");
}

static void clone_tests(void)
{
    struct data_extents v = {0};
    reset();
    open_device(&v, true);
    assert(data_extents_write(&v, "/clone-source", "original", 8, false) == FS_OK);
    observe_payload = START + (uint64_t)v.first_block * (BLOCK / SECTOR);
    payload_writes = 0;
    assert(data_extents_clone(&v, "/clone-source", "/clone-copy") == FS_OK);
    assert(data_extents_clone(&v, "/clone-source", "/clone-copy") == FS_EXISTS);
    assert(!payload_writes);
    observe_payload = 0;
    struct fs_metadata source, copy;
    assert(data_extents_metadata(&v, "/clone-source", &source) == FS_OK);
    assert(data_extents_metadata(&v, "/clone-copy", &copy) == FS_OK && source.inode != copy.inode && copy.links == 1);
    release(&v);
    restart();
    open_device(&v, true);
    equals(&v, "/clone-copy", "original", 8);
    assert(data_extents_patch(&v, "/clone-copy", 8, 4, "CLON", 4) == FS_OK);
    equals(&v, "/clone-source", "original", 8);
    assert(data_extents_remove(&v, "/clone-source", false) == FS_OK);
    release(&v);
    restart();
    open_device(&v, false);
    equals(&v, "/clone-copy", "origCLON", 8);
    release(&v);
    puts("PASS: reflink shares allocation, preserves independent identity, copies on write and survives remount.");
}
static void ownership_tests(void)
{
    struct data_extents v = {0};
    reset();
    open_device(&v, true);
    data_extents_identity(70001, 80001);
    data_extents_file_defaults(0027, 11);
    assert(data_extents_mkdir(&v, "/owned") == FS_OK);
    assert(data_extents_write(&v, "/owned/item", "abc", 3, false) == FS_OK);
    assert(data_extents_chmod(&v, "/owned/item", 0640) == FS_OK);
    data_extents_identity(70002, 80001);
    assert(data_extents_chmod(&v, "/owned/item", 0777) == FS_ACCESS);
    assert(data_extents_remove(&v, "/owned/item", false) == FS_ACCESS);
    assert(data_extents_move(&v, "/owned/item", "/moved", false) == FS_ACCESS);
    assert(data_extents_move(&v, "/keep", "/owned/keep", false) == FS_ACCESS);
    data_extents_identity(70001, 80001);
    assert(data_extents_move(&v, "/owned/item", "/owned/moved", false) == FS_OK);
    release(&v);
    restart();
    open_device(&v, true);
    struct fs_metadata info;
    assert(data_extents_metadata(&v, "/owned/moved", &info) == FS_OK);
    assert(info.uid == 70001 && info.gid == 80001 && (info.mode & 0777) == 0640);
    data_extents_identity(0, 0);
    data_extents_file_defaults(0, 0);
    release(&v);
    puts("PASS: v6 ownership and mode survive rename and remount, with both parent permissions enforced.");
}
static void torture(void)
{
    static struct fault_media media = {.random = 0xb32fa4a7};
    static unsigned char replacement[7701];
    for (unsigned i = 0; i < sizeof(replacement); ++i) { replacement[i] = (unsigned char)(i * 71 + 31); }
    reset();
    struct block_device model = fault_device(&media, disk);
    unsigned events = 0, old_count = 0, new_count = 0;
    for (unsigned trial = 0; trial <= FAULT_TRIALS; ++trial) {
        struct data_extents v = {0};
        fault_trial(&media, trial);
        assert(data_extents_mount(&v, &model) == FS_OK);
        assert(data_extents_enable_writes(&v) == FS_OK);
        media.events = 0;
        if (trial) { media.cut = 1 + fault_next(&media) % events; }
        enum fs_result result = data_extents_write(&v, "/cut32.txt", replacement, sizeof(replacement), false);
        if (!trial) {
            assert(result == FS_OK);
            events = media.events;
        } else {
            assert(result == FS_IO && media.stopped);
        }
        for (unsigned i = 0; i < media.used; ++i) {
            assert(media.sector[i].lba >= START + 2 * BLOCK / SECTOR && media.sector[i].lba < START + SECTORS);
        }
        release(&v);
        assert(data_extents_mount(&v, &model) == FS_OK);
        if (v.generation == 1) {
            equals(&v, "/cut32.txt", old, sizeof(old) - 1);
            ++old_count;
        } else {
            assert(v.generation == 2);
            equals(&v, "/cut32.txt", replacement, sizeof(replacement));
            ++new_count;
        }
        equals(&v, "/keep", "unchanged", 9);
        release(&v);
    }
    assert(old_count && new_count && old_count + new_count == FAULT_TRIALS + 1);
    printf(
        "PASS: %u randomized v6 cuts preserved a complete checkpoint (old=%u new=%u).\n", FAULT_TRIALS, old_count,
        new_count - 1);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f && fread(original, 1, sizeof(original), f) == sizeof(original));
    assert(!fclose(f));
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    mbr[450] = 0xda;
    put32(mbr + 454, START);
    put32(mbr + 458, SECTORS);
    mutation_tests();
    clone_tests();
    ownership_tests();
    fault_tests();
    torture();
    static _Alignas(BLOCK_CACHE_PAGE_BYTES) unsigned char backing[BLOCK_CACHE_BACKING_PAGES * BLOCK_CACHE_PAGE_BYTES];
    assert(block_cache_init(backing, sizeof(backing)));
    disk.write_batch = write_batch;
    fault_tests();
    struct block_cache_stats stats = block_cache_stats();
    assert(
        stats.peak_dirty_pages == BLOCK_WRITE_CACHE_PAGES && !stats.dirty_pages && !stats.dirty_sectors &&
        stats.write_sectors > stats.write_batches);
    puts("PASS: v6 recovery also holds with multi-page write staging and batched transport.");
    puts("PASS: v6 mount and mutation allocations returned to baseline.");
    return 0;
}
