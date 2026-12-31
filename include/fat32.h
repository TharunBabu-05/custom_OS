#ifndef OS_FAT32_H
#define OS_FAT32_H
#include "block.h"
#include "ramfs.h"
struct partition_id;
struct fat32_volume {
    struct block_device device;
    uint32_t start, sectors, fat_lba, fat_sectors, data_lba, clusters, root;
    unsigned spc, fats;
    uint32_t next_free, fsinfo, backup;
    bool ready, writable, failed;
    /* Rises on mount and on every directory-entry write, so a cached name
     * lookup is valid while it is unchanged (VFS name cache, task 552). */
    uint64_t generation;
};
enum { FAT32_NAME_MAX = 255 };
struct fat32_entry {
    char name[FAT32_NAME_MAX + 1], alias[13];
    uint32_t cluster, size, slot, parent, lba;
    unsigned offset, long_slots;
    bool directory, readonly;
};
/* Read index of an open file: runs of adjacent clusters, checked once. Files
 * in more pieces than this are read through the chain instead. */
enum { FAT32_PLAN_RUNS = 64 };
struct fat32_read_plan {
    const struct fat32_volume *volume;
    uint32_t bytes, runs;
    struct {
        uint32_t sector, lba; /* first sector within the file, and on the disk */
    } run[FAT32_PLAN_RUNS];
};
/* Read-only opened file. Keep a full index for small, fragmented files and
 * use a run index when a longer chain would exceed the fixed storage. */
struct fat32_file {
    struct fat32_volume *volume;
    struct fat32_entry entry;
    union {
        uint32_t chain[4096];
        struct fat32_read_plan plan;
    };
    unsigned clusters;
    bool ready, use_plan;
};
struct fat32_extent {
    const struct fat32_volume *volume;
    uint32_t first, sectors;
};
struct fat32_stream {
    struct fat32_volume *volume;
    uint32_t cluster, within, remaining;
};
typedef enum fs_result (*fat32_source)(void *, void *, size_t);
enum fs_result fat32_stream_open(struct fat32_volume *, const struct fat32_entry *, struct fat32_stream *);
enum fs_result fat32_stream_read(struct fat32_stream *, void *, size_t);
enum fs_result fat32_contiguous_extent(struct fat32_volume *, const char *, struct fat32_extent *);
enum fs_result fat32_extent_read_window(const struct fat32_extent *, uint32_t offset, unsigned char *, unsigned count);
enum fs_result fat32_extent_read(const struct fat32_extent *, uint32_t sector, unsigned char *);
typedef bool (*fat32_emit)(const struct fat32_entry *entry, void *context);
enum fs_result fat32_mount(struct fat32_volume *volume, const struct block_device *device);
enum fs_result fat32_mount_id(struct fat32_volume *, const struct block_device *, const struct partition_id *);
enum fs_result fat32_mount_boot_slot(struct fat32_volume *, const struct block_device *, unsigned partition);
enum fs_result fat32_mount_exchange(struct fat32_volume *, const struct block_device *);
enum fs_result fat32_lookup(struct fat32_volume *volume, const char *path, struct fat32_entry *entry);
enum fs_result fat32_list(struct fat32_volume *volume, const char *path, fat32_emit emit, void *context);
enum fs_result fat32_read(
    struct fat32_volume *volume, const struct fat32_entry *entry, uint32_t offset, void *buffer, size_t capacity,
    size_t *read_count);
enum fs_result fat32_open(struct fat32_volume *volume, const char *path, struct fat32_file *file);
enum fs_result
fat32_file_read(const struct fat32_file *file, uint32_t offset, void *buffer, size_t capacity, size_t *read_count);
enum fs_result fat32_plan_open(struct fat32_volume *, const char *path, struct fat32_read_plan *);
/* Cache-only callers provide staging storage. On a miss, count is zero
 * and the staging buffer can contain a prefix. */
enum fs_result fat32_plan_read(
    const struct fat32_read_plan *, uint32_t offset, void *buffer, size_t capacity, size_t *count, bool cache_only);
size_t fat32_check_workspace(const struct fat32_volume *);
enum fs_result fat32_check(struct fat32_volume *, void *, size_t, bool repair);
enum fs_result fat32_enable_writes(struct fat32_volume *);
enum fs_result fat32_format(const struct block_device *, uint32_t start, uint32_t total, const char label[11]);
enum fs_result fat32_mkdir(struct fat32_volume *, const char *);
enum fs_result fat32_replace(
    struct fat32_volume *, const char *, uint32_t size, uint32_t offset, const void *, size_t bytes, bool preserve);
enum fs_result fat32_replace_from(struct fat32_volume *, const char *, uint32_t size, fat32_source, void *);
enum fs_result fat32_unlink(struct fat32_volume *, const char *);
#endif
