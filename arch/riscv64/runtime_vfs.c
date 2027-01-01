#include "runtime_internal.h"

bool rv_equals(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool rv_path_copy(struct app *app, uint64_t address, uint64_t length, char path[RAMFS_PATH_MAX])
{
    if (!length || length >= RAMFS_PATH_MAX) { return false; }
    if (!rv_copy_from_user(app, path, address, (size_t)length)) { return false; }
    for (size_t i = 0; i < length; ++i) {
        if (!path[i]) { return false; }
    }
    path[length] = 0;
    return true;
}
const char *rv_boot_path(const struct app *app, const char *path)
{
    static const char prefix[] = "/boot";
    unsigned i = 0;
    while (prefix[i] && prefix[i] == path[i]) { ++i; }
    if (!prefix[i] && (!path[i] || path[i] == '/')) { return path[i] ? path + i : "/"; }
    return app->cwd == BOOT_CWD && path[0] != '/' ? path : NULL;
}
size_t rv_text_length(const char *text)
{
    size_t n = 0;
    while (text[n]) { ++n; }
    return n;
}
bool rv_data_route(const struct app *app, const char *path)
{
    const char prefix[] = "/data";
    unsigned i = 0;
    while (prefix[i] && path[i] == prefix[i]) { ++i; }
    return (!prefix[i] && (!path[i] || path[i] == '/')) || (app->cwd == DATA_CWD && path[0] != '/');
}
const char *rv_data_path(const struct app *app, const char *path, char result[RAMFS_PATH_MAX])
{
    unsigned length = 0;
    if (path[0] == '/') {
        path += 5;
    } else {
        length = (unsigned)rv_text_length(app->data_cwd);
        if (length == 1) { length = 0; }
        memcpy(result, app->data_cwd, length);
    }
    while (*path) {
        while (*path == '/') { ++path; }
        if (!*path) { break; }
        const char *part = path;
        unsigned n = 0;
        while (*path && *path != '/') {
            ++path;
            ++n;
        }
        if (n == 1 && part[0] == '.') { continue; }
        if (n == 2 && part[0] == '.' && part[1] == '.') {
            while (length && result[--length] != '/') {}
            continue;
        }
        if (n > 31 || length + n + 1 >= RAMFS_PATH_MAX) { return NULL; }
        result[length++] = '/';
        memcpy(result + length, part, n);
        length += n;
    }
    if (!length) { result[length++] = '/'; }
    result[length] = 0;
    return result;
}

int64_t rv_data_error(enum fs_result r)
{
    if (r == FS_OK) { return 0; }
    if (r == FS_NOT_FOUND) { return UOS_ENOENT; }
    if (r == FS_READ_ONLY || r == FS_ACCESS) { return UOS_EACCES; }
    if (r == FS_NO_NODES || r == FS_NO_SPACE || r == FS_FILE_TOO_LARGE) { return UOS_ENOSPC; }
    if (r == FS_NO_MEMORY) { return UOS_ENOMEM; }
    if (r == FS_EXISTS) { return UOS_EEXIST; }
    return UOS_ERROR;
}

enum fs_result rv_mount_v7(const struct block_device *device)
{
    unsigned char sector[OURFS_V7_SECTOR];
    uint32_t first, sectors;
    if (block_read(device, 0, sector) != BLOCK_OK) { return FS_IO; }
    enum fs_result r = persist_data_partition(sector, device->sectors, &first, &sectors);
    if (r != FS_OK) { return r; }
    if (block_read(device, first, sector) != BLOCK_OK) { return FS_IO; }
    if (!crypto_equal(sector, "OUROSFV7", 8)) { return FS_UNSUPPORTED; }
    rv_v7_device = *device;
    rv_v7_device.cached = false;
    rv_v7_device.sectors = (uint64_t)first + sectors;
    struct ourfs_v7_volume volume;
    r = ourfs_v7_volume_open(&volume, &rv_v7_device, first);
    if (r != FS_OK) { return r; }
    /* This runtime still has 32-bit limits in its writable file path. */
    if (volume.features & OURFS_V7_WIDE_FILES) { return FS_UNSUPPORTED; }
    bool pending;
    r = ourfs_v7_check(&volume.journal, &pending);
    if (r == FS_OK && pending) {
        if (!rv_v7_device.write || !rv_v7_device.flush) { return FS_READ_ONLY; }
        r = ourfs_v7_replay(&volume.journal);
        if (r == FS_OK) { rv_print("PASS: RV64 replayed the OurFS v7 redo journal.\n"); }
    }
    if (r != FS_OK) { return r; }
    if (volume.features & OURFS_V7_LARGE_INDEX) {
        struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        r = ourfs_v7_resume(&volume, work);
        (void)kfree(work);
        if (r != FS_OK) { return r; }
    }
    size_t bytes = ourfs_v7_workspace(&volume);
    void *workspace = bytes ? kmalloc(bytes) : NULL;
    if (bytes && !workspace) { return FS_NO_MEMORY; }
    r = ourfs_v7_validate(&volume, workspace, bytes);
    (void)kfree(workspace);
    if (r == FS_OK && (volume.features & OURFS_V7_CHECKED) && rv_v7_device.write && rv_v7_device.flush) {
        struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        r = ourfs_v7_reap_all(&volume, work);
        (void)kfree(work);
    }
    if (r == FS_OK) { rv_v7_volume = volume; }
    return r;
}

bool rv_v7_writable(void)
{ return (rv_v7_volume.features & OURFS_V7_CHECKED) && rv_v7_device.write && rv_v7_device.flush && !rv_v7_failed; }

bool rv_data_writable(void)
{ return rv_v7_volume.inode_count ? rv_v7_writable() : rv_data_volume.ready && rv_data_volume.device.write; }

enum fs_result rv_data_sync(void)
{
    if (rv_v7_volume.inode_count) {
        if (rv_v7_failed) { return FS_IO; }
        if (rv_v7_writable() && block_flush(&rv_v7_device) != BLOCK_OK) {
            rv_v7_failed = true;
            return FS_IO;
        }
        return FS_OK;
    }
    return rv_data_volume.ready ? persist_sync(&rv_data_volume) : FS_OK;
}

enum fs_result rv_data_read(const char *path, size_t offset, void *out, size_t count, size_t *got)
{
    if (!rv_v7_volume.inode_count) { return persist_read(&rv_data_volume, path, (uint32_t)offset, out, count, got); }
    enum fs_result r = ourfs_v7_read(&rv_v7_volume, path, offset, out, count, got);
    if (r == FS_CORRUPT || r == FS_IO) { rv_v7_failed = true; }
    return r;
}

enum fs_result rv_data_list(const char *path, ramfs_emit emit, void *context)
{
    return rv_v7_volume.inode_count ? ourfs_v7_list(&rv_v7_volume, path, emit, context)
                                    : persist_list(&rv_data_volume, path, emit, context);
}

enum fs_result
rv_v7_replace(const char *path, size_t size, size_t offset, const void *bytes, size_t count, bool preserve)
{
    if (!rv_v7_writable()) { return rv_v7_failed ? FS_IO : FS_READ_ONLY; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r = ourfs_v7_replace(&rv_v7_volume, work, path, size, offset, bytes, count, preserve);
    (void)kfree(work);
    if (r == FS_IO || r == FS_CORRUPT) { rv_v7_failed = true; }
    return r;
}

enum fs_result rv_data_replace(const char *path, const void *bytes, size_t count)
{
    return rv_v7_volume.inode_count ? rv_v7_replace(path, count, 0, bytes, count, false)
                                    : persist_write(&rv_data_volume, path, bytes, count, false);
}

enum fs_result rv_data_namespace(uint64_t call, const char *path, const char *target, bool directory)
{
    if (!rv_v7_volume.inode_count) {
        if (call == UOS_SYS_MKDIR) { return persist_mkdir(&rv_data_volume, path); }
        if (call == UOS_SYS_REMOVE) { return persist_remove(&rv_data_volume, path, directory); }
        return persist_rename(&rv_data_volume, path, target);
    }
    if (!rv_v7_writable()) { return rv_v7_failed ? FS_IO : FS_READ_ONLY; }
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r;
    if (call == UOS_SYS_MKDIR) {
        r = ourfs_v7_mkdir(&rv_v7_volume, work, path);
    } else if (call == UOS_SYS_REMOVE) {
        r = ourfs_v7_unlink(&rv_v7_volume, work, path, directory);
    } else {
        r = ourfs_v7_rename(&rv_v7_volume, work, path, target, false);
    }
    (void)kfree(work);
    if (r == FS_IO || r == FS_CORRUPT) { rv_v7_failed = true; }
    return r;
}

int64_t rv_read_line(struct app *app, char *line, size_t capacity)
{
    size_t length = 0;
    bool overflow = false;
    for (;;) {
        rv_net_poll();
        if (rv_time() >= app->deadline) { return UOS_EINTR; }
        unsigned char key;
        if (!rv_console_poll(&key)) { continue; }
        if (key == '\n' && rv_skip_lf) {
            rv_skip_lf = false;
            continue;
        }
        rv_skip_lf = key == '\r';
        if (key == '\r' || key == '\n') {
            rv_print("\r\n");
            line[length] = 0;
            return overflow ? UOS_ERROR : (int64_t)length;
        }
        if (key == 3) {
            rv_print("^C\r\n");
            return UOS_ERROR;
        }
        if (key == 4 && !length) { return UOS_EOF; }
        if ((key == 8 || key == 127) && length && !overflow) {
            --length;
            rv_print("\b \b");
        }
        if (key >= ' ' && key < 127 && !overflow) {
            if (length == capacity - 1) {
                overflow = true;
            } else {
                line[length++] = (char)key;
                rv_write((const char *)&key, 1);
            }
        }
    }
}

void rv_list_ram(const char *name, bool directory, size_t bytes, void *context)
{
    struct listing *list = context;
    if (list->found || list->remaining--) { return; }
    size_t i = 0;
    while (name[i] && i + 1 < sizeof(list->entry.name)) {
        list->entry.name[i] = name[i];
        ++i;
    }
    list->entry.bytes = bytes;
    list->entry.type = directory ? UOS_DIRECTORY : UOS_FILE;
    list->found = true;
}
bool rv_list_boot(const struct fat32_entry *entry, void *context)
{
    if (!rv_equals(entry->name, ".") && !rv_equals(entry->name, "..")) {
        rv_list_ram(entry->alias, entry->directory, entry->size, context);
    }
    return !((const struct listing *)context)->found;
}

enum fs_result rv_data_stat(const char *path, bool *directory, uint64_t *size)
{
    if (rv_v7_volume.inode_count) { return ourfs_v7_stat(&rv_v7_volume, path, directory, size); }
    enum fs_result r = persist_stat(&rv_data_volume, path, directory);
    *size = 0;
    if (r == FS_OK && !*directory) {
        struct listing first = {0};
        r = persist_list(&rv_data_volume, path, rv_list_ram, &first);
        *size = first.entry.bytes;
    }
    return r;
}

int64_t rv_stat_file(struct app *p, const char *path, struct uos_entry *out)
{
    const char *fat = rv_boot_path(p, path);
    struct listing list = {0};
    if (rv_data_route(p, path)) {
        char relative[RAMFS_PATH_MAX];
        bool directory;
        uint64_t bytes;
        if (!rv_data_path(p, path, relative) || rv_data_stat(relative, &directory, &bytes) != FS_OK) {
            return UOS_ENOENT;
        }
        if (directory) {
            rv_list_ram("", true, 0, &list);
        } else {
            const char *name = relative;
            for (const char *part = relative; *part; ++part) {
                if (*part == '/') { name = part + 1; }
            }
            rv_list_ram(name, false, (size_t)bytes, &list);
        }
    } else if (fat) {
        if (rv_equals(fat, "/") || rv_equals(fat, ".")) {
            rv_list_ram("boot", true, 0, &list);
        } else {
            struct fat32_entry entry;
            if (fat32_lookup(&rv_boot_volume, fat, &entry) != FS_OK) { return UOS_ENOENT; }
            rv_list_boot(&entry, &list);
        }
    } else {
        int node;
        if (ramfs_lookup(p->cwd < 0 ? 0 : p->cwd, path, &node) != FS_OK) { return UOS_ENOENT; }
        char canonical[RAMFS_PATH_MAX];
        struct fs_metadata meta;
        if (ramfs_node_path(node, canonical, sizeof(canonical)) != FS_OK || ramfs_metadata(canonical, &meta) != FS_OK) {
            return UOS_ENOENT;
        }
        rv_list_ram("", (meta.mode & FS_MODE_TYPE) == FS_MODE_DIR, (size_t)meta.bytes, &list);
    }
    *out = list.entry;
    return 0;
}

/* A v7 descriptor stores its canonical path. Keep that path bound to the
 * same inode until the last descriptor closes, including across fork. */
bool rv_v7_path_busy(const char *path, bool write, bool subtree)
{
    if (!rv_v7_volume.inode_count) { return false; }
    size_t length = rv_text_length(path);
    if (rv_pipeline_destination && write) {
        size_t n = 0;
        while (n < length && rv_pipeline_destination[n] == path[n]) { ++n; }
        if (n == length &&
            (!rv_pipeline_destination[n] || (subtree && (length == 1 || rv_pipeline_destination[n] == '/')))) {
            return true;
        }
    }
    for (unsigned i = 0; i < DEPTH + UOS_PIPE_STAGES; ++i) {
        const struct app *app = i < DEPTH ? &rv_apps[i] : &rv_stages_pool[i - DEPTH];
        for (unsigned j = 0; j < HANDLES; ++j) {
            const struct file *file = &app->files[j];
            if (!file->live || !file->v7 || (!write && !file->writable)) { continue; }
            size_t n = 0;
            while (n < length && file->path[n] == path[n]) { ++n; }
            if (n == length && (!file->path[n] || (subtree && (length == 1 || file->path[n] == '/')))) { return true; }
        }
    }
    return false;
}

int64_t rv_open_file(struct app *app, const char *path, unsigned flags)
{
    if (flags & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC | UOS_EXCL | UOS_APPEND | UOS_CLOEXEC)) {
        return UOS_ERROR;
    }
    for (unsigned i = 0; i < HANDLES; ++i) {
        struct file *file = &app->files[i];
        if (file->live) { continue; }
        const char *fat = rv_boot_path(app, path), *bytes;
        file->data = rv_data_route(app, path);
        file->fat = false;
        file->writable = false;
        file->buf = NULL;
        file->v7 = file->data && rv_v7_volume.inode_count;
        file->capacity = 0;
        file->flags = flags;
        if (flags & UOS_WRITE) {
            if (!file->data || !rv_data_writable()) { return UOS_EACCES; }
            if (!rv_data_path(app, path, file->path)) { return UOS_ENOENT; }
            bool directory = false;
            uint64_t bytes;
            enum fs_result st = rv_data_stat(file->path, &directory, &bytes);
            if (st == FS_OK && directory) { return UOS_ERROR; }
            if (st == FS_OK && (flags & UOS_EXCL)) { return UOS_EEXIST; }
            if (st == FS_NOT_FOUND && !(flags & UOS_CREATE)) { return UOS_ENOENT; }
            if (st != FS_OK && st != FS_NOT_FOUND) { return rv_data_error(st); }
            if (file->v7) {
                if (rv_v7_path_busy(file->path, true, false)) { return UOS_EBUSY; }
                if (st == FS_NOT_FOUND || (flags & UOS_TRUNC)) {
                    st = rv_v7_replace(file->path, 0, 0, NULL, 0, false);
                    if (st != FS_OK) { return rv_data_error(st); }
                    bytes = 0;
                }
                file->size = bytes;
                file->offset = 0;
                file->writable = true;
                file->live = true;
                return (int64_t)(i + 1);
            }
            file->buf = kmalloc(DATA_V5_FILE_BYTES);
            if (!file->buf) { return UOS_ENOMEM; }
            file->capacity = DATA_V5_FILE_BYTES;
            file->size = 0;
            if (st == FS_OK && !(flags & UOS_TRUNC)) {
                enum fs_result rd =
                    persist_read(&rv_data_volume, file->path, 0, file->buf, file->capacity, &file->size);
                if (rd != FS_OK) {
                    (void)kfree(file->buf);
                    file->buf = NULL;
                    return rv_data_error(rd);
                }
            }
            file->writable = true;
            file->offset = 0;
            file->live = true;
            return (int64_t)(i + 1);
        }
        if (flags != UOS_READ && flags != (UOS_READ | UOS_CLOEXEC)) { return UOS_EACCES; }
        if (file->data) {
            bool directory;
            uint64_t bytes;
            if (!rv_data_path(app, path, file->path) || rv_data_stat(file->path, &directory, &bytes) != FS_OK ||
                directory) {
                return UOS_ENOENT;
            }
            if (rv_v7_path_busy(file->path, false, false)) { return UOS_EBUSY; }
            file->size = bytes;
        } else if (fat) {
            if (fat32_lookup(&rv_boot_volume, fat, &file->entry) != FS_OK || file->entry.directory) {
                return UOS_ENOENT;
            }
            file->size = file->entry.size;
            file->fat = true;
        } else {
            int node;
            if (ramfs_lookup(app->cwd < 0 ? 0 : app->cwd, path, &node) != FS_OK ||
                ramfs_node_path(node, file->path, sizeof(file->path)) != FS_OK ||
                ramfs_read(0, file->path, &bytes, &file->size) != FS_OK) {
                return UOS_ENOENT;
            }
            file->fat = false;
        }
        file->offset = 0;
        file->live = true;
        return (int64_t)(i + 1);
    }
    return UOS_ENOSPC;
}

int64_t rv_close_file(struct app *app, struct file *file)
{
    unsigned inode = file->record_inode;
    if (!inode && file->v7 && ourfs_v7_file_id(&rv_v7_volume, file->path, &inode) != FS_OK) { inode = 0; }
    if (inode) { record_release(&rv_file_records, (uintptr_t)app, inode); }
    int64_t r = 0;
    if (file->writable && !file->v7) {
        enum fs_result wr =
            persist_write(&rv_data_volume, file->path, file->buf ? file->buf : (const void *)"", file->size, false);
        r = wr == FS_OK ? 0 : rv_data_error(wr);
    }
    if (file->buf) {
        (void)kfree(file->buf);
        file->buf = NULL;
    }
    *file = (struct file){0};
    return r;
}

int64_t rv_file_read(struct file *file, void *out, size_t capacity)
{
    if (!(file->flags & UOS_READ)) { return UOS_EACCES; }
    if (file->offset >= file->size) { return 0; }
    size_t size = file->size - file->offset, count = 0;
    if (size > capacity) { size = capacity; }
    if (!size) { return 0; }
    if (file->writable && !file->v7) {
        memcpy(out, file->buf + file->offset, size);
        count = size;
    } else if (file->data) {
        enum fs_result r = rv_data_read(file->path, file->offset, out, size, &count);
        if (r != FS_OK) { return rv_data_error(r); }
    } else if (file->fat) {
        if (fat32_read(&rv_boot_volume, &file->entry, (uint32_t)file->offset, out, size, &count) != FS_OK) {
            return UOS_ERROR;
        }
    } else {
        const char *data;
        size_t available;
        if (ramfs_read(0, file->path, &data, &available) != FS_OK || file->offset > available ||
            size > available - file->offset) {
            return UOS_ERROR;
        }
        memcpy(out, data + file->offset, size);
        count = size;
    }
    file->offset += count;
    return (int64_t)count;
}
