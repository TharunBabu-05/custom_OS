/* Owned file descriptions. Checked v7 and pinned RAMFS readers retain inode
 * identity while files are open. Other backends retain their pathname lease. */
#include "kfile.h"
#include "vfs.h"
#include "page_cache.h"
#include "console.h"
#include "heap.h"
#include "memory.h"
#include "user_abi.h"
#include "fuse.h"
#include "net_wire.h"
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "smp_lock.h"
#include "cpu.h"
#include "smp.h"
#include "io_lock_order.h"
#endif
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "tunnel.h"
#endif
struct description {
    uint64_t offset, length; /* 64-bit through the descriptor layer (task 555) */
    unsigned flags, refs, mappings, slot;
    char path[RAMFS_PATH_MAX];
    struct fat32_read_plan *plan;
    struct inode *ram_inode;
    struct vfs_mount_ref *mount;
    void *snapshot;
    unsigned char *checked_page;
    uint64_t checked_revision, checked_offset;
    uint32_t checked_bytes;
    unsigned kind, v7_inode;
    uint64_t stage_revision;
    bool plan_attempted, writeback_failed, staged, sealed;
};
struct descriptor {
    uint64_t owner, token;
    struct description *file;
    unsigned flags;
    bool mapping;
};
enum { TABLE_LIMIT = UOS_AARCH64_FILE_HANDLES, TOKEN_BITS = 7 };
enum { FILE_SLAB_SLOTS = 16 };
struct file_table_slab {
    struct descriptor handles[FILE_SLAB_SLOTS];
    struct description files[FILE_SLAB_SLOTS];
};
static struct file_table_slab initial_slab;
static struct file_table_slab *slabs[TABLE_LIMIT / FILE_SLAB_SLOTS] = {&initial_slab};
static unsigned table_slots = FILE_SLAB_SLOTS;
_Static_assert(TABLE_LIMIT == (1 << TOKEN_BITS), "file token slot encoding");

static struct descriptor *handle_at(unsigned i) { return &slabs[i / FILE_SLAB_SLOTS]->handles[i % FILE_SLAB_SLOTS]; }
static struct description *description_at(unsigned i)
{ return &slabs[i / FILE_SLAB_SLOTS]->files[i % FILE_SLAB_SLOTS]; }

static bool reserve_slots(unsigned count)
{
    unsigned needed = kfile_count() + count;
    if (needed > TABLE_LIMIT) { return false; }
    while (table_slots < needed) {
        struct file_table_slab *slab = kmalloc(sizeof(*slab));
        if (!slab) { return false; }
        *slab = (struct file_table_slab){0};
        slabs[table_slots / FILE_SLAB_SLOTS] = slab;
        table_slots += FILE_SLAB_SLOTS;
    }
    return true;
}
static void trim_slots(void)
{
    while (table_slots > FILE_SLAB_SLOTS) {
        unsigned start = table_slots - FILE_SLAB_SLOTS;
        for (unsigned i = start; i < table_slots; ++i) {
            if (handle_at(i)->token || description_at(i)->refs) { return; }
        }
        (void)kfree(slabs[start / FILE_SLAB_SLOTS]);
        slabs[start / FILE_SLAB_SLOTS] = NULL;
        table_slots = start;
    }
}
enum { LOCK_LIMIT = 96, LOCK_WAIT_LIMIT = 64 };
struct file_lock {
    struct description *file;
    uint64_t owner, first, end;
    unsigned mode;
};
struct lock_wait {
    struct file_lock request;
    uint64_t token;
};
static struct file_lock locks[LOCK_LIMIT];
static struct lock_wait lock_waits[LOCK_WAIT_LIMIT];
static uint64_t generation = 1;
static bool operating;
static unsigned char scratch[VFS_FILE_MAX];
static void (*resize_pages)(const void *, uint32_t);
void kfile_set_page_resize(void (*resize)(const void *, uint32_t)) { resize_pages = resize; }
static void *(*resident_page)(const void *, uint64_t, bool *);
static enum fs_result (*sync_pages)(const void *, uint64_t, uint64_t, uint32_t);
void kfile_set_page_lookup(void *(*lookup_page)(const void *, uint64_t, bool *)) { resident_page = lookup_page; }
void kfile_set_page_sync(enum fs_result (*writeback)(const void *, uint64_t, uint64_t, uint32_t))
{ sync_pages = writeback; }

static bool same_description_inode(const struct description *a, const struct description *b)
{
    if (a->v7_inode || b->v7_inode) { return a->v7_inode && a->v7_inode == b->v7_inode; }
    if (a->ram_inode && b->ram_inode) { return a->ram_inode == b->ram_inode; }
    if (a->ram_inode) { return ramfs_pin_at(a->ram_inode, b->path); }
    if (b->ram_inode) { return ramfs_pin_at(b->ram_inode, a->path); }
    return vfs_same_file(a->path, b->path);
}

static struct description *mapping_file(struct description *file)
{
    if (file->mappings) { return file; }
    if (file->kind != VFS_REGULAR) { return NULL; }
    for (unsigned i = 0; i < table_slots; ++i) {
        if (description_at(i)->mappings && same_description_inode(file, description_at(i))) {
            return description_at(i);
        }
    }
    return NULL;
}
static void wipe(void *p, size_t n)
{
    volatile unsigned char *out = p;
    while (n--) { *out++ = 0; }
}
static void copy(void *d, const void *s, size_t n) { __builtin_memcpy(d, s, n); }
static struct descriptor *lookup(uint64_t owner, uint64_t token)
{
    if (!owner || !token) { return NULL; }
    unsigned slot = token & (TABLE_LIMIT - 1);
    if (slot < table_slots) {
        struct descriptor *fd = handle_at(slot);
        if (fd->owner == owner && fd->token == token) { return fd; }
    }
    for (unsigned i = 0; i < table_slots; ++i) {
        if (handle_at(i)->owner == owner && handle_at(i)->token == token) { return handle_at(i); }
    }
    return NULL;
}
enum { ACCESS = KFILE_READ | KFILE_WRITE };
static unsigned free_slot(void)
{
    for (unsigned i = 0; i < table_slots; ++i) {
        if (!handle_at(i)->token) { return i; }
    }
    return TABLE_LIMIT;
}
static uint64_t install(unsigned slot, uint64_t owner, struct description *file, unsigned flags)
{
    uint64_t token = (generation << TOKEN_BITS) | slot;
    generation = generation == ((uint64_t)INT64_MAX >> TOKEN_BITS) ? 0 : generation + 1;
    *handle_at(slot) = (struct descriptor){owner, token, file, flags, false};
    ++file->refs;
    return token;
}
static void release_range_locks(const struct descriptor *fd)
{
    for (unsigned i = 0; i < LOCK_LIMIT; ++i) {
        struct file_lock *lock = &locks[i];
        if (lock->file && !(lock->mode & UOS_LOCK_WHOLE) && lock->owner == fd->owner &&
            same_description_inode(lock->file, fd->file)) {
            *lock = (struct file_lock){0};
        }
    }
    for (unsigned i = 0; i < LOCK_WAIT_LIMIT; ++i) {
        if (lock_waits[i].request.owner == fd->owner && lock_waits[i].token == fd->token) {
            lock_waits[i] = (struct lock_wait){0};
        }
    }
}
bool kfile_v7_pinned(unsigned id)
{
    if (id) {
        for (unsigned i = 0; i < table_slots; ++i) {
            if (description_at(i)->refs && description_at(i)->v7_inode == id) { return true; }
        }
    }
    return false;
}
void kfile_v7_moved(unsigned id, const char *path)
{
    if (!id) { return; }
    for (unsigned i = 0; i < table_slots; ++i) {
        struct description *file = description_at(i);
        if (file->refs && file->v7_inode == id) {
            size_t n = 0;
            do {
                file->path[n] = path[n];
            } while (path[n++]);
        }
    }
}
static void close_descriptor(struct descriptor *fd)
{
    release_range_locks(fd);
    if (fd->mapping) { --fd->file->mappings; }
    if (!--fd->file->refs) {
        if (net_equal((const uint8_t *)fd->file->path, (const uint8_t *)"/dev/fuse", sizeof("/dev/fuse"))) {
            fuse_cancel(fd->owner);
        }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (net_equal((const uint8_t *)fd->file->path, (const uint8_t *)"/dev/tun0", sizeof("/dev/tun0"))) {
            tunnel_release(fd->owner);
        }
#endif
        for (unsigned i = 0; i < LOCK_LIMIT; ++i) {
            if (locks[i].file == fd->file) { locks[i] = (struct file_lock){0}; }
        }
        (void)kfree(fd->file->plan);
        (void)kfree(fd->file->snapshot);
        (void)kfree(fd->file->checked_page);
        ramfs_unpin(fd->file->ram_inode);
        vfs_mount_drop(fd->file->mount);
        unsigned id = fd->file->v7_inode;
        wipe(fd->file, sizeof(*fd->file));
        if (id && !kfile_v7_pinned(id)) { vfs_v7_drop_inode(id); }
    }
    wipe(fd, sizeof(*fd));
}

