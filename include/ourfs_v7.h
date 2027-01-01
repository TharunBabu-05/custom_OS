#ifndef OUROS_OURFS_V7_H
#define OUROS_OURFS_V7_H
#include "block.h"
#include "ramfs.h"

enum { OURFS_V7_SECTOR = 512, OURFS_V7_TX_MAX = 56, OURFS_V7_LOG_SECTORS = 9 };

enum ourfs_v7_transition { OURFS_V7_BEFORE_PUBLICATION, OURFS_V7_AFTER_PUBLICATION, OURFS_V7_REPLAY_HOME_SECTOR };
struct ourfs_v7_journal {
    const struct block_device *device;
    uint64_t start, home_first, home_count;
    unsigned log_sectors; /* Zero selects the legacy nine-sector reservation. */
    /* Optional fault injector. Returning true simulates a stopped device. */
    bool (*interrupt)(void *, enum ourfs_v7_transition, unsigned);
    void *interrupt_context;
};
struct ourfs_v7_edit {
    uint64_t lba;
    unsigned char bytes[OURFS_V7_SECTOR];
};
/* The caller serializes a journal and all writes to its home range. The
 * device must provide atomic 512-byte sector writes and durable flushes.
 * A zero header means an empty journal. Log sectors and home never overlap.
 * A failed commit may have published a redo record: check/replay before reuse. */
enum fs_result ourfs_v7_commit(const struct ourfs_v7_journal *, const struct ourfs_v7_edit *, unsigned);
enum fs_result ourfs_v7_check(const struct ourfs_v7_journal *, bool *committed);
enum fs_result ourfs_v7_replay(const struct ourfs_v7_journal *);
/* Prototype volume layout. A superblock defines 4 KiB allocation units,
 * contiguous inode and bitmap areas, and the beginning of metadata/data space. */
enum {
    OURFS_V7_BLOCK_SECTORS = 8,
    OURFS_V7_INODES = 4096,
    OURFS_V7_CHECKED = 1,
    OURFS_V7_OWNERS = 2,
    OURFS_V7_PATH_COW = 4,
    OURFS_V7_LARGE_INDEX = 8,
    OURFS_V7_COMPRESSED = 16,
    OURFS_V7_WIDE_FILES = 32,
    OURFS_V7_LEAF_ROWS = 8,
    OURFS_V7_INDEX_ROWS = 9,
    OURFS_V7_TREE_MAX_LEVEL = 4,
    OURFS_V7_WIDE_TREE_MAX_LEVEL = 6,
    OURFS_V7_INODE_EXT_SLOTS = 8,
    OURFS_V7_WRITE_MAX = 128 * 1024 * 1024,
    OURFS_V7_MUTATION_EDITS = 20
};
#define OURFS_V7_WIDE_WRITE_MAX (UINT64_C(8) * 1024 * 1024 * 1024)
struct ourfs_v7_volume {
    const struct block_device *device;
    uint64_t first, blocks, inodes, bitmap, data;
    unsigned inode_count, bitmap_blocks;
    unsigned features;
    unsigned uid, gid, umask; /* Request credentials. Newly opened volumes use UID 0. */
    struct ourfs_v7_journal journal;
};
struct ourfs_v7_repair_report {
    unsigned journal_replayed;
    unsigned journal_cleared;
    unsigned staging_reclaimed;
    unsigned inodes_cleared;
    unsigned inode_blocks_reclaimed;
    unsigned extent_errors_cleared;
    unsigned bitmap_fixed;
};
enum fs_result ourfs_v7_volume_open(struct ourfs_v7_volume *, const struct block_device *, uint64_t first);
enum fs_result
ourfs_v7_format(const struct block_device *, uint64_t first, uint64_t sectors, unsigned inode_count, unsigned features);
struct ourfs_v7_mutation;
struct ourfs_v7_quota {
    uint64_t nodes, blocks, max_nodes, max_blocks;
};
enum fs_result
ourfs_v7_quota(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, struct ourfs_v7_quota *, bool);
enum fs_result ourfs_v7_file_id(const struct ourfs_v7_volume *, const char *, unsigned *);
enum fs_result ourfs_v7_read_inode(const struct ourfs_v7_volume *, unsigned, uint64_t, void *, size_t, size_t *);
/* Read one aligned logical block and distinguish a hole from allocated zeros. */
enum fs_result ourfs_v7_read_block(const struct ourfs_v7_volume *, unsigned, uint64_t, void *, size_t *, bool *);
enum fs_result ourfs_v7_patch_inode(
    const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, unsigned, uint64_t, uint64_t, const void *, size_t);
