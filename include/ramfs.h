#ifndef OS_RAMFS_H
#define OS_RAMFS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { RAMFS_NODES = 64, RAMFS_NAME_MAX = 31, RAMFS_PATH_MAX = 256, RAMFS_FILE_MAX = 4096 };
enum { TMPFS_FILE_MAX = 1024 * 1024 };
enum fs_result {
    FS_OK,
    FS_NOT_FOUND,
    FS_NOT_DIR,
    FS_IS_DIR,
    FS_EXISTS,
    FS_INVALID_PATH,
    FS_NAME_TOO_LONG,
    FS_PATH_TOO_LONG,
    FS_NO_NODES,
    FS_NO_MEMORY,
    FS_FILE_TOO_LARGE,
    FS_NOT_EMPTY,
    FS_BUSY,
    FS_NOT_READY,
    FS_BAD_ARGUMENT,
    FS_READ_ONLY,
    FS_IO,
    FS_CORRUPT,
    FS_UNSUPPORTED,
    FS_BAD_HANDLE,
    FS_ACCESS,
    FS_NO_HANDLES,
    FS_CROSS_DEVICE,
    FS_NO_SPACE,
    FS_AGAIN,
    FS_NOT_TTY,
    FS_LOOP
};
struct ramfs_stats {
    unsigned files, directories, pages, buffers;
    size_t bytes, capacity_bytes;
    bool ready;
};
typedef void (*ramfs_emit)(const char *name, bool directory, size_t bytes, void *context);
enum {
    FS_MODE_STICKY = 01000,
    FS_MODE_FILE = 0100000,
    FS_MODE_DIR = 0040000,
    FS_MODE_LINK = 0120000,
    FS_MODE_CHAR = 0020000,
    FS_MODE_BLOCK = 0060000,
    FS_MODE_TYPE = 0170000
};
struct fs_metadata {
    uint64_t inode, bytes, created, modified;
    uint32_t mode, links, uid, gid;
};
void fs_identity(unsigned uid, unsigned gid);
/* Supplementary groups for permission checks; fs_identity clears them. */
enum { FS_GROUPS_MAX = 8 };
void fs_identity_groups(const unsigned *groups, unsigned count);
bool fs_group_member(unsigned gid);
void fs_get_identity(unsigned *uid, unsigned *gid);
bool fs_mode_allows(const struct fs_metadata *, unsigned owner_bits);
/* A single volatile root filesystem. Node IDs are internal, not open handles. */
enum fs_result ramfs_init(const char *board);
enum fs_result ramfs_enable_tmpfs(void);
enum fs_result ramfs_lookup(int cwd, const char *path, int *node);
void ramfs_name_cache_set(bool enabled);
void ramfs_name_cache_stats(uint64_t *hits, uint64_t *misses);
enum fs_result ramfs_pwd(int node, char *buffer, size_t capacity);
enum fs_result ramfs_node_path(int node, char *buffer, size_t capacity);
enum fs_result ramfs_list(int cwd, const char *path, ramfs_emit emit, void *context);
enum fs_result ramfs_chdir(int cwd, const char *path, int *directory);
enum fs_result ramfs_read(int cwd, const char *path, const char **data, size_t *length);
bool ramfs_slice_patch(
    const char *path, uint32_t size, uint32_t offset, const void *data, size_t length, uint64_t timestamp);
enum fs_result ramfs_patch(const char *path, uint32_t size, uint32_t offset, const void *data, size_t length);
enum fs_result ramfs_mkdir(int cwd, const char *path);
enum fs_result ramfs_mkdir_at(int cwd, const char *path, unsigned mask, uint64_t timestamp);
struct inode;
struct inode *ramfs_pin_read(const char *path);
void ramfs_unpin(struct inode *inode);
bool ramfs_pin_at(const struct inode *inode, const char *path);
enum fs_result ramfs_read_pin(const struct inode *inode, uint32_t offset, void *data, size_t bytes, size_t *count);
enum fs_result ramfs_touch(int cwd, const char *path);
enum fs_result ramfs_write(int cwd, const char *path, const char *data, size_t length);
enum fs_result
ramfs_write_at(int cwd, const char *path, const char *data, size_t length, unsigned mask, uint64_t timestamp);
enum fs_result ramfs_remove(int cwd, const char *path, bool directory);
enum fs_result ramfs_rename_file(int cwd, const char *source, const char *target);
enum fs_result ramfs_publish_file(int cwd, const char *source, const char *target);
enum fs_result ramfs_metadata(const char *, struct fs_metadata *);
enum fs_result ramfs_chmod(const char *, unsigned mode);
enum fs_result ramfs_chown(const char *, unsigned uid, unsigned gid);
enum fs_result ramfs_link(const char *source, const char *target);
enum fs_result ramfs_symlink(const char *target, const char *path);
enum fs_result ramfs_readlink(const char *path, char *buffer, size_t capacity, size_t *count);
void ramfs_set_file_defaults(unsigned mask, uint64_t now);
struct ramfs_stats ramfs_get_stats(void);
const char *ramfs_error(enum fs_result result);
bool filesystem_command(const char *line);
const char *filesystem_cwd(void);
#endif
