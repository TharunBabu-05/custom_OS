#ifndef OS_DATA_EXTENTS_H
#define OS_DATA_EXTENTS_H

#include "block.h"
#include "ramfs.h"

enum { DATA_EXTENT_SLOTS = 4, DATA_EXTENT_NODES = 4096, DATA_EXTENT_WRITE_MAX = 1024 * 1024 };
enum data_extent_state { DATA_EXTENT_EMPTY, DATA_EXTENT_INVALID, DATA_EXTENT_VALID };
struct data_extent_slot {
    uint64_t generation;
    enum data_extent_state state;
    bool matches_mounted;
};
struct data_extent_report {
    unsigned superblocks;
    unsigned mounted_slot;
    uint64_t mounted_generation;
    struct data_extent_slot slots[DATA_EXTENT_SLOTS];
};
struct data_extents {
    struct block_device disk;
    uint32_t start, sectors, first_block, bitmap_bytes, slot_blocks;
    unsigned superblocks, slot, nodes, index_pages;
    uint64_t generation;
    const unsigned char *index;
    uint32_t *entries;
    unsigned char digest[32];
    bool writable, failed;
    const char *write_phase;
};

/* Returns FS_UNSUPPORTED for a volume belonging to the legacy backend. */
enum fs_result data_extents_mount(struct data_extents *, const struct block_device *);
enum fs_result data_extents_check(const struct data_extents *, struct data_extent_report *);
enum fs_result data_extents_stat(const struct data_extents *, const char *, bool *, uint64_t *);
enum fs_result data_extents_list(const struct data_extents *, const char *, ramfs_emit, void *);
enum fs_result data_extents_read(const struct data_extents *, const char *, uint64_t, void *, size_t, size_t *);
enum fs_result data_extents_load_verified(const struct data_extents *, const char *, void *, size_t);
enum fs_result data_extents_enable_writes(struct data_extents *);
enum fs_result data_extents_sync(struct data_extents *);
enum fs_result data_extents_write(struct data_extents *, const char *, const void *, size_t, bool touch);
enum fs_result data_extents_patch(struct data_extents *, const char *, uint32_t, uint32_t, const void *, size_t);
enum fs_result data_extents_mkdir(struct data_extents *, const char *);
enum fs_result data_extents_remove(struct data_extents *, const char *, bool);
enum fs_result data_extents_move(struct data_extents *, const char *, const char *, bool);
void data_extents_file_defaults(unsigned mask, uint64_t timestamp);
void data_extents_identity(unsigned uid, unsigned gid);
/* Supplementary groups; data_extents_identity clears them (task 549). */
enum { DATA_GROUPS_MAX = 8 };
void data_extents_identity_groups(const unsigned *groups, unsigned count);
enum fs_result data_extents_metadata(const struct data_extents *, const char *, struct fs_metadata *);
enum fs_result data_extents_chmod(struct data_extents *, const char *, unsigned);
enum fs_result data_extents_chown(struct data_extents *, const char *, unsigned uid, unsigned gid);
enum fs_result data_extents_link(struct data_extents *, const char *, const char *);
enum fs_result data_extents_clone(struct data_extents *, const char *, const char *);
enum fs_result data_extents_symlink(struct data_extents *, const char *, const char *);
enum fs_result data_extents_readlink(const struct data_extents *, const char *, char *, size_t, size_t *);
enum fs_result data_extents_interruption_test(struct data_extents *);

#endif
