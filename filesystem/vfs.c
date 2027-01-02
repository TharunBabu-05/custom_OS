#include "vfs.h"
#include "console.h"
#include "persist.h"
#include "ourfs_v7.h"
#include "kfile.h"
#include "data_extents.h"
#include "memory.h"
#include "heap.h"
#include "user_abi.h"
#include <string.h>
static struct fat32_volume boot, exchange, removable;
static struct persist_volume data_volume;
static struct data_extents extents;
static struct ourfs_v7_volume v7;
static struct block_device v7_device;
static bool v7_writable, v7_failed;
static uint64_t v7_revision = 1;
uint64_t vfs_v7_revision(void) { return v7_revision; }
static unsigned v7_umask;
static enum { ROOT_RAM, ROOT_OVERLAY, ROOT_V7 } root_profile;
static bool data_attempted;
static enum fs_result data_mount_result;
static bool package_edit, account_edit, audit_edit;
enum { WATCH_LIMIT = 64, WATCH_QUEUE = 8 };
struct fs_watch {
    struct fs_watch *next;
    struct uos_fs_event *events[WATCH_QUEUE];
    char path[RAMFS_PATH_MAX];
    unsigned mask, head, count;
    bool directory, overflow, disconnected;
};
static struct fs_watch *watches;
static unsigned watch_count;
static void watch_emit(unsigned kind, const char *path, const char *target);
static void watch_disconnect(const char *path);
/* Existing regular files only. Namespace changes still publish synchronously. */
enum { PENDING_MAX_FILES = 64, PENDING_MAX_PAGES = 1024 };
struct pending_file {
    char path[RAMFS_PATH_MAX];
    uint64_t physical;
    unsigned pages;
    uint32_t size;
};
static struct pending_file *pending;
static unsigned pending_capacity;
static unsigned pending_count;
static bool deferred_writes;
static const char *boot_path(const char *path);
static const char *fat_path(const char *, struct fat32_volume **);
static const char *path_suffix(const char *root, const char *path);
static bool same(const char *a, const char *b);
extern bool process_namespace_directory_busy(const char *path) __attribute__((weak));

static bool directory_busy(const char *path)
{ return process_namespace_directory_busy && process_namespace_directory_busy(path); }

static bool tmpfs_path(const char *path) { return root_profile == ROOT_V7 && path && path_suffix("/tmp", path); }

/* Mount changes and virtual backend calls are brokered on the boot CPU. */
struct vfs_mount_ref {
    struct vfs_mount_ref *next;
    char path[RAMFS_PATH_MAX];
    const struct vfs_virtual_ops *ops;
    unsigned type, refs;
    bool created_directory;
};
static struct vfs_mount_ref *virtual_mounts;
static struct vfs_mount_ref core_mounts[] = {
    {.path = "/", .type = VFS_RAM},          {.path = "/boot", .type = VFS_FAT},
    {.path = "/data", .type = VFS_SNAPSHOT}, {.path = "/exchange", .type = VFS_FAT},
    {.path = "/removable", .type = VFS_FAT}, {.path = "/tmp", .type = VFS_RAM},
    {.path = "/mnt", .type = VFS_RAM}};
enum { CORE_ROOT, CORE_BOOT, CORE_DATA, CORE_EXCHANGE, CORE_REMOVABLE, CORE_TMP, CORE_MNT };
static struct block_io_stats mount_io[CORE_REMOVABLE + 1];

struct block_io_stats vfs_mount_io(const char *path)
{
    if (!path) { return (struct block_io_stats){0}; }
    if (same(path, "/boot")) { return mount_io[CORE_BOOT]; }
    if (same(path, "/data")) { return mount_io[CORE_DATA]; }
    if (same(path, "/exchange")) { return mount_io[CORE_EXCHANGE]; }
    if (same(path, "/removable")) { return mount_io[CORE_REMOVABLE]; }
    return (struct block_io_stats){0};
}

static bool core_mounted(unsigned index)
{
    switch (index) {
        case CORE_ROOT: return true;
        case CORE_BOOT: return boot.ready;
        case CORE_DATA: return vfs_data_mounted();
        case CORE_EXCHANGE: return exchange.ready;
        case CORE_REMOVABLE: return removable.ready;
        case CORE_TMP:
        case CORE_MNT: return root_profile == ROOT_V7;
        default: return false;
    }
}

static struct vfs_mount_ref *find_virtual_mount(const char *path)
{
    if (!path) { return NULL; }
    struct vfs_mount_ref *best = NULL;
    size_t length = 0;
    for (struct vfs_mount_ref *mount = virtual_mounts; mount; mount = mount->next) {
        const char *suffix = path_suffix(mount->path, path);
        if (suffix && (size_t)(suffix - path) > length) {
            best = mount;
            length = (size_t)(suffix - path);
        }
    }
    return best;
}
static struct vfs_mount_ref *overlay_reference(const char *path);

struct vfs_mount_ref *vfs_mount_hold(const char *path)
{
    struct vfs_mount_ref *mount = find_virtual_mount(path);
    if (!mount && path) { mount = overlay_reference(path); }
    if (!mount && vfs_on_v7(path)) {
        mount = &core_mounts[root_profile == ROOT_V7 && !path_suffix("/data", path) ? CORE_ROOT : CORE_DATA];
    }
    if (!mount && path) {
        mount = &core_mounts[CORE_ROOT];
        for (unsigned i = CORE_BOOT; i <= CORE_MNT; ++i) {
            if (core_mounted(i) && path_suffix(core_mounts[i].path, path)) {
                mount = &core_mounts[i];
                break;
            }
        }
    }
    if (mount) { ++mount->refs; }
    return mount;
}
void vfs_mount_drop(struct vfs_mount_ref *mount)
{
    if (mount) { --mount->refs; }
}

static enum fs_result register_mount(const char *path, unsigned type, const struct vfs_virtual_ops *ops, bool mkdir)
{
    if (!ops) { return FS_BAD_ARGUMENT; }
    for (struct vfs_mount_ref *mount = virtual_mounts; mount; mount = mount->next) {
        if (path_suffix(path, mount->path)) { return FS_BUSY; }
    }
    if (kfile_path_busy(path, true) || directory_busy(path)) { return FS_BUSY; }
    struct vfs_mount_ref *slot = kcalloc(1, sizeof(*slot));
    if (!slot) { return FS_NO_MEMORY; }
    if (mkdir) {
        enum fs_result result = ramfs_mkdir(0, path);
        if (result == FS_EXISTS) {
            struct fs_metadata info;
            result = ramfs_metadata(path, &info);
            if (result == FS_OK && (info.mode & FS_MODE_TYPE) != FS_MODE_DIR) { result = FS_NOT_DIR; }
        } else if (result == FS_OK) {
            slot->created_directory = true;
        }
        if (result != FS_OK) {
            (void)kfree(slot);
            return result;
        }
    }
    size_t i = 0;
    do {
        slot->path[i] = path[i];
    } while (path[i++]);
    slot->type = type;
    slot->ops = ops;
    slot->next = virtual_mounts;
    virtual_mounts = slot;
    return FS_OK;
}
void vfs_register_virtual(const struct vfs_virtual_ops *ops)
{
    (void)register_mount("/proc", VFS_PROC, ops, false);
    (void)register_mount("/dev", VFS_DEV, ops, false);
}
enum fs_result vfs_mount_host_share(const struct vfs_virtual_ops *ops)
{ return register_mount("/mnt/host", VFS_9P, ops, true); }

static const char *aux_path(unsigned type)
{
    switch (type) {
        case VFS_ISO: return "/mnt/iso";
        case VFS_FOREIGN: return "/mnt/media";
        case VFS_FUSE: return "/mnt/fuse";
        default: return NULL;
    }
}
bool vfs_mounted_aux(unsigned type)
{
    if (!aux_path(type)) { return false; }
    for (const struct vfs_mount_ref *mount = virtual_mounts; mount; mount = mount->next) {
        if (mount->type == type) { return true; }
    }
    return false;
}
static bool auxiliary_mount_path(const char *path)
{
    const char *part = path;
    if (!part || *part != '/' || !part[1]) { return false; }
    size_t total = 0;
    do {
        const char *name = ++part;
        while (*part && *part != '/') {
            if (++total >= RAMFS_PATH_MAX - 1) { return false; }
            ++part;
        }
        size_t length = (size_t)(part - name);
        if (!length || length > RAMFS_NAME_MAX ||
            (name[0] == '.' && (length == 1 || (length == 2 && name[1] == '.')))) {
            return false;
        }
        if (++total >= RAMFS_PATH_MAX) { return false; }
    } while (*part);
    return true;
}
enum fs_result vfs_mount_aux_at(const char *path, unsigned type, const struct vfs_virtual_ops *ops)
{
    if (!aux_path(type) || !auxiliary_mount_path(path)) { return FS_BAD_ARGUMENT; }
    /* Existing nested /mnt mounts use RAMFS backing directories. Other
     * auxiliary mount targets must be local directories in the visible root. */
    if (!path_suffix("/mnt", path) && !vfs_slice_ramfs(path, false)) { return FS_UNSUPPORTED; }
    if (path_suffix("/dev", path) || path_suffix("/proc", path) || path_suffix("/exchange", path) ||
        path_suffix("/removable", path)) {
        return FS_BUSY;
    }
    return register_mount(path, type, ops, true);
}
enum fs_result vfs_mount_aux(unsigned type, const struct vfs_virtual_ops *ops)
{ return vfs_mount_aux_at(aux_path(type), type, ops); }

enum fs_result vfs_unmount_aux_at(const char *path)
{
    if (!auxiliary_mount_path(path)) { return FS_BAD_ARGUMENT; }
    struct vfs_mount_ref *mount = find_virtual_mount(path);
    if (!mount || !aux_path(mount->type) || !same(path, mount->path)) { return FS_NOT_FOUND; }
    if (mount->refs || kfile_path_busy(path, true) || directory_busy(path)) { return FS_BUSY; }
    struct vfs_mount_ref **link = &virtual_mounts;
    for (struct vfs_mount_ref **at = &virtual_mounts; *at; at = &(*at)->next) {
        if (*at == mount) {
            link = at;
        } else if (path_suffix(path, (*at)->path)) {
            return FS_BUSY;
        }
    }
    enum fs_result result = mount->created_directory ? ramfs_remove(0, path, true) : FS_OK;
    if (result == FS_OK) {
        *link = mount->next;
        (void)kfree(mount);
    }
    return result;
}
enum fs_result vfs_unmount_aux(unsigned type)
{
    const char *path = aux_path(type);
    const struct vfs_mount_ref *mount = find_virtual_mount(path);
    if (!mount || mount->type != type || !same(mount->path, path)) { return FS_NOT_FOUND; }
    return vfs_unmount_aux_at(path);
}
const struct vfs_virtual_ops *vfs_virtual(const char *path)
{
    const struct vfs_mount_ref *mount = find_virtual_mount(path);
    return mount ? mount->ops : NULL;
}

static unsigned pending_pages(void)
{
    unsigned pages = 0;
    for (unsigned i = 0; i < pending_count; ++i) { pages += pending[i].pages; }
    return pages;
}
unsigned vfs_data_pending_files(void) { return pending_count; }
unsigned vfs_data_owned_pages(void) { return extents.index_pages + pending_pages(); }

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static const char *path_suffix(const char *root, const char *path)
{
    while (*root) {
        if (*root++ != *path++) { return NULL; }
    }
    return !*path || *path == '/' ? path : NULL;
}

static bool watch_matches(const struct fs_watch *watch, const char *path)
{
    if (!path) { return false; }
    if (same(watch->path, path)) { return true; }
    if (!watch->directory) { return false; }
    const char *child = same(watch->path, "/") ? path + 1 : path_suffix(watch->path, path);
    if (!child || !*child) { return false; }
    if (*child == '/') { ++child; }
    if (watch->mask & UOS_FS_RECURSIVE) { return true; }
    while (*child && *child != '/') { ++child; }
    return !*child;
}

static void watch_clear(struct fs_watch *watch)
{
    while (watch->count) {
        kfree(watch->events[watch->head]);
        watch->head = (watch->head + 1) % WATCH_QUEUE;
        --watch->count;
    }
}

static void watch_emit(unsigned kind, const char *path, const char *target)
{
    if (same(path, "/data/.passwd") || same(path, "/data/.audit") ||
        (target && (same(target, "/data/.passwd") || same(target, "/data/.audit")))) {
        return;
    }
    for (struct fs_watch *watch = watches; watch; watch = watch->next) {
        if (watch->disconnected || !(watch->mask & kind) || watch->overflow ||
            (!watch_matches(watch, path) && !watch_matches(watch, target))) {
            continue;
        }
        struct uos_fs_event *event = watch->count < WATCH_QUEUE ? kcalloc(1, sizeof(*event)) : NULL;
        if (!event) {
            watch_clear(watch);
            watch->overflow = true;
            continue;
        }
        watch->events[(watch->head + watch->count) % WATCH_QUEUE] = event;
        event->kind = kind;
        unsigned n = 0;
        do {
            event->path[n] = path[n];
        } while (path[n++]);
        if (target) {
            n = 0;
            do {
                event->target[n] = target[n];
            } while (target[n++]);
        }
        ++watch->count;
    }
}

enum fs_result
vfs_watch_open_in(const char *root, const char *cwd, const char *path, unsigned mask, struct fs_watch **result)
{
    const unsigned events = UOS_FS_CREATE | UOS_FS_MODIFY | UOS_FS_DELETE | UOS_FS_RENAME;
    if (!result || !(mask & events) || (mask & ~(events | UOS_FS_RECURSIVE))) { return FS_BAD_ARGUMENT; }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(root, cwd, path, absolute, &directory, true);
    if (r != FS_OK) { return r; }
    struct fs_metadata info;
    r = vfs_metadata(absolute, &info);
    if (r != FS_OK) { return r; }
    if (vfs_virtual(absolute) || !fs_mode_allows(&info, directory ? 0500 : 0400)) { return FS_ACCESS; }
    if (!directory && (mask & UOS_FS_RECURSIVE)) { return FS_BAD_ARGUMENT; }
    if (watch_count == WATCH_LIMIT) { return FS_NO_HANDLES; }
    struct fs_watch *watch = kcalloc(1, sizeof(*watch));
    if (!watch) { return FS_NO_MEMORY; }
    watch->mask = mask;
    watch->directory = directory;
    unsigned n = 0;
    do {
        watch->path[n] = absolute[n];
    } while (absolute[n++]);
    watch->next = watches;
    watches = watch;
    ++watch_count;
    *result = watch;
    return FS_OK;
}
enum fs_result vfs_watch_open(const char *cwd, const char *path, unsigned mask, struct fs_watch **result)
{ return vfs_watch_open_in(NULL, cwd, path, mask, result); }
void vfs_watch_close(struct fs_watch *watch)
{
    for (struct fs_watch **at = &watches; *at; at = &(*at)->next) {
        if (*at == watch) {
            *at = watch->next;
            --watch_count;
            watch_clear(watch);
            kfree(watch);
            return;
        }
    }
}
static void watch_disconnect(const char *path)
{
    for (struct fs_watch *watch = watches; watch; watch = watch->next) {
        if (path_suffix(path, watch->path)) { watch->disconnected = true; }
    }
}
bool vfs_watch_disconnected(const struct fs_watch *watch) { return watch && watch->disconnected; }
bool vfs_watch_ready(const struct fs_watch *watch) { return watch && (watch->count || watch->overflow); }
bool vfs_watch_read(struct fs_watch *watch, struct uos_fs_event *event)
{
    if (!vfs_watch_ready(watch)) { return false; }
    if (watch->overflow) {
        *event = (struct uos_fs_event){.kind = UOS_FS_OVERFLOW};
        watch->overflow = false;
    } else {
        *event = *watch->events[watch->head];
        kfree(watch->events[watch->head]);
        watch->head = (watch->head + 1) % WATCH_QUEUE;
        --watch->count;
    }
    return true;
}
static bool prefixed(const char *prefix, const char *path)
{
    if (!path) { return false; }
    size_t i = 0;
    for (; prefix[i]; ++i) {
        if (path[i] != prefix[i]) { return false; }
    }
    return !path[i] || path[i] == '/';
}
static bool security_locked(const char *path)
{
    return path &&
        ((!account_edit && same(path, "/data/.passwd")) || (!audit_edit && same(path, "/data/.audit")) ||
         (!package_edit && same(path, "/data/.pkg/trust")));
}
static bool app_locked(const char *path) { return prefixed("/data/.apps", path); }
void vfs_account_edit(bool enable) { account_edit = enable; }
void vfs_file_defaults(unsigned mask, uint64_t timestamp)
{
    ramfs_set_file_defaults(mask, timestamp);
    data_extents_file_defaults(mask, timestamp);
    v7_umask = mask & 0777;
}
void vfs_package_edit(bool enable) { package_edit = enable; }
static bool package_locked(const char *path) { return !package_edit && prefixed("/data/.pkg", path); }
static bool package_meta(const char *path)
{
    return path &&
        (same(path, "/data/.pkg") || same(path, "/data/.pkg/index") || same(path, "/data/.pkg/catalog") ||
         same(path, "/data/.pkg/trust"));
}
static bool unprivileged(void)
{
    unsigned uid, gid;
    fs_get_identity(&uid, &gid);
    return uid != 0;
}
static enum fs_result write_gate(const char *path)
{
    if (unprivileged()) {
        if (security_locked(path) || app_locked(path) || package_locked(path) || prefixed("/data/known_hosts", path) ||
            prefixed("/data/.ssh", path) || same(path, "/data/.tlsroots") || same(path, "/data/boot-profile") ||
            same(path, "/data/display-profile") || same(path, "/data/net-profile") ||
            same(path, "/data/net-profile.previous") || same(path, "/data/.net-policy") ||
            prefixed("/exchange", path) || prefixed("/removable", path) || prefixed("/boot", path)) {
            return FS_ACCESS;
        }
    }
    return vfs_read_only(path) ? FS_READ_ONLY : FS_OK;
}
bool vfs_write_denied(const char *path) { return write_gate(path) == FS_ACCESS; }
static bool root_lower(const char *path)
{
    static const char *const reserved[] = {"/boot",       "/data",     "/dev",       "/proc",    "/tmp",
                                           "/mnt",        "/exchange", "/removable", "/overlay", "/.ouros-overlay",
                                           "/.ouros-root"};
    for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i) {
        if (path_suffix(reserved[i], path)) { return true; }
    }
    if (root_profile == ROOT_OVERLAY &&
        (path_suffix("/sys", path) || path_suffix("/var", path) || path_suffix("/README.txt", path))) {
        return true;
    }
    return path[0] == '/' && path[1] == 'o' && path[2] == 'v' && path[3] == 'l' && path[4] == '-';
}
static const char *data_relative(const char *path, char upper[RAMFS_PATH_MAX + 5])
{
    if (!path) { return NULL; }
    const char *local = path_suffix("/data", path);
    if (local) { return *local ? local : "/"; }
    if (root_profile == ROOT_RAM || path[0] != '/' || root_lower(path)) { return NULL; }
    if (!path[1]) { return root_profile == ROOT_V7 ? "/root" : NULL; }
    size_t length = 0;
    while (length < RAMFS_PATH_MAX && path[length]) { ++length; }
    if (length == RAMFS_PATH_MAX) { return NULL; }
    memcpy(upper, "/root", 5);
    memcpy(upper + 5, path, length + 1);
    return upper;
}
#define data_path(path) data_relative((path), (char[RAMFS_PATH_MAX + 5]){0})
static unsigned pending_find(const char *path)
{
    unsigned i = 0;
    while (i < pending_count && !same(pending[i].path, path)) { ++i; }
    return i;
}
static void pending_drop(unsigned i)
{
    if (i == pending_count) { return; }
    if (pending[i].pages) { (void)page_free_run(pending[i].physical, pending[i].pages); }
    for (; i + 1 < pending_count; ++i) { pending[i] = pending[i + 1]; }
    if (!--pending_count) {
        kfree(pending);
        pending = NULL;
        pending_capacity = 0;
    }
}
static enum fs_result pending_flush(unsigned i)
{
    if (i == pending_count) { return FS_OK; }
    struct pending_file *f = &pending[i];
    enum fs_result r =
        data_extents_write(&extents, data_path(f->path), (const void *)(uintptr_t)f->physical, f->size, false);
    if (r == FS_OK) { pending_drop(i); }
    return r;
}