static bool lock_overlaps(const struct file_lock *a, const struct file_lock *b)
{
    return a->file && ((a->mode ^ b->mode) & UOS_LOCK_WHOLE) == 0 && a->first < b->end && b->first < a->end &&
        same_description_inode(a->file, b->file);
}
static bool lock_same_owner(const struct file_lock *a, const struct file_lock *b)
{ return (a->mode & UOS_LOCK_WHOLE) ? a->file == b->file : a->owner == b->owner; }
static bool lock_conflicts(const struct file_lock *held, const struct file_lock *request)
{
    return lock_overlaps(held, request) && !lock_same_owner(held, request) &&
        ((held->mode | request->mode) & UOS_LOCK_EXCLUSIVE);
}

static struct lock_wait *lock_wait_slot(uint64_t owner)
{
    if (!owner) { return NULL; }
    for (unsigned i = 0; i < LOCK_WAIT_LIMIT; ++i) {
        if (lock_waits[i].request.owner == owner) { return &lock_waits[i]; }
    }
    return NULL;
}
void kfile_lock_cancel(uint64_t owner)
{
    struct lock_wait *wait = lock_wait_slot(owner);
    if (wait) { *wait = (struct lock_wait){0}; }
}

_Static_assert(LOCK_WAIT_LIMIT <= 64, "lock wait visited mask");
static bool lock_cycle(const struct file_lock *request, uint64_t origin, uint64_t *visited);
static bool lock_reaches(uint64_t actor, uint64_t origin, uint64_t *visited)
{
    if (actor == origin) { return true; }
    const struct lock_wait *wait = lock_wait_slot(actor);
    if (!wait) { return false; }
    uint64_t bit = UINT64_C(1) << (unsigned)(wait - lock_waits);
    if (*visited & bit) { return false; }
    *visited |= bit;
    return lock_cycle(&wait->request, origin, visited);
}
static bool lock_cycle(const struct file_lock *request, uint64_t origin, uint64_t *visited)
{
    for (unsigned i = 0; i < LOCK_LIMIT; ++i) {
        const struct file_lock *held = &locks[i];
        if (!lock_conflicts(held, request)) { continue; }
        if (!(held->mode & UOS_LOCK_WHOLE)) {
            if (lock_reaches(held->owner, origin, visited)) { return true; }
            continue;
        }
        for (unsigned j = 0; j < table_slots; ++j) {
            if (handle_at(j)->token && handle_at(j)->file == held->file &&
                lock_reaches(handle_at(j)->owner, origin, visited)) {
                return true;
            }
        }
    }
    return false;
}

static int64_t lock_apply(const struct file_lock *request)
{
    struct file_lock edit[LOCK_LIMIT] = {0};
    unsigned count = 0;
    for (unsigned i = 0; i < LOCK_LIMIT; ++i) {
        struct file_lock held = locks[i];
        if (!held.file) { continue; }
        if (!lock_overlaps(&held, request) || !lock_same_owner(&held, request)) {
            if (count == LOCK_LIMIT) { return UOS_ENOSPC; }
            edit[count++] = held;
            continue;
        }
        if (held.first < request->first) {
            if (count == LOCK_LIMIT) { return UOS_ENOSPC; }
            edit[count] = held;
            edit[count++].end = request->first;
        }
        if (request->end < held.end) {
            if (count == LOCK_LIMIT) { return UOS_ENOSPC; }
            edit[count] = held;
            edit[count++].first = request->end;
        }
    }
    if (request->mode & (UOS_LOCK_SHARED | UOS_LOCK_EXCLUSIVE)) {
        if (count == LOCK_LIMIT) { return UOS_ENOSPC; }
        edit[count] = *request;
    }
    copy(locks, edit, sizeof(edit));
    return 0;
}

static bool lock_blocked(const struct file_lock *request)
{
    if (!(request->mode & (UOS_LOCK_SHARED | UOS_LOCK_EXCLUSIVE))) { return false; }
    for (unsigned i = 0; i < LOCK_LIMIT; ++i) {
        if (lock_conflicts(&locks[i], request)) { return true; }
    }
    return false;
}

