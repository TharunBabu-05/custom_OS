#ifndef OS_KFILE_H
#define OS_KFILE_H
#include "ramfs.h"
#include <stdint.h>

enum {
    KFILE_LIMIT = 64,
    KFILE_READ = 1,
    KFILE_WRITE = 2,
    KFILE_CREATE = 4,
    KFILE_TRUNC = 8,
    KFILE_EXCL = 16,
    KFILE_APPEND = 32,
    KFILE_CLOEXEC = 64,
    /* Kernel only: reads bypass the page cache and the worker read window
     * (swap files, whose pages are read once and rewritten constantly). */
    KFILE_DIRECT = 128,
    /* Kernel-only unnamed OurFS output. Publication is explicit. */
    KFILE_STAGE = 256
};
enum kfile_whence { KFILE_SET, KFILE_CUR, KFILE_END };
struct kfile_status {
    uint64_t bytes, offset; /* each filesystem keeps its own size limit (task 555) */
    unsigned flags;
};
struct kfile_entry {
    uint64_t token;
    struct kfile_status status;
    unsigned descriptor_flags;
};
/* Single-core cooperative kernel API. Operations never yield and cannot be
 * called from IRQ context. Owners identify kernel tasks, not EL0 principals.
 * Tokens are opaque, generation checked, and owned by one nonzero owner.
 * Shared readers or one writer pin a canonical file until close/owner cleanup.
 * Writable files follow their mount's bound. Read-only v7 files use 64-bit
 * cursors. Other read limits depend on the backend. Deferred v6 descriptor
 * writes commit at sync or cache pressure. Close releases the handle without
 * additional I/O. */
enum fs_result kfile_open(uint64_t owner, const char *cwd, const char *path, unsigned flags, uint64_t *handle);
enum fs_result kfile_snapshot(uint64_t owner, const void *data, uint32_t bytes, uint64_t *handle);
enum fs_result
kfile_open_in(uint64_t owner, const char *root, const char *cwd, const char *path, unsigned flags, uint64_t *handle);
enum fs_result kfile_read(uint64_t owner, uint64_t handle, void *buffer, size_t capacity, size_t *count);
enum fs_result kfile_write(uint64_t owner, uint64_t handle, const void *buffer, size_t length, size_t *count);
enum fs_result
kfile_pread(uint64_t owner, uint64_t handle, void *buffer, size_t capacity, uint64_t offset, size_t *count);
bool kfile_immutable_boot(uint64_t owner, uint64_t handle);
bool kfile_regular(uint64_t owner, uint64_t handle);
/* Only during a quiescent EL0 round. A miss leaves the cursor unchanged.
 * Buffer is staging storage and is published to users only on success. */
bool kfile_cached_read(
    uint64_t owner, uint64_t handle, void *buffer, size_t capacity, uint64_t offset, bool positioned,
    bool ramfs_allowed, size_t *count);
bool kfile_slice_stat(uint64_t owner, uint64_t handle, struct kfile_status *status);
bool kfile_slice_seek(
    uint64_t owner, uint64_t handle, int64_t delta, enum kfile_whence whence, uint32_t *position,
    enum fs_result *result);
bool kfile_slice_write(
    uint64_t owner, uint64_t handle, const void *buffer, size_t length, uint64_t offset, bool positioned,
    uint64_t timestamp);