enum fs_result
ourfs_v7_unlink_open(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, bool, bool);
/* Anonymous staging inode. The caller serializes destination changes through
 * publication, then reaps the returned inode (which may hold old extents). */
enum fs_result ourfs_v7_stage_file(
    const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, bool append, unsigned *, uint64_t *);
enum fs_result
ourfs_v7_publish_file(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, unsigned, bool replace);
enum fs_result ourfs_v7_rename_open(
    const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, const char *, bool, bool);
enum fs_result ourfs_v7_reap(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, unsigned);
enum fs_result ourfs_v7_reap_all(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *);
unsigned ourfs_v7_total_inodes(const struct ourfs_v7_volume *);
uint64_t ourfs_v7_write_limit(const struct ourfs_v7_volume *);
size_t ourfs_v7_workspace(const struct ourfs_v7_volume *);
enum fs_result ourfs_v7_validate(const struct ourfs_v7_volume *, void *workspace, size_t);
struct ourfs_v7_scrub {
    unsigned inode;
    uint64_t offset, extent, failed_block;
    char name[64];
    bool done;
};
enum fs_result ourfs_v7_scrub_step(const struct ourfs_v7_volume *, struct ourfs_v7_scrub *, void *block);
struct ourfs_v7_space {
    uint64_t total, reserved, allocated, free;
};
struct ourfs_v7_inode_info {
    uint64_t parent, pending, stage;
    bool present, snapshot, detached;
    char name[64];
};
typedef void (*ourfs_v7_block_emit)(unsigned inode, uint64_t physical, uint64_t logical, bool data, void *);
enum fs_result ourfs_v7_inspect(const struct ourfs_v7_volume *, unsigned, ourfs_v7_block_emit, void *, unsigned *);
enum fs_result ourfs_v7_inode_info(const struct ourfs_v7_volume *, unsigned, struct ourfs_v7_inode_info *);
enum fs_result ourfs_v7_space_info(const struct ourfs_v7_volume *, struct ourfs_v7_space *);
/* Caller validates the volume and serializes writers throughout this pass. */
enum fs_result ourfs_v7_trim(const struct ourfs_v7_volume *, uint64_t *cursor, unsigned budget, uint64_t *discarded);
enum fs_result
ourfs_v7_repair(const struct ourfs_v7_volume *, void *workspace, size_t, struct ourfs_v7_repair_report *);
enum fs_result ourfs_v7_stat(const struct ourfs_v7_volume *, const char *, bool *directory, uint64_t *bytes);
enum fs_result ourfs_v7_metadata(const struct ourfs_v7_volume *, const char *, struct fs_metadata *);
enum fs_result ourfs_v7_list(const struct ourfs_v7_volume *, const char *, ramfs_emit, void *);
enum fs_result ourfs_v7_next(const struct ourfs_v7_volume *, const char *, unsigned *, ramfs_emit, void *);
enum fs_result ourfs_v7_dir_page(
    const struct ourfs_v7_volume *, const char *, unsigned *, unsigned limit, bool *done, ramfs_emit, void *);
enum fs_result ourfs_v7_read(const struct ourfs_v7_volume *, const char *, uint64_t offset, void *, size_t, size_t *);
struct ourfs_v7_mutation {
    struct ourfs_v7_edit edits[OURFS_V7_MUTATION_EDITS];
    unsigned count;
    uint64_t allocation_next;
    bool released, quotas_enabled;
    unsigned peer_owner, peer_count;
    struct {
        uint64_t root, blocks;
    } peers[32];
    unsigned char block[OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR];
};
enum fs_result ourfs_v7_replace(
    const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, uint64_t size, uint64_t offset,
    const void *, size_t, bool preserve);
enum fs_result ourfs_v7_mkdir(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *);
enum fs_result ourfs_v7_chmod(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, unsigned);
enum fs_result
ourfs_v7_chown(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, unsigned, unsigned);
/* A directory's policy is inherited by subsequently created children.
 * Existing extents retain their encoded form until rewritten. */
enum fs_result
ourfs_v7_compression(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, bool *enabled, bool set);
enum fs_result
ourfs_v7_unlink(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, bool directory);
enum fs_result
ourfs_v7_rename(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, const char *, bool replace);
enum fs_result ourfs_v7_reflink(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, const char *);
enum fs_result
ourfs_v7_snapshot(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *, const char *);
enum fs_result ourfs_v7_snapshot_remove(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *);
enum fs_result ourfs_v7_snapshot_detach(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, const char *);
enum fs_result ourfs_v7_reclaim(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *, unsigned, unsigned *);
enum fs_result ourfs_v7_resume(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *);
#endif