int64_t kfile_lock_begin(uint64_t owner, uint64_t token, const struct uos_file_lock *args)
{
    struct descriptor *fd = lookup(owner, token);
    if (!fd || fd->file->kind) { return UOS_EBADF; }
    bool whole = (args->mode & UOS_LOCK_WHOLE) != 0;
    if (args->mode > (UOS_LOCK_EXCLUSIVE | UOS_LOCK_WHOLE) ||
        (args->mode & (UOS_LOCK_EXCLUSIVE | UOS_LOCK_SHARED)) == (UOS_LOCK_EXCLUSIVE | UOS_LOCK_SHARED) ||
        args->timeout_ms > UOS_WAIT_MAX_MS || (whole && (args->first || args->length)) || args->first == UINT64_MAX ||
        args->length > UINT64_MAX - args->first) {
        return UOS_ERROR;
    }
    struct file_lock request = {
        fd->file, owner, args->first, args->length ? args->first + args->length : UINT64_MAX, args->mode};
    if (!lock_blocked(&request)) { return lock_apply(&request); }
    if (!args->timeout_ms) { return UOS_EAGAIN; }
    uint64_t visited = 0;
    if (lock_cycle(&request, owner, &visited)) { return UOS_EDEADLK; }
    for (unsigned i = 0; i < LOCK_WAIT_LIMIT; ++i) {
        if (!lock_waits[i].token) {
            lock_waits[i] = (struct lock_wait){request, token};
            return UOS_EAGAIN;
        }
    }
    return UOS_ENOSPC;
}
int64_t kfile_lock_retry(uint64_t owner)
{
    struct lock_wait *wait = lock_wait_slot(owner);
    if (!wait || !lookup(owner, wait->token)) { return UOS_EBADF; }
    if (lock_blocked(&wait->request)) {
        uint64_t visited = 0;
        return lock_cycle(&wait->request, owner, &visited) ? UOS_EDEADLK : UOS_EAGAIN;
    }
    return lock_apply(&wait->request);
}
static struct kfile_status status_of(const struct descriptor *fd)
{
    const struct description *f = fd->file;
    return (struct kfile_status){f->length, f->offset, (fd->flags & ACCESS) | (f->flags & KFILE_APPEND)};
}
static bool file_at(const struct description *f, const char *path)
{
    if (f->v7_inode) { return f->v7_inode == vfs_v7_file_id(path); }
    return f->ram_inode ? ramfs_pin_at(f->ram_inode, path) : vfs_same_file(path, f->path);
}
static void publish_length(const char *path, uint32_t length)
{
    for (unsigned i = 0; i < table_slots; ++i) {
        if (description_at(i)->refs && file_at(description_at(i), path)) { description_at(i)->length = length; }
    }
}
static bool conflict(const char *path, unsigned flags)
{
    if (vfs_on_v7(path)) { return false; }
    bool writer = (flags & KFILE_WRITE) != 0;
    for (unsigned i = 0; i < table_slots; ++i) {
        if (description_at(i)->refs && (writer || (description_at(i)->flags & KFILE_WRITE)) &&
            file_at(description_at(i), path)) {
            return true;
        }
    }
    return false;
}
bool kfile_path_busy(const char *path, bool directory)
{
    if (!path) { return false; }
    for (unsigned i = 0; i < table_slots; ++i) {
        if (!description_at(i)->refs) { continue; }
        if (file_at(description_at(i), path)) { return true; }
        if (directory && description_at(i)->v7_inode) {
            /* Snapshots and data repair must not delete open descendants.
             * The original pathname may have moved since open. */
            if (vfs_on_v7(path) || (path[0] == '/' && !path[1])) { return true; }
            continue;
        }
        if (directory &&
            (!description_at(i)->ram_inode || ramfs_pin_at(description_at(i)->ram_inode, description_at(i)->path))) {
            if (path[0] == '/' && !path[1]) { return true; }
            size_t n = 0;
            while (path[n] && path[n] == description_at(i)->path[n]) { ++n; }
            if (!path[n] && description_at(i)->path[n] == '/') { return true; }
        }
    }
    return false;
}
bool kfile_unlink_busy(const char *path)
{
    for (unsigned i = 0; i < table_slots; ++i) {
        const struct description *f = description_at(i);
        if (!f->refs || !file_at(f, path)) { continue; }
        if (!f->ram_inode || f->mappings) { return true; }
        for (unsigned j = 0; j < LOCK_LIMIT; ++j) {
            if (locks[j].file == f) { return true; }
        }
    }
    return false;
}
enum fs_result
kfile_open_in(uint64_t owner, const char *root, const char *cwd, const char *path, unsigned flags, uint64_t *handle)
{
    if (handle) { *handle = 0; }
    if (!owner || !cwd || !path || !handle || !(flags & (KFILE_READ | KFILE_WRITE)) ||
        (flags &
         ~(KFILE_READ | KFILE_WRITE | KFILE_CREATE | KFILE_TRUNC | KFILE_EXCL | KFILE_APPEND | KFILE_CLOEXEC |
           KFILE_DIRECT | KFILE_STAGE)) ||
        ((flags & KFILE_STAGE) && (flags & (ACCESS | KFILE_CREATE | KFILE_TRUNC)) != (KFILE_WRITE | KFILE_CREATE)) ||
        ((flags & (KFILE_CREATE | KFILE_TRUNC | KFILE_APPEND)) && !(flags & KFILE_WRITE)) ||
        ((flags & KFILE_EXCL) && !(flags & KFILE_CREATE))) {
        return FS_BAD_ARGUMENT;
    }
    if (operating) { return FS_BUSY; }
    operating = true;
    enum fs_result r = FS_NO_HANDLES;
    unsigned slot = reserve_slots(1) ? free_slot() : TABLE_LIMIT;
    if (slot == TABLE_LIMIT || !generation) { goto out; }
    struct description *f = NULL;
    unsigned file_slot = 0;
    for (; file_slot < table_slots; ++file_slot) {
        if (!description_at(file_slot)->refs) {
            f = description_at(file_slot);
            break;
        }
    }
    if (!f) { goto out; }
    char absolute[RAMFS_PATH_MAX];
    bool directory = false, missing = false;
    if (flags & KFILE_EXCL) {
        r = vfs_resolve_in(root, cwd, path, absolute, &directory, false);
        if (r == FS_OK) {
            r = FS_EXISTS;
            goto out;
        }
        if (r != FS_NOT_FOUND) { goto out; }
    }
    r = vfs_resolve_in(root, cwd, path, absolute, &directory, true);
    if (r == FS_NOT_FOUND && (flags & KFILE_CREATE)) {
        size_t n = 0;
        while (n < RAMFS_PATH_MAX && path[n]) { ++n; }
        if (!n || n == RAMFS_PATH_MAX) {
            r = FS_INVALID_PATH;
            goto out;
        }
        if (path[n - 1] == '/') {
            r = FS_NOT_DIR;
            goto out;
        }
        r = vfs_prepare_in(root, cwd, path, absolute);
        missing = r == FS_OK;
    }
    if (r != FS_OK) { goto out; }
    if (!missing && (flags & KFILE_EXCL)) {
        r = FS_EXISTS;
        goto out;
    }
    if (!missing && directory) {
        r = FS_IS_DIR;
        goto out;
    }
    const struct vfs_virtual_ops *ops = vfs_virtual(absolute);
    struct vfs_virtual_node virtual_node = {0};
    if (ops) {
        if (flags & (KFILE_CREATE | KFILE_TRUNC | KFILE_APPEND)) {
            r = FS_READ_ONLY;
            goto out;
        }
        r = ops->lookup(absolute, &virtual_node);
        if (r != FS_OK) { goto out; }
        r = ops->open(absolute, owner, flags & ACCESS);
        if (r != FS_OK) { goto out; }
    }
    if ((flags & KFILE_WRITE) && vfs_write_denied(absolute)) {
        r = FS_ACCESS;
        goto out;
    }
    if ((flags & KFILE_WRITE) && vfs_read_only(absolute)) {
        r = FS_READ_ONLY;
        goto out;
    }
    if (!missing && !ops && !vfs_on_boot(absolute)) {
        struct fs_metadata info;
        r = vfs_metadata(absolute, &info);
        if (r != FS_OK) { goto out; }
        unsigned access = (flags & KFILE_READ ? 0400 : 0) | (flags & KFILE_WRITE ? 0200 : 0);
        if (!fs_mode_allows(&info, access)) {
            r = FS_ACCESS;
            goto out;
        }
    }
    if (!ops && conflict(absolute, flags)) {
        r = FS_BUSY;
        goto out;
    }
    uint64_t bytes = 0;
    void *snapshot = NULL;
    if (ops) {
        if (virtual_node.kind == VFS_SNAPSHOT_FILE) {
            uint32_t snapshot_bytes;
            r = ops->snapshot(absolute, &snapshot, &snapshot_bytes);
            if (r != FS_OK) { goto out; }
            bytes = snapshot_bytes;
        } else {
            if (virtual_node.bytes > UINT32_MAX) {
                r = FS_FILE_TOO_LARGE;
                goto out;
            }
            bytes = (uint32_t)virtual_node.bytes;
        }
    } else if (!missing) {
        r = vfs_file_bytes(absolute, &bytes);
        if (r != FS_OK) { goto out; }
        if (bytes > UINT32_MAX && !vfs_on_v7(absolute)) {
            r = FS_FILE_TOO_LARGE;
            goto out;
        }
    }
    uint32_t read_limit = vfs_on_boot(absolute) ? VFS_BOOT_FILE_MAX : 65536;
    if (!ops &&
        ((bytes > read_limit && !vfs_on_extents(absolute) && !vfs_on_v7(absolute)) ||
         ((flags & KFILE_WRITE) && bytes > vfs_write_limit(absolute)))) {
        r = FS_FILE_TOO_LARGE;
        goto out;
    }
    unsigned staged_inode = 0;
    if (flags & KFILE_STAGE) {
        if (!missing && kfile_path_busy(absolute, false)) {
            r = FS_BUSY;
            goto out;
        }
        r = vfs_v7_stage_output(absolute, (flags & KFILE_APPEND) != 0, &staged_inode, &bytes);
        if (r != FS_OK) { goto out; }
    } else if (missing || (flags & KFILE_TRUNC)) {
        r = vfs_replace_open(absolute, "", 0);
        if (r != FS_OK) { goto out; }
        bytes = 0;
        if (vfs_on_v7(absolute)) {
            publish_length(absolute, 0);
            if (resize_pages) {
                for (unsigned i = 0; i < table_slots; ++i) {
                    struct description *mapped = description_at(i);
                    if (mapped->mappings && file_at(mapped, absolute)) { resize_pages(mapped, 0); }
                }
            }
        }
    }
    f->offset = 0;
    f->length = bytes;
    f->snapshot = snapshot;
    f->kind = virtual_node.kind;
    if (!ops && !(flags & KFILE_WRITE) && vfs_slice_ramfs(absolute, false)) { f->ram_inode = ramfs_pin_read(absolute); }
    f->flags = flags & (KFILE_READ | KFILE_WRITE | KFILE_APPEND | KFILE_DIRECT);
    size_t n = 0;
    do {
        f->path[n] = absolute[n];
    } while (absolute[n++]);
    f->v7_inode = staged_inode ? staged_inode : vfs_v7_file_id(absolute);
    f->staged = staged_inode != 0;
    f->stage_revision = staged_inode && !missing ? vfs_v7_revision() : 0;
    f->slot = file_slot;
    f->mount = vfs_mount_hold(absolute);
    *handle = install(slot, owner, f, flags & (ACCESS | KFILE_CLOEXEC));
    r = FS_OK;
out:
    operating = false;
    if (r != FS_OK) { trim_slots(); }
    return r;
}
enum fs_result kfile_open(uint64_t owner, const char *cwd, const char *path, unsigned flags, uint64_t *handle)
{ return kfile_open_in(owner, NULL, cwd, path, flags, handle); }
enum fs_result kfile_snapshot(uint64_t owner, const void *data, uint32_t bytes, uint64_t *handle)
{
    if (!owner || !data || !bytes || !handle) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    unsigned slot = reserve_slots(1) ? free_slot() : TABLE_LIMIT;
    if (slot == TABLE_LIMIT || !generation) { return FS_NO_HANDLES; }
    for (unsigned i = 0; i < table_slots; ++i) {
        struct description *file = description_at(i);
        if (file->refs) { continue; }
        void *snapshot = kmalloc(bytes);
        if (!snapshot) {
            trim_slots();
            return FS_NO_MEMORY;
        }
        copy(snapshot, data, bytes);
        *file = (struct description){
            .length = bytes, .flags = KFILE_READ, .snapshot = snapshot, .kind = VFS_SNAPSHOT_FILE, .slot = i};
        *handle = install(slot, owner, file, KFILE_READ | KFILE_CLOEXEC);
        return FS_OK;
    }
    return FS_NO_HANDLES;
}
static void index_boot_file(struct description *f)
{
    if (f->plan_attempted || !vfs_on_boot(f->path)) { return; }
    f->plan_attempted = true;
    struct fat32_read_plan *plan = kmalloc(sizeof(*plan));
    if (!plan) { return; }
    if (vfs_boot_plan(f->path, plan) == FS_OK && plan->bytes == f->length) {
        f->plan = plan;
    } else {
        (void)kfree(plan);
    }
}
/* Only the boot CPU fills this cache. Boot files are immutable for the
 * lifetime of the mount. VM faults and ELF loading both read through here. */
