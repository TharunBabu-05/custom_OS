#ifndef OS_VFS_H
#define OS_VFS_H
#include <stdbool.h>
#include <stdint.h>
void vfs_identity(unsigned uid, unsigned gid);
/* Supplementary groups for the identity just set (task 549). */
void vfs_identity_groups(const unsigned *groups, unsigned count);
/* VFS name cache for FAT32 lookups (task 552); off flushes it. */
void vfs_name_cache_set(bool enabled);
/* The block device under the mounted /boot volume, or NULL (task 554). */
struct block_device;
const struct block_device *vfs_boot_block_device(void);
void vfs_name_cache_stats(bool *enabled, uint64_t *hits, uint64_t *misses);
#include "fat32.h"
#include "persist.h"
#include "data_extents.h"
struct ourfs_v7_quota;
enum { VFS_FILE_MAX = DATA_V5_FILE_BYTES, VFS_BOOT_FILE_MAX = 16 * 1024 * 1024 };
enum {
    VFS_RAM = 1,
    VFS_FAT = 2,
    VFS_SNAPSHOT = 3,
    VFS_PROC = 4,
    VFS_DEV = 5,
    VFS_9P = 6,
    VFS_ISO = 7,
    VFS_FUSE = 8,
    VFS_OVERLAY = 9,
    VFS_FOREIGN = 10,
    VFS_READONLY = 1,
    VFS_VOLATILE = 2,
    VFS_MODE_BITS = 4
};
enum {
    VFS_REGULAR,
    VFS_DIRECTORY,
    VFS_SNAPSHOT_FILE,
    VFS_STREAM_DEVICE,
    VFS_SEEK_DEVICE,
    VFS_REMOTE_FILE,
    VFS_SYMLINK
};
bool vfs_slice_ramfs(const char *path, bool writing);
struct vfs_virtual_node {
    unsigned kind;
    uint64_t bytes;
    bool readonly, block;
};
struct vfs_virtual_ops {
    enum fs_result (*lookup)(const char *, struct vfs_virtual_node *);
    enum fs_result (*list)(const char *, ramfs_emit, void *);
    enum fs_result (*open)(const char *, uint64_t owner, unsigned access);
    enum fs_result (*snapshot)(const char *, void **, uint32_t *);
    enum fs_result (*read)(const char *, uint64_t owner, uint64_t offset, void *, size_t, size_t *);
    enum fs_result (*write)(const char *, uint64_t owner, uint64_t offset, const void *, size_t, size_t *);
    enum fs_result (*ioctl)(const char *, uint64_t owner, unsigned, void *, size_t);
    unsigned (*ready)(const char *, uint64_t owner, unsigned access);
    enum fs_result (*readlink)(const char *, char *, size_t, size_t *);
};
struct fs_watch;
struct uos_fs_event;
enum fs_result vfs_watch_open(const char *cwd, const char *path, unsigned mask, struct fs_watch **);
enum fs_result
vfs_watch_open_in(const char *root, const char *cwd, const char *path, unsigned mask, struct fs_watch **);
void vfs_watch_close(struct fs_watch *);
bool vfs_watch_disconnected(const struct fs_watch *);
bool vfs_watch_ready(const struct fs_watch *);
bool vfs_watch_read(struct fs_watch *, struct uos_fs_event *);
enum fs_result vfs_overlay_mount(void);
bool vfs_overlay_mounted(void);
enum fs_result vfs_overlay_mount_named(const char *name);
void vfs_register_virtual(const struct vfs_virtual_ops *);
enum fs_result vfs_mount_host_share(const struct vfs_virtual_ops *);
enum fs_result vfs_mount_aux(unsigned type, const struct vfs_virtual_ops *);
enum fs_result vfs_unmount_aux(unsigned type);
enum fs_result vfs_mount_aux_at(const char *canonical, unsigned type, const struct vfs_virtual_ops *);
enum fs_result vfs_unmount_aux_at(const char *canonical);
bool vfs_mounted_aux(unsigned type);
const struct vfs_virtual_ops *vfs_virtual(const char *);
struct vfs_mount_ref;
struct vfs_mount_ref *vfs_mount_hold(const char *canonical);
void vfs_mount_drop(struct vfs_mount_ref *);
typedef void (*vfs_mount_visitor)(void *context, const char *path, unsigned type, unsigned refs);
void vfs_visit_mounts(vfs_mount_visitor visit, void *context);
struct block_io_stats vfs_mount_io(const char *path);
struct vfs_volume_info {
    uint64_t max_write_bytes;
    uint32_t type, version, nodes, used;
    uint64_t flags;
};
enum fs_result vfs_volume_info(const char *canonical, struct vfs_volume_info *);
/* The writable file bound comes from the mounted format. */
size_t vfs_write_limit(const char *canonical);
/* Mount routes: volatile RAM root, read-only /boot FAT and snapshot /data. */
enum fs_result vfs_mount_boot(const struct block_device *device);
enum fs_result vfs_mount_boot_slot(const struct block_device *, unsigned partition);
enum fs_result vfs_mount_boot_id(const struct block_device *, const struct partition_id *);
bool vfs_boot_mounted(void);
enum fs_result vfs_exchange_check(bool repair);
enum fs_result vfs_exchange_enable_writes(void);
enum fs_result vfs_exchange_mount(void);
/* Classify a previously resolved regular-file path without disk I/O. */
bool vfs_on_boot(const char *canonical);
enum fs_result vfs_boot_extent(const char *canonical, struct fat32_extent *);
bool vfs_on_extents(const char *canonical);
bool vfs_on_v7(const char *canonical);
void vfs_v7_drop_inode(unsigned);
unsigned vfs_v7_file_id(const char *path);
enum fs_result vfs_v7_read_inode(unsigned, uint64_t, void *, size_t, size_t *);
enum fs_result vfs_v7_stage_output(const char *path, bool append, unsigned *id, uint64_t *size);
enum fs_result vfs_v7_publish_output(const char *path, unsigned id, bool replace);
enum fs_result vfs_v7_copy_from(uint64_t owner, uint64_t handle, const char *absolute, uint32_t size);
enum fs_result vfs_v7_patch_inode(unsigned, const char *, uint64_t, uint64_t, const void *, size_t);
uint64_t vfs_v7_revision(void);
enum fs_result vfs_boot_open(const char *absolute, struct fat32_file *file);
enum fs_result vfs_boot_plan(const char *absolute, struct fat32_read_plan *);
void vfs_boot_info(void);
enum fs_result vfs_resolve(const char *cwd, const char *path, char *absolute, bool *directory);
enum fs_result
vfs_resolve_in(const char *root, const char *cwd, const char *path, char *absolute, bool *directory, bool follow);
enum fs_result vfs_prepare_in(const char *root, const char *cwd, const char *path, char *absolute);
enum fs_result vfs_link_in(const char *root, const char *cwd, const char *source, const char *target);
enum fs_result vfs_symlink_in(const char *root, const char *cwd, const char *source, const char *target);
enum fs_result vfs_clone_in(const char *root, const char *cwd, const char *source, const char *target);
enum fs_result vfs_move_in(const char *root, const char *cwd, const char *source, const char *target, bool replace);
enum fs_result vfs_lresolve(const char *cwd, const char *path, char *absolute, bool *directory);
enum fs_result vfs_metadata(const char *, struct fs_metadata *);
enum fs_result vfs_chmod(const char *, unsigned);
enum fs_result vfs_data_compression(const char *, bool *enabled, bool set);
enum fs_result vfs_chown(const char *, unsigned uid, unsigned gid);
bool vfs_write_denied(const char *);
enum fs_result vfs_link(const char *cwd, const char *source, const char *target);
enum fs_result vfs_clone(const char *cwd, const char *source, const char *target);
enum fs_result vfs_symlink(const char *cwd, const char *target, const char *path);
enum fs_result vfs_readlink(const char *, char *, size_t, size_t *);
bool vfs_same_file(const char *, const char *);
void vfs_file_defaults(unsigned mask, uint64_t timestamp);
enum fs_result vfs_list(const char *absolute, ramfs_emit emit, void *context);
enum fs_result vfs_read(const char *absolute, uint32_t offset, void *buffer, size_t capacity, size_t *count);
bool vfs_read_only(const char *absolute);
enum fs_result vfs_prepare_write(const char *cwd, const char *path, char *absolute);
enum fs_result vfs_root_overlay_enable(void);
enum fs_result vfs_root_v7_enable(void);
enum fs_result vfs_mount_data(const struct block_device *device);
enum fs_result vfs_data_enable_writes(bool deferred);
bool vfs_removable_mounted(void);
bool vfs_on_removable(const char *);
enum fs_result vfs_removable_mount(const struct block_device *, bool writable);
enum fs_result vfs_removable_unmount(void);
enum fs_result vfs_removable_lost(void);
enum fs_result vfs_data_rescue_enable(const struct block_device *device);
void vfs_data_rescue_disable(void);
void vfs_data_info(void);
bool vfs_data_failed(void);
bool vfs_data_mounted(void);
bool vfs_data_v7(void);
bool vfs_data_v7_queued(void);
bool vfs_data_ownership(void);
enum fs_result vfs_data_snapshot(const char *cwd, const char *source, const char *target);
enum fs_result vfs_data_snapshot_remove(const char *cwd, const char *path);
enum fs_result vfs_data_snapshot_detach(const char *cwd, const char *path);
enum fs_result vfs_data_reclaim(unsigned budget, unsigned *steps);
enum fs_result vfs_data_trim(uint64_t *cursor, uint64_t *discarded);
enum fs_result vfs_data_trim_step(uint64_t *cursor, uint64_t *discarded);
enum fs_result vfs_data_quota(const char *path, struct ourfs_v7_quota *, bool);
enum fs_result vfs_snapshot_report(const char *path);
enum fs_result vfs_v7_readdir(const char *absolute, unsigned index, ramfs_emit, void *);
enum fs_result vfs_v7_dir_page(const char *, unsigned *, unsigned, bool *, ramfs_emit, void *);
enum fs_result vfs_data_snapshot_in(const char *root, const char *cwd, const char *source, const char *target);
struct ourfs_v7_repair_report;
enum fs_result vfs_data_v7_check(void);
struct ourfs_v7_scrub;
enum fs_result vfs_data_v7_scrub_step(struct ourfs_v7_scrub *, void *);
enum fs_result vfs_data_v7_repair(const struct block_device *device, struct ourfs_v7_repair_report *report);
/* Data pages owned directly by the PMM, excluding kernel-heap objects. */
unsigned vfs_data_pending_files(void);
unsigned vfs_data_owned_pages(void);
enum fs_result vfs_data_check(struct persist_report *);
enum fs_result vfs_data_extent_check(struct data_extent_report *);
enum fs_result vfs_data_history(const char *, struct persist_path_history *);
enum fs_result vfs_data_recover(const char *source, const char *destination, uint64_t *generation);
enum fs_result vfs_data_interruption_test(void);
enum fs_result vfs_data_export(persist_emit, void *);
enum fs_result vfs_data_export_previous(persist_emit, void *);
enum fs_result vfs_data_restore(const char *boot_path);
enum fs_result vfs_data_sync(void);
enum fs_result vfs_write(const char *, const void *, size_t);
enum fs_result vfs_touch(const char *);
enum fs_result vfs_mkdir(const char *);
enum fs_result vfs_remove(const char *, bool directory);
/* Canonicalize both paths; regular files only, same mount, no replacement. */
enum fs_result vfs_rename(const char *cwd, const char *source, const char *target);
/* Explicit atomic replacement: consumes source, same writable mount, no open
 * source/target handles. Directories cannot be published or replaced. */
enum fs_result vfs_publish(const char *cwd, const char *source, const char *target);
enum fs_result vfs_file_bytes(const char *canonical, uint64_t *bytes);
enum fs_result vfs_file_size(const char *canonical, uint32_t *bytes);
/* Trusted handle backend: caller holds an exclusive canonical-path lease.
 * Public mutations below the handle layer must use vfs_write instead. */
enum fs_result vfs_replace_open(const char *canonical, const void *, size_t);
enum fs_result vfs_patch_open(const char *canonical, uint32_t size, uint32_t offset, const void *, size_t);
/* The serial monitor installer holds this while staging or publishing.
 * It must clear access before returning or entering EL0. */
void vfs_package_edit(bool);
void vfs_account_edit(bool);
/* Kernel-only append. No EL0 descriptor can open this file for mutation. */
enum fs_result vfs_append_audit(uint32_t offset, const void *, size_t);
enum fs_result vfs_audit_metadata(struct fs_metadata *);
enum fs_result vfs_read_audit(uint32_t offset, void *, size_t, size_t *);
bool vfs_audit_writable(void);
#endif
