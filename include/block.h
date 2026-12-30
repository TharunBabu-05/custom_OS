#ifndef OS_BLOCK_H
#define OS_BLOCK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum block_result {
    BLOCK_OK,
    BLOCK_ARGUMENT,
    BLOCK_RANGE,
    BLOCK_TIMEOUT,
    BLOCK_IO,
    BLOCK_UNSUPPORTED,
    BLOCK_NOT_READY,
    BLOCK_STALL
};
enum { BLOCK_BATCH_SECTORS = 3, BLOCK_MAX_BATCH_SECTORS = 8 };
enum block_op { BLOCK_OP_READ, BLOCK_OP_WRITE, BLOCK_OP_FLUSH };
enum { BLOCK_REQ_FUA = 1 };
struct block_io_stats {
    uint64_t read_sectors, write_sectors, flushes, write_batches;
    unsigned dirty_pages;
};
struct block_device {
    const char *name;
    uint64_t sectors; /* Bounds, in 512-byte sectors. May be an address limit. */
    bool capacity_known;
    enum block_result (*read)(void *context, uint64_t lba, unsigned char *sector);
    void *context;
    /* Read-only transports leave these NULL. Writes require known capacity
     * and synchronous flush support; users select a bounded data volume. */
    enum block_result (*write)(void *context, uint64_t lba, const unsigned char *sector);
    enum block_result (*flush)(void *context);
    /* Opt-in for ordinary reads. Commit verification uses uncached reads. */
    bool cached;
    enum block_result (*read_batch)(void *context, uint64_t lba, unsigned char *sectors, unsigned count);
    /* Removable transports validate the mounted session before cache hits. */
    enum block_result (*check_media)(void *context);
    enum block_result (*write_batch)(void *context, uint64_t lba, const unsigned char *sectors, unsigned count);
    enum block_result (*discard)(void *context, uint64_t lba, unsigned sectors);
    struct block_io_stats *io_stats;
    unsigned batch_sectors; /* Zero uses the legacy controller limit. */
    /* Optional queue at the transport boundary. Cache and fault accounting
     * remain in the block layer; callers still own their buffers until return. */
    void *queue_context;
    enum block_result (*queue_io)(void *, enum block_op, uint64_t, void *, unsigned, unsigned);
};
/* Sectors one read_batch call may move on this device. */
unsigned block_batch_limit(const struct block_device *);
enum block_result block_read(const struct block_device *device, uint64_t lba, void *sector);
enum block_result block_read_window(const struct block_device *device, uint64_t lba, void *sector, unsigned contiguous);
/* Read a resident clean sector without transport calls or cache mutation.
 * The owner must keep the cache frozen until all readers have returned. */
bool block_cache_peek(const struct block_device *, uint64_t lba, void *buffer);
enum block_result block_write(const struct block_device *device, uint64_t lba, const void *sector);
enum block_result block_write_fua(const struct block_device *device, uint64_t lba, const void *sector);
enum block_result block_flush(const struct block_device *device);
enum block_result block_discard(const struct block_device *, uint64_t lba, unsigned sectors);
/* A boot-CPU transaction may queue dirty sectors across several pages.
 * Reads see the transport. Flush before readback and discard pending sectors
 * on transaction failure. A full queue may issue writes before the barrier. */
enum block_result block_stage_write(const struct block_device *device, uint64_t lba, const void *sector);
void block_discard_staged(const struct block_device *device);
const char *block_error(enum block_result result);
enum {
    BLOCK_CACHE_PAGE_BYTES = 4096,
    BLOCK_CACHE_PAGES = 8,
    BLOCK_WRITE_CACHE_PAGES = 4,
    BLOCK_CACHE_BACKING_PAGES = BLOCK_CACHE_PAGES + BLOCK_WRITE_CACHE_PAGES
};
/* The boot CPU supplies kernel-owned RAM for the lifetime of the cache. */
bool block_cache_init(void *arena, size_t bytes);
/* Shared page LRU with sector validity. Writes invalidate overlapping data. */
struct block_cache_stats {
    uint64_t hits, misses, evictions, read_ahead_batches, read_ahead_sectors, write_batches, write_sectors;
    uint64_t discard_requests, discard_sectors, discard_errors, syncs;
    unsigned capacity, valid, pages, dirty_pages, dirty_sectors, peak_dirty_pages;
};
uint64_t block_cache_generation(void);
void block_cache_reset(void);
void block_cache_invalidate(const struct block_device *, uint64_t first, uint64_t sectors);
struct block_cache_stats block_cache_stats(void);
bool platform_storage_attach(struct block_device *device, uintptr_t dtb);
/* Foreground only, after any writable mount has been flushed. */
enum block_result platform_storage_quiesce(void);
bool virtio_block_diagnostic(void);
void platform_storage_info(void);
void storage_setup(const char *board, uintptr_t dtb);
void storage_set_rescue(void);
bool storage_mount_boot(void);
bool storage_mount_data(void);
bool storage_boot_device(struct block_device *out);
unsigned storage_boot_partition(void);
unsigned storage_trial_partition(void);
bool storage_trial_ready(void);
bool storage_trial_arm(void);
bool storage_trial_resolve(bool healthy);
bool storage_command(const char *line);
#endif
