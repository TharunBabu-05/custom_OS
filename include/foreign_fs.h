#ifndef OUROS_FOREIGN_FS_H
#define OUROS_FOREIGN_FS_H
#include "ramfs.h"

enum foreign_kind { FOREIGN_EXT4 = 1, FOREIGN_EXFAT };
typedef enum fs_result (*foreign_read)(void *, uint64_t, void *, size_t);
struct foreign_fs {
    foreign_read read;
    void *context;
    uint64_t bytes, units, table, heap, groups;
    uint32_t unit, inodes, inodes_per_group, inode_bytes, root;
    enum foreign_kind kind;
};
struct foreign_node {
    uint64_t bytes, initialized;
    uint32_t first;
    bool directory, contiguous;
    unsigned char extents[60];
};
enum fs_result foreign_mount(struct foreign_fs *, foreign_read, void *, uint64_t);
enum fs_result foreign_lookup(const struct foreign_fs *, const char *, struct foreign_node *);
enum fs_result foreign_list(const struct foreign_fs *, const char *, ramfs_emit, void *);
enum fs_result
foreign_read_file(const struct foreign_fs *, const struct foreign_node *, uint64_t, void *, size_t, size_t *);
#endif