enum { BOOT_CACHE_PAGES = 16 };
static struct boot_cache_page {
    char path[RAMFS_PATH_MAX];
    uint64_t generation;
    uint32_t offset, bytes;
    unsigned char data[PAGE_SIZE];
} boot_pages[BOOT_CACHE_PAGES];
static unsigned boot_next;
static uint64_t boot_hits, boot_fills;

void kfile_boot_cache_stats(uint64_t *hits, uint64_t *fills)
{
    *hits = boot_hits;
    *fills = boot_fills;
}

static struct boot_cache_page *boot_page_find(const struct description *f, uint32_t base, uint64_t generation)
{
    for (unsigned i = 0; i < BOOT_CACHE_PAGES; ++i) {
        if (boot_pages[i].bytes && boot_pages[i].generation == generation && boot_pages[i].offset == base &&
            net_equal((const unsigned char *)boot_pages[i].path, (const unsigned char *)f->path, sizeof(f->path))) {
            return &boot_pages[i];
        }
    }
    return NULL;
}
static enum fs_result
boot_page_fill(const struct description *f, uint32_t base, uint64_t generation, struct boot_cache_page **filled)
{
    struct boot_cache_page *page = &boot_pages[boot_next++ % BOOT_CACHE_PAGES];
    page->bytes = 0;
    size_t expected = f->length - base, received;
    if (expected > PAGE_SIZE) { expected = PAGE_SIZE; }
    enum fs_result r = fat32_plan_read(f->plan, base, page->data, expected, &received, false);
    if (r != FS_OK) { return r; }
    if (received != expected) { return FS_IO; }
    copy(page->path, f->path, sizeof(page->path));
    page->generation = generation;
    page->offset = base;
    page->bytes = (uint32_t)received;
    ++boot_fills;
    *filled = page;
    return FS_OK;
}
static enum fs_result
read_boot_cached(const struct description *f, uint64_t offset, void *out, size_t bytes, size_t *got)
{
    if (f->plan->volume->device.check_media) {
        return fat32_plan_read(f->plan, (uint32_t)offset, out, bytes, got, false);
    }
    uint64_t media_generation = block_cache_generation();
    *got = 0;
    while (*got < bytes) {
        uint32_t at = (uint32_t)(offset + *got), base = at & ~(uint32_t)(PAGE_SIZE - 1);
        struct boot_cache_page *page = boot_page_find(f, base, media_generation);
        if (!page) {
            enum fs_result r = boot_page_fill(f, base, media_generation, &page);
            if (r != FS_OK) { return r; }
        } else {
            ++boot_hits;
        }
        size_t part = page->bytes - (at - base);
        if (part > bytes - *got) { part = bytes - *got; }
        copy((unsigned char *)out + *got, page->data + (at - base), part);
        *got += part;
    }
    return FS_OK;
}
/* Sequential readers on worker CPUs find the next pages already cached, so
 * one brokered read serves the following READ_AHEAD_BYTES locally. */
enum { READ_AHEAD_BYTES = 16384 };
_Static_assert(READ_AHEAD_BYTES / PAGE_SIZE < BOOT_CACHE_PAGES, "read-ahead must not cycle the boot cache");
static void warm_boot_pages(const struct description *f, uint64_t end)
{
    if (!f->plan || f->plan->volume->device.check_media || !end) { return; }
    uint64_t media_generation = block_cache_generation();
    uint32_t base = (uint32_t)((end - 1) & ~(uint64_t)(PAGE_SIZE - 1)) + PAGE_SIZE;
    for (unsigned i = 0; i < READ_AHEAD_BYTES / PAGE_SIZE - 1 && base < f->length; ++i, base += PAGE_SIZE) {
        struct boot_cache_page *page = boot_page_find(f, base, media_generation);
        if (!page && boot_page_fill(f, base, media_generation, &page) != FS_OK) { return; }
    }
}
/* Workers only copy from pages the boot CPU filled before this round. */
static bool boot_page_peek(const struct description *f, uint64_t offset, void *buffer, size_t bytes)
{
    if (!f->plan || f->plan->volume->device.check_media) { return false; }
    uint32_t base = (uint32_t)(offset & ~(uint64_t)(PAGE_SIZE - 1));
    const struct boot_cache_page *page = boot_page_find(f, base, block_cache_generation());
    if (!page || offset - base > page->bytes || bytes > page->bytes - (offset - base)) { return false; }
    copy(buffer, page->data + (offset - base), bytes);
    return true;
}
/* A read window is published only after the boot CPU has checked it through
 * v7. Workers never call the disk driver or populate a cache window. */
static bool checked_read(const struct description *file, uint64_t offset, void *buffer, size_t bytes)
{
    if (!file->checked_page || file->checked_revision != vfs_v7_revision() || offset < file->checked_offset ||
        offset - file->checked_offset > file->checked_bytes ||
        bytes > file->checked_bytes - (offset - file->checked_offset)) {
        return false;
    }
    copy(buffer, file->checked_page + (offset - file->checked_offset), bytes);
    return true;
}

static void warm_checked_page(struct description *file, uint64_t offset, size_t bytes)
{
    if (!file->v7_inode || vfs_data_failed()) { return; }
    uint64_t base = offset & ~(uint64_t)(PAGE_SIZE - 1);
    if (file->checked_page && file->checked_revision == vfs_v7_revision() && offset >= file->checked_offset &&
        offset - file->checked_offset <= file->checked_bytes &&
        bytes <= file->checked_bytes - (offset - file->checked_offset)) {
        return;
    }
    if (!file->checked_page) { file->checked_page = kmalloc(READ_AHEAD_BYTES); }
    if (!file->checked_page) { return; }
    size_t count = 0;
    file->checked_revision = 0;
    uint64_t available = file->length > base ? file->length - base : 0;
    count = available > READ_AHEAD_BYTES ? READ_AHEAD_BYTES : (size_t)available;
    if (count && !page_cache_read(file->v7_inode, file->length, base, file->checked_page, count) &&
        vfs_v7_read_inode(file->v7_inode, base, file->checked_page, READ_AHEAD_BYTES, &count) != FS_OK) {
        count = 0;
    }
    if (count) {
        file->checked_offset = base;
        file->checked_bytes = (uint32_t)count;
        file->checked_revision = vfs_v7_revision();
    }
}
static enum fs_result
read_at(uint64_t owner, uint64_t handle, void *buffer, size_t capacity, uint64_t offset, bool positioned, size_t *count)
{
    if (count) { *count = 0; }
    if (!count || (!buffer && capacity)) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    if (!(fd->flags & KFILE_READ)) { return FS_ACCESS; }
    struct description *f = fd->file;
    if (!positioned) { offset = f->offset; }
    if (f->kind == VFS_STREAM_DEVICE || f->kind == VFS_SEEK_DEVICE || f->kind == VFS_REMOTE_FILE) {
        if (positioned && f->kind == VFS_STREAM_DEVICE) { return FS_UNSUPPORTED; }
        if (f->kind == VFS_REMOTE_FILE) {
            if (offset >= f->length) { return FS_OK; }
            if (capacity > f->length - offset) { capacity = f->length - (size_t)offset; }
        }
        if (!capacity) { return FS_OK; }
        operating = true;
        enum fs_result r = vfs_virtual(f->path)->read(f->path, owner, offset, buffer, capacity, count);
        operating = false;
        if (r == FS_OK && !positioned && f->kind != VFS_STREAM_DEVICE) { f->offset += (uint32_t)*count; }
        return r;
    }
    if (!capacity || offset >= f->length) { return FS_OK; }
    uint64_t available = f->length - offset;
    size_t n = available > capacity ? capacity : (size_t)available;
    size_t actual = 0;
    if (f->kind == VFS_SNAPSHOT_FILE) {
        copy(buffer, (const unsigned char *)f->snapshot + offset, n);
        if (!positioned) { f->offset += (uint32_t)n; }
        *count = n;
        return FS_OK;
    }
    struct description *mapped = resident_page ? mapping_file(f) : NULL;
    operating = true;
    index_boot_file(f);
    bool direct = (f->flags & KFILE_DIRECT) != 0;
    if (!mapped && !direct && n <= PAGE_SIZE) { warm_checked_page(f, offset, n); }
    enum fs_result r = FS_OK;
    while (actual < n) {
        uint64_t at = offset + actual, base = at & ~(uint64_t)(PAGE_SIZE - 1);
        bool dirty;
        const unsigned char *cached = mapped ? resident_page(mapped, base, &dirty) : NULL;
        size_t part = n - actual, got;
        if (mapped && part > PAGE_SIZE - (at - base)) { part = (size_t)(PAGE_SIZE - (at - base)); }
        unsigned char *out = (unsigned char *)buffer + actual;
        if (cached) {
            copy(out, cached + (at - base), part);
            got = part;
        } else if (!mapped && checked_read(f, at, out, part)) {
            got = part;
        } else {
            if (f->ram_inode) {
                r = ramfs_read_pin(f->ram_inode, (uint32_t)at, out, part, &got);
            } else if (f->plan) {
                r = read_boot_cached(f, at, out, part, &got);
            } else if (f->v7_inode) {
                if (!direct && page_cache_read(f->v7_inode, f->length, at, out, part)) {
                    got = part;
                } else {
                    r = vfs_v7_read_inode(f->v7_inode, at, out, part, &got);
                }
            } else {
                r = vfs_read(f->path, (uint32_t)at, out, part, &got);
            }
            if (r != FS_OK || got != part) { break; }
        }
        actual += got;
    }
    if (r == FS_OK && !mapped && actual == n) { warm_boot_pages(f, offset + n); }
    operating = false;
    /* Pinned length and backend contracts require an exact read before EOF.
     * Unexpected shortening must not silently advance the application's cursor. */
    if (r != FS_OK) { return r; }
    if (actual != n) { return FS_IO; }
    if (!positioned) { f->offset += actual; }
    *count = actual;
    return FS_OK;
}
enum fs_result kfile_read(uint64_t owner, uint64_t handle, void *buffer, size_t capacity, size_t *count)
{ return read_at(owner, handle, buffer, capacity, 0, false, count); }
enum fs_result
kfile_pread(uint64_t owner, uint64_t handle, void *buffer, size_t capacity, uint64_t offset, size_t *count)
{ return read_at(owner, handle, buffer, capacity, offset, true, count); }
bool kfile_immutable_boot(uint64_t owner, uint64_t handle)
{
    const struct descriptor *fd = lookup(owner, handle);
    return fd && fd->file->kind == VFS_REGULAR && vfs_on_boot(fd->file->path);
}

