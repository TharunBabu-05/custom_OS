#include "iso9660.h"
#include "console.h"
#include "kfile.h"
#include "user_abi.h"
#include "qemu_peripherals.h"
#include <string.h>

#define ISO_PATH "/mnt/iso"
#define ISO_OWNER (UINT64_MAX - 8)
static struct iso_volume volume;
static char source[RAMFS_PATH_MAX];
static char mount_path[RAMFS_PATH_MAX] = ISO_PATH;
static size_t mount_length = sizeof(ISO_PATH) - 1;
static uint64_t handle;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static struct block_device nvme;
#endif
static bool prefix(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++) { return false; }
    }
    return true;
}
static bool command_is(const char *s, const char *p)
{
    while (*p && *s == *p) {
        ++s;
        ++p;
    }
    return !*s && !*p;
}

static enum fs_result file_read(void *context, uint64_t at, void *out, size_t bytes)
{
    size_t count = 0;
    enum fs_result r = vfs_read(context, (uint32_t)at, out, bytes, &count);
    return r == FS_OK && count != bytes ? FS_IO : r;
}
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static enum fs_result device_read(void *context, uint64_t at, void *out, size_t bytes)
{
    const struct block_device *device = context;
    unsigned char sector[512];
    while (bytes) {
        size_t within = (size_t)(at % 512), n = 512 - within;
        if (n > bytes) { n = bytes; }
        if (block_read(device, at / 512, sector) != BLOCK_OK) { return FS_IO; }
        memcpy(out, sector + within, n);
        out = (unsigned char *)out + n;
        bytes -= n;
        at += n;
    }
    return FS_OK;
}
#endif
static enum fs_result lookup(const char *path, struct vfs_virtual_node *out)
{
    struct iso_node node;
    enum fs_result r = iso_lookup(&volume, path + mount_length, &node);
    if (r == FS_OK) {
        *out = (struct vfs_virtual_node){
            .kind = node.directory ? VFS_DIRECTORY
                : node.link[0]     ? VFS_SYMLINK
                                   : VFS_REMOTE_FILE,
            .bytes = node.directory ? 0 : node.bytes,
            .readonly = true};
    }
    return r;
}
static enum fs_result list(const char *path, ramfs_emit emit, void *context)
{ return iso_list(&volume, path + mount_length, emit, context); }
static enum fs_result open_file(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    return access & KFILE_WRITE ? FS_READ_ONLY : FS_OK;
}
static enum fs_result read_file(const char *path, uint64_t owner, uint64_t off, void *out, size_t cap, size_t *actual)
{
    (void)owner;
    struct iso_node node;
    enum fs_result r = iso_lookup(&volume, path + mount_length, &node);
    return r == FS_OK ? iso_read(&volume, &node, off, out, cap, actual) : r;
}
static enum fs_result read_link(const char *path, char *out, size_t cap, size_t *actual)
{
    struct iso_node node;
    enum fs_result r = iso_lookup(&volume, path + mount_length, &node);
    if (r != FS_OK) { return r; }
    size_t n = 0;
    while (node.link[n]) { ++n; }
    if (!n) { return FS_UNSUPPORTED; }
    if (n > cap) { return FS_PATH_TOO_LONG; }
    memcpy(out, node.link, n);
    *actual = n;
    return FS_OK;
}
static unsigned ready(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    return access & KFILE_READ ? UOS_EVENT_READ : 0;
}

bool iso_command(const char *line, uintptr_t dtb)
{
    (void)dtb;
    if (command_is(line, "isounmount")) {
        enum fs_result r = volume.read ? vfs_unmount_aux_at(mount_path) : FS_NOT_FOUND;
        if (r == FS_OK) {
            if (handle) {
                (void)kfile_close(ISO_OWNER, handle);
                handle = 0;
            }
            volume = (struct iso_volume){0};
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
            if (nvme.read && qemu_nvme_detach(0)) { nvme = (struct block_device){0}; }
#endif
        }
        console_write(r == FS_OK ? "ISO unmounted.\n" : "ISO is busy or unavailable.\n");
        return true;
    }
    bool custom = prefix(line, "isomountat") && (!line[10] || line[10] == ' ');
    unsigned command_length = custom ? 10 : 8;
    if (!custom && (!prefix(line, "isomount") || (line[8] && line[8] != ' '))) { return false; }
    if (!line[command_length]) {
        console_write("Usage: isomount IMAGE|md0|nvme0 | isomountat TARGET IMAGE|md0|nvme0\n");
        return true;
    }
    if (volume.read) {
        console_write("ISO already mounted.\n");
        return true;
    }
    const char *arg = line + command_length + 1;
    if (custom) {
        size_t length = 0;
        while (arg[length] && arg[length] != ' ') { ++length; }
        if (!length || length >= sizeof(mount_path) || !arg[length] || !arg[length + 1] || arg[0] != '/') {
            console_write("Usage: isomountat TARGET IMAGE|md0|nvme0\n");
            return true;
        }
        memcpy(mount_path, arg, length);
        mount_path[length] = 0;
        mount_length = length;
        arg += length + 1;
    } else {
        memcpy(mount_path, ISO_PATH, sizeof(ISO_PATH));
        mount_length = sizeof(ISO_PATH) - 1;
    }
    const struct block_device *md = NULL;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (command_is(arg, "md0")) { md = qemu_md_device(); }
    if (command_is(arg, "nvme0") && !nvme.read && qemu_nvme_attach(dtb, 0, &nvme)) { md = &nvme; }
#endif
    enum fs_result r = FS_NOT_READY;
    if (md) {
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (md->sectors <= UINT64_MAX / 512) { r = iso_mount(&volume, md->sectors * 512, device_read, (void *)md); }
#endif
    } else if (!command_is(arg, "md0") && !command_is(arg, "nvme0")) {
        bool directory;
        r = vfs_resolve("/", arg, source, &directory);
        if (r == FS_OK && (directory || vfs_virtual(source))) { r = FS_INVALID_PATH; }
        if (r == FS_OK) { r = kfile_open(ISO_OWNER, "/", source, KFILE_READ, &handle); }
        uint64_t bytes;
        if (r == FS_OK) { r = vfs_file_bytes(source, &bytes); }
        if (r == FS_OK && bytes > UINT32_MAX) { r = FS_FILE_TOO_LARGE; }
        if (r == FS_OK) { r = iso_mount(&volume, bytes, file_read, source); }
    }
    static const struct vfs_virtual_ops ops = {
        .lookup = lookup, .list = list, .open = open_file, .read = read_file, .ready = ready, .readlink = read_link};
    if (r == FS_OK) { r = vfs_mount_aux_at(mount_path, VFS_ISO, &ops); }
    if (r != FS_OK) {
        if (handle) {
            (void)kfile_close(ISO_OWNER, handle);
            handle = 0;
        }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (nvme.read && qemu_nvme_detach(0)) { nvme = (struct block_device){0}; }
#endif
        volume = (struct iso_volume){0};
        console_write("ISO mount failed: ");
        console_write(ramfs_error(r));
        console_write("\n");
    } else {
        console_write("ISO mounted read-only at ");
        console_write(mount_path);
        console_write(".\n");
    }
    return true;
}