enum fs_result
kfile_pwrite(uint64_t owner, uint64_t handle, const void *buffer, size_t length, uint64_t offset, size_t *count);
enum fs_result kfile_stat(uint64_t owner, uint64_t handle, struct kfile_status *status);
/* Task 579: the canonical path an open handle names. */
enum fs_result kfile_handle_path(uint64_t owner, uint64_t handle, char path[RAMFS_PATH_MAX]);
enum fs_result kfile_ioctl(uint64_t owner, uint64_t handle, unsigned request, void *data, size_t bytes);
unsigned kfile_ready(uint64_t owner, uint64_t handle);
struct uos_file_lock;
int64_t kfile_lock_begin(uint64_t owner, uint64_t handle, const struct uos_file_lock *);
int64_t kfile_lock_retry(uint64_t owner);
void kfile_lock_cancel(uint64_t owner);
enum fs_result kfile_truncate(uint64_t owner, uint64_t handle, uint64_t bytes);
enum fs_result
kfile_seek(uint64_t owner, uint64_t handle, int64_t displacement, enum kfile_whence whence, uint32_t *position);
enum fs_result
kfile_seek64(uint64_t owner, uint64_t handle, int64_t displacement, enum kfile_whence whence, uint64_t *position);
enum fs_result kfile_close(uint64_t owner, uint64_t handle);
enum fs_result kfile_publish_stage(uint64_t owner, uint64_t handle);
unsigned kfile_close_owner(uint64_t owner);
unsigned kfile_close_writers(uint64_t owner);
/* Zero access keeps the source rights. Duplicates share the cursor. */
enum fs_result kfile_dup(uint64_t owner, uint64_t handle, unsigned access, unsigned flags, uint64_t *duplicate);
enum fs_result
kfile_dup_to(uint64_t owner, uint64_t handle, uint64_t recipient, unsigned access, unsigned flags, uint64_t *duplicate);
/* Fork inherits the same owner-local token values, rights and cursors. */
enum fs_result kfile_clone_owner(uint64_t owner, uint64_t recipient);
/* Hold a read-only descriptor for a /boot mapping after the caller closes
 * its handle. The mapping uses positioned reads on its own owner ID. */
enum fs_result kfile_pin_boot(uint64_t owner, uint64_t handle, uint64_t recipient, uint64_t *pin);
/* Kernel-only mapping pin. Normal writes and truncate are serialized
 * against live pins. Mapping writeback preserves the descriptor cursor. */
enum fs_result kfile_pin_mapping(
    uint64_t owner, uint64_t handle, uint64_t recipient, unsigned access, uint64_t *pin, const void **identity);
bool kfile_take_mapping_page(uint64_t owner, uint64_t pin, uint64_t offset, uint64_t *physical);
enum fs_result kfile_write_mapping(uint64_t owner, uint64_t pin, const void *buffer, size_t bytes, uint64_t offset);
enum fs_result kfile_sync_mapping(uint64_t owner, uint64_t pin);
enum fs_result kfile_sync(uint64_t owner, uint64_t handle);
/* Resident file-backed VM pages, queried only between EL0 rounds. */
void kfile_set_page_lookup(void *(*lookup)(const void *identity, uint64_t offset, bool *dirty));
void kfile_set_page_resize(void (*resize)(const void *, uint32_t));
void kfile_set_page_sync(enum fs_result (*writeback)(const void *, uint64_t, uint64_t, uint32_t));
enum fs_result kfile_receive(uint64_t escrow, uint64_t handle, uint64_t recipient);
unsigned kfile_owner_count(uint64_t owner);
enum fs_result kfile_set_cloexec(uint64_t owner, uint64_t handle, bool enabled);
enum fs_result kfile_set_append(uint64_t owner, uint64_t handle, bool enabled);
size_t kfile_list_owner(uint64_t owner, uint64_t input, uint64_t output, struct kfile_entry out[KFILE_LIMIT]);
unsigned kfile_close_on_exec(uint64_t owner);
unsigned kfile_count(void);
unsigned kfile_count_owner(uint64_t owner);
void kfile_boot_cache_stats(uint64_t *, uint64_t *);
/* VFS calls this only after canonicalizing a mutation's target. */
bool kfile_path_busy(const char *canonical, bool removing_directory);
bool kfile_v7_pinned(unsigned);
void kfile_v7_moved(unsigned, const char *);
bool kfile_v7_stream(uint64_t owner, uint64_t handle);
bool kfile_v7_queued_write(uint64_t owner, uint64_t handle);
bool kfile_unlink_busy(const char *canonical);
struct uos_entry;
bool kfile_slice_path_stat(const char *, struct uos_entry *);
bool kfile_slice_namespace(
    const char *path, uint64_t call, const char *data, size_t bytes, unsigned mask, uint64_t timestamp,
    enum fs_result *result);
void kfile_info(void);
bool file_command(const char *line);
#endif