bool kfile_take_mapping_page(uint64_t owner, uint64_t pin, uint64_t offset, uint64_t *physical)
{
    const struct descriptor *fd = lookup(owner, pin);
    if (operating || !fd || !fd->mapping || !(fd->flags & KFILE_READ) || !fd->file->v7_inode ||
        (fd->file->flags & KFILE_DIRECT) || vfs_data_failed()) {
        return false;
    }
    operating = true;
    bool ready = page_cache_take(fd->file->v7_inode, fd->file->length, offset, physical);
    operating = false;
    return ready;
}
bool kfile_regular(uint64_t owner, uint64_t handle)
{
    const struct descriptor *fd = lookup(owner, handle);
    return fd && fd->file->kind == VFS_REGULAR;
}
#if defined(__aarch64__) && !__STDC_HOSTED__
static struct smp_lock cursor_locks[TABLE_LIMIT];
static enum io_lock_rank cursor_previous[SMP_LOCK_SLOTS];
static struct smp_lock namespace_lock;
#endif
static bool cursor_enter(const struct description *file)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    return smp_io_lock_acquire(&cursor_locks[file->slot], IO_CURSOR, &cursor_previous[smp_current_slot()]);
#else
    (void)file;
    return true;
#endif
}
static void cursor_leave(const struct description *file)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    smp_io_lock_release(&cursor_locks[file->slot], IO_CURSOR, cursor_previous[smp_current_slot()]);
#else
    (void)file;
#endif
}

static bool namespace_enter(unsigned *prior)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    enum io_lock_rank saved;
    if (!smp_io_lock_acquire(&namespace_lock, IO_NAMESPACE, &saved)) { return false; }
    *prior = saved;
#else
    *prior = 0;
#endif
    return true;
}

static void namespace_leave(unsigned prior)
{
#if defined(__aarch64__) && !__STDC_HOSTED__
    smp_io_lock_release(&namespace_lock, IO_NAMESPACE, (enum io_lock_rank)prior);
#else
    (void)prior;
#endif
}
bool kfile_slice_stat(uint64_t owner, uint64_t handle, struct kfile_status *status)
{
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd || !cursor_enter(fd->file)) { return false; }
    bool ok = kfile_stat(owner, handle, status) == FS_OK;
    cursor_leave(fd->file);
    return ok;
}
/* Worker-local read outcomes (task 528), counted from any CPU. */
enum {
    LOCAL_HIT,
    LOCAL_BUSY,
    LOCAL_HANDLE,
    LOCAL_MAPPED,
    LOCAL_SOURCE,
    LOCAL_LOCK,
    LOCAL_PLAN,
    LOCAL_REVISION,
    LOCAL_WINDOW,
    LOCAL_RAMFS,
    LOCAL_OUTCOMES
};
static uint64_t local_reads[LOCAL_OUTCOMES];
static bool local_outcome(unsigned outcome)
{
    __atomic_fetch_add(&local_reads[outcome], 1, __ATOMIC_RELAXED);
    return outcome == LOCAL_HIT;
}

bool kfile_cached_read(
    uint64_t owner, uint64_t handle, void *buffer, size_t capacity, uint64_t offset, bool positioned,
    bool ramfs_allowed, size_t *count)
{
    if (!count || (!buffer && capacity)) { return false; }
    *count = 0;
    if (operating) { return local_outcome(LOCAL_BUSY); }
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd || !(fd->flags & KFILE_READ)) { return local_outcome(LOCAL_HANDLE); }
    struct description *file = fd->file;
    if (resident_page) {
        for (unsigned i = 0; i < table_slots; ++i) {
            if (description_at(i)->mappings) { return local_outcome(LOCAL_MAPPED); }
        }
    }
    bool ramfs = ramfs_allowed && file->kind == VFS_REGULAR && vfs_slice_ramfs(file->path, false);
    if (!file->plan && !file->snapshot && !file->checked_page && !ramfs) { return local_outcome(LOCAL_SOURCE); }
    if (!cursor_enter(file)) { return local_outcome(LOCAL_LOCK); }
    if (!positioned) { offset = file->offset; }
    bool ok = true;
    unsigned miss = LOCAL_WINDOW;
    if (offset < file->length && capacity) {
        uint64_t available = file->length - offset;
        if (capacity > available) { capacity = (size_t)available; }
        if (file->snapshot) {
            copy(buffer, (const unsigned char *)file->snapshot + offset, capacity);
            *count = capacity;
        } else if (ramfs) {
            unsigned prior;
            ok = namespace_enter(&prior);
            miss = LOCAL_RAMFS;
            if (ok) {
                enum fs_result r = file->ram_inode
                    ? ramfs_read_pin(file->ram_inode, (uint32_t)offset, buffer, capacity, count)
                    : vfs_read(file->path, (uint32_t)offset, buffer, capacity, count);
                ok = r == FS_OK && *count == capacity;
                namespace_leave(prior);
            }
        } else if (file->plan) {
            ok = boot_page_peek(file, offset, buffer, capacity);
            if (ok) {
                *count = capacity;
            } else {
                ok = fat32_plan_read(file->plan, (uint32_t)offset, buffer, capacity, count, true) == FS_OK;
            }
            miss = LOCAL_PLAN;
        } else {
            ok = checked_read(file, offset, buffer, capacity);
            miss = file->checked_revision != vfs_v7_revision() ? LOCAL_REVISION : LOCAL_WINDOW;
            if (ok) { *count = capacity; }
        }
    }
    if (ok && !positioned) { file->offset += *count; }
    cursor_leave(file);
    return local_outcome(ok ? LOCAL_HIT : miss);
}
bool kfile_slice_seek(
    uint64_t owner, uint64_t handle, int64_t delta, enum kfile_whence whence, uint32_t *position,
    enum fs_result *result)
{
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd ||
        (!fd->file->plan && !fd->file->snapshot &&
         !(fd->file->kind == VFS_REGULAR && vfs_slice_ramfs(fd->file->path, false))) ||
        !cursor_enter(fd->file)) {
        return false;
    }
    *result = kfile_seek(owner, handle, delta, whence, position);
    cursor_leave(fd->file);
    return true;
}
bool kfile_slice_write(
    uint64_t owner, uint64_t handle, const void *buffer, size_t length, uint64_t offset, bool positioned,
    uint64_t timestamp)
{
    const struct descriptor *fd = lookup(owner, handle);
    if (operating || !fd || !(fd->flags & KFILE_WRITE) || fd->mapping || fd->file->mappings ||
        fd->file->kind != VFS_REGULAR || !vfs_slice_ramfs(fd->file->path, true) || vfs_read_only(fd->file->path) ||
        !cursor_enter(fd->file)) {
        return false;
    }
    struct description *file = fd->file;
    if (!positioned) { offset = (file->flags & KFILE_APPEND) ? file->length : file->offset; }
    unsigned prior;
    bool ok = false;
    if (offset <= file->length && length <= file->length - offset && namespace_enter(&prior)) {
        ok = ramfs_slice_patch(file->path, file->length, (uint32_t)offset, buffer, length, timestamp);
        namespace_leave(prior);
    }
    if (ok && !positioned) { file->offset = (uint32_t)(offset + length); }
    cursor_leave(file);
    return ok;
}