void vfs_identity(unsigned uid, unsigned gid)
{
    fs_identity(uid, gid);
    data_extents_identity(uid, gid);
}

void vfs_identity_groups(const unsigned *groups, unsigned count)
{
    fs_identity_groups(groups, count);
    data_extents_identity_groups(groups, count);
}

static enum fs_result pending_patch(const char *path, uint32_t size, uint32_t offset, const void *bytes, size_t length)
{
    if (extents.failed) { return FS_IO; }
    if (extents.generation == INT64_MAX) { return FS_NO_SPACE; }
    if (size > DATA_EXTENT_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
    if ((!bytes && length) || offset > size || length > size - offset) { return FS_BAD_ARGUMENT; }
    unsigned slot = pending_find(path), pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    bool fresh = slot == pending_count, dir;
    uint64_t old_size;
    enum fs_result r = FS_OK;
    struct pending_file file = {0};
    if (fresh) {
        r = data_extents_stat(&extents, data_path(path), &dir, &old_size);
        if (r != FS_OK) { return r; }
        if (dir) { return FS_IS_DIR; }
        if (old_size > DATA_EXTENT_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
        unsigned i = 0;
        do {
            file.path[i] = path[i];
        } while (path[i++]);
    } else {
        file = pending[slot];
        old_size = file.size;
    }
    /* On the first edit, reserve room to authenticate the complete source,
     * even when the requested truncation preserves only a prefix. */
    unsigned source_pages = fresh && size ? (old_size + PAGE_SIZE - 1) / PAGE_SIZE : 0;
    unsigned allocate = pages > source_pages ? pages : source_pages;
    uint64_t physical = file.physical;
    bool grew = allocate > file.pages;
    if (grew && !page_alloc_run(allocate, &physical)) { return FS_NO_MEMORY; }
    unsigned char *data = (void *)(uintptr_t)physical;
    if (fresh && size && old_size) {
        r = data_extents_load_verified(&extents, data_path(path), data, (size_t)old_size);
        if (r != FS_OK) { goto failed; }
    } else if (grew && old_size && !fresh) {
        memcpy(data, (const void *)(uintptr_t)file.physical, (size_t)old_size);
    }
    unsigned owned = pending_pages();
    uint64_t budget = (pages_stats().free_pages + owned) / 32;
    if (budget > PENDING_MAX_PAGES) { budget = PENDING_MAX_PAGES; }
    if (budget < pages) {
        r = FS_NO_MEMORY;
        goto failed;
    }
    while ((fresh && pending_count == PENDING_MAX_FILES) || owned - file.pages + pages > budget) {
        unsigned oldest = (!fresh && !slot) ? 1 : 0;
        if (oldest >= pending_count) {
            r = FS_NO_MEMORY;
            goto failed;
        }
        r = pending_flush(oldest);
        if (r != FS_OK) { goto failed; }
        if (!fresh && oldest < slot) { --slot; }
        owned = pending_pages();
    }
    if (fresh && pending_count == pending_capacity) {
        unsigned capacity = pending_capacity ? pending_capacity * 2 : 4;
        struct pending_file *grown = krealloc(pending, capacity * sizeof(*pending));
        if (!grown) {
            r = FS_NO_MEMORY;
            goto failed;
        }
        pending = grown;
        pending_capacity = capacity;
    }
    if (size > old_size) { memset(data + old_size, 0, size - old_size); }
    if (length) { memcpy(data + offset, bytes, length); }
    if (grew && file.pages) { (void)page_free_run(file.physical, file.pages); }
    unsigned available = grew ? allocate : file.pages;
    if (available > pages) { (void)page_free_run(physical + pages * PAGE_SIZE, available - pages); }
    file.physical = pages ? physical : 0;
    file.pages = pages;
    file.size = size;
    if (fresh) { slot = pending_count++; }
    pending[slot] = file;
    return FS_OK;

failed:
    if (grew) { (void)page_free_run(physical, allocate); }
    return r;
}

size_t vfs_write_limit(const char *path)
{
    if (tmpfs_path(path)) { return TMPFS_FILE_MAX; }
    struct fat32_volume *volume;
    if (path && fat_path(path, &volume)) { return volume->writable && !volume->failed ? VFS_BOOT_FILE_MAX : 0; }
    if (vfs_on_extents(path)) { return extents.writable ? DATA_EXTENT_WRITE_MAX : 0; }
    if (vfs_data_v7() && path && data_path(path)) {
        if (!v7_writable || v7_failed) { return 0; }
        uint64_t limit = ourfs_v7_write_limit(&v7);
#if SIZE_MAX < UINT64_MAX
        if (limit > SIZE_MAX) { return SIZE_MAX; }
#endif
        return (size_t)limit;
    }
    return path && data_path(path) ? data_volume.ready ? data_volume.file_bytes : 0 : RAMFS_FILE_MAX;
}
bool vfs_on_extents(const char *path) { return extents.generation && data_path(path); }
bool vfs_on_v7(const char *path) { return vfs_data_v7() && data_path(path); }
bool vfs_data_ownership(void) { return vfs_data_v7() && (v7.features & OURFS_V7_OWNERS); }
static enum fs_result validate_v7(const struct ourfs_v7_volume *volume)
{
    size_t needed = ourfs_v7_workspace(volume);
    void *workspace = needed ? kmalloc(needed) : NULL;
    if (!workspace) { return FS_NO_MEMORY; }
    enum fs_result r = ourfs_v7_validate(volume, workspace, needed);
    (void)kfree(workspace);
    return r;
}

static enum fs_result resume_v7(const struct ourfs_v7_volume *volume)
{
    if (!(volume->features & OURFS_V7_LARGE_INDEX)) { return FS_OK; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r = ourfs_v7_resume(volume, work);
    (void)kfree(work);
    return r;
}

static enum fs_result mount_v7(const struct block_device *device)
{
    if (!device || !device->capacity_known) { return FS_UNSUPPORTED; }
    unsigned char mbr[512];
    if (block_read(device, 0, mbr) != BLOCK_OK) { return FS_IO; }
    uint32_t first, sectors;
    if (persist_data_partition(mbr, device->sectors, &first, &sectors) != FS_OK) { return FS_UNSUPPORTED; }
    struct ourfs_v7_volume volume;
    v7_device = *device;
    v7_device.sectors = (uint64_t)first + sectors;
    v7_device.cached = false;
    enum fs_result r = ourfs_v7_volume_open(&volume, &v7_device, first);
    if (r != FS_OK) { return r; }
    if (!volume.journal.log_sectors) { return FS_CORRUPT; }
    bool pending;
    r = ourfs_v7_check(&volume.journal, &pending);
    if (r == FS_OK && pending) { r = ourfs_v7_replay(&volume.journal); }
    if (r == FS_OK) { r = resume_v7(&volume); }
    if (r == FS_OK) { r = validate_v7(&volume); }
    if (r == FS_OK && (volume.features & OURFS_V7_CHECKED) && v7_device.write && v7_device.flush) {
        struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        r = ourfs_v7_reap_all(&volume, work);
        kfree(work);
    }
    if (r == FS_OK) {
        v7 = volume;
        ++v7_revision;
    }
    return r;
}

static enum fs_result repair_v7(const struct ourfs_v7_volume *volume, struct ourfs_v7_repair_report *report)
{
    if (volume->features & OURFS_V7_LARGE_INDEX) {
        bool pending;
        enum fs_result r = ourfs_v7_check(&volume->journal, &pending);
        if (r == FS_OK && pending) { r = ourfs_v7_replay(&volume->journal); }
        if (r == FS_OK) { r = resume_v7(volume); }
        if (r != FS_OK) { return r; }
        *report = (struct ourfs_v7_repair_report){.journal_replayed = pending};
        return validate_v7(volume);
    }
    enum fs_result r = FS_NO_SPACE;
    for (unsigned attempt = 0; attempt < 2 && r == FS_NO_SPACE; ++attempt) {
        size_t needed = ourfs_v7_workspace(volume);
        void *workspace = needed ? kmalloc(needed) : NULL;
        if (!workspace) { return FS_NO_MEMORY; }
        r = ourfs_v7_repair(volume, workspace, needed, report);
        (void)kfree(workspace);
    }
    return r;
}

bool vfs_data_v7(void) { return v7.inode_count != 0; }
bool vfs_data_v7_queued(void) { return vfs_data_v7() && v7.device->queue_io != NULL; }
enum fs_result vfs_data_v7_check(void) { return v7_failed ? FS_IO : vfs_data_v7() ? validate_v7(&v7) : FS_NOT_READY; }

enum fs_result vfs_data_v7_scrub_step(struct ourfs_v7_scrub *cursor, void *buffer)
{
    if (!vfs_data_v7()) { return FS_NOT_READY; }
    if (v7_failed) { return FS_IO; }
    struct block_device uncached = *v7.device;
    uncached.cached = false;
    struct ourfs_v7_volume scanned = v7;
    scanned.device = &uncached;
    return ourfs_v7_scrub_step(&scanned, cursor, buffer);
}

enum fs_result vfs_data_v7_repair(const struct block_device *device, struct ourfs_v7_repair_report *report)
{
    if (!report) { return FS_BAD_ARGUMENT; }
    if (vfs_data_mounted() && !vfs_data_v7()) { return FS_UNSUPPORTED; }
    if (vfs_data_v7()) {
        if (kfile_path_busy("/data", true)) { return FS_BUSY; }
        enum fs_result r = repair_v7(&v7, report);
        ++v7_revision;
        if (r == FS_OK) {
            v7_failed = false;
        } else if (r == FS_IO || r == FS_CORRUPT) {
            v7_failed = true;
        }
        return r;
    }
    if (!device || !device->capacity_known) { return FS_UNSUPPORTED; }
    unsigned char mbr[512];
    if (block_read(device, 0, mbr) != BLOCK_OK) { return FS_IO; }
    uint32_t first, sectors;
    if (persist_data_partition(mbr, device->sectors, &first, &sectors) != FS_OK) { return FS_UNSUPPORTED; }
    struct block_device raw = *device;
    raw.sectors = (uint64_t)first + sectors;
    raw.cached = false;
    struct ourfs_v7_volume volume;
    enum fs_result r = ourfs_v7_volume_open(&volume, &raw, first);
    if (r != FS_OK) { return r; }
    r = repair_v7(&volume, report);
    if (r == FS_OK) {
        data_attempted = false;
        data_mount_result = FS_OK;
    }
    return r;
}

static struct ourfs_v7_volume v7_request(void)
{
    struct ourfs_v7_volume volume = v7;
    fs_get_identity(&volume.uid, &volume.gid);
    volume.umask = v7_umask;
    return volume;
}

static struct {
    char path[RAMFS_PATH_MAX + 5];
    unsigned next, cursor;
} v7_directory;

enum fs_result
vfs_v7_dir_page(const char *absolute, unsigned *cursor, unsigned limit, bool *done, ramfs_emit emit, void *context)
{
    const char *path = data_path(absolute);
    if (!path || !vfs_data_v7()) { return FS_UNSUPPORTED; }
    if (security_locked(absolute) || (unprivileged() && !package_edit && package_meta(absolute))) { return FS_ACCESS; }
    if (v7_failed) { return FS_IO; }
    struct ourfs_v7_volume volume = v7_request();
    return ourfs_v7_dir_page(&volume, path, cursor, limit, done, emit, context);
}

static void discard_entry(const char *name, bool dir, size_t bytes, void *ctx)
{
    (void)name;
    (void)dir;
    (void)bytes;
    (void)ctx;
}

struct indexed_listing {
    ramfs_emit emit;
    void *context;
    unsigned index, current;
    bool found;
};

static void emit_index(const char *name, bool directory, size_t bytes, void *context)
{
    struct indexed_listing *listing = context;
    if (listing->current++ == listing->index) {
        listing->emit(name, directory, bytes, listing->context);
        listing->found = true;
    }
}

enum fs_result vfs_v7_readdir(const char *absolute, unsigned index, ramfs_emit emit, void *context)
{
    const char *path = data_path(absolute);
    if (!path || !vfs_data_v7() || !emit) { return FS_BAD_ARGUMENT; }
    if (root_profile == ROOT_V7 && same(absolute, "/")) {
        struct indexed_listing listing = {.emit = emit, .context = context, .index = index};
        enum fs_result r = vfs_list(absolute, emit_index, &listing);
        return r == FS_OK && !listing.found ? FS_NOT_FOUND : r;
    }
    if (v7_failed) { return FS_IO; }
    struct ourfs_v7_volume volume = v7_request();
    if (!same(path, v7_directory.path) || index < v7_directory.next) {
        size_t bytes = 0;
        while (path[bytes]) { ++bytes; }
        memcpy(v7_directory.path, path, bytes + 1);
        v7_directory.next = 0;
        v7_directory.cursor = 2;
    }
    for (; v7_directory.next <= index; ++v7_directory.next) {
        bool wanted = v7_directory.next == index;
        enum fs_result r = ourfs_v7_next(&volume, path, &v7_directory.cursor, wanted ? emit : discard_entry, context);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

unsigned vfs_v7_file_id(const char *path)
{
    const char *local = data_path(path);
    unsigned id;
    struct ourfs_v7_volume volume = v7_request();
    return local && vfs_data_v7() && !v7_failed && ourfs_v7_file_id(&volume, local, &id) == FS_OK ? id : 0;
}
enum fs_result vfs_v7_read_inode(unsigned id, uint64_t offset, void *buffer, size_t bytes, size_t *count)
{ return v7_failed ? FS_IO : ourfs_v7_read_inode(&v7, id, offset, buffer, bytes, count); }
enum fs_result
vfs_v7_patch_inode(unsigned id, const char *path, uint64_t size, uint64_t offset, const void *data, size_t length)
{
    if (v7_failed) { return FS_IO; }
    if (!v7_writable) { return FS_READ_ONLY; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r = ourfs_v7_patch_inode(&v7, work, id, size, offset, data, length);
    kfree(work);
    if (r == FS_OK || r == FS_IO || r == FS_CORRUPT) { ++v7_revision; }
    if (r == FS_IO || r == FS_CORRUPT) { v7_failed = true; }
    if (r == FS_OK && path && vfs_v7_file_id(path) == id) { watch_emit(UOS_FS_MODIFY, path, NULL); }
    return r == FS_NO_NODES ? FS_NO_SPACE : r;
}

void vfs_v7_drop_inode(unsigned id)
{
    if (!v7_writable || v7_failed) { return; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return; }
    enum fs_result r = ourfs_v7_reap(&v7, work, id);
    kfree(work);
    if (r == FS_IO || r == FS_CORRUPT) {
        ++v7_revision;
        v7_failed = true;
    }
}

enum fs_result vfs_v7_stage_output(const char *path, bool append, unsigned *id, uint64_t *size)
{
    *id = 0;
    *size = 0;
    const char *local = data_path(path);
    if (!local || !vfs_data_v7()) { return FS_UNSUPPORTED; }
    if (v7_failed) { return FS_IO; }
    enum fs_result r = write_gate(path);
    if (r != FS_OK) { return r; }
    struct ourfs_v7_volume volume = v7_request();
    if (volume.uid && !(volume.features & OURFS_V7_OWNERS)) { return FS_ACCESS; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    r = ourfs_v7_stage_file(&volume, work, local, append, id, size);
    if (r == FS_OK && append && !*size) {
        /* A flat extent tree cannot share its blocks with the staging inode. */
        unsigned original = vfs_v7_file_id(path);
        uint64_t bytes;
        r = vfs_file_bytes(path, &bytes);
        if (r == FS_NOT_FOUND) {
            r = FS_OK;
        } else if (r == FS_OK && bytes) {
            unsigned char *buffer = kmalloc(PAGE_SIZE);
            if (!buffer) { r = FS_NO_MEMORY; }
            while (r == FS_OK && *size < bytes) {
                size_t count, chunk = bytes - *size > PAGE_SIZE ? PAGE_SIZE : (size_t)(bytes - *size);
                r = vfs_v7_read_inode(original, *size, buffer, chunk, &count);
                if (r == FS_OK && count != chunk) { r = FS_IO; }
                if (r == FS_OK) { r = ourfs_v7_patch_inode(&volume, work, *id, *size + chunk, *size, buffer, chunk); }
                if (r == FS_OK) { *size += chunk; }
            }
            if (buffer) { kfree(buffer); }
        }
    }
    if (*id && r != FS_OK && r != FS_IO && r != FS_CORRUPT) {
        enum fs_result cleanup = ourfs_v7_reap(&volume, work, *id);
        if (cleanup != FS_OK) { r = cleanup; }
    }
    if (*id || r == FS_IO || r == FS_CORRUPT) { ++v7_revision; }
    if (r == FS_IO || r == FS_CORRUPT) { v7_failed = true; }
    kfree(work);
    return r;
}

enum fs_result vfs_v7_publish_output(const char *path, unsigned id, bool replace)
{
    if (v7_failed) { return FS_IO; }
    enum fs_result r = write_gate(path);
    if (r != FS_OK) { return r; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    struct ourfs_v7_volume volume = v7_request();
    r = ourfs_v7_publish_file(&volume, work, data_path(path), id, replace);
    kfree(work);
    if (r == FS_OK || r == FS_IO || r == FS_CORRUPT) { ++v7_revision; }
    if (r == FS_IO || r == FS_CORRUPT) { v7_failed = true; }
    if (r == FS_OK) { watch_emit(replace ? UOS_FS_MODIFY : UOS_FS_CREATE, path, NULL); }
    return r;
}

enum fs_result vfs_v7_copy_from(uint64_t owner, uint64_t handle, const char *absolute, uint32_t size)
{
    const char *path = data_path(absolute);
    if (!path || !vfs_data_v7()) { return FS_BAD_ARGUMENT; }
    enum fs_result r = write_gate(absolute);
    if (r != FS_OK) { return r; }
    if (v7_failed) { return FS_IO; }
    if (!v7_writable) { return FS_READ_ONLY; }
    if (size > ourfs_v7_write_limit(&v7)) { return FS_FILE_TOO_LARGE; }

    struct ourfs_v7_volume volume = v7_request();
    if (volume.uid && !(volume.features & OURFS_V7_OWNERS)) { return FS_ACCESS; }
    enum { COPY_CHUNK = UOS_V7_STREAM_BYTES };
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    unsigned char *buffer = kvmalloc(2 * COPY_CHUNK);
    if (!work || !buffer) {
        if (buffer) { kfree(buffer); }
        if (work) { kfree(work); }
        return FS_NO_MEMORY;
    }

    /* Checkpoint an unnamed inode in bounded transactions. Replay can reap an
     * interrupted copy, and the destination appears only after publication. */
    unsigned id = 0;
    uint64_t initial_size;
    r = ourfs_v7_stage_file(&volume, work, path, false, &id, &initial_size);
    bool source_failed = false;
    for (uint32_t offset = 0; r == FS_OK && offset < size;) {
        size_t count = 0, chunk = size - offset;
        if (chunk > COPY_CHUNK) { chunk = COPY_CHUNK; }
        r = kfile_read(owner, handle, buffer, chunk, &count);
        if (r != FS_OK || count != chunk) {
            source_failed = true;
            r = FS_IO;
            break;
        }
        r = ourfs_v7_patch_inode(&volume, work, id, offset + (uint32_t)chunk, offset, buffer, chunk);
        if (r != FS_OK) { break; }
        r = ourfs_v7_read_inode(&volume, id, offset, buffer + COPY_CHUNK, chunk, &count);
        if (r == FS_OK && count != chunk) { r = FS_CORRUPT; }
        for (size_t i = 0; r == FS_OK && i < chunk; ++i) {
            if (buffer[i] != buffer[COPY_CHUNK + i]) { r = FS_CORRUPT; }
        }
        offset += (uint32_t)chunk;
    }
    if (r == FS_OK) { r = ourfs_v7_publish_file(&volume, work, path, id, false); }
    if (r != FS_OK && id && (source_failed || (r != FS_IO && r != FS_CORRUPT))) {
        enum fs_result cleanup = ourfs_v7_reap(&volume, work, id);
        if (cleanup != FS_OK) {
            source_failed = false;
            r = cleanup;
        }
    }
    kfree(buffer);
    kfree(work);
    if (!source_failed && (r == FS_IO || r == FS_CORRUPT)) { v7_failed = true; }
    if (id || v7_failed) { ++v7_revision; }
    if (r == FS_OK) {
        v7_directory.path[0] = 0;
        watch_emit(UOS_FS_CREATE, absolute, NULL);
    }
    return r == FS_NO_NODES ? FS_NO_SPACE : r;
}

enum v7_operation {
    V7_REPLACE,
    V7_PATCH,
    V7_MKDIR,
    V7_REMOVE,
    V7_RENAME,
    V7_CLONE,
    V7_SNAPSHOT,
    V7_UNSNAPSHOT,
    V7_DETACH,
    V7_CHMOD,
    V7_CHOWN,
    V7_COMPRESS
};
static enum fs_result v7_mutate(
    enum v7_operation operation, const char *path, const char *target, uint64_t size, uint64_t offset,
    const void *bytes, size_t length, bool option)
{
    struct ourfs_v7_volume volume = v7_request();
    if (volume.uid && !(volume.features & OURFS_V7_OWNERS)) { return FS_ACCESS; }
    if (v7_failed) { return FS_IO; }
    if (!v7_writable) { return FS_READ_ONLY; }
    v7_directory.path[0] = 0;
    /* Persistent VFS mutations are serialized by the boot CPU. */
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result result;
    switch (operation) {
        case V7_MKDIR: result = ourfs_v7_mkdir(&volume, work, path); break;
        case V7_REMOVE:
            result = ourfs_v7_unlink_open(&volume, work, path, option, kfile_v7_pinned((unsigned)size));
            break;
        case V7_RENAME:
            result = ourfs_v7_rename_open(&volume, work, path, target, option, kfile_v7_pinned((unsigned)size));
            break;
        case V7_CLONE: result = ourfs_v7_reflink(&volume, work, path, target); break;
        case V7_SNAPSHOT: result = ourfs_v7_snapshot(&volume, work, path, target); break;
        case V7_UNSNAPSHOT: result = ourfs_v7_snapshot_remove(&volume, work, path); break;
        case V7_DETACH: result = ourfs_v7_snapshot_detach(&volume, work, path); break;
        case V7_CHMOD: result = ourfs_v7_chmod(&volume, work, path, (unsigned)size); break;
        case V7_CHOWN: result = ourfs_v7_chown(&volume, work, path, (unsigned)size, (unsigned)offset); break;
        case V7_COMPRESS: result = ourfs_v7_compression(&volume, work, path, &option, true); break;
        default:
            result = ourfs_v7_replace(&volume, work, path, size, offset, bytes, length, operation == V7_PATCH);
            break;
    }
    kfree(work);
    if (result == FS_OK || result == FS_IO || result == FS_CORRUPT) { ++v7_revision; }
    if (result == FS_IO || result == FS_CORRUPT) { v7_failed = true; }
    return result == FS_NO_NODES ? FS_NO_SPACE : result;
}

enum fs_result vfs_data_compression(const char *path, bool *enabled, bool set)
{
    if (!enabled) { return FS_BAD_ARGUMENT; }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve("/", path, absolute, &directory);
    if (r != FS_OK) { return r; }
    if (!vfs_on_v7(absolute) || vfs_virtual(absolute)) { return FS_UNSUPPORTED; }
    if (set) {
        r = write_gate(absolute);
        return r == FS_OK ? v7_mutate(V7_COMPRESS, data_path(absolute), NULL, 0, 0, NULL, 0, *enabled) : r;
    }
    struct ourfs_v7_volume volume = v7_request();
    return v7_failed ? FS_IO : ourfs_v7_compression(&volume, NULL, data_path(absolute), enabled, false);
}

enum fs_result vfs_data_snapshot_in(const char *root, const char *cwd, const char *source, const char *target)
{
    if (!vfs_data_v7()) { return FS_UNSUPPORTED; }
    char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result result = vfs_resolve_in(root, cwd, source, from, &directory, true);
    if (result != FS_OK) { return result; }
    if (!directory) { return FS_NOT_DIR; }
    result = vfs_prepare_in(root, cwd, target, to);
    if (result != FS_OK) { return result; }
    if (!data_path(from) || !data_path(to)) { return FS_CROSS_DEVICE; }
    if (same(from, "/data")) {
        /* A root tree copy would otherwise publish reserved files under
         * aliases outside the credential, audit and package policies. */
        const char *const reserved[] = {"/.passwd", "/.audit", "/.pkg"};
        for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i) {
            uint64_t bytes;
            result = ourfs_v7_stat(&v7, reserved[i], &directory, &bytes);
            if (result == FS_OK) { return FS_ACCESS; }
            if (result != FS_NOT_FOUND) { return result; }
        }
    }
    result = v7_mutate(V7_SNAPSHOT, data_path(from), data_path(to), 0, 0, NULL, 0, false);
    if (result == FS_OK) { watch_emit(UOS_FS_CREATE, to, NULL); }
    return result;
}

enum fs_result vfs_data_snapshot(const char *cwd, const char *source, const char *target)
{ return vfs_data_snapshot_in("/", cwd, source, target); }

static enum fs_result remove_snapshot(const char *cwd, const char *path, enum v7_operation operation)
{
    if (!vfs_data_v7()) { return FS_UNSUPPORTED; }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve(cwd, path, absolute, &directory);
    if (r != FS_OK) { return r; }
    if (!directory || !data_path(absolute)) { return FS_NOT_DIR; }
    if (kfile_path_busy(absolute, true)) { return FS_BUSY; }
    r = v7_mutate(operation, data_path(absolute), NULL, 0, 0, NULL, 0, false);
    if (r == FS_OK) { watch_emit(UOS_FS_DELETE, absolute, NULL); }
    return r;
}

enum fs_result vfs_data_snapshot_remove(const char *cwd, const char *path)
{ return remove_snapshot(cwd, path, V7_UNSNAPSHOT); }

enum fs_result vfs_data_snapshot_detach(const char *cwd, const char *path)
{ return remove_snapshot(cwd, path, V7_DETACH); }

enum fs_result vfs_data_reclaim(unsigned budget, unsigned *steps)
{
    if (!v7_writable) { return FS_READ_ONLY; }
    if (v7_failed) { return FS_IO; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r = ourfs_v7_reclaim(&v7, work, budget, steps);
    (void)kfree(work);
    if (*steps || r == FS_IO || r == FS_CORRUPT) { ++v7_revision; }
    if (r == FS_IO || r == FS_CORRUPT) { v7_failed = true; }
    return r;
}

enum fs_result vfs_data_trim_step(uint64_t *cursor, uint64_t *discarded)
{
    if (!v7_writable) { return FS_READ_ONLY; }
    if (v7_failed) { return FS_IO; }
    enum fs_result r = ourfs_v7_trim(&v7, cursor, 128, discarded);
    if (r == FS_OK && *cursor == v7.blocks) { *cursor = 0; }
    return r;
}

enum fs_result vfs_data_trim(uint64_t *cursor, uint64_t *discarded)
{
    if (!v7_writable) { return FS_READ_ONLY; }
    if (v7_failed) { return FS_IO; }
    if (!v7.device->discard) { return FS_UNSUPPORTED; }
    enum fs_result r = validate_v7(&v7);
    return r == FS_OK ? ourfs_v7_trim(&v7, cursor, 4096, discarded) : r;
}

enum fs_result vfs_data_quota(const char *path, struct ourfs_v7_quota *info, bool change)
{
    const char *relative = data_path(path);
    if (!vfs_data_v7() || !relative) { return FS_BAD_ARGUMENT; }
    if (v7_failed) { return FS_IO; }
    if (change && !v7_writable) { return FS_READ_ONLY; }
    struct ourfs_v7_mutation *work = change ? kmalloc(sizeof(*work)) : NULL;
    if (change && !work) { return FS_NO_MEMORY; }
    struct ourfs_v7_volume volume = v7_request();
    enum fs_result r = ourfs_v7_quota(&volume, work, relative, info, change);
    if (work) { (void)kfree(work); }
    if (r == FS_IO || r == FS_CORRUPT) {
        v7_failed = true;
        ++v7_revision;
    } else if (change && r == FS_OK) {
        ++v7_revision;
    }
    return r;
}

struct snapshot_blocks {
    unsigned char *set;
};
static void snapshot_block(unsigned inode, uint64_t physical, uint64_t logical, bool data, void *context)
{
    (void)inode;
    (void)logical;
    (void)data;
    struct snapshot_blocks *blocks = context;
    blocks->set[physical / 8] |= (unsigned char)(1u << (physical % 8));
}

enum fs_result vfs_snapshot_report(const char *path)
{
    if (!vfs_data_v7()) { return FS_NOT_READY; }
    struct ourfs_v7_inode_info root;
    enum fs_result r = ourfs_v7_inode_info(&v7, 1, &root);
    if (r != FS_OK) { return r; }
    unsigned total = ourfs_v7_total_inodes(&v7);
    struct ourfs_v7_space space;
    r = ourfs_v7_space_info(&v7, &space);
    if (r != FS_OK) { return r; }
    console_write("Snapshot reclamation pending_inode=");
    console_u64(root.pending);
    console_write(" staging_inode=");
    console_u64(root.stage);
    console_write(" free_blocks=");
    console_u64(space.free);
    console_write("\n");
    unsigned selected = 0;
    if (path) {
        struct fs_metadata info;
        const char *relative = data_path(path);
        r = relative ? ourfs_v7_metadata(&v7, relative, &info) : FS_BAD_ARGUMENT;
        if (r != FS_OK) { return r; }
        selected = (unsigned)info.inode;
        r = ourfs_v7_inode_info(&v7, selected, &root);
        if (r != FS_OK || !root.snapshot) { return r == FS_OK ? FS_BAD_ARGUMENT : r; }
    }
    for (unsigned id = 2; id <= total; ++id) {
        struct ourfs_v7_inode_info entry;
        r = ourfs_v7_inode_info(&v7, id, &entry);
        if (r != FS_OK) { return r; }
        if (entry.snapshot && !entry.detached) {
            console_write("Snapshot inode=");
            console_u64(id);
            console_write(" parent=");
            console_u64(entry.parent);
            console_write(" name=");
            console_write(entry.name);
            console_write("\n");
        }
    }
    if (!selected) { return FS_OK; }
    size_t bytes = (size_t)((v7.blocks - 1) / 8 + 1);
    unsigned char *sets = kmalloc(bytes * 2);
    if (!sets) { return FS_NO_MEMORY; }
    memset(sets, 0, bytes * 2);
    for (unsigned id = 2; id <= total; ++id) {
        bool inside = false;
        unsigned parent = id;
        for (unsigned depth = 0; parent > 1 && depth < total; ++depth) {
            if (parent == selected) {
                inside = true;
                break;
            }
            r = ourfs_v7_inode_info(&v7, parent, &root);
            if (r != FS_OK) { break; }
            parent = (unsigned)root.parent;
        }
        if (r != FS_OK) { break; }
        struct snapshot_blocks marks = {sets + (inside ? 0 : bytes)};
        unsigned failed;
        r = ourfs_v7_inspect(&v7, id, snapshot_block, &marks, &failed);
        if (r != FS_OK) { break; }
    }
    if (r == FS_OK) {
        uint64_t shared = 0, exclusive = 0;
        for (uint64_t block = 0; block < v7.blocks; ++block) {
            unsigned mask = 1u << (block % 8);
            if (!(sets[block / 8] & mask)) { continue; }
            if (sets[bytes + block / 8] & mask) {
                ++shared;
            } else {
                ++exclusive;
            }
        }
        console_write("Snapshot extent blocks shared=");
        console_u64(shared);
        console_write(" exclusive=");
        console_u64(exclusive);
        console_write("\n");
    }
    (void)kfree(sets);
    return r;
}

static const char root_marker[] = "ouros-root-v1\n";

static enum fs_result seed_root_overlay(void)
{
    const char *dirs[] = {"/data/root", "/data/root/etc", "/data/root/home", "/data/root/home/user"};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(*dirs); ++i) {
        enum fs_result r = vfs_mkdir(dirs[i]);
        if (r != FS_OK) { return r; }
    }
    const char *source[] = {"/etc/hostname", "/etc/board"};
    const char *target[] = {"/data/root/etc/hostname", "/data/root/etc/board"};
    for (unsigned i = 0; i < 2; ++i) {
        const char *bytes;
        size_t length;
        enum fs_result r = ramfs_read(0, source[i], &bytes, &length);
        if (r == FS_OK) { r = vfs_write(target[i], bytes, length); }
        if (r != FS_OK) { return r; }
    }
    return vfs_write("/data/root/.ouros-root", root_marker, sizeof(root_marker) - 1);
}

static enum fs_result seed_v7_mount_root(void)
{
    /* These paths were volatile in the overlay profile. Initialize them on
     * disk before publishing the root mount, retaining existing contents. */
    const char *dirs[] = {"/data/root/var", "/data/root/var/log", "/data/root/sys"};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(*dirs); ++i) {
        struct fs_metadata info;
        enum fs_result r = vfs_metadata(dirs[i], &info);
        if (r == FS_NOT_FOUND) {
            r = vfs_mkdir(dirs[i]);
        } else if (r == FS_OK && (info.mode & FS_MODE_TYPE) != FS_MODE_DIR) {
            r = FS_NOT_DIR;
        }
        if (r != FS_OK) { return r; }
    }
    struct fs_metadata info;
    enum fs_result r = vfs_metadata("/data/root/README.txt", &info);
    if (r == FS_NOT_FOUND) {
        static const char contents[] = "Welcome to OurOS. The root filesystem is OurFS v7. /tmp is volatile.\n";
        return vfs_write("/data/root/README.txt", contents, sizeof(contents) - 1);
    }
    return r == FS_OK && (info.mode & FS_MODE_TYPE) != FS_MODE_FILE ? FS_CORRUPT : r;
}

static enum fs_result activate_root(bool pure)
{
    if (root_profile != ROOT_RAM) { return root_profile == (pure ? ROOT_V7 : ROOT_OVERLAY) ? FS_OK : FS_BUSY; }
    if (!vfs_data_v7() || v7_failed || (pure && !(v7.features & OURFS_V7_OWNERS))) { return FS_UNSUPPORTED; }
    struct fs_metadata info;
    enum fs_result r = ourfs_v7_metadata(&v7, "/root", &info);
    bool new_root = r == FS_NOT_FOUND;
    if (!new_root) {
        if (r != FS_OK || (info.mode & FS_MODE_TYPE) != FS_MODE_DIR) { return FS_CORRUPT; }
        if ((v7.features & OURFS_V7_OWNERS) && (info.uid || (info.mode & 0022))) { return FS_ACCESS; }
        if (v7.features & OURFS_V7_OWNERS) {
            r = ourfs_v7_metadata(&v7, "/root/.ouros-root", &info);
            if (r != FS_OK || info.uid || (info.mode & 0022)) { return FS_ACCESS; }
        }
        char stamp[sizeof(root_marker)];
        size_t length;
        r = ourfs_v7_read(&v7, "/root/.ouros-root", 0, stamp, sizeof(stamp), &length);
        if (r != FS_OK || length != sizeof(root_marker) - 1) { return FS_CORRUPT; }
        for (size_t i = 0; i < length; ++i) {
            if (stamp[i] != root_marker[i]) { return FS_CORRUPT; }
        }
        const char *dirs[] = {"/root/etc", "/root/home"};
        for (unsigned i = 0; i < 2; ++i) {
            if (ourfs_v7_metadata(&v7, dirs[i], &info) != FS_OK || (info.mode & FS_MODE_TYPE) != FS_MODE_DIR) {
                return FS_CORRUPT;
            }
        }
    }
    r = vfs_data_enable_writes(false);
    if (r != FS_OK) { return r; }
    if (new_root || pure) {
        unsigned saved_mask = v7_umask;
        v7_umask = 022;
        if (new_root) { r = seed_root_overlay(); }
        if (r == FS_OK && pure) { r = seed_v7_mount_root(); }
        if (r == FS_OK && pure) { r = ramfs_enable_tmpfs(); }
        v7_umask = saved_mask;
        if (r != FS_OK) {
            v7_writable = false;
            return r;
        }
    }
    root_profile = pure ? ROOT_V7 : ROOT_OVERLAY;
    if (pure) { core_mounts[CORE_ROOT].type = VFS_SNAPSHOT; }
    return FS_OK;
}

enum fs_result vfs_root_overlay_enable(void) { return activate_root(false); }
enum fs_result vfs_root_v7_enable(void) { return activate_root(true); }

enum fs_result vfs_mount_data(const struct block_device *device)
{
    if (!device) { return FS_BAD_ARGUMENT; }
    if (vfs_data_mounted()) { return FS_BUSY; }
    if (!data_attempted) {
        data_attempted = true;
        struct block_device tracked = *device;
        tracked.io_stats = &mount_io[CORE_DATA];
        data_mount_result = mount_v7(&tracked);
        if (data_mount_result == FS_UNSUPPORTED) { data_mount_result = data_extents_mount(&extents, &tracked); }
        if (data_mount_result == FS_UNSUPPORTED) { data_mount_result = persist_mount(&data_volume, &tracked); }
    }
    return data_mount_result;
}
enum fs_result vfs_data_sync(void)
{
    if (vfs_data_v7()) { return v7_failed ? FS_IO : FS_OK; }
    if (!extents.generation) { return persist_sync(&data_volume); }
    while (pending_count) {
        enum fs_result r = pending_flush(0);
        if (r != FS_OK) { return r; }
    }
    return data_extents_sync(&extents);
}
enum fs_result vfs_data_enable_writes(bool deferred)
{
    if (vfs_data_v7()) {
        if (v7_failed) { return FS_IO; }
        if (deferred || !(v7.features & OURFS_V7_CHECKED) || !v7_device.write || !v7_device.flush) {
            return FS_UNSUPPORTED;
        }
        v7_writable = true;
        return FS_OK;
    }
    if (!extents.generation) { return FS_UNSUPPORTED; }
    enum fs_result r = data_extents_enable_writes(&extents);
    if (r == FS_OK && !deferred && pending_count) { r = vfs_data_sync(); }
    if (r == FS_OK) { deferred_writes = deferred; }
    return r;
}
/* Rescue swaps in write callbacks only while the synchronous package transaction runs.
 * The mounted volume retains its partition bounds and cache policy. */
enum fs_result vfs_data_rescue_enable(const struct block_device *device)
{
    if (!vfs_data_v7() || v7_writable || v7_device.write || v7_device.flush || !device || !device->write ||
        !device->flush || device->context != v7_device.context || device->read != v7_device.read ||
        device->sectors < v7_device.sectors) {
        return FS_UNSUPPORTED;
    }
    v7_device.write = device->write;
    v7_device.flush = device->flush;
    enum fs_result result = vfs_data_enable_writes(false);
    if (result != FS_OK) { vfs_data_rescue_disable(); }
    return result;
}
void vfs_data_rescue_disable(void)
{
    v7_writable = false;
    v7_device.write = NULL;
    v7_device.flush = NULL;
}
bool vfs_data_failed(void) { return data_volume.failed || extents.failed || v7_failed; }
bool vfs_data_mounted(void) { return data_volume.ready || extents.generation || vfs_data_v7(); }
enum fs_result vfs_data_check(struct persist_report *out) { return persist_check(&data_volume, out); }
enum fs_result vfs_data_extent_check(struct data_extent_report *out) { return data_extents_check(&extents, out); }
enum fs_result vfs_data_history(const char *path, struct persist_path_history *out)
{
    const char *relative = data_path(path);
    if (relative && extents.generation) { return FS_UNSUPPORTED; }
    return relative ? persist_history(&data_volume, relative, out) : FS_INVALID_PATH;
}
enum fs_result vfs_data_recover(const char *source, const char *destination, uint64_t *generation)
{
    const char *from = data_path(source), *to = data_path(destination);
    if (to && vfs_read_only(destination)) { return FS_READ_ONLY; }
    if (extents.generation) { return FS_UNSUPPORTED; }
    return from && to ? persist_recover_previous(&data_volume, from, to, generation) : FS_INVALID_PATH;
}
enum fs_result vfs_data_interruption_test(void)
{
    if (pending_count) { return FS_BUSY; }
    static const char marker[] = "OurOS spare-media cut test v1\n", path[] = "/boot/CUTTEST.TAG";
    char bytes[sizeof(marker)];
    size_t read = 0;
    enum fs_result result = vfs_read(path, 0, bytes, sizeof(bytes), &read);
    if (result != FS_OK || read != sizeof(marker) - 1) { return FS_ACCESS; }
    for (unsigned i = 0; i < read; ++i) {
        if (bytes[i] != marker[i]) { return FS_ACCESS; }
    }
    if (kfile_path_busy("/data/cut32.txt", false)) { return FS_BUSY; }
    return extents.generation ? data_extents_interruption_test(&extents) : persist_interruption_test(&data_volume);
}
enum fs_result vfs_data_export(persist_emit emit, void *context)
{ return extents.generation ? FS_UNSUPPORTED : persist_export(&data_volume, emit, context); }
enum fs_result vfs_data_export_previous(persist_emit emit, void *context)
{ return extents.generation ? FS_UNSUPPORTED : persist_export_previous(&data_volume, emit, context); }
static struct fat32_file restore_source;
struct restore_cursor {
    uint32_t offset;
};
static bool restore_read_at(uint32_t offset, void *buffer, size_t bytes, void *context)
{
    (void)context;
    size_t n = 0;
    return fat32_file_read(&restore_source, offset, buffer, bytes, &n) == FS_OK && n == bytes;
}
static bool restore_read(void *buffer, size_t bytes, void *context)
{
    struct restore_cursor *c = context;
    if (!restore_read_at(c->offset, buffer, bytes, NULL)) { return false; }
    c->offset += (uint32_t)bytes;
    return true;
}
enum fs_result vfs_data_restore(const char *path)
{
    if (extents.generation) { return FS_UNSUPPORTED; }
    /* A fixed boot file source avoids writable path aliases and extra leases;
     * the archive may exceed the general per-file RAM/data bound. */
    struct restore_cursor cursor = {0};
    enum fs_result r = vfs_boot_open(path, &restore_source);
    if (r == FS_OK) {
        r = data_volume.version == 5
            ? persist_restore_extents(&data_volume, restore_source.entry.size, restore_read_at, NULL)
            : persist_restore(&data_volume, restore_source.entry.size, restore_read, &cursor);
    }
    restore_source.ready = false;
    return r;
}
void vfs_data_info(void)
{
    if (vfs_data_v7()) {
        console_write(
            v7_failed         ? "/data: OurFS v7 requires reboot and journal replay; allocation blocks="
                : v7_writable ? "/data: OurFS v7 writable; allocation blocks="
                              : "/data: OurFS v7 read-only; allocation blocks=");
        console_u64(v7.blocks);
        console_write(" inodes=");
        console_u64(ourfs_v7_total_inodes(&v7));
        console_write("\n");
        struct ourfs_v7_space space;
        if (!v7_failed && ourfs_v7_space_info(&v7, &space) == FS_OK) {
            console_write("v7 blocks reserved=");
            console_u64(space.reserved);
            console_write(" allocated=");
            console_u64(space.allocated);
            console_write(" free=");
            console_u64(space.free);
            console_write("\n");
        }
        return;
    }
    if (extents.generation) {
        console_write(
            extents.writable ? "/data: OurOS extents v6 writable; nodes="
                             : "/data: OurOS extents v6 read-only; nodes=");
        console_u64(extents.nodes);
        if (extents.writable) {
            console_write(" max_write_bytes=");
            console_u64(DATA_EXTENT_WRITE_MAX);
        }
        console_write("\npartition_start_lba=");
        console_u64(extents.start);
        console_write(" sectors=");
        console_u64(extents.sectors);
        console_write(" checkpoint=");
        console_u64(extents.slot);
        console_write(" generation=");
        console_u64(extents.generation);
        console_write(" superblocks=");
        console_u64((extents.superblocks & 1) + (extents.superblocks >> 1));
        console_write("/2\n");
        if (deferred_writes) {
            console_write("File write-back: pending_files=");
            console_u64(pending_count);
            console_write(" pending_pages=");
            console_u64(pending_pages());
            console_write("\n");
        }
        if (extents.failed) {
            console_write("Data writes stopped at ");
            console_write(extents.write_phase);
            console_write(". Reboot to select a verified checkpoint.\n");
        }
        return;
    }
    if (!data_volume.ready) {
        console_write("/data: not mounted; datainit requires a supported data partition.\n");
        if (data_attempted) {
            console_write("Data mount phase=");
            console_write(data_volume.mount_phase ? data_volume.mount_phase : "extent probe");
            console_write(" result=");
            console_write(ramfs_error(data_mount_result));
            console_write(" block_result=");
            console_write(block_error(data_volume.mount_io));
            console_write(" last_read_lba=");
            console_u64(data_volume.mount_lba);
            console_write("\nMount failure retained; reboot before retrying. No file writes were accepted.\n");
        }
        return;
    }
    console_write(data_volume.version == 5 ? "/data: OurOS extents v" : "/data: OurOS snapshot v");
    console_u64(data_volume.version);
    console_write(data_volume.version >= 3 ? "; nodes=" : "; files=");
    console_u64(data_volume.files);
    console_write(" max_file_bytes=");
    console_u64(data_volume.file_bytes);
    console_write("; writes=");
    console_write(data_volume.failed ? "failed (reboot required)" : "synchronous");
    console_write("\npartition_start_lba=");
    console_u64(data_volume.start);
    console_write(" sectors=");
    console_u64(data_volume.sectors);
    console_write(" bank=");
    console_u64(data_volume.bank);
    console_write(" generation=");
    console_u64(data_volume.generation);
    console_write(" valid_banks=");
    console_u64(data_volume.valid_banks);
    console_write("\n");
    if (data_volume.failed) {
        console_write("Data update phase=");
        console_write(data_volume.write_phase ? data_volume.write_phase : "unknown");
        console_write(" block_result=");
        console_write(block_error(data_volume.write_io));
        console_write(" last_lba=");
        console_u64(data_volume.write_lba);
        console_write(" readback_mismatch=");
        console_write(data_volume.readback_mismatch ? "yes" : "no");
        console_write("\nUpdate failure retained; capture storageinfo and reboot before further writes.\n");
    }
}
static const char *boot_path(const char *path)
{
    const char *relative = path_suffix(core_mounts[CORE_BOOT].path, path);
    return relative && !*relative ? "/" : relative;
}
static const char *fat_path(const char *path, struct fat32_volume **volume)
{
    const char *relative = boot_path(path);
    *volume = &boot;
    if (relative) { return relative; }
    relative = exchange.ready ? path_suffix(core_mounts[CORE_EXCHANGE].path, path) : NULL;
    if (relative) {
        *volume = &exchange;
        return *relative ? relative : "/";
    }
    relative = removable.ready ? path_suffix(core_mounts[CORE_REMOVABLE].path, path) : NULL;
    if (relative) {
        *volume = &removable;
        return *relative ? relative : "/";
    }
    return NULL;
}
static bool on_fat(const char *path)
{
    struct fat32_volume *volume;
    return fat_path(path, &volume) != NULL;
}
static const char union_root[] = "/overlay", upper_root[] = "/.ouros-overlay";
enum { OVERLAY_NAME_MAX = 12 };
struct overlay_mount {
    struct vfs_mount_ref ref;
    struct overlay_mount *next;
    char upper[sizeof(upper_root) + OVERLAY_NAME_MAX + 1];
};
static struct overlay_mount *overlays;
static char whiteouts[RAMFS_NODES][RAMFS_PATH_MAX];

static struct overlay_mount *overlay_for(const char *path)
{
    for (struct overlay_mount *mount = overlays; mount; mount = mount->next) {
        if (path_suffix(mount->ref.path, path)) { return mount; }
    }
    return NULL;
}
static struct vfs_mount_ref *overlay_reference(const char *path)
{
    struct overlay_mount *mount = overlay_for(path);
    return mount ? &mount->ref : NULL;
}

bool vfs_overlay_mounted(void) { return overlay_for(union_root) != NULL; }

static const char *union_path(const char *path)
{
    const struct overlay_mount *mount = path ? overlay_for(path) : NULL;
    return mount ? path_suffix(mount->ref.path, path) : NULL;
}

static bool joined(char out[RAMFS_PATH_MAX], const char *prefix, const char *suffix)
{
    size_t at = 0;
    while (*prefix && at < RAMFS_PATH_MAX) { out[at++] = *prefix++; }
    while (*suffix && at < RAMFS_PATH_MAX) { out[at++] = *suffix++; }
    if (at == RAMFS_PATH_MAX) { return false; }
    out[at] = 0;
    return true;
}

static bool union_upper(char out[RAMFS_PATH_MAX], const char *path)
{
    const struct overlay_mount *mount = path ? overlay_for(path) : NULL;
    return mount && joined(out, mount->upper, path_suffix(mount->ref.path, path));
}

enum fs_result vfs_overlay_mount_named(const char *name)
{
    if (!boot.ready) { return FS_NOT_READY; }
    if (boot.writable) { return FS_BUSY; }
    size_t bytes = 0;
    if (name) {
        for (; name[bytes]; ++bytes) {
            char c = name[bytes];
            if (bytes == OVERLAY_NAME_MAX || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
                return FS_BAD_ARGUMENT;
            }
        }
        if (!bytes || same(name, "default")) { return FS_BAD_ARGUMENT; }
    }
    char path[RAMFS_PATH_MAX], upper[RAMFS_PATH_MAX];
    (void)joined(path, name ? "/ovl-" : union_root, name ? name : "");
    if (overlay_for(path)) { return FS_BUSY; }
    (void)joined(upper, "/.ouros-overlay/", name ? name : "default");
    struct overlay_mount *mount = kcalloc(1, sizeof(*mount));
    if (!mount) { return FS_NO_MEMORY; }
    if (!overlays) {
        enum fs_result root = ramfs_mkdir(0, upper_root);
        if (root != FS_OK) {
            (void)kfree(mount);
            return root;
        }
    }
    enum fs_result r = ramfs_mkdir(0, upper);
    if (r == FS_OK) {
        r = ramfs_mkdir(0, path);
        if (r != FS_OK) { (void)ramfs_remove(0, upper, true); }
    }
    if (r != FS_OK) {
        if (!overlays) { (void)ramfs_remove(0, upper_root, true); }
        (void)kfree(mount);
        return r;
    }
    mount->ref.type = VFS_OVERLAY;
    memcpy(mount->ref.path, path, name ? sizeof("/ovl-") + bytes : sizeof(union_root));
    memcpy(mount->upper, upper, sizeof("/.ouros-overlay/") + (name ? bytes : sizeof("default") - 1));
    mount->next = overlays;
    overlays = mount;
    return FS_OK;
}
enum fs_result vfs_overlay_mount(void) { return vfs_overlay_mount_named(NULL); }

static unsigned whiteout_slot(const char *path, bool allocate)
{
    unsigned empty = RAMFS_NODES;
    for (unsigned i = 0; i < RAMFS_NODES; ++i) {
        if (whiteouts[i][0]) {
            if (allocate ? same(whiteouts[i], path) : path_suffix(whiteouts[i], path) != NULL) { return i; }
        } else if (empty == RAMFS_NODES) {
            empty = i;
        }
    }
    return allocate ? empty : RAMFS_NODES;
}

static enum fs_result vfs_fat_lookup(struct fat32_volume *volume, const char *path, struct fat32_entry *entry);

static enum fs_result union_lower(const char *path, struct fat32_entry *entry)
{
    const char *suffix = union_path(path);
    if (whiteout_slot(path, false) != RAMFS_NODES) { return FS_NOT_FOUND; }
    return vfs_fat_lookup(&boot, *suffix ? suffix : "/", entry);
}

static enum fs_result union_metadata(const char *path, struct fs_metadata *info)
{
    char upper[RAMFS_PATH_MAX];
    if (!union_upper(upper, path)) { return FS_PATH_TOO_LONG; }
    enum fs_result r = ramfs_metadata(upper, info);
    if (r != FS_NOT_FOUND) { return r; }
    struct fat32_entry lower;
    r = union_lower(path, &lower);
    if (r == FS_OK) {
        *info = (struct fs_metadata){
            .bytes = lower.size, .mode = lower.directory ? FS_MODE_DIR | 0777 : FS_MODE_FILE | 0666, .links = 1};
    }
    return r;
}

static enum fs_result union_parents(char upper[RAMFS_PATH_MAX])
{
    char *p = upper + sizeof(upper_root);
    while (*p && *p != '/') { ++p; }
    for (; *p; ++p) {
        if (*p != '/') { continue; }
        *p = 0;
        struct fs_metadata info;
        enum fs_result r = ramfs_metadata(upper, &info);
        if (r == FS_NOT_FOUND) {
            r = ramfs_mkdir(0, upper);
        } else if (r == FS_OK && (info.mode & FS_MODE_TYPE) != FS_MODE_DIR) {
            r = FS_NOT_DIR;
        }
        *p = '/';
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

static enum fs_result union_copy_up(const char *path, char upper[RAMFS_PATH_MAX])
{
    if (!union_upper(upper, path)) { return FS_PATH_TOO_LONG; }
    struct fs_metadata info;
    enum fs_result r = ramfs_metadata(upper, &info);
    if (r != FS_NOT_FOUND) { return r == FS_OK && (info.mode & FS_MODE_TYPE) == FS_MODE_DIR ? FS_IS_DIR : r; }
    struct fat32_entry lower;
    r = union_lower(path, &lower);
    if (r != FS_OK) { return r; }
    if (lower.directory) { return FS_IS_DIR; }
    if (lower.size > RAMFS_FILE_MAX) { return FS_FILE_TOO_LARGE; }
    unsigned char *bytes = kmalloc(lower.size ? lower.size : 1);
    if (!bytes) { return FS_NO_MEMORY; }
    size_t got = 0;
    r = fat32_read(&boot, &lower, 0, bytes, lower.size, &got);
    if (r == FS_OK && got != lower.size) { r = FS_IO; }
    if (r == FS_OK) { r = union_parents(upper); }
    if (r == FS_OK) { r = ramfs_write(0, upper, (const char *)bytes, got); }
    (void)kfree(bytes);
    return r;
}
enum fs_result vfs_mount_boot(const struct block_device *device) { return vfs_mount_boot_slot(device, 0); }
const struct block_device *vfs_boot_block_device(void) { return boot.ready ? &boot.device : NULL; }
enum fs_result vfs_mount_boot_slot(const struct block_device *device, unsigned partition)
{
    if (boot.ready) { return FS_BUSY; }
    if (!device) { return FS_BAD_ARGUMENT; }
    struct block_device cached = *device;
    cached.cached = true;
    block_cache_reset();
    cached.io_stats = &mount_io[CORE_BOOT];
    return fat32_mount_boot_slot(&boot, &cached, partition);
}
enum fs_result vfs_mount_boot_id(const struct block_device *device, const struct partition_id *id)
{
    if (boot.ready) { return FS_BUSY; }
    if (!device || !id) { return FS_BAD_ARGUMENT; }
    struct block_device cached = *device;
    cached.cached = true;
    cached.io_stats = &mount_io[CORE_BOOT];
    return fat32_mount_id(&boot, &cached, id);
}
bool vfs_boot_mounted(void) { return boot.ready; }
static enum fs_result check_exchange(bool repair)
{
    size_t bytes = fat32_check_workspace(&exchange);
    void *work = bytes ? kvmalloc(bytes) : NULL;
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r = fat32_check(&exchange, work, bytes, repair);
    kfree(work);
    return r;
}

static enum fs_result exchange_writable(void)
{
    if (exchange.writable) { return FS_OK; }
    enum fs_result r = check_exchange(false);
    return r == FS_OK ? fat32_enable_writes(&exchange) : r;
}

static enum fs_result mount_exchange(bool writable)
{
    if (!boot.ready) { return FS_NOT_READY; }
    if (exchange.ready) {
        if (exchange.failed) { return FS_IO; }
        return writable ? exchange_writable() : FS_OK;
    }
    if (kfile_path_busy("/exchange", true)) { return FS_BUSY; }
    int node;
    if (ramfs_lookup(0, "/exchange", &node) != FS_NOT_FOUND) { return FS_EXISTS; }
    struct block_device tracked = boot.device;
    tracked.io_stats = &mount_io[CORE_EXCHANGE];
    enum fs_result result = fat32_mount_exchange(&exchange, &tracked);
    if (result == FS_OK) { result = ramfs_mkdir(0, "/exchange"); }
    if (result != FS_OK) { exchange.ready = false; }
    return result == FS_OK && writable ? exchange_writable() : result;
}
enum fs_result vfs_exchange_mount(void) { return mount_exchange(false); }
enum fs_result vfs_exchange_enable_writes(void) { return mount_exchange(true); }
enum fs_result vfs_exchange_check(bool repair)
{
    if (repair && kfile_path_busy("/exchange", true)) { return FS_BUSY; }
    enum fs_result r = mount_exchange(false);
    return r == FS_OK ? check_exchange(repair) : r;
}

bool vfs_removable_mounted(void) { return removable.ready; }
bool vfs_on_removable(const char *path) { return removable.ready && path && path_suffix("/removable", path); }
enum fs_result vfs_removable_mount(const struct block_device *device, bool writable)
{
    if (!boot.ready || !device || (device->context == boot.device.context && device->read == boot.device.read)) {
        return FS_BAD_ARGUMENT;
    }
    if (removable.ready || kfile_path_busy("/removable", true)) { return FS_BUSY; }
    int node;
    if (ramfs_lookup(0, "/removable", &node) != FS_NOT_FOUND) { return FS_EXISTS; }
    struct block_device tracked = *device;
    tracked.io_stats = &mount_io[CORE_REMOVABLE];
    enum fs_result result = fat32_mount(&removable, &tracked);
    if (result == FS_OK && writable) { result = fat32_enable_writes(&removable); }
    if (result == FS_OK) { result = ramfs_mkdir(0, "/removable"); }
    if (result != FS_OK) { removable = (struct fat32_volume){0}; }
    return result;
}
static enum fs_result removable_unmount(bool lost)
{
    if (!removable.ready) { return FS_NOT_FOUND; }
    if (core_mounts[CORE_REMOVABLE].refs || kfile_path_busy("/removable", true) || directory_busy("/removable")) {
        return FS_BUSY;
    }
    if (lost) {
        block_discard_staged(&removable.device);
    } else if (removable.writable && block_flush(&removable.device) != BLOCK_OK) {
        return FS_IO;
    }
    enum fs_result result = ramfs_remove(0, "/removable", true);
    if (result == FS_OK) {
        block_cache_invalidate(&removable.device, 0, removable.device.sectors);
        removable = (struct fat32_volume){0};
        watch_disconnect("/removable");
    }
    return result;
}
enum fs_result vfs_removable_unmount(void) { return removable_unmount(false); }
enum fs_result vfs_removable_lost(void) { return removable_unmount(true); }
bool vfs_on_boot(const char *canonical) { return canonical && boot.ready && boot_path(canonical); }
enum fs_result vfs_boot_extent(const char *canonical, struct fat32_extent *extent)
{
    const char *path = canonical ? boot_path(canonical) : NULL;
    return path ? fat32_contiguous_extent(&boot, path, extent) : FS_INVALID_PATH;
}
enum fs_result vfs_boot_open(const char *absolute, struct fat32_file *file)
{
    if (file) { file->ready = false; }
    if (!absolute || !file) { return FS_BAD_ARGUMENT; }
    const char *path = boot_path(absolute);
    if (!boot.ready || !path) { return FS_NOT_READY; }
    return fat32_open(&boot, path, file);
}
enum fs_result vfs_boot_plan(const char *absolute, struct fat32_read_plan *plan)
{
    const char *path = absolute ? boot_path(absolute) : NULL;
    return path && boot.ready && !boot.writable ? fat32_plan_open(&boot, path, plan) : FS_NOT_READY;
}
bool vfs_read_only(const char *path)
{
    const struct vfs_virtual_ops *ops = vfs_virtual(path);
    if (ops) {
        struct vfs_virtual_node node;
        return ops->lookup(path, &node) != FS_OK || node.readonly;
    }
    struct fat32_volume *volume;
    return path &&
        ((fat_path(path, &volume) && (!volume->writable || volume->failed)) ||
         (vfs_on_extents(path) && !extents.writable) ||
         (vfs_data_v7() && data_path(path) && (!v7_writable || v7_failed)) || package_locked(path) ||
         security_locked(path));
}
void vfs_boot_info(void)
{
    if (!boot.ready) {
        console_write("/boot: not mounted; run storageinit\n");
        return;
    }
    console_write(
        boot.writable && !boot.failed ? "/boot: FAT32 read-write start_lba=" : "/boot: FAT32 read-only start_lba=");
    console_u64(boot.start);
    console_write(" sectors=");
    console_u64(boot.sectors);
    console_write(" clusters=");
    console_u64(boot.clusters);
    struct block_cache_stats cache = block_cache_stats();
    console_write(" cache_hits=");
    console_u64(cache.hits);
    console_write(" cache_misses=");
    console_u64(cache.misses);
    console_write(" cache_sectors=");
    console_u64(cache.valid);
    console_write("/");
    console_u64(cache.capacity);
    console_write(" cache_pages=");
    console_u64(cache.pages);
    console_write(" read_ahead_batches=");
    console_u64(cache.read_ahead_batches);
    console_write(" read_ahead_sectors=");
    console_u64(cache.read_ahead_sectors);
    console_write(" write_batches=");
    console_u64(cache.write_batches);
    console_write(" write_sectors=");
    console_u64(cache.write_sectors);
    console_write(" dirty_pages=");
    console_u64(cache.dirty_pages);
    console_write(" dirty_sectors=");
    console_u64(cache.dirty_sectors);
    console_write(" peak_dirty_pages=");
    console_u64(cache.peak_dirty_pages);
    console_write("\n");
}
/* Name cache (task 552): positive and negative FAT32 lookups with their
 * directory entries, keyed by volume and path within it, and valid while the
 * volume's namespace generation is unchanged (every directory-entry write
 * raises it). Direct-mapped by a hash of the path. */
enum { NAME_CACHE_SLOTS = 64 };
static struct name_cache_entry {
    const struct fat32_volume *volume;
    uint64_t generation;
    uint32_t hash;
    enum fs_result result;
    struct fat32_entry entry;
    char path[RAMFS_PATH_MAX];
} name_cache[NAME_CACHE_SLOTS];
static bool name_cache_enabled = true;
static uint64_t name_cache_hits, name_cache_misses;
/* V7 lookup checks search permission on every ancestor. Cache the result
 * only for the same effective UID/GID and filesystem revision. */
static struct v7_name_cache_entry {
    uint64_t revision;
    unsigned uid, gid;
    enum fs_result result;
    struct fs_metadata metadata;
    char path[RAMFS_PATH_MAX];
} v7_name_cache[NAME_CACHE_SLOTS];

static uint32_t name_hash(const char *path)
{
    uint32_t hash = 2166136261u;
    while (*path) { hash = (hash ^ (unsigned char)*path++) * 16777619u; }
    return hash;
}

static bool same_path(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static enum fs_result v7_cached_metadata(const char *path, struct fs_metadata *info)
{
    if (v7_failed) { return FS_IO; }
    struct ourfs_v7_volume volume = v7_request();
    uint32_t hash = name_hash(path);
    struct v7_name_cache_entry *entry = &v7_name_cache[hash % NAME_CACHE_SLOTS];
    uint64_t revision = v7_revision;
    if (name_cache_enabled && entry->revision == revision && entry->uid == volume.uid && entry->gid == volume.gid &&
        same_path(entry->path, path)) {
        ++name_cache_hits;
        if (entry->result == FS_OK) { *info = entry->metadata; }
        return entry->result;
    }
    ++name_cache_misses;
    enum fs_result r = ourfs_v7_metadata(&volume, path, info);
    size_t length = 0;
    while (length < sizeof(entry->path) && path[length]) { ++length; }
    if (name_cache_enabled && (r == FS_OK || r == FS_NOT_FOUND) && length < sizeof(entry->path) &&
        revision == v7_revision && !v7_failed) {
        entry->revision = revision;
        entry->uid = volume.uid;
        entry->gid = volume.gid;
        entry->result = r;
        if (r == FS_OK) { entry->metadata = *info; }
        memcpy(entry->path, path, length + 1);
    }
    return r;
}

static enum fs_result vfs_fat_lookup(struct fat32_volume *volume, const char *path, struct fat32_entry *entry)
{
    uint32_t hash = name_hash(path) ^ (uint32_t)(uintptr_t)volume;
    struct name_cache_entry *e = &name_cache[hash % NAME_CACHE_SLOTS];
    if (name_cache_enabled && e->volume == volume && e->generation == volume->generation && e->hash == hash &&
        same_path(e->path, path)) {
        ++name_cache_hits;
        if (e->result == FS_OK) { *entry = e->entry; }
        return e->result;
    }
    ++name_cache_misses;
    uint64_t generation = volume->generation;
    enum fs_result r = fat32_lookup(volume, path, entry);
    size_t length = 0;
    while (path[length] && length < RAMFS_PATH_MAX) { ++length; }
    if (name_cache_enabled && (r == FS_OK || r == FS_NOT_FOUND) && length < RAMFS_PATH_MAX &&
        generation == volume->generation) {
        e->volume = volume;
        e->generation = generation;
        e->hash = hash;
        e->result = r;
        if (r == FS_OK) { e->entry = *entry; }
        memcpy(e->path, path, length + 1);
    }
    return r;
}

void vfs_name_cache_set(bool enabled)
{
    name_cache_enabled = enabled;
    ramfs_name_cache_set(enabled);
    for (unsigned i = 0; i < NAME_CACHE_SLOTS; ++i) {
        name_cache[i].volume = NULL;
        v7_name_cache[i].revision = 0;
    }
}

void vfs_name_cache_stats(bool *enabled, uint64_t *hits, uint64_t *misses)
{
    *enabled = name_cache_enabled;
    ramfs_name_cache_stats(hits, misses);
    *hits += name_cache_hits;
    *misses += name_cache_misses;
}

static enum fs_result stat_path(const char *path, bool *directory)
{
    if (security_locked(path) || (unprivileged() && !package_edit && package_meta(path)) ||
        path_suffix(upper_root, path)) {
        return FS_ACCESS;
    }
    if (union_path(path)) {
        struct fs_metadata info;
        enum fs_result r = union_metadata(path, &info);
        if (r == FS_OK) { *directory = (info.mode & FS_MODE_TYPE) == FS_MODE_DIR; }
        return r;
    }
    const struct vfs_virtual_ops *ops = vfs_virtual(path);
    if (ops) {
        struct vfs_virtual_node node;
        enum fs_result r = ops->lookup(path, &node);
        if (r == FS_OK) { *directory = node.kind == VFS_DIRECTORY; }
        return r;
    }
    const char *dp = data_path(path);
    if (dp) {
        uint64_t size;
        if (vfs_data_v7()) {
            struct fs_metadata info;
            enum fs_result r = v7_cached_metadata(dp, &info);
            if (r == FS_OK) { *directory = (info.mode & FS_MODE_TYPE) == FS_MODE_DIR; }
            return r;
        }
        return extents.generation ? data_extents_stat(&extents, dp, directory, &size)
                                  : persist_stat(&data_volume, dp, directory);
    }
    struct fat32_volume *volume;
    const char *relative = fat_path(path, &volume);
    if (relative && volume->ready) {
        struct fat32_entry entry;
        enum fs_result r = vfs_fat_lookup(volume, relative, &entry);
        if (r == FS_OK) { *directory = entry.directory; }
        return r;
    }
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r != FS_OK) { return r; }
    int ignored;
    r = ramfs_chdir(0, path, &ignored);
    *directory = r == FS_OK;
    return r == FS_NOT_DIR ? FS_OK : r;
}
static bool canonical_absolute(const char *path)
{
    if (*path++ != '/') { return false; }
    while (*path) {
        const char *name = path;
        while (*path && *path != '/') { ++path; }
        size_t length = (size_t)(path - name);
        if (!length || (name[0] == '.' && (length == 1 || (length == 2 && name[1] == '.')))) { return false; }
        if (*path++ == 0) { return true; }
    }
    return false;
}

static enum fs_result resolve(
    const char *root, const char *cwd, const char *path, char *absolute, bool *directory, bool follow,
    bool allow_missing)
{
    if (!cwd || !path || !absolute || !directory) { return FS_BAD_ARGUMENT; }
    size_t input = 0;
    while (input < RAMFS_PATH_MAX && path[input]) { ++input; }
    if (!input) { return FS_INVALID_PATH; }
    if (input == RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
    /* A canonical absolute RAMFS path stays on one filesystem. Its cached
     * full-path lookup already checked ancestor search permissions. Paths
     * that need symlink expansion, normalization or a jailed root continue
     * through the component resolver below. */
    if (name_cache_enabled && !root && root_profile == ROOT_RAM && canonical_absolute(path) &&
        vfs_slice_ramfs(path, false)) {
        struct fs_metadata info;
        enum fs_result r = ramfs_metadata(path, &info);
        if (r == FS_OK && (!follow || (info.mode & FS_MODE_TYPE) != FS_MODE_LINK)) {
            memcpy(absolute, path, input + 1);
            *directory = (info.mode & FS_MODE_TYPE) == FS_MODE_DIR;
            return FS_OK;
        }
        if (r == FS_NOT_FOUND && !allow_missing) { return r; }
    }
    size_t floor = 1;
    if (root) {
        floor = 0;
        while (root[floor]) { ++floor; }
    }
    bool proc = root && *path != '/' && path_suffix("/proc", cwd);
    size_t n = 0;
    unsigned links = 0;
    char expanded[RAMFS_PATH_MAX];
    if (*path != '/') {
        while (n < RAMFS_PATH_MAX && cwd[n]) {
            absolute[n] = cwd[n];
            ++n;
        }
        if (!n || n >= RAMFS_PATH_MAX || absolute[0] != '/') { return FS_INVALID_PATH; }
        if (root && !proc && !path_suffix(root, cwd)) { return FS_ACCESS; }
    } else if (root) {
        memcpy(absolute, root, floor);
        n = floor;
    } else {
        absolute[n++] = '/';
    }
    absolute[n] = '\0';
    bool is_dir;
    enum fs_result r = stat_path(absolute, &is_dir);
    if (r != FS_OK) { return r; }
    const char *p = path;
    while (*p) {
        if (!is_dir) { return FS_NOT_DIR; }
        struct fs_metadata mode;
        if ((vfs_on_extents(absolute) || (root_profile == ROOT_V7 && same(absolute, "/")) ||
             (!on_fat(absolute) && !data_path(absolute) && !vfs_virtual(absolute))) &&
            vfs_metadata(absolute, &mode) == FS_OK && !fs_mode_allows(&mode, 0100)) {
            return FS_ACCESS;
        }
        while (*p == '/') { ++p; }
        if (!*p) { break; }
        size_t containing = n;
        char name[FAT32_NAME_MAX + 1];
        size_t len = 0;
        unsigned limit = on_fat(absolute) ? FAT32_NAME_MAX : RAMFS_NAME_MAX;
        while (*p && *p != '/') {
            if (len == limit) { return FS_NAME_TOO_LONG; }
            name[len++] = *p++;
        }
        name[len] = '\0';
        if (same(name, ".")) { continue; }
        bool parent = same(name, "..");
        if (parent) {
            size_t bottom = proc ? 5 : floor;
            if (proc && n == 5) {
                memcpy(absolute, root, floor);
                n = floor;
                proc = false;
            } else if (n > bottom) {
                while (n > bottom && absolute[n - 1] != '/') { --n; }
                if (n > bottom) { --n; }
            }
            absolute[n] = '\0';
        } else if (root && !proc && n == floor && same(name, "proc")) {
            memcpy(absolute, "/proc", 6);
            n = 5;
            proc = true;
        } else {
            if (n + (n > 1 ? 1 : 0) + len >= RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
            if (n > 1) { absolute[n++] = '/'; }
            for (size_t i = 0; i < len; ++i) { absolute[n++] = name[i]; }
            absolute[n] = '\0';
        }
        struct fat32_volume *volume;
        const char *fat = fat_path(absolute, &volume);
        if (!parent && fat && volume->ready && fat[1]) {
            struct fat32_entry entry;
            r = vfs_fat_lookup(volume, fat, &entry);
            if (r == FS_OK) {
                n -= len;
                size_t canonical = 0;
                while (entry.name[canonical]) { ++canonical; }
                if (canonical >= RAMFS_PATH_MAX - n) { return FS_PATH_TOO_LONG; }
                memcpy(absolute + n, entry.name, canonical + 1);
                n += canonical;
                is_dir = entry.directory;
            }
        } else {
            r = stat_path(absolute, &is_dir);
            const char *suffix = union_path(absolute);
            if (!parent && suffix && *suffix && (r == FS_OK || r == FS_NOT_FOUND)) {
                struct fat32_entry lower;
                if (vfs_fat_lookup(&boot, suffix, &lower) == FS_OK) {
                    size_t canonical = 0;
                    while (lower.name[canonical]) { ++canonical; }
                    const char *name_on_disk = lower.name;
                    if (canonical > RAMFS_NAME_MAX) {
                        canonical = 0;
                        name_on_disk = lower.alias;
                        while (name_on_disk[canonical]) { ++canonical; }
                    }
                    if (canonical >= RAMFS_PATH_MAX - (n - len)) { return FS_PATH_TOO_LONG; }
                    n -= len;
                    memcpy(absolute + n, name_on_disk, canonical + 1);
                    n += canonical;
                    r = stat_path(absolute, &is_dir);
                }
            }
        }
        if (r != FS_OK) {
            const char *tail = p;
            while (*tail == '/') { ++tail; }
            if (r == FS_NOT_FOUND && allow_missing && !*tail && !parent) {
                *directory = false;
                return FS_OK;
            }
            return r;
        }
        if (!parent && !is_dir && !fat && (follow || *p) && vfs_metadata(absolute, &mode) == FS_OK &&
            (mode.mode & FS_MODE_TYPE) == FS_MODE_LINK) {
            if (++links > 40) { return FS_LOOP; }
            char target[RAMFS_PATH_MAX];
            size_t length;
            r = vfs_readlink(absolute, target, sizeof(target) - 1, &length);
            if (r != FS_OK) { return r; }
            size_t remain = 0;
            while (p[remain]) { ++remain; }
            if (!length || length + remain >= sizeof(expanded)) { return FS_PATH_TOO_LONG; }
            for (size_t i = 0; i < length; ++i) {
                if (!target[i]) { return FS_INVALID_PATH; }
            }
            memcpy(target + length, p, remain + 1);
            memcpy(expanded, target, length + remain + 1);
            p = expanded;
            if (target[0] == '/') {
                proc = false;
                n = floor;
                if (root) { memcpy(absolute, root, floor); }
            } else {
                n = containing;
            }
            absolute[n] = 0;
            is_dir = true;
        }
    }
    *directory = is_dir;
    return FS_OK;
}
enum fs_result vfs_resolve(const char *cwd, const char *path, char *absolute, bool *directory)
{ return resolve(NULL, cwd, path, absolute, directory, true, false); }
enum fs_result vfs_lresolve(const char *cwd, const char *path, char *absolute, bool *directory)
{ return resolve(NULL, cwd, path, absolute, directory, false, false); }
enum fs_result
vfs_resolve_in(const char *root, const char *cwd, const char *path, char *absolute, bool *directory, bool follow)
{ return resolve(root, cwd, path, absolute, directory, follow, false); }
enum fs_result vfs_metadata(const char *path, struct fs_metadata *info)
{
    if (!path || !info) { return FS_BAD_ARGUMENT; }
    if (security_locked(path) || (unprivileged() && !package_edit && package_meta(path)) ||
        path_suffix(upper_root, path)) {
        return FS_ACCESS;
    }
    if (union_path(path)) { return union_metadata(path, info); }
    if (vfs_on_extents(path)) { return data_extents_metadata(&extents, data_path(path), info); }
    const char *dp = data_path(path);
    if (dp && (v7.features & OURFS_V7_OWNERS)) { return v7_cached_metadata(dp, info); }
    if (!data_path(path) && !on_fat(path) && !vfs_virtual(path)) { return ramfs_metadata(path, info); }
    const struct vfs_virtual_ops *ops = vfs_virtual(path);
    if (ops) {
        struct vfs_virtual_node node;
        enum fs_result r = ops->lookup(path, &node);
        if (r != FS_OK) { return r; }
        unsigned type = node.kind == VFS_DIRECTORY                             ? FS_MODE_DIR
            : node.kind == VFS_SYMLINK                                         ? FS_MODE_LINK
            : (node.kind == VFS_SNAPSHOT_FILE || node.kind == VFS_REMOTE_FILE) ? FS_MODE_FILE
            : node.block                                                       ? FS_MODE_BLOCK
                                                                               : FS_MODE_CHAR;
        unsigned mode = node.kind == VFS_DIRECTORY ? 0555 : node.readonly ? 0444 : 0666;
        *info = (struct fs_metadata){.bytes = node.bytes, .mode = type | mode, .links = 1};
        return FS_OK;
    }
    bool directory;
    enum fs_result r = stat_path(path, &directory);
    if (r != FS_OK) { return r; }
    uint64_t bytes = 0;
    if (!directory) {
        r = vfs_file_bytes(path, &bytes);
        if (r != FS_OK) { return r; }
    }
    *info = (struct fs_metadata){
        .bytes = bytes,
        .mode = (directory ? FS_MODE_DIR : FS_MODE_FILE) | (vfs_read_only(path) ? 0555 : 0755),
        .links = 1};
    return FS_OK;
}
bool vfs_same_file(const char *a, const char *b)
{
    if (same(a, b)) { return true; }
    if (union_path(a) || union_path(b)) { return false; }
    if (vfs_on_extents(a) != vfs_on_extents(b) || on_fat(a) || on_fat(b) || vfs_virtual(a) || vfs_virtual(b) ||
        (data_path(a) && !vfs_on_extents(a)) || (data_path(b) && !vfs_on_extents(b))) {
        return false;
    }
    struct fs_metadata first, second;
    return vfs_metadata(a, &first) == FS_OK && first.inode && vfs_metadata(b, &second) == FS_OK &&
        first.inode == second.inode;
}
enum fs_result vfs_readlink(const char *path, char *buffer, size_t bytes, size_t *count)
{
    if (vfs_on_extents(path)) { return data_extents_readlink(&extents, data_path(path), buffer, bytes, count); }
    const struct vfs_virtual_ops *ops = vfs_virtual(path);
    if (ops) { return ops->readlink ? ops->readlink(path, buffer, bytes, count) : FS_UNSUPPORTED; }
    if (data_path(path) || on_fat(path)) { return FS_UNSUPPORTED; }
    return ramfs_readlink(path, buffer, bytes, count);
}
enum fs_result vfs_chmod(const char *path, unsigned mode)
{
    enum fs_result gate = write_gate(path);
    if (gate != FS_OK) { return gate; }
    if (vfs_virtual(path)) { return FS_READ_ONLY; }
    if (union_path(path) || path_suffix(upper_root, path)) { return FS_UNSUPPORTED; }
    if (vfs_on_extents(path)) {
        enum fs_result r = vfs_data_sync();
        return r == FS_OK ? data_extents_chmod(&extents, data_path(path), mode) : r;
    }
    if ((v7.features & OURFS_V7_OWNERS) && data_path(path)) {
        return v7_mutate(V7_CHMOD, data_path(path), NULL, mode, 0, NULL, 0, false);
    }
    if (data_path(path) || on_fat(path)) { return FS_UNSUPPORTED; }
    return ramfs_chmod(path, mode);
}
enum fs_result vfs_chown(const char *path, unsigned uid, unsigned gid)
{
    if (unprivileged()) { return FS_ACCESS; }
    enum fs_result gate = write_gate(path);
    if (gate != FS_OK) { return gate; }
    if (vfs_virtual(path)) { return FS_READ_ONLY; }
    if (union_path(path) || path_suffix(upper_root, path)) { return FS_UNSUPPORTED; }
    if (vfs_on_extents(path)) {
        enum fs_result r = vfs_data_sync();
        return r == FS_OK ? data_extents_chown(&extents, data_path(path), uid, gid) : r;
    }
    if ((v7.features & OURFS_V7_OWNERS) && data_path(path)) {
        return v7_mutate(V7_CHOWN, data_path(path), NULL, uid, gid, NULL, 0, false);
    }
    if (data_path(path) || on_fat(path)) { return FS_UNSUPPORTED; }
    return ramfs_chown(path, uid, gid);
}
struct listing {
    ramfs_emit emit;
    void *context;
};
struct overlay_listing {
    ramfs_emit emit;
    void *context;
    const char *path;
};
static void overlay_entry(const char *name, bool directory, size_t bytes, void *context)
{
    struct overlay_listing *l = context;
    for (unsigned i = 0; !directory && i < pending_count; ++i) {
        const char *p = pending[i].path;
        unsigned n = 0;
        while (p[n] && p[n] == l->path[n]) { ++n; }
        if (!l->path[n] && (!p[n] || (p[n] == '/' && same(p + n + 1, name)))) {
            bytes = pending[i].size;
            break;
        }
    }
    l->emit(name, directory, bytes, l->context);
}
static bool fat_entry(const struct fat32_entry *entry, void *context)
{
    struct listing *l = context;
    unsigned n = 0;
    while (n <= RAMFS_NAME_MAX && entry->name[n]) { ++n; }
    l->emit(n > RAMFS_NAME_MAX ? entry->alias : entry->name, entry->directory, entry->size, l->context);
    return true;
}
struct union_listing {
    struct listing list;
    const char *path;
};
static bool union_list_lower(const struct fat32_entry *entry, void *context)
{
    struct union_listing *listing = context;
    char parent[RAMFS_PATH_MAX], child[RAMFS_PATH_MAX], upper[RAMFS_PATH_MAX];
    size_t n = 0;
    while (n <= RAMFS_NAME_MAX && entry->name[n]) { ++n; }
    const char *name = n <= RAMFS_NAME_MAX ? entry->name : entry->alias;
    if (!joined(parent, listing->path, "/") || !joined(child, parent, name) || !union_upper(upper, child)) {
        return true;
    }
    struct fs_metadata info;
    if (whiteout_slot(child, false) == RAMFS_NODES && ramfs_metadata(upper, &info) == FS_NOT_FOUND) {
        listing->list.emit(name, entry->directory, entry->size, listing->list.context);
    }
    return true;
}

static enum fs_result union_list(const char *path, ramfs_emit emit, void *context)
{
    struct fs_metadata info;
    enum fs_result r = union_metadata(path, &info);
    if (r != FS_OK) { return r; }
    const char *suffix = union_path(path);
    char upper[RAMFS_PATH_MAX];
    if (!union_upper(upper, path)) { return FS_PATH_TOO_LONG; }
    if ((info.mode & FS_MODE_TYPE) != FS_MODE_DIR) {
        const char *leaf = path;
        while (*path) {
            if (*path++ == '/') { leaf = path; }
        }
        emit(leaf, false, (size_t)info.bytes, context);
        return FS_OK;
    }
    if (!fs_mode_allows(&info, 0400)) { return FS_ACCESS; }
    r = ramfs_list(0, upper, emit, context);
    if (r != FS_OK && r != FS_NOT_FOUND) { return r; }
    if (whiteout_slot(path, false) != RAMFS_NODES) { return FS_OK; }
    struct fat32_entry lower;
    r = union_lower(path, &lower);
    if (r == FS_NOT_FOUND || (r == FS_OK && !lower.directory)) { return FS_OK; }
    if (r != FS_OK) { return r; }
    struct union_listing listing = {{emit, context}, path};
    return fat32_list(&boot, *suffix ? suffix : "/", union_list_lower, &listing);
}
static void ramfs_public_entry(const char *name, bool directory, size_t bytes, void *context)
{
    struct listing *listing = context;
    if (!same(name, upper_root + 1)) { listing->emit(name, directory, bytes, listing->context); }
}

static void root_layer_entry(const char *name, bool directory, size_t bytes, void *context)
{
    const struct listing *listing = context;
    char path[RAMFS_PATH_MAX];
    if (joined(path, "/", name) && !root_lower(path)) { listing->emit(name, directory, bytes, listing->context); }
}

static void root_base_entry(const char *name, bool directory, size_t bytes, void *context)
{
    char path[RAMFS_PATH_MAX];
    if (joined(path, "/", name) && root_lower(path)) { ramfs_public_entry(name, directory, bytes, context); }
}

static enum fs_result v7_root_list(ramfs_emit emit, void *context)
{
    struct listing listing = {emit, context};
    struct ourfs_v7_volume volume = v7_request();
    if (v7_failed) { return FS_IO; }
    enum fs_result r = ourfs_v7_list(&volume, "/root", root_layer_entry, &listing);
    if (r != FS_OK) { return r; }
    /* Root entries come from V7 plus the explicitly grafted mountpoints.
     * No directory scan of the volatile bootstrap root participates. */
    const char *mountpoints[] = {"boot", "data", "dev", "proc", "tmp", "mnt"};
    for (unsigned i = 0; i < sizeof(mountpoints) / sizeof(*mountpoints); ++i) {
        emit(mountpoints[i], true, 0, context);
    }
    if (exchange.ready) { emit("exchange", true, 0, context); }
    if (removable.ready) { emit("removable", true, 0, context); }
    for (const struct overlay_mount *mount = overlays; mount; mount = mount->next) {
        emit(mount->ref.path + 1, true, 0, context);
    }
    return FS_OK;
}

enum fs_result vfs_list(const char *absolute, ramfs_emit emit, void *context)
{
    if (!absolute || !emit) { return FS_BAD_ARGUMENT; }
    if (security_locked(absolute) || (unprivileged() && !package_edit && package_meta(absolute)) ||
        path_suffix(upper_root, absolute)) {
        return FS_ACCESS;
    }
    if (root_profile == ROOT_V7 && same(absolute, "/")) { return v7_root_list(emit, context); }
    if (union_path(absolute)) { return union_list(absolute, emit, context); }
    const struct vfs_virtual_ops *ops = vfs_virtual(absolute);
    if (ops) { return ops->list(absolute, emit, context); }
    const char *dp = data_path(absolute);
    if (dp) {
        if (vfs_data_v7()) {
            struct ourfs_v7_volume volume = v7_request();
            return v7_failed ? FS_IO : ourfs_v7_list(&volume, dp, emit, context);
        }
        if (!extents.generation) { return persist_list(&data_volume, dp, emit, context); }
        struct fs_metadata info;
        enum fs_result r = data_extents_metadata(&extents, dp, &info);
        if (r != FS_OK) { return r; }
        if ((info.mode & FS_MODE_TYPE) == FS_MODE_DIR && !fs_mode_allows(&info, 0400)) { return FS_ACCESS; }
        if (!pending_count) { return data_extents_list(&extents, dp, emit, context); }
        struct overlay_listing overlay = {emit, context, absolute};
        return data_extents_list(&extents, dp, overlay_entry, &overlay);
    }
    struct fat32_volume *volume;
    const char *path = fat_path(absolute, &volume);
    if (path && volume->ready) {
        struct listing l = {emit, context};
        return fat32_list(volume, path, fat_entry, &l);
    }
    struct listing listing = {emit, context};
    if (root_profile == ROOT_OVERLAY && same(absolute, "/")) {
        struct ourfs_v7_volume volume = v7_request();
        if (v7_failed) { return FS_IO; }
        enum fs_result r = ourfs_v7_list(&volume, "/root", root_layer_entry, &listing);
        return r == FS_OK ? ramfs_list(0, absolute, root_base_entry, &listing) : r;
    }
    return same(absolute, "/") ? ramfs_list(0, absolute, ramfs_public_entry, &listing)
                               : ramfs_list(0, absolute, emit, context);
}
enum fs_result vfs_read(const char *absolute, uint32_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (security_locked(absolute) || (unprivileged() && !package_edit && package_meta(absolute))) { return FS_ACCESS; }
    if (!absolute || !buffer || !count) { return FS_BAD_ARGUMENT; }
    if (path_suffix(upper_root, absolute)) { return FS_ACCESS; }
    char upper[RAMFS_PATH_MAX];
    if (union_path(absolute)) {
        if (!union_upper(upper, absolute)) { return FS_PATH_TOO_LONG; }
        struct fs_metadata info;
        enum fs_result r = ramfs_metadata(upper, &info);
        if (r == FS_NOT_FOUND) {
            struct fat32_entry lower;
            r = union_lower(absolute, &lower);
            return r == FS_OK ? fat32_read(&boot, &lower, offset, buffer, capacity, count) : r;
        }
        if (r != FS_OK) { return r; }
        absolute = upper;
    }
    const struct vfs_virtual_ops *ops = vfs_virtual(absolute);
    if (ops) { return ops->read(absolute, 0, offset, buffer, capacity, count); }
    const char *dp = data_path(absolute);
    if (dp) {
        if (vfs_data_v7()) {
            struct ourfs_v7_volume volume = v7_request();
            return v7_failed ? FS_IO : ourfs_v7_read(&volume, dp, offset, buffer, capacity, count);
        }
        if (extents.generation) {
            struct fs_metadata info;
            enum fs_result r = data_extents_metadata(&extents, dp, &info);
            if (r != FS_OK) { return r; }
            if (!fs_mode_allows(&info, 0400)) { return FS_ACCESS; }
        }
        unsigned i = pending_find(absolute);
        if (i < pending_count) {
            const struct pending_file *f = &pending[i];
            *count = offset < f->size ? f->size - offset : 0;
            if (*count > capacity) { *count = capacity; }
            if (*count) { memcpy(buffer, (const unsigned char *)(uintptr_t)f->physical + offset, *count); }
            return FS_OK;
        }
        return extents.generation ? data_extents_read(&extents, dp, offset, buffer, capacity, count)
                                  : persist_read(&data_volume, dp, offset, buffer, capacity, count);
    }
    struct fat32_volume *volume;
    const char *path = fat_path(absolute, &volume);
    if (path && volume->ready) {
        struct fat32_entry entry;
        enum fs_result r = vfs_fat_lookup(volume, path, &entry);
        if (r != FS_OK) { return r; }
        if (entry.size > VFS_BOOT_FILE_MAX) { return FS_FILE_TOO_LARGE; }
        return fat32_read(volume, &entry, offset, buffer, capacity, count);
    }
    const char *data;
    size_t length;
    enum fs_result r = ramfs_read(0, absolute, &data, &length);
    if (r != FS_OK) { return r; }
    *count = 0;
    if (offset >= length) { return FS_OK; }
    size_t n = length - offset;
    if (n > capacity) { n = capacity; }
    for (size_t i = 0; i < n; ++i) { ((char *)buffer)[i] = data[offset + i]; }
    *count = n;
    return FS_OK;
}
bool vfs_slice_ramfs(const char *path, bool writing)
{
    if (data_path(path) || on_fat(path) || union_path(path) || vfs_virtual(path) || path_suffix(upper_root, path)) {
        return false;
    }
    if (writing) {
        if (watches) { return false; }
    }
    return true;
}
static enum fs_result prepare(const char *root, const char *cwd, const char *path, char *absolute, bool follow)
{
    if (!cwd || !path || !absolute) { return FS_BAD_ARGUMENT; }
    bool dir;
    enum fs_result r = resolve(root, cwd, path, absolute, &dir, follow, true);
    return r == FS_OK ? write_gate(absolute) : r;
}
enum fs_result vfs_prepare_write(const char *cwd, const char *path, char *absolute)
{ return prepare(NULL, cwd, path, absolute, true); }
enum fs_result vfs_prepare_in(const char *root, const char *cwd, const char *path, char *absolute)
{ return prepare(root, cwd, path, absolute, true); }
enum fs_result vfs_link_in(const char *root, const char *cwd, const char *source, const char *target)
{
    char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(root, cwd, source, from, &directory, true);
    if (r != FS_OK) { return r; }
    if (directory) { return FS_IS_DIR; }
    if (package_locked(from)) { return FS_READ_ONLY; }
    r = prepare(root, cwd, target, to, false);
    if (r != FS_OK) { return r; }
    if (union_path(from) || union_path(to)) { return FS_UNSUPPORTED; }
    if (tmpfs_path(from) != tmpfs_path(to)) { return FS_CROSS_DEVICE; }
    if (vfs_on_extents(from) != vfs_on_extents(to) || (data_path(from) != NULL) != (data_path(to) != NULL) ||
        on_fat(from) != on_fat(to) || (vfs_virtual(from) != NULL) != (vfs_virtual(to) != NULL)) {
        return FS_CROSS_DEVICE;
    }
    if (vfs_on_extents(from)) {
        r = vfs_data_sync();
        if (r == FS_OK) { r = data_extents_link(&extents, data_path(from), data_path(to)); }
    } else if (data_path(from) || on_fat(from) || vfs_virtual(from)) {
        return FS_UNSUPPORTED;
    } else {
        r = ramfs_link(from, to);
    }
    if (r == FS_OK) { watch_emit(UOS_FS_CREATE, to, NULL); }
    return r;
}
enum fs_result vfs_link(const char *cwd, const char *source, const char *target)
{ return vfs_link_in(NULL, cwd, source, target); }
enum fs_result vfs_clone_in(const char *root, const char *cwd, const char *source, const char *target)
{
    char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(root, cwd, source, from, &directory, true);
    if (r != FS_OK) { return r; }
    if (directory) { return FS_IS_DIR; }
    r = prepare(root, cwd, target, to, false);
    if (r != FS_OK) { return r; }
    if (vfs_data_v7() && data_path(from) && data_path(to)) {
        r = v7_mutate(V7_CLONE, data_path(from), data_path(to), 0, 0, NULL, 0, false);
        if (r == FS_OK) { watch_emit(UOS_FS_CREATE, to, NULL); }
        return r;
    }
    if (!vfs_on_extents(from) || !vfs_on_extents(to)) { return FS_CROSS_DEVICE; }
    struct fs_metadata info;
    r = vfs_metadata(from, &info);
    if (r != FS_OK) { return r; }
    if (!fs_mode_allows(&info, 0400)) { return FS_ACCESS; }
    r = pending_flush(pending_find(from));
    if (r == FS_OK) { r = data_extents_clone(&extents, data_path(from), data_path(to)); }
    if (r == FS_OK) { watch_emit(UOS_FS_CREATE, to, NULL); }
    return r;
}
enum fs_result vfs_clone(const char *cwd, const char *source, const char *target)
{ return vfs_clone_in(NULL, cwd, source, target); }
enum fs_result vfs_symlink_in(const char *root, const char *cwd, const char *target, const char *path)
{
    char absolute[RAMFS_PATH_MAX];
    enum fs_result r = prepare(root, cwd, path, absolute, false);
    if (r != FS_OK) { return r; }
    if (vfs_on_extents(absolute)) {
        r = data_extents_symlink(&extents, target, data_path(absolute));
    } else if (data_path(absolute) || on_fat(absolute) || vfs_virtual(absolute) || union_path(absolute)) {
        return FS_UNSUPPORTED;
    } else {
        r = ramfs_symlink(target, absolute);
    }
    if (r == FS_OK) { watch_emit(UOS_FS_CREATE, absolute, NULL); }
    return r;
}
enum fs_result vfs_symlink(const char *cwd, const char *target, const char *path)
{ return vfs_symlink_in(NULL, cwd, target, path); }
enum fs_result vfs_write(const char *absolute, const void *bytes, size_t length)
{
    char path[RAMFS_PATH_MAX];
    enum fs_result r = vfs_prepare_write("/", absolute, path);
    if (r != FS_OK) { return r; }
    if (kfile_path_busy(path, false)) { return FS_BUSY; }
    return vfs_replace_open(path, bytes, length);
}
static enum fs_result replace_open(const char *absolute, const void *bytes, size_t length)
{
    if (!absolute || absolute[0] != '/') { return FS_BAD_ARGUMENT; }
    if (path_suffix(upper_root, absolute)) { return FS_ACCESS; }
    const char *suffix = union_path(absolute);
    if (suffix) {
        if (!*suffix) { return FS_IS_DIR; }
        if (length > RAMFS_FILE_MAX) { return FS_FILE_TOO_LARGE; }
        struct fs_metadata info;
        enum fs_result r = union_metadata(absolute, &info);
        if (r == FS_OK && (info.mode & FS_MODE_TYPE) == FS_MODE_DIR) { return FS_IS_DIR; }
        if (r != FS_OK && r != FS_NOT_FOUND) { return r; }
        char upper[RAMFS_PATH_MAX];
        if (!union_upper(upper, absolute)) { return FS_PATH_TOO_LONG; }
        r = union_parents(upper);
        return r == FS_OK ? ramfs_write(0, upper, bytes, length) : r;
    }
    if (vfs_virtual(absolute)) { return FS_READ_ONLY; }
    enum fs_result gate = write_gate(absolute);
    if (gate != FS_OK) { return gate; }
    const char *dp = data_path(absolute);
    struct fat32_volume *volume;
    const char *fat = fat_path(absolute, &volume);
    if (fat) {
        return length > VFS_BOOT_FILE_MAX ? FS_FILE_TOO_LARGE
                                          : fat32_replace(volume, fat, (uint32_t)length, 0, bytes, length, false);
    }
    if (dp && vfs_data_v7()) { return v7_mutate(V7_REPLACE, dp, NULL, length, 0, bytes, length, false); }
    if (dp && extents.generation) {
        enum fs_result r = data_extents_write(&extents, dp, bytes, length, false);
        if (r == FS_OK) { pending_drop(pending_find(absolute)); }
        return r;
    }
    return dp ? persist_write(&data_volume, dp, bytes, length, false) : ramfs_write(0, absolute, bytes, length);
}
enum fs_result vfs_replace_open(const char *absolute, const void *bytes, size_t length)
{
    bool directory;
    bool create = absolute && stat_path(absolute, &directory) == FS_NOT_FOUND;
    enum fs_result r = replace_open(absolute, bytes, length);
    if (r == FS_OK) { watch_emit(create ? UOS_FS_CREATE : UOS_FS_MODIFY, absolute, NULL); }
    return r;
}
static enum fs_result patch_open(const char *absolute, uint32_t size, uint32_t offset, const void *bytes, size_t length)
{
    if (!absolute || absolute[0] != '/') { return FS_BAD_ARGUMENT; }
    if (vfs_virtual(absolute)) { return FS_READ_ONLY; }
    enum fs_result gate = write_gate(absolute);
    if (gate != FS_OK) { return gate; }
    if (tmpfs_path(absolute)) { return ramfs_patch(absolute, size, offset, bytes, length); }
    struct fat32_volume *volume;
    const char *fat = fat_path(absolute, &volume);
    if (fat) {
        return size > VFS_BOOT_FILE_MAX ? FS_FILE_TOO_LARGE
                                        : fat32_replace(volume, fat, size, offset, bytes, length, true);
    }
    const char *path = data_path(absolute);
    if (path && vfs_data_v7()) { return v7_mutate(V7_PATCH, path, NULL, size, offset, bytes, length, false); }
    if (path && extents.generation) {
        if (deferred_writes && !package_edit && !audit_edit) {
            struct fs_metadata info;
            enum fs_result r = data_extents_metadata(&extents, path, &info);
            if (r != FS_OK) { return r; }
            unsigned uid, gid;
            fs_get_identity(&uid, &gid);
            if (info.links == 1 && !uid && !info.uid && !info.gid) {
                return pending_patch(absolute, size, offset, bytes, length);
            }
        }
        enum fs_result r = pending_flush(pending_find(absolute));
        return r == FS_OK ? data_extents_patch(&extents, path, size, offset, bytes, length) : r;
    }
    return path ? persist_patch(&data_volume, path, size, offset, bytes, length) : FS_UNSUPPORTED;
}
enum fs_result vfs_patch_open(const char *absolute, uint32_t size, uint32_t offset, const void *bytes, size_t length)
{
    enum fs_result r = patch_open(absolute, size, offset, bytes, length);
    if (r == FS_OK) { watch_emit(UOS_FS_MODIFY, absolute, NULL); }
    return r;
}
enum fs_result vfs_append_audit(uint32_t offset, const void *bytes, size_t length)
{
    static const char path[] = "/data/.audit";
    if (audit_edit || !length || length > UINT32_MAX - offset) { return FS_BAD_ARGUMENT; }
    uint32_t current = 0;
    audit_edit = true;
    enum fs_result result = vfs_file_size(path, &current);
    bool create = result == FS_NOT_FOUND && !offset;
    if (create) {
        vfs_file_defaults(077, 0);
        result = vfs_write(path, bytes, length);
        vfs_file_defaults(0, 0);
    } else if (result == FS_OK && current == offset) {
        if (vfs_data_v7() || extents.generation || data_volume.version >= 5) {
            result = vfs_patch_open(path, offset + (uint32_t)length, offset, bytes, length);
        } else if (offset + length <= data_volume.file_bytes) {
            unsigned char *contents = kvmalloc(offset + length);
            if (!contents) {
                result = FS_NO_MEMORY;
            } else {
                size_t got;
                result = vfs_read(path, 0, contents, offset, &got);
                if (result == FS_OK) {
                    if (got == offset) {
                        memcpy(contents + offset, bytes, length);
                        result = vfs_write(path, contents, offset + length);
                    } else {
                        result = FS_IO;
                    }
                }
                (void)kfree(contents);
            }
        } else {
            result = FS_FILE_TOO_LARGE;
        }
    } else {
        result = FS_IO;
    }
    audit_edit = false;
    return result;
}
enum fs_result vfs_audit_metadata(struct fs_metadata *metadata)
{
    audit_edit = true;
    enum fs_result result = vfs_metadata("/data/.audit", metadata);
    audit_edit = false;
    return result;
}
enum fs_result vfs_read_audit(uint32_t offset, void *data, size_t length, size_t *got)
{
    audit_edit = true;
    enum fs_result result = vfs_read("/data/.audit", offset, data, length, got);
    audit_edit = false;
    return result;
}
bool vfs_audit_writable(void)
{
    if (!vfs_data_mounted()) { return false; }
    audit_edit = true;
    bool writable = !vfs_read_only("/data/.audit");
    audit_edit = false;
    return writable;
}
static enum fs_result touch(const char *path)
{
    enum fs_result r;
    if (vfs_virtual(path)) { return FS_READ_ONLY; }
    if (kfile_path_busy(path, false)) { return FS_BUSY; }
    const char *dp = data_path(path);
    if (union_path(path)) {
        char upper[RAMFS_PATH_MAX];
        r = union_copy_up(path, upper);
        return r == FS_NOT_FOUND ? replace_open(path, NULL, 0) : r;
    }
    struct fat32_volume *volume;
    const char *fat = fat_path(path, &volume);
    if (fat) {
        struct fat32_entry entry;
        r = vfs_fat_lookup(volume, fat, &entry);
        if (r == FS_OK) { return entry.directory ? FS_IS_DIR : FS_OK; }
        return r == FS_NOT_FOUND ? fat32_replace(volume, fat, 0, 0, NULL, 0, false) : r;
    }
    if (dp && vfs_data_v7()) {
        bool directory;
        uint64_t size;
        struct ourfs_v7_volume volume = v7_request();
        r = ourfs_v7_stat(&volume, dp, &directory, &size);
        return r == FS_NOT_FOUND ? replace_open(path, NULL, 0) : r == FS_OK && directory ? FS_IS_DIR : r;
    }
    if (dp && extents.generation) { return data_extents_write(&extents, dp, NULL, 0, true); }
    return dp ? persist_write(&data_volume, dp, NULL, 0, true) : ramfs_touch(0, path);
}
enum fs_result vfs_touch(const char *absolute)
{
    char path[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_prepare_write("/", absolute, path);
    if (r != FS_OK) { return r; }
    bool create = stat_path(path, &directory) == FS_NOT_FOUND;
    r = touch(path);
    if (r == FS_OK) { watch_emit(create ? UOS_FS_CREATE : UOS_FS_MODIFY, path, NULL); }
    return r;
}
static enum fs_result mkdir_path(const char *path)
{
    enum fs_result r;
    if (vfs_virtual(path)) { return FS_READ_ONLY; }
    if (kfile_path_busy(path, false)) { return FS_BUSY; }
    const char *dp = data_path(path);
    if (union_path(path)) {
        struct fs_metadata info;
        r = union_metadata(path, &info);
        if (r != FS_NOT_FOUND) { return r == FS_OK ? FS_EXISTS : r; }
        char upper[RAMFS_PATH_MAX];
        if (!union_upper(upper, path)) { return FS_PATH_TOO_LONG; }
        r = union_parents(upper);
        return r == FS_OK ? ramfs_mkdir(0, upper) : r;
    }
    if (on_fat(path)) { return FS_UNSUPPORTED; }
    if (dp && vfs_data_v7()) { return v7_mutate(V7_MKDIR, dp, NULL, 0, 0, NULL, 0, false); }
    if (dp && extents.generation) { return data_extents_mkdir(&extents, dp); }
    return dp ? persist_mkdir(&data_volume, dp) : ramfs_mkdir(0, path);
}
enum fs_result vfs_mkdir(const char *absolute)
{
    char path[RAMFS_PATH_MAX];
    enum fs_result r = vfs_prepare_write("/", absolute, path);
    if (r != FS_OK) { return r; }
    r = mkdir_path(path);
    if (r == FS_OK) { watch_emit(UOS_FS_CREATE, path, NULL); }
    return r;
}
static void found_entry(const char *name, bool directory, size_t bytes, void *context)
{
    (void)name;
    (void)directory;
    (void)bytes;
    *(bool *)context = true;
}

static enum fs_result union_remove(const char *path, bool directory)
{
    const char *suffix = union_path(path);
    if (!*suffix) { return FS_BUSY; }
    if (directory) {
        bool has_child = false;
        enum fs_result r = union_list(path, found_entry, &has_child);
        if (r != FS_OK || has_child) { return r == FS_OK ? FS_NOT_EMPTY : r; }
    }
    struct fat32_entry lower;
    bool hide = union_lower(path, &lower) == FS_OK;
    unsigned slot = hide ? whiteout_slot(path, true) : RAMFS_NODES;
    if (hide && slot == RAMFS_NODES) { return FS_NO_NODES; }
    char upper[RAMFS_PATH_MAX];
    if (!union_upper(upper, path)) { return FS_PATH_TOO_LONG; }
    enum fs_result r = ramfs_remove(0, upper, directory);
    if (r != FS_OK && r != FS_NOT_FOUND) { return r; }
    if (hide) { (void)joined(whiteouts[slot], path, ""); }
    return FS_OK;
}
static bool root_mountpoint(const char *path)
{
    if (root_profile == ROOT_RAM) { return false; }
    if (same(path, "/") || same(path, "/data/root")) { return true; }
    return root_profile == ROOT_V7 && (same(path, "/tmp") || same(path, "/mnt"));
}
static enum fs_result remove_path(const char *path, bool directory, bool dir)
{
    if (root_mountpoint(path)) { return FS_BUSY; }
    if (vfs_virtual(path)) { return FS_READ_ONLY; }
    enum fs_result gate = write_gate(path);
    if (gate != FS_OK) { return gate; }
    if (directory && directory_busy(path)) { return FS_BUSY; }
    if (directory ? kfile_path_busy(path, true) : !vfs_on_v7(path) && kfile_unlink_busy(path)) { return FS_BUSY; }
    const char *dp = data_path(path);
    if (union_path(path)) {
        return dir == directory ? union_remove(path, directory) : directory ? FS_NOT_DIR : FS_IS_DIR;
    }
    struct fat32_volume *volume;
    const char *fat = fat_path(path, &volume);
    if (fat) { return directory ? FS_UNSUPPORTED : fat32_unlink(volume, fat); }
    if (dp && vfs_data_v7()) { return v7_mutate(V7_REMOVE, dp, NULL, vfs_v7_file_id(path), 0, NULL, 0, directory); }
    if (dp && extents.generation) {
        enum fs_result r = data_extents_remove(&extents, dp, directory);
        if (r == FS_OK) { pending_drop(pending_find(path)); }
        return r;
    }
    return dp ? persist_remove(&data_volume, dp, directory) : ramfs_remove(0, path, directory);
}
enum fs_result vfs_remove(const char *absolute, bool directory)
{
    char path[RAMFS_PATH_MAX];
    bool dir;
    enum fs_result r = vfs_lresolve("/", absolute, path, &dir);
    if (r != FS_OK) { return r; }
    r = remove_path(path, directory, dir);
    if (r == FS_OK) { watch_emit(UOS_FS_DELETE, path, NULL); }
    return r;
}
struct file_size {
    uint64_t bytes;
    bool seen, bad;
};
static enum fs_result union_move(const char *from, const char *to, bool replace)
{
    struct fs_metadata info;
    enum fs_result r = union_metadata(to, &info);
    if (r == FS_OK && !replace) { return FS_EXISTS; }
    if (r == FS_OK && (info.mode & FS_MODE_TYPE) == FS_MODE_DIR) { return FS_IS_DIR; }
    if (r != FS_OK && r != FS_NOT_FOUND) { return r; }
    struct fat32_entry lower;
    bool hide = union_lower(from, &lower) == FS_OK;
    unsigned slot = hide ? whiteout_slot(from, true) : RAMFS_NODES;
    if (hide && slot == RAMFS_NODES) { return FS_NO_NODES; }
    char upper_from[RAMFS_PATH_MAX], upper_to[RAMFS_PATH_MAX];
    if (!union_upper(upper_to, to)) { return FS_PATH_TOO_LONG; }
    r = union_parents(upper_to);
    if (r != FS_OK) { return r; }
    r = union_copy_up(from, upper_from);
    if (r != FS_OK) { return r; }
    r = replace ? ramfs_publish_file(0, upper_from, upper_to) : ramfs_rename_file(0, upper_from, upper_to);
    if (r == FS_OK && hide) { (void)joined(whiteouts[slot], from, ""); }
    return r;
}

static enum fs_result move_file(const char *from, const char *to, bool replace)
{
    if (root_mountpoint(from) || root_mountpoint(to)) { return FS_BUSY; }
    if (tmpfs_path(from) != tmpfs_path(to)) { return FS_CROSS_DEVICE; }
    enum fs_result r;
    if (vfs_virtual(from) || vfs_virtual(to)) { return FS_READ_ONLY; }
    r = write_gate(from);
    if (r != FS_OK) { return r; }
    r = write_gate(to);
    if (r != FS_OK) { return r; }
    if (on_fat(from) || on_fat(to)) { return on_fat(from) && on_fat(to) ? FS_UNSUPPORTED : FS_CROSS_DEVICE; }
    const char *a = data_path(from), *b = data_path(to);
    if ((a != NULL) != (b != NULL)) { return FS_CROSS_DEVICE; }
    unsigned i = 0;
    while (from[i] && from[i] == to[i]) { ++i; }
    bool identical = !from[i] && !to[i];
    if (!identical && !vfs_on_v7(from) && (kfile_path_busy(from, false) || kfile_path_busy(to, false))) {
        return FS_BUSY;
    }
    if (union_path(from) || union_path(to)) {
        if (overlay_for(from) != overlay_for(to)) { return FS_CROSS_DEVICE; }
        return identical ? FS_OK : union_move(from, to, replace);
    }
    if (a && vfs_data_v7()) {
        unsigned id = vfs_v7_file_id(from);
        r = v7_mutate(V7_RENAME, a, b, vfs_v7_file_id(to), 0, NULL, 0, replace);
        if (r == FS_OK) { kfile_v7_moved(id, to); }
        return r;
    }
    if (a && extents.generation) {
        if (!identical && pending_count) {
            bool target_dir;
            uint64_t target_bytes;
            r = data_extents_stat(&extents, b, &target_dir, &target_bytes);
            if (r == FS_OK && !replace) { return FS_EXISTS; }
            if (r == FS_OK && target_dir) { return FS_IS_DIR; }
            if (r != FS_NOT_FOUND && r != FS_OK) { return r; }
            r = pending_flush(pending_find(from));
            if (r != FS_OK) { return r; }
        }
        r = data_extents_move(&extents, a, b, replace);
        if (r == FS_OK && !identical) { pending_drop(pending_find(to)); }
        return r;
    }
    if (identical) { return a ? persist_rename(&data_volume, a, b) : FS_OK; }
    if (replace) { return a ? persist_publish(&data_volume, a, b) : ramfs_publish_file(0, from, to); }
    return a ? persist_rename(&data_volume, a, b) : ramfs_rename_file(0, from, to);
}
enum fs_result vfs_move_in(const char *root, const char *cwd, const char *source, const char *target, bool replace)
{
    if (!cwd || !source || !target) { return FS_BAD_ARGUMENT; }
    size_t n = 0;
    while (n < RAMFS_PATH_MAX && target[n]) { ++n; }
    if (!n || n == RAMFS_PATH_MAX) { return FS_INVALID_PATH; }
    if (target[n - 1] == '/') { return FS_NOT_DIR; }
    char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(root, cwd, source, from, &directory, false);
    if (r != FS_OK) { return r; }
    if (directory) {
        if (replace || !vfs_on_v7(from)) { return FS_IS_DIR; }
        if (kfile_path_busy(from, true) || directory_busy(from)) { return FS_BUSY; }
    }
    if (vfs_virtual(from)) { return FS_READ_ONLY; }
    r = write_gate(from);
    if (r != FS_OK) { return r; }
    r = prepare(root, cwd, target, to, false);
    if (r != FS_OK) { return r; }
    r = move_file(from, to, replace);
    if (r == FS_OK && !same(from, to)) { watch_emit(UOS_FS_RENAME, from, to); }
    return r;
}
enum fs_result vfs_rename(const char *cwd, const char *source, const char *target)
{ return vfs_move_in(NULL, cwd, source, target, false); }
enum fs_result vfs_publish(const char *cwd, const char *source, const char *target)
{ return vfs_move_in(NULL, cwd, source, target, true); }
static void size_entry(const char *name, bool directory, size_t bytes, void *context)
{
    (void)name;
    struct file_size *s = context;
    if (s->seen || directory) { s->bad = true; }
    s->seen = true;
    s->bytes = bytes;
}
enum fs_result vfs_file_bytes(const char *path, uint64_t *bytes)
{
    if (security_locked(path)) { return FS_ACCESS; }
    if (!path || !bytes) { return FS_BAD_ARGUMENT; }
    *bytes = 0;
    bool directory;
    const struct vfs_virtual_ops *ops = vfs_virtual(path);
    if (ops) {
        struct vfs_virtual_node node;
        enum fs_result r = ops->lookup(path, &node);
        if (r != FS_OK) { return r; }
        if (node.kind == VFS_DIRECTORY) { return FS_IS_DIR; }
        *bytes = node.bytes;
        return FS_OK;
    }
    if (vfs_on_extents(path)) {
        unsigned i = pending_find(path);
        if (i < pending_count) {
            *bytes = pending[i].size;
            return FS_OK;
        }
        uint64_t size;
        enum fs_result r = data_extents_stat(&extents, data_path(path), &directory, &size);
        if (r != FS_OK) { return r; }
        if (directory) { return FS_IS_DIR; }
        *bytes = size;
        return FS_OK;
    }
    if (vfs_data_v7() && data_path(path)) {
        struct fs_metadata info;
        enum fs_result result = v7_cached_metadata(data_path(path), &info);
        if (result != FS_OK) { return result; }
        if ((info.mode & FS_MODE_TYPE) == FS_MODE_DIR) { return FS_IS_DIR; }
        *bytes = info.bytes;
        return FS_OK;
    }
    if (vfs_slice_ramfs(path, false)) {
        struct fs_metadata info;
        enum fs_result result = ramfs_metadata(path, &info);
        if (result != FS_OK) { return result; }
        if ((info.mode & FS_MODE_TYPE) == FS_MODE_DIR) { return FS_IS_DIR; }
        *bytes = info.bytes;
        return FS_OK;
    }
    enum fs_result r = stat_path(path, &directory);
    if (r != FS_OK) { return r; }
    if (directory) { return FS_IS_DIR; }
    /* A FAT32 file's size is in its directory entry, which the name cache
     * holds (task 552); listing the directory would scan it again. */
    struct fat32_volume *volume;
    const char *relative = union_path(path) ? NULL : fat_path(path, &volume);
    if (relative && volume->ready) {
        struct fat32_entry entry;
        r = vfs_fat_lookup(volume, relative, &entry);
        if (r == FS_OK && !entry.directory) { *bytes = entry.size; }
        return r != FS_OK ? r : entry.directory ? FS_IS_DIR : FS_OK;
    }
    struct file_size size = {0};
    r = vfs_list(path, size_entry, &size);
    if (r != FS_OK) { return r; }
    if (!size.seen || size.bad) { return FS_CORRUPT; }
    *bytes = size.bytes;
    return FS_OK;
}
enum fs_result vfs_file_size(const char *path, uint32_t *bytes)
{
    if (!bytes) { return FS_BAD_ARGUMENT; }
    *bytes = 0;
    uint64_t size;
    enum fs_result r = vfs_file_bytes(path, &size);
    if (r != FS_OK) { return r; }
    if (size > UINT32_MAX) { return FS_FILE_TOO_LARGE; }
    *bytes = (uint32_t)size;
    return FS_OK;
}
enum fs_result vfs_volume_info(const char *path, struct vfs_volume_info *out)
{
    if (!path || !out) { return FS_BAD_ARGUMENT; }
    bool dir;
    enum fs_result r = stat_path(path, &dir);
    if (r != FS_OK) { return r; }
    struct vfs_volume_info info = {0};
    const struct vfs_mount_ref *mount = find_virtual_mount(path);
    if (mount) {
        info.type = mount->type;
        info.flags = VFS_VOLATILE | (info.type != VFS_DEV && info.type != VFS_FUSE ? VFS_READONLY : 0);
    } else if (vfs_on_extents(path)) {
        info.type = VFS_SNAPSHOT;
        info.version = 6;
        info.nodes = DATA_EXTENT_NODES;
        info.used = extents.nodes;
        if (extents.writable) {
            info.max_write_bytes = DATA_EXTENT_WRITE_MAX;
        } else {
            info.flags = VFS_READONLY;
        }
    } else if (vfs_data_v7() && data_path(path)) {
        info.type = VFS_SNAPSHOT;
        info.version = 7;
        info.nodes = ourfs_v7_total_inodes(&v7);
        if (v7_writable && !v7_failed) {
            info.max_write_bytes = ourfs_v7_write_limit(&v7);
        } else {
            info.flags = VFS_READONLY;
        }
        if (v7.features & OURFS_V7_OWNERS) { info.flags |= VFS_MODE_BITS; }
    } else if (data_path(path)) {
        info.type = VFS_SNAPSHOT;
        info.version = data_volume.version;
        info.max_write_bytes = data_volume.file_bytes;
        info.nodes = data_volume.files;
        for (unsigned i = 0; i < data_volume.files; ++i) {
            if (data_volume.live[i * 64]) { ++info.used; }
        }
    } else if (on_fat(path)) {
        info.type = VFS_FAT;
        if (vfs_read_only(path)) {
            info.flags = VFS_READONLY;
        } else {
            info.max_write_bytes = VFS_BOOT_FILE_MAX;
        }
    } else {
        struct ramfs_stats s = ramfs_get_stats();
        info.type = VFS_RAM;
        info.flags = VFS_VOLATILE;
        info.max_write_bytes = tmpfs_path(path) ? TMPFS_FILE_MAX : RAMFS_FILE_MAX;
        info.nodes = RAMFS_NODES;
        info.used = s.files + s.directories;
    }
    *out = info;
    return FS_OK;
}

void vfs_visit_mounts(vfs_mount_visitor visit, void *context)
{
    for (unsigned i = CORE_ROOT; i <= CORE_MNT; ++i) {
        const struct vfs_mount_ref *mount = &core_mounts[i];
        if (core_mounted(i)) { visit(context, mount->path, mount->type, mount->refs); }
    }
    for (const struct vfs_mount_ref *mount = virtual_mounts; mount; mount = mount->next) {
        if (mount->ops) { visit(context, mount->path, mount->type, mount->refs); }
    }
    for (const struct overlay_mount *mount = overlays; mount; mount = mount->next) {
        visit(context, mount->ref.path, VFS_OVERLAY, mount->ref.refs);
    }
}
