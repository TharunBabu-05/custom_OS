#include "fuse.h"
#include "cpu.h"
#include "kfile.h"
#include <string.h>

#define MOUNT_PATH "/mnt/fuse"
enum { QUEUE_DEPTH = 32 };
enum request_state { FREE, QUEUED, IN_FLIGHT, ANSWERED };
struct request {
    struct uos_fuse_message packet;
    uint64_t owner, pc, deadline;
    enum request_state state;
};
static struct request queue[QUEUE_DEPTH];
static uint64_t daemon, serial, caller, call_pc;
static bool deferred;

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool fuse_path(const char *path)
{
    const char *p = MOUNT_PATH;
    while (*p && *p == *path) {
        ++p;
        ++path;
    }
    return !*p && (!*path || *path == '/') && vfs_mounted_aux(VFS_FUSE);
}
bool fuse_io_busy(const char *path)
{
    if (!fuse_path(path)) { return false; }
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        if (queue[i].state != FREE && queue[i].packet.operation >= UOS_FUSE_READ &&
            same(queue[i].packet.path, path + sizeof(MOUNT_PATH) - 1)) {
            return true;
        }
    }
    return false;
}

void fuse_begin(uint64_t owner, uint64_t pc)
{
    caller = owner;
    call_pc = pc;
    deferred = false;
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        if (queue[i].owner == owner && queue[i].pc != pc) { queue[i] = (struct request){0}; }
    }
}
bool fuse_end(void)
{
    if (!deferred && caller) {
        for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
            if (queue[i].owner == caller) { queue[i] = (struct request){0}; }
        }
    }
    caller = 0;
    call_pc = 0;
    return deferred;
}
void fuse_cancel(uint64_t owner)
{
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        if (queue[i].owner == owner || owner == daemon) { queue[i] = (struct request){0}; }
    }
    if (owner && owner == daemon) {
        daemon = 0;
        (void)vfs_unmount_aux(VFS_FUSE);
    }
}

static enum fs_result exchange(
    const char *path, unsigned op, uint64_t offset, const void *data, size_t length,
    const struct uos_fuse_message **out)
{
    if (!daemon || !caller || caller == daemon || !timer_frequency()) { return FS_NOT_READY; }
    unsigned uid, gid;
    fs_get_identity(&uid, &gid);
    if (uid) { return FS_ACCESS; }
    struct request *free_slot = NULL;
    uint64_t now = timer_ticks();
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        struct request *entry = &queue[i];
        if (entry->state == FREE) {
            if (!free_slot) { free_slot = entry; }
            continue;
        }
        const struct uos_fuse_message *p = &entry->packet;
        if (entry->owner != caller || entry->pc != call_pc || p->operation != op || p->offset != offset ||
            !same(p->path, path)) {
            continue;
        }
        if ((int64_t)(now - entry->deadline) >= 0) { return FS_IO; }
        if (entry->state != ANSWERED) {
            deferred = true;
            return FS_AGAIN;
        }
        *out = p;
        switch (p->status) {
            case UOS_FUSE_OK: return FS_OK;
            case UOS_FUSE_MISSING: return FS_NOT_FOUND;
            case UOS_FUSE_DENIED: return FS_ACCESS;
            default: return FS_IO;
        }
    }
    if (op >= UOS_FUSE_READ && length) {
        for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
            if (queue[i].state != FREE && queue[i].packet.operation >= UOS_FUSE_READ &&
                same(queue[i].packet.path, path)) {
                return FS_BUSY;
            }
        }
    }
    if (!free_slot || serial == UINT64_MAX) { return FS_NO_HANDLES; }
    *free_slot = (struct request){
        .owner = caller,
        .pc = call_pc,
        .deadline = now + 5 * timer_frequency(),
        .state = QUEUED,
        .packet = {.id = ++serial, .operation = op, .offset = offset, .bytes = (uint32_t)length}};
    size_t n = 0;
    while (path[n]) { ++n; }
    memcpy(free_slot->packet.path, path, n + 1);
    if (data) { memcpy(free_slot->packet.data, data, length); }
    deferred = true;
    return FS_AGAIN;
}
static enum fs_result lookup(const char *path, struct vfs_virtual_node *out)
{
    const char *name = path + sizeof(MOUNT_PATH) - 1;
    if (!*name && daemon) {
        *out = (struct vfs_virtual_node){.kind = VFS_DIRECTORY, .readonly = true};
        return FS_OK;
    }
    const struct uos_fuse_message *reply;
    enum fs_result r = exchange(name, UOS_FUSE_LOOKUP, 0, NULL, 0, &reply);
    if (r == FS_OK) {
        *out = (struct vfs_virtual_node){
            .kind = reply->type == UOS_DIRECTORY ? VFS_DIRECTORY : VFS_REMOTE_FILE,
            .bytes = reply->size,
            .readonly = reply->readonly != 0};
    }
    return r;
}
static enum fs_result open_file(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)access;
    return daemon && owner != daemon ? FS_OK : FS_NOT_READY;
}

