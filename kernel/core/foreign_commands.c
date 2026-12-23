#include "foreign_commands.h"
#include "foreign_fs.h"
#include "console.h"
#include "kfile.h"
#include "partition.h"
#include "qemu_peripherals.h"
#include "user_abi.h"
#include "vfs.h"
#include <string.h>

#define MEDIA_PATH "/mnt/media"
#define MEDIA_OWNER (UINT64_MAX - 9)
static struct foreign_fs fs;
static char source[RAMFS_PATH_MAX];
static uint64_t handle;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static struct block_device nvme;
static const struct block_device *raw;
static uint64_t first;
#endif

static bool command(const char *text, const char *name)
{
    while (*name && *text == *name) {
        ++text;
        ++name;
    }
    return !*name && (!*text || *text == ' ');
}
static bool in_mount(void)
{
    const char *path = filesystem_cwd(), *mount = MEDIA_PATH;
    while (*mount && *path == *mount) {
        ++path;
        ++mount;
    }
    return !*mount && (!*path || *path == '/');
}
static enum fs_result file_read(void *context, uint64_t at, void *out, size_t bytes)
{
    (void)context;
    size_t got = 0;
    enum fs_result r = kfile_pread(MEDIA_OWNER, handle, out, bytes, at, &got);
    return r == FS_OK && got != bytes ? FS_IO : r;
}
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static enum fs_result raw_read(void *context, uint64_t at, void *out, size_t bytes)
{
    (void)context;
    unsigned char sector[512];
    while (bytes) {
        size_t offset = (size_t)(at % 512), chunk = 512 - offset;
        if (chunk > bytes) { chunk = bytes; }
        if (block_read(raw, first + at / 512, sector) != BLOCK_OK) { return FS_IO; }
        memcpy(out, sector + offset, chunk);
        out = (unsigned char *)out + chunk;
        at += chunk;
        bytes -= chunk;
    }
    return FS_OK;
}
#endif
static enum fs_result lookup(const char *path, struct vfs_virtual_node *out)
{
    struct foreign_node node;
    enum fs_result r = foreign_lookup(&fs, path + sizeof(MEDIA_PATH) - 1, &node);
    if (r == FS_OK) {
        *out = (struct vfs_virtual_node){
            .kind = node.directory ? VFS_DIRECTORY : VFS_REMOTE_FILE,
            .bytes = node.directory ? 0 : node.bytes,
            .readonly = true};
    }
    return r;
}
static enum fs_result list(const char *path, ramfs_emit emit, void *context)
{ return foreign_list(&fs, path + sizeof(MEDIA_PATH) - 1, emit, context); }
static enum fs_result open_file(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    return access & KFILE_WRITE ? FS_READ_ONLY : FS_OK;
}
static enum fs_result read_file(const char *path, uint64_t owner, uint64_t off, void *out, size_t cap, size_t *count)
{
    (void)owner;
    struct foreign_node node;
    enum fs_result r = foreign_lookup(&fs, path + sizeof(MEDIA_PATH) - 1, &node);
    return r == FS_OK ? foreign_read_file(&fs, &node, off, out, cap, count) : r;
}
static unsigned ready(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    return access & KFILE_READ ? UOS_EVENT_READ : 0;
}

static bool release(void)
{
    if (handle && kfile_close(MEDIA_OWNER, handle) != FS_OK) { return false; }
    handle = 0;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (nvme.read && !qemu_nvme_detach(0)) { return false; }
    nvme = (struct block_device){0};
    raw = NULL;
    first = 0;
#endif
    fs = (struct foreign_fs){0};
    return true;
}

bool foreign_command(const char *line, uintptr_t dtb)
{
    (void)dtb;
    if (command(line, "mediaeject") && !line[10]) {
        enum fs_result r = in_mount() ? FS_BUSY : vfs_unmount_aux(VFS_FOREIGN);
        if (r == FS_BUSY) {
            console_write("Media busy. Close files and leave the mounted directory.\n");
        } else if (r == FS_OK || r == FS_NOT_FOUND) {
            console_write(release() ? "Media detached.\n" : "Media detach unverified.\n");
        } else {
            console_write("Media unmount failed.\n");
        }
        return true;
    }
    if (!command(line, "mediamount")) { return false; }
    if (line[10] != ' ' || !line[11]) {
        console_write("Usage: mediamount PATH|nvme0 [PARTUUID]\n");
        return true;
    }
    if (fs.kind || handle) {
        console_write("Media already mounted.\n");
        return true;
    }
    const char *path = line + 11;
    enum fs_result r = FS_NOT_READY;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (command(path, "nvme0")) {
        if (!nvme.read && qemu_nvme_attach(dtb, 0, &nvme)) {
            raw = &nvme;
            first = 0;
            uint64_t length = raw->sectors;
            r = FS_OK;
            if (path[5]) {
                struct partition_id id;
                struct disk_partition part;
                size_t index;
                if (!partition_parse_id(path + 6, &id)) {
                    r = FS_BAD_ARGUMENT;
                } else if (partition_find(&raw, 1, &id, &index, &part) != PARTITION_OK) {
                    r = FS_NOT_FOUND;
                } else {
                    first = part.first;
                    length = part.sectors;
                }
            }
            if (r == FS_OK) {
                r = length > UINT64_MAX / 512 ? FS_CORRUPT : foreign_mount(&fs, raw_read, NULL, length * 512);
            }
        }
    } else
#endif
    {
        bool directory;
        r = vfs_resolve("/", path, source, &directory);
        if (r == FS_OK && (directory || vfs_virtual(source))) { r = FS_INVALID_PATH; }
        if (r == FS_OK) { r = kfile_open(MEDIA_OWNER, "/", source, KFILE_READ, &handle); }
        uint64_t bytes;
        if (r == FS_OK) { r = vfs_file_bytes(source, &bytes); }
        if (r == FS_OK) { r = foreign_mount(&fs, file_read, NULL, bytes); }
    }
    static const struct vfs_virtual_ops ops = {
        .lookup = lookup, .list = list, .open = open_file, .read = read_file, .ready = ready};
    if (r == FS_OK) { r = vfs_mount_aux(VFS_FOREIGN, &ops); }
    if (r == FS_OK) {
        console_write(fs.kind == FOREIGN_EXT4 ? "ext4" : "exFAT");
        console_write(" mounted read-only at /mnt/media.\n");
    } else {
        (void)release();
        console_write("Media mount failed: ");
        console_write(ramfs_error(r));
        console_write("\n");
    }
    return true;
}