static bool slice_tmp_path(const char *path)
{
    static const char prefix[] = "/tmp/";
    for (unsigned i = 0; i < sizeof(prefix) - 1; ++i) {
        if (path[i] != prefix[i]) { return false; }
    }
    for (const char *part = path + sizeof(prefix) - 1; *part;) {
        const char *end = part;
        while (*end && *end != '/') { ++end; }
        if (part == end || (part[0] == '.' && (end - part == 1 || (end - part == 2 && part[1] == '.'))) ||
            (*end && !end[1])) {
            return false;
        }
        part = *end ? end + 1 : end;
    }
    return true;
}

bool kfile_slice_path_stat(const char *path, struct uos_entry *entry)
{
    unsigned prior;
    if (!slice_tmp_path(path) || !vfs_slice_ramfs(path, false) || !namespace_enter(&prior)) { return false; }
    struct fs_metadata info;
    bool ok = ramfs_metadata(path, &info) == FS_OK && (info.mode & FS_MODE_TYPE) != FS_MODE_LINK;
    if (ok) {
        bool dir = (info.mode & FS_MODE_TYPE) == FS_MODE_DIR;
        *entry = (struct uos_entry){.bytes = dir ? 0 : info.bytes, .type = dir ? UOS_DIRECTORY : UOS_FILE};
    }
    namespace_leave(prior);
    return ok;
}

bool kfile_slice_namespace(
    const char *path, uint64_t call, const char *data, size_t bytes, unsigned mask, uint64_t timestamp,
    enum fs_result *result)
{
    if (!slice_tmp_path(path)) { return false; }
    unsigned uid, gid, prior;
    fs_get_identity(&uid, &gid);
    if (uid || !vfs_slice_ramfs(path, true) || vfs_read_only(path) || !namespace_enter(&prior)) { return false; }
    if (call == UOS_SYS_MKDIR) {
        *result = ramfs_mkdir_at(0, path, mask, timestamp);
    } else if (call == UOS_SYS_REPLACE) {
        int node;
        *result = ramfs_lookup(0, path, &node);
        if (*result != FS_NOT_FOUND) {
            namespace_leave(prior);
            return false;
        }
        *result = ramfs_write_at(0, path, data, bytes, mask, timestamp);
    } else {
        *result = kfile_unlink_busy(path) ? FS_BUSY : ramfs_remove(0, path, false);
    }
    namespace_leave(prior);
    /* Let VFS resolve non-RAMFS parents and supply existing error policy. */
    return *result == FS_OK || *result == FS_EXISTS || *result == FS_BUSY;
}

/* The caller holds the write lease and has checked the final length. Only
 * advance the cached length after the filesystem publishes the new bytes. */
static enum fs_result
replace_bytes(struct description *f, uint64_t bytes, uint64_t offset, const void *buffer, size_t length)
{
    if (f->sealed || (f->stage_revision && f->stage_revision != vfs_v7_revision())) { return FS_BUSY; }
    operating = true;
    if (f->v7_inode) {
        enum fs_result r = vfs_v7_patch_inode(f->v7_inode, f->path, bytes, offset, buffer, length);
        if (r == FS_OK) {
            if (f->stage_revision) { f->stage_revision = vfs_v7_revision(); }
            for (unsigned i = 0; i < table_slots; ++i) {
                struct description *other = description_at(i);
                if (other->refs && other->v7_inode == f->v7_inode) { other->length = bytes; }
            }
        } else if (r == FS_IO || r == FS_CORRUPT) {
            for (unsigned i = 0; i < table_slots; ++i) {
                struct description *other = description_at(i);
                if (other->refs && other->v7_inode == f->v7_inode) { other->writeback_failed = true; }
            }
        }
        operating = false;
        return r;
    }
    if (bytes > UINT32_MAX || offset > UINT32_MAX) {
        operating = false;
        return FS_FILE_TOO_LARGE;
    }
    enum fs_result r = vfs_patch_open(f->path, (uint32_t)bytes, (uint32_t)offset, buffer, length);
    if (r != FS_UNSUPPORTED) {
        if (r == FS_OK) {
            f->length = bytes;
            if (vfs_on_v7(f->path)) { publish_length(f->path, bytes); }
        }
        operating = false;
        return r;
    }
    size_t preserve = bytes < f->length ? bytes : f->length;
    size_t actual = 0;
    if (preserve) {
        r = vfs_read(f->path, 0, scratch, preserve, &actual);
        if (r != FS_OK || actual != preserve) {
            if (r == FS_OK) { r = FS_IO; }
            goto out;
        }
    }
    if (length) {
        copy(scratch + offset, buffer, length);
    } else {
        wipe(scratch + preserve, bytes - preserve);
    }
    r = vfs_replace_open(f->path, scratch, bytes);
    if (r == FS_OK) { f->length = bytes; }
out:
    wipe(scratch, sizeof(scratch));
    operating = false;
    return r;
}

static enum fs_result write_at(
    uint64_t owner, uint64_t handle, const void *buffer, size_t length, uint64_t offset, bool positioned, bool mapping,
    size_t *count)
{
    if (count) { *count = 0; }
    if (!count || (!buffer && length)) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    if (!(fd->flags & KFILE_WRITE)) { return FS_ACCESS; }
    struct description *f = fd->file;
    if (fd->mapping != mapping || (!mapping && f->mappings && !resident_page)) { return FS_BUSY; }
    if (!positioned) { offset = (f->flags & KFILE_APPEND) ? f->length : f->offset; }
    if (f->kind == VFS_STREAM_DEVICE || f->kind == VFS_SEEK_DEVICE || f->kind == VFS_REMOTE_FILE) {
        if (positioned && f->kind == VFS_STREAM_DEVICE) { return FS_UNSUPPORTED; }
        if (!length) { return FS_OK; }
        const struct vfs_virtual_ops *ops = vfs_virtual(f->path);
        if (!ops || !ops->write) { return FS_READ_ONLY; }
        enum fs_result r = ops->write(f->path, owner, offset, buffer, length, count);
        if (r == FS_OK && f->kind != VFS_STREAM_DEVICE) {
            if (!positioned) { f->offset = (uint32_t)(offset + *count); }
            if (f->kind == VFS_REMOTE_FILE && offset + *count > f->length) { f->length = (uint32_t)(offset + *count); }
        }
        return r;
    }
    if (offset > f->length && !vfs_on_v7(f->path)) { return FS_BAD_ARGUMENT; }
    if (!length) { return FS_OK; }
    size_t maximum = vfs_write_limit(f->path);
    if (length > maximum || offset > maximum - length) { return FS_FILE_TOO_LARGE; }
    uint64_t end = offset + length;
    struct description *mapped = mapping_file(f);
    if (mapped && end > UINT32_MAX) { return FS_FILE_TOO_LARGE; }
    if (!mapping && mapped && (end > f->length || !resident_page)) { return FS_BUSY; }
    uint64_t total = end > f->length ? end : f->length;
    enum fs_result r = replace_bytes(f, total, offset, buffer, length);
    if (r == FS_OK) {
        if (!mapping && mapped) {
            const unsigned char *source = buffer;
            for (uint64_t at = offset; at < end;) {
                uint64_t base = at & ~(uint64_t)(PAGE_SIZE - 1), part = PAGE_SIZE - (at - base);
                if (part > end - at) { part = end - at; }
                bool dirty;
                unsigned char *cached = resident_page(mapped, base, &dirty);
                if (cached) { copy(cached + (at - base), source + (at - offset), (size_t)part); }
                at += part;
            }
        }
        if (!positioned) { f->offset = end; }
        *count = length;
    }
    return r;
}
bool kfile_v7_stream(uint64_t owner, uint64_t handle)
{
    struct descriptor *fd = lookup(owner, handle);
    return fd && (fd->flags & KFILE_WRITE) && vfs_on_v7(fd->file->path);
}

