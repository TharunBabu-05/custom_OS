#ifndef OS_VFS_H
#define OS_VFS_H
#include "fat32.h"
#include "persist.h"
#include "data_extents.h"
enum { VFS_FILE_MAX=DATA_V5_FILE_BYTES, VFS_BOOT_FILE_MAX=16*1024*1024 };
enum { VFS_RAM=1,VFS_FAT=2,VFS_SNAPSHOT=3,VFS_READONLY=1,VFS_VOLATILE=2 };
struct vfs_volume_info { uint64_t max_write_bytes;uint32_t type,version,nodes,used;uint64_t flags; };
enum fs_result vfs_volume_info(const char *canonical,struct vfs_volume_info *);
/* The writable file bound comes from the mounted format. */
size_t vfs_write_limit(const char *canonical);
/* Mount routes: volatile RAM root, read-only /boot FAT and snapshot /data. */
enum fs_result vfs_mount_boot(const struct block_device *device);
bool vfs_boot_mounted(void);
/* Classify a previously resolved regular-file path without disk I/O. */
bool vfs_on_boot(const char *canonical);
bool vfs_on_extents(const char *canonical);
enum fs_result vfs_boot_open(const char *absolute,struct fat32_file *file);
enum fs_result vfs_boot_plan(const char *absolute,struct fat32_read_plan *);
void vfs_boot_info(void);
enum fs_result vfs_resolve(const char *cwd,const char *path,char *absolute,bool *directory);
enum fs_result vfs_list(const char *absolute,ramfs_emit emit,void *context);
enum fs_result vfs_read(const char *absolute,uint32_t offset,void *buffer,size_t capacity,size_t *count);
bool vfs_read_only(const char *absolute);
enum fs_result vfs_prepare_write(const char *cwd,const char *path,char *absolute);
enum fs_result vfs_mount_data(const struct block_device *device);
enum fs_result vfs_data_enable_writes(bool deferred);
void vfs_data_info(void);
bool vfs_data_failed(void);
bool vfs_data_mounted(void);
/* Data pages owned directly by the PMM, excluding kernel-heap objects. */
unsigned vfs_data_owned_pages(void);
enum fs_result vfs_data_check(struct persist_report *);
enum fs_result vfs_data_extent_check(struct data_extent_report *);
enum fs_result vfs_data_history(const char *,struct persist_path_history *);
enum fs_result vfs_data_recover(const char *source,const char *destination,uint64_t *generation);
enum fs_result vfs_data_interruption_test(void);
enum fs_result vfs_data_export(persist_emit,void *);
enum fs_result vfs_data_export_previous(persist_emit,void *);
enum fs_result vfs_data_restore(const char *boot_path);
enum fs_result vfs_data_sync(void);
enum fs_result vfs_write(const char *,const void *,size_t);
enum fs_result vfs_touch(const char *);
enum fs_result vfs_mkdir(const char *);
enum fs_result vfs_remove(const char *,bool directory);
/* Canonicalize both paths; regular files only, same mount, no replacement. */
enum fs_result vfs_rename(const char *cwd,const char *source,const char *target);
/* Explicit atomic replacement: consumes source, same writable mount, no open
 * source/target handles. Directories cannot be published or replaced. */
enum fs_result vfs_publish(const char *cwd,const char *source,const char *target);
enum fs_result vfs_file_bytes(const char *canonical,uint64_t *bytes);
enum fs_result vfs_file_size(const char *canonical,uint32_t *bytes);
/* Trusted handle backend: caller holds an exclusive canonical-path lease.
 * Public mutations below the handle layer must use vfs_write instead. */
enum fs_result vfs_replace_open(const char *canonical,const void *,size_t);
enum fs_result vfs_patch_open(const char *canonical,uint32_t size,uint32_t offset,const void *,size_t);
/* The serial monitor installer holds this while staging or publishing.
 * It must clear access before returning or entering EL0. */
void vfs_package_edit(bool);
#endif
