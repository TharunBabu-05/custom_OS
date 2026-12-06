#ifndef OUROS_OURFS_V7_H
#define OUROS_OURFS_V7_H
#include "block.h"
#include "ramfs.h"

enum { OURFS_V7_SECTOR=512, OURFS_V7_TX_MAX=8, OURFS_V7_LOG_SECTORS=OURFS_V7_TX_MAX+1 };

struct ourfs_v7_journal {
    const struct block_device *device;
    uint64_t start,home_first,home_count;
};
struct ourfs_v7_edit {
    uint64_t lba;
    unsigned char bytes[OURFS_V7_SECTOR];
};
/* The caller serializes a journal and all writes to its home range. The
 * device must provide atomic 512-byte sector writes and durable flushes.
 * A zero header means an empty journal. Log sectors and home never overlap.
 * A failed commit may have published a redo record: check/replay before reuse. */
enum fs_result ourfs_v7_commit(const struct ourfs_v7_journal *,const struct ourfs_v7_edit *,unsigned);
enum fs_result ourfs_v7_check(const struct ourfs_v7_journal *,bool *committed);
enum fs_result ourfs_v7_replay(const struct ourfs_v7_journal *);
#endif