bool kfile_v7_queued_write(uint64_t owner, uint64_t handle)
{
    const struct descriptor *fd = lookup(owner, handle);
    return fd && (fd->flags & KFILE_WRITE) && fd->file->kind == VFS_REGULAR && fd->file->v7_inode && !fd->mapping &&
        !fd->file->staged && vfs_data_v7_queued() && !mapping_file(fd->file);
}

enum fs_result kfile_write(uint64_t owner, uint64_t handle, const void *buffer, size_t length, size_t *count)
{ return write_at(owner, handle, buffer, length, 0, false, false, count); }
enum fs_result
kfile_pwrite(uint64_t owner, uint64_t handle, const void *buffer, size_t length, uint64_t offset, size_t *count)
{ return write_at(owner, handle, buffer, length, offset, true, false, count); }
enum fs_result kfile_write_mapping(uint64_t owner, uint64_t pin, const void *buffer, size_t bytes, uint64_t offset)
{
    size_t count;
    enum fs_result result = write_at(owner, pin, buffer, bytes, offset, true, true, &count);
    return result == FS_OK && count != bytes ? FS_IO : result;
}
static enum fs_result sync_file(const struct descriptor *fd)
{
    if (fd->file->writeback_failed) { return FS_IO; }
    const char *p = fd->file->path, *prefix = "/data/";
    while (*prefix && *p == *prefix) {
        ++p;
        ++prefix;
    }
    return *prefix ? FS_OK : vfs_data_sync();
}

enum fs_result kfile_sync_mapping(uint64_t owner, uint64_t pin)
{
    const struct descriptor *fd = lookup(owner, pin);
    return fd && fd->mapping ? sync_file(fd) : FS_BAD_HANDLE;
}

enum fs_result kfile_sync(uint64_t owner, uint64_t handle)
{
    if (operating) { return FS_BUSY; }
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd || fd->mapping) { return FS_BAD_HANDLE; }
    if (vfs_virtual(fd->file->path)) { return FS_UNSUPPORTED; }
    struct description *mapped = mapping_file(fd->file);
    if (mapped && sync_pages && vfs_on_v7(fd->file->path)) {
        for (unsigned i = 0; i < table_slots; ++i) {
            const struct descriptor *pin = handle_at(i);
            if (pin->mapping && pin->file == mapped && (pin->flags & KFILE_WRITE)) {
                enum fs_result r = sync_pages(mapped, pin->owner, pin->token, mapped->length);
                if (r != FS_OK) { return r; }
                break;
            }
        }
    }
    return sync_file(fd);
}

enum fs_result kfile_stat(uint64_t owner, uint64_t handle, struct kfile_status *status)
{
    if (!status) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    *status = status_of(fd);
    return FS_OK;
}
/* Task 579: the canonical path an open handle names, for checkpoints. */
enum fs_result kfile_handle_path(uint64_t owner, uint64_t handle, char path[RAMFS_PATH_MAX])
{
    if (operating) { return FS_BUSY; }
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd || !fd->file || !fd->file->path[0]) { return FS_BAD_HANDLE; }
    copy(path, fd->file->path, RAMFS_PATH_MAX);
    path[RAMFS_PATH_MAX - 1] = 0;
    return FS_OK;
}
enum fs_result kfile_ioctl(uint64_t owner, uint64_t handle, unsigned request, void *data, size_t bytes)
{
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    const struct vfs_virtual_ops *ops = vfs_virtual(fd->file->path);
    return ops && ops->ioctl ? ops->ioctl(fd->file->path, owner, request, data, bytes) : FS_NOT_TTY;
}
unsigned kfile_ready(uint64_t owner, uint64_t handle)
{
    const struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return UOS_EVENT_ERROR; }
    const struct vfs_virtual_ops *ops = vfs_virtual(fd->file->path);
    if (ops && ops->ready) { return ops->ready(fd->file->path, owner, fd->flags & ACCESS); }
    return (fd->flags & KFILE_READ ? UOS_EVENT_READ : 0) | (fd->flags & KFILE_WRITE ? UOS_EVENT_WRITE : 0);
}

enum fs_result kfile_truncate(uint64_t owner, uint64_t handle, uint64_t bytes)
{
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd || fd->mapping) { return FS_BAD_HANDLE; }
    if (!(fd->flags & KFILE_WRITE)) { return FS_ACCESS; }
    struct description *f = fd->file;
    if (f->kind) { return FS_UNSUPPORTED; }
    struct description *mapped = mapping_file(f);
    if (mapped && (!f->v7_inode || !resize_pages)) { return FS_BUSY; }
    if (bytes > vfs_write_limit(f->path) || (mapped && bytes > UINT32_MAX)) { return FS_FILE_TOO_LARGE; }
    if (bytes == f->length) { return FS_OK; }
    enum fs_result r = replace_bytes(f, bytes, 0, NULL, 0);
    if (r == FS_OK && mapped) { resize_pages(mapped, (uint32_t)bytes); }
    if (r == FS_OK && !f->v7_inode && f->offset > f->length) { f->offset = f->length; }
    return r;
}
static enum fs_result seek_position(
    uint64_t owner, uint64_t handle, int64_t delta, enum kfile_whence whence, uint64_t max, uint64_t *position)
{
    if (!position || (whence != KFILE_SET && whence != KFILE_CUR && whence != KFILE_END)) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    struct description *f = fd->file;
    if (f->kind == VFS_STREAM_DEVICE) { return FS_UNSUPPORTED; }
    if (fuse_io_busy(f->path)) { return FS_BUSY; }
    uint64_t base = whence == KFILE_SET ? 0 : whence == KFILE_CUR ? f->offset : f->length, next;
    if (delta < 0) {
        uint64_t magnitude = (uint64_t)(-(delta + 1)) + 1;
        if (magnitude > base) { return FS_BAD_ARGUMENT; }
        next = base - magnitude;
    } else {
        uint64_t limit = vfs_on_v7(f->path) && (fd->flags & KFILE_WRITE) ? vfs_write_limit(f->path) : f->length;
        if (base > limit || (uint64_t)delta > limit - base) { return FS_BAD_ARGUMENT; }
        next = base + (uint64_t)delta;
    }
    if (next > max) { return FS_FILE_TOO_LARGE; }
    f->offset = next;
    *position = f->offset;
    return FS_OK;
}
enum fs_result kfile_seek(uint64_t owner, uint64_t handle, int64_t delta, enum kfile_whence whence, uint32_t *position)
{
    if (!position) { return FS_BAD_ARGUMENT; }
    uint64_t next;
    enum fs_result r = seek_position(owner, handle, delta, whence, UINT32_MAX, &next);
    if (r == FS_OK) { *position = (uint32_t)next; }
    return r;
}
enum fs_result
kfile_seek64(uint64_t owner, uint64_t handle, int64_t delta, enum kfile_whence whence, uint64_t *position)
{ return seek_position(owner, handle, delta, whence, INT64_MAX, position); }
enum fs_result kfile_close(uint64_t owner, uint64_t handle)
{
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    close_descriptor(fd);
    trim_slots();
    return FS_OK;
}

