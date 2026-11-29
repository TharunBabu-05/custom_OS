#ifndef OS_BLOCK_H
#define OS_BLOCK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum block_result { BLOCK_OK, BLOCK_ARGUMENT, BLOCK_RANGE, BLOCK_TIMEOUT, BLOCK_IO, BLOCK_UNSUPPORTED, BLOCK_NOT_READY, BLOCK_STALL };
enum { BLOCK_BATCH_SECTORS=3 };
struct block_device {
    const char *name;
    uint64_t sectors; /* Bounds, in 512-byte sectors. May be an address limit. */
    bool capacity_known;
    enum block_result (*read)(void *context,uint64_t lba,unsigned char *sector);
    void *context;
    /* Read-only transports leave these NULL. Writes require known capacity
     * and synchronous flush support; users select a bounded data volume. */
    enum block_result (*write)(void *context,uint64_t lba,const unsigned char *sector);
    enum block_result (*flush)(void *context);
    /* Opt-in read cache for read-only mounts such as /boot. Never set it on
     * a writable volume: persist verifies writes by reading them back. */
    bool cached;
    enum block_result (*read_batch)(void *context,uint64_t lba,unsigned char *sectors,unsigned count);
};
enum block_result block_read(const struct block_device *device,uint64_t lba,void *sector);
enum block_result block_read_window(const struct block_device *device,uint64_t lba,void *sector,unsigned contiguous);
enum block_result block_write(const struct block_device *device,uint64_t lba,const void *sector);
enum block_result block_flush(const struct block_device *device);
const char *block_error(enum block_result result);
/* Shared LRU sector cache for devices with cached set. Writes through any
 * device evict matching sectors; reset drops everything (remount). */
struct block_cache_stats { uint64_t hits,misses,evictions,read_ahead_batches,read_ahead_sectors;unsigned capacity,valid; };
void block_cache_reset(void);
struct block_cache_stats block_cache_stats(void);
bool platform_storage_attach(struct block_device *device,uintptr_t dtb);
/* Foreground only, after any writable mount has been flushed. */
enum block_result platform_storage_quiesce(void);
void platform_storage_info(void);
void storage_setup(const char *board,uintptr_t dtb);
bool storage_mount_boot(void);
bool storage_mount_data(void);
bool storage_command(const char *line);
#endif