enum fs_result fuse_readdir(const char *path, uint64_t index, struct uos_entry *out, bool *found)
{
    const struct uos_fuse_message *reply;
    enum fs_result r = exchange(path + sizeof(MOUNT_PATH) - 1, UOS_FUSE_READDIR, index, NULL, 0, &reply);
    *found = false;
    if (r == FS_OK && reply->bytes) {
        memcpy(out, reply->data, sizeof(*out));
        *found = true;
    }
    return r;
}
static enum fs_result list(const char *path, ramfs_emit emit, void *context)
{
    struct vfs_virtual_node node;
    enum fs_result r = lookup(path, &node);
    if (r != FS_OK) { return r; }
    if (node.kind != VFS_DIRECTORY) {
        const char *name = path;
        for (const char *p = path; *p; ++p) {
            if (*p == '/') { name = p + 1; }
        }
        emit(name, false, (size_t)node.bytes, context);
        return FS_OK;
    }
    /* EL0 enumerates via the indexed readdir operation. */
    return FS_UNSUPPORTED;
}
static enum fs_result read_file(const char *path, uint64_t owner, uint64_t off, void *out, size_t cap, size_t *actual)
{
    (void)owner;
    const struct uos_fuse_message *reply;
    enum fs_result r = exchange(
        path + sizeof(MOUNT_PATH) - 1, UOS_FUSE_READ, off, NULL, cap > UOS_FUSE_DATA ? UOS_FUSE_DATA : cap, &reply);
    if (r == FS_OK) {
        if (reply->bytes > cap) { return FS_IO; }
        memcpy(out, reply->data, reply->bytes);
        *actual = reply->bytes;
    }
    return r;
}
static enum fs_result
write_file(const char *path, uint64_t owner, uint64_t off, const void *data, size_t cap, size_t *actual)
{
    (void)owner;
    const struct uos_fuse_message *reply;
    enum fs_result r = exchange(
        path + sizeof(MOUNT_PATH) - 1, UOS_FUSE_WRITE, off, data, cap > UOS_FUSE_DATA ? UOS_FUSE_DATA : cap, &reply);
    if (r == FS_OK) { *actual = reply->bytes; }
    return r;
}
static unsigned file_ready(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    if (!daemon) { return UOS_EVENT_HANGUP; }
    return (access & KFILE_READ ? UOS_EVENT_READ : 0) | (access & KFILE_WRITE ? UOS_EVENT_WRITE : 0);
}
unsigned fuse_ready(uint64_t owner)
{
    if (owner != daemon) { return 0; }
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        if (queue[i].state == QUEUED) { return UOS_EVENT_READ; }
    }
    return 0;
}
static bool valid_entry(const unsigned char *data)
{
    struct uos_entry entry;
    memcpy(&entry, data, sizeof(entry));
    if ((entry.type != UOS_FILE && entry.type != UOS_DIRECTORY) || entry.bytes > UINT32_MAX || entry.reserved) {
        return false;
    }
    size_t i = 0;
    while (i < sizeof(entry.name) && entry.name[i] && (unsigned char)entry.name[i] >= 32 && entry.name[i] != '/') {
        ++i;
    }
    return i && i < sizeof(entry.name) && !entry.name[i] && !same(entry.name, ".") && !same(entry.name, "..");
}
static bool valid_reply(const struct uos_fuse_message *reply, const struct uos_fuse_message *asked)
{
    if (reply->status > UOS_FUSE_IO || reply->reserved) { return false; }
    if (reply->status != UOS_FUSE_OK) { return !reply->bytes; }
    if (asked->operation == UOS_FUSE_LOOKUP) {
        return !reply->bytes && (reply->type == UOS_FILE || reply->type == UOS_DIRECTORY) &&
            reply->size <= UINT32_MAX && reply->readonly <= 1;
    }
    if (asked->operation == UOS_FUSE_READDIR) {
        return !reply->bytes || (reply->bytes == sizeof(struct uos_entry) && valid_entry(reply->data));
    }
    return reply->bytes <= asked->bytes &&
        (asked->operation != UOS_FUSE_WRITE || (reply->bytes && asked->offset <= UINT32_MAX - reply->bytes));
}

enum fs_result fuse_ioctl(uint64_t owner, unsigned cmd, void *buffer, size_t bytes)
{
    if (cmd == UOS_IOCTL_FUSE_MOUNT) {
        if (daemon || bytes) { return FS_BUSY; }
        if (vfs_mounted_aux(VFS_FUSE) && vfs_unmount_aux(VFS_FUSE) != FS_OK) { return FS_BUSY; }
        static const struct vfs_virtual_ops ops = {
            .lookup = lookup,
            .list = list,
            .open = open_file,
            .read = read_file,
            .write = write_file,
            .ready = file_ready};
        enum fs_result r = vfs_mount_aux(VFS_FUSE, &ops);
        if (r == FS_OK) { daemon = owner; }
        return r;
    }
    if (owner != daemon || !daemon) { return FS_ACCESS; }
    if (cmd == UOS_IOCTL_FUSE_UNMOUNT && !bytes) {
        fuse_cancel(owner);
        return FS_OK;
    }
    if (bytes != sizeof(struct uos_fuse_message) || !buffer) { return FS_BAD_ARGUMENT; }
    struct uos_fuse_message *message = buffer;
    if (cmd == UOS_IOCTL_FUSE_NEXT) {
        struct request *first = NULL;
        for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
            if (queue[i].state == QUEUED && (!first || queue[i].packet.id < first->packet.id)) { first = &queue[i]; }
        }
        if (!first) { return FS_AGAIN; }
        *message = first->packet;
        first->state = IN_FLIGHT;
        return FS_OK;
    }
    if (cmd == UOS_IOCTL_FUSE_REPLY) {
        for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
            struct request *r = &queue[i];
            if (r->state != IN_FLIGHT || r->packet.id != message->id) { continue; }
            if (!valid_reply(message, &r->packet)) { return FS_BAD_ARGUMENT; }
            r->packet.status = message->status;
            r->packet.type = message->type;
            r->packet.size = message->size;
            r->packet.readonly = message->readonly;
            r->packet.bytes = message->bytes;
            if (r->packet.operation != UOS_FUSE_WRITE) { memcpy(r->packet.data, message->data, message->bytes); }
            r->state = ANSWERED;
            return FS_OK;
        }
        return FS_NOT_FOUND;
    }
    return FS_UNSUPPORTED;
}