enum fs_result kfile_publish_stage(uint64_t owner, uint64_t handle)
{
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd || !fd->file->staged || fd->file->sealed) { return FS_BAD_HANDLE; }
    struct description *f = fd->file;
    f->sealed = true;
    if (f->writeback_failed) { return FS_IO; }
    bool replace = f->stage_revision != 0;
    if (replace && (f->stage_revision != vfs_v7_revision() || kfile_path_busy(f->path, false))) { return FS_BUSY; }
    return vfs_v7_publish_output(f->path, f->v7_inode, replace);
}
enum fs_result
kfile_dup_to(uint64_t owner, uint64_t handle, uint64_t recipient, unsigned access, unsigned flags, uint64_t *duplicate)
{
    if (!duplicate) { return FS_BAD_ARGUMENT; }
    *duplicate = 0;
    if (!recipient || (access & ~ACCESS) || (flags & ~KFILE_CLOEXEC)) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd || fd->mapping) { return FS_BAD_HANDLE; }
    unsigned current = fd->flags & ACCESS;
    if (access & ~current) { return FS_ACCESS; }
    unsigned slot = reserve_slots(1) ? free_slot() : TABLE_LIMIT;
    if (slot == TABLE_LIMIT || !generation) { return FS_NO_HANDLES; }
    *duplicate = install(slot, recipient, fd->file, (access ? access : current) | flags);
    return FS_OK;
}
enum fs_result kfile_dup(uint64_t owner, uint64_t handle, unsigned access, unsigned flags, uint64_t *duplicate)
{ return kfile_dup_to(owner, handle, owner, access, flags, duplicate); }
enum fs_result kfile_pin_mapping(
    uint64_t owner, uint64_t handle, uint64_t recipient, unsigned access, uint64_t *pin, const void **identity)
{
    if (!identity || !pin || !recipient || !(access & KFILE_READ)) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    const struct descriptor *source = lookup(owner, handle);
    if (!source) { return FS_BAD_HANDLE; }
    if (access & ~(source->flags & ACCESS)) { return FS_ACCESS; }
    if (source->file->length > UINT32_MAX) { return FS_FILE_TOO_LARGE; }
    unsigned slot = reserve_slots(1) ? free_slot() : TABLE_LIMIT;
    if (slot == TABLE_LIMIT || !generation) { return FS_NO_HANDLES; }
    struct description *file = mapping_file(source->file);
    if (!file) { file = source->file; }
    *pin = install(slot, recipient, file, access);
    handle_at(slot)->mapping = true;
    ++file->mappings;
    *identity = file;
    return FS_OK;
}
enum fs_result kfile_clone_owner(uint64_t owner, uint64_t recipient)
{
    if (!owner || !recipient || owner == recipient) { return FS_BAD_ARGUMENT; }
    if (operating || kfile_owner_count(recipient)) { return FS_BUSY; }
    if (!reserve_slots(kfile_owner_count(owner))) {
        trim_slots();
        return FS_NO_HANDLES;
    }
    for (unsigned i = 0; i < table_slots; ++i) {
        const struct descriptor *source = handle_at(i);
        if (source->owner != owner) { continue; }
        if (source->file->refs == UINT32_MAX || (source->mapping && source->file->mappings == UINT32_MAX)) {
            return FS_NO_HANDLES;
        }
        struct descriptor *target = handle_at(free_slot());
        *target = *source;
        target->owner = recipient;
        ++target->file->refs;
        if (target->mapping) { ++target->file->mappings; }
    }
    return FS_OK;
}
enum fs_result kfile_pin_boot(uint64_t owner, uint64_t handle, uint64_t recipient, uint64_t *pin)
{
    if (!pin) { return FS_BAD_ARGUMENT; }
    *pin = 0;
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    if (!(fd->flags & KFILE_READ) || !vfs_on_boot(fd->file->path)) { return FS_ACCESS; }
    if (fd->file->length > VFS_BOOT_FILE_MAX) { return FS_FILE_TOO_LARGE; }
    return kfile_dup_to(owner, handle, recipient, KFILE_READ, 0, pin);
}
enum fs_result kfile_receive(uint64_t escrow, uint64_t handle, uint64_t recipient)
{
    if (!recipient) { return FS_BAD_ARGUMENT; }
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(escrow, handle);
    if (!fd) { return FS_BAD_HANDLE; }
    if (escrow != recipient) {
        if (lookup(recipient, handle)) { return FS_BUSY; }
        release_range_locks(fd);
    }
    fd->owner = recipient;
    return FS_OK;
}
unsigned kfile_owner_count(uint64_t owner)
{
    unsigned count = 0;
    if (owner) {
        for (unsigned i = 0; i < table_slots; ++i) { count += handle_at(i)->owner == owner; }
    }
    return count;
}
enum fs_result kfile_set_cloexec(uint64_t owner, uint64_t handle, bool enabled)
{
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd || fd->mapping) { return FS_BAD_HANDLE; }
    fd->flags = (fd->flags & ~KFILE_CLOEXEC) | (enabled ? KFILE_CLOEXEC : 0);
    return FS_OK;
}
enum fs_result kfile_set_append(uint64_t owner, uint64_t handle, bool enabled)
{
    if (operating) { return FS_BUSY; }
    struct descriptor *fd = lookup(owner, handle);
    if (!fd || fd->mapping) { return FS_BAD_HANDLE; }
    if (!(fd->flags & KFILE_WRITE)) { return FS_ACCESS; }
    fd->file->flags = (fd->file->flags & ~KFILE_APPEND) | (enabled ? KFILE_APPEND : 0);
    return FS_OK;
}
size_t kfile_list_owner(uint64_t owner, uint64_t input, uint64_t output, struct kfile_entry out[KFILE_LIMIT])
{
    size_t n = 0;
    if (!owner || !out || operating) { return 0; }
    for (unsigned i = 0; i < table_slots; ++i) {
        const struct descriptor *fd = handle_at(i);
        if (!fd->token || fd->owner != owner || fd->token == input || fd->token == output) { continue; }
        if (n == KFILE_LIMIT) { break; }
        out[n++] = (struct kfile_entry){fd->token, status_of(fd), fd->flags & KFILE_CLOEXEC};
    }
    return n;
}
static unsigned close_owner(uint64_t owner, unsigned required_flags)
{
    if (!owner || operating) { return 0; }
    unsigned n = 0;
    for (unsigned i = 0; i < table_slots; ++i) {
        struct descriptor *fd = handle_at(i);
        if (fd->token && fd->owner == owner && (fd->flags & required_flags) == required_flags) {
            close_descriptor(fd);
            ++n;
        }
    }
    trim_slots();
    return n;
}
unsigned kfile_close_owner(uint64_t owner) { return close_owner(owner, 0); }
unsigned kfile_close_on_exec(uint64_t owner) { return close_owner(owner, KFILE_CLOEXEC); }
unsigned kfile_close_writers(uint64_t owner) { return close_owner(owner, KFILE_WRITE); }
unsigned kfile_count_owner(uint64_t owner)
{
    unsigned count = 0;
    for (unsigned i = 0; i < table_slots; ++i) {
        const struct descriptor *fd = handle_at(i);
        count += fd->token && fd->owner == owner;
    }
    return count;
}
unsigned kfile_count(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < table_slots; ++i) {
        if (handle_at(i)->token) { ++n; }
    }
    return n;
}
void kfile_info(void)
{
    uint64_t hits, fills;
    kfile_boot_cache_stats(&hits, &fills);
    console_write("Boot file cache hits=");
    console_u64(hits);
    console_write(" fills=");
    console_u64(fills);
    console_write("\n");
    static const char *const outcome[LOCAL_OUTCOMES] = {"hits", "busy",           "handle",      "mapped",    "source",
                                                        "lock", "boot_plan_miss", "v7_revision", "v7_window", "ramfs"};
    console_write("Worker cached reads");
    for (unsigned i = 0; i < LOCAL_OUTCOMES; ++i) {
        console_write(" ");
        console_write(outcome[i]);
        console_write("=");
        console_u64(__atomic_load_n(&local_reads[i], __ATOMIC_RELAXED));
    }
    console_write("\n");
    struct page_cache_stats cache = page_cache_stats();
    static const char *const cache_names[] = {"pages", "limit",    "hits",      "misses",   "filled", "evictions",
                                              "stale", "failures", "reclaimed", "metadata", "mapped"};
    const uint64_t cache_values[] = {cache.pages,     cache.limit,     cache.hits,  cache.misses,
                                     cache.filled,    cache.evictions, cache.stale, cache.failures,
                                     cache.reclaimed, cache.metadata,  cache.mapped};
    console_write("Page cache");
    for (unsigned i = 0; i < sizeof(cache_values) / sizeof(*cache_values); ++i) {
        console_write(" ");
        console_write(cache_names[i]);
        console_write("=");
        console_u64(cache_values[i]);
    }
    console_write("\nOpen files: ");
    console_u64(kfile_count());
    console_write("/");
    console_u64(table_slots);
    console_write("; shared readers or one writer; task-owned kernel handles\n");
    for (unsigned i = 0; i < table_slots; ++i) {
        const struct descriptor *fd = handle_at(i);
        if (!fd->token) { continue; }
        const struct description *f = fd->file;
        console_write("handle=");
        console_u64(fd->token);
        console_write(" owner=");
        console_u64(fd->owner);
        console_write(" mode=");
        console_write(fd->flags & KFILE_READ ? (fd->flags & KFILE_WRITE ? "rw" : "r") : "w");
        if (f->flags & KFILE_APPEND) { console_write(" append"); }
        if (fd->flags & KFILE_CLOEXEC) { console_write(" cloexec"); }
        console_write(" offset=");
        console_u64(f->offset);
        console_write(" bytes=");
        console_u64(f->length);
        console_write(" path=");
        console_write(f->path);
        console_write("\n");
    }
}
