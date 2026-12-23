/* Streaming host transport for logical OurFS backups. Paths and payloads are hex. */
#include "ourfs_v7.h"
#include "sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { CHUNK = OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR };
static const char digits[] = "0123456789abcdef";
static size_t export_prefix;

static bool seek_sector(FILE *file, uint64_t lba)
{ return lba <= INT64_MAX / 512 && !_fseeki64(file, (int64_t)lba * 512, SEEK_SET); }
static enum block_result read_sector(void *file, uint64_t lba, unsigned char *bytes)
{ return seek_sector(file, lba) && fread(bytes, 1, 512, file) == 512 ? BLOCK_OK : BLOCK_IO; }
static enum block_result write_sector(void *file, uint64_t lba, const unsigned char *bytes)
{ return seek_sector(file, lba) && fwrite(bytes, 1, 512, file) == 512 ? BLOCK_OK : BLOCK_IO; }
static enum block_result sync_file(void *file)
{ return !fflush(file) && !_commit(_fileno(file)) ? BLOCK_OK : BLOCK_IO; }

struct scrub_io {
    FILE *file;
    uint64_t budget, reads;
    bool exhausted, corrupt;
};
static enum block_result scrub_read(void *context, uint64_t lba, unsigned char *bytes)
{
    struct scrub_io *io = context;
    if (io->reads == io->budget) {
        io->exhausted = true;
        return BLOCK_IO;
    }
    ++io->reads;
    return read_sector(io->file, lba, bytes);
}

static bool inode_path(const struct ourfs_v7_volume *volume, unsigned id, char *path, size_t room)
{
    char reversed[RAMFS_PATH_MAX];
    size_t used = sizeof(reversed) - 1;
    reversed[used] = 0;
    while (id != 1) {
        struct ourfs_v7_inode_info entry;
        if (!id || ourfs_v7_inode_info(volume, id, &entry) != FS_OK || !entry.present) { return false; }
        size_t n = strlen(entry.name);
        if (!n || n >= used) { return false; }
        used -= n;
        memcpy(reversed + used, entry.name, n);
        reversed[--used] = '/';
        id = (unsigned)entry.parent;
    }
    const char *result = reversed[used] ? reversed + used : "/";
    if (strlen(result) >= room) { return false; }
    strcpy(path, result);
    return true;
}

struct owner_query {
    const struct ourfs_v7_volume *volume;
    uint64_t block;
};
static void print_owner(unsigned id, uint64_t physical, uint64_t logical, bool data, void *context)
{
    const struct owner_query *query = context;
    if (physical != query->block) { return; }
    char path[RAMFS_PATH_MAX] = "(unresolved)";
    (void)inode_path(query->volume, id, path, sizeof(path));
    printf(
        "block=%llu inode=%u logical=%llu role=%s path=%s\n", (unsigned long long)physical, id,
        (unsigned long long)logical, data ? "data" : "extent", path);
}

static bool scrub_volume(const struct ourfs_v7_volume *volume, struct scrub_io *io, char **args)
{
    struct ourfs_v7_scrub cursor = {0};
    unsigned long long offset, extent;
    unsigned done;
    char tail;
    if (sscanf(args[6], "%u:%llu:%llu:%u%c", &cursor.inode, &offset, &extent, &done, &tail) != 4 || done > 1 ||
        offset % CHUNK) {
        return false;
    }
    cursor.offset = offset;
    cursor.extent = extent;
    cursor.done = done;
    unsigned char block[CHUNK];
    bool pending;
    if (ourfs_v7_check(&volume->journal, &pending) != FS_OK || pending) { return false; }
    unsigned advanced = 0;
    while (!cursor.done) {
        struct ourfs_v7_scrub before = cursor;
        enum fs_result result = ourfs_v7_scrub_step(volume, &cursor, block);
        if (io->exhausted) {
            cursor = before;
            break;
        }
        if (result != FS_OK) {
            io->corrupt = result == FS_CORRUPT;
            char path[RAMFS_PATH_MAX] = "(unresolved within budget)";
            (void)inode_path(volume, cursor.inode, path, sizeof(path));
            fprintf(
                stderr, "Scrub failure=%d inode=%u logical_block=%llu physical_block=%llu path=%s\n", result,
                cursor.inode, (unsigned long long)(cursor.offset / CHUNK), (unsigned long long)cursor.failed_block,
                path);
            return false;
        }
        ++advanced;
    }
    if (!advanced && !cursor.done) {
        fputs("Scrub budget too small to advance.\n", stderr);
        return false;
    }
    printf(
        "%u:%llu:%llu:%u %llu\n", cursor.inode, (unsigned long long)cursor.offset, (unsigned long long)cursor.extent,
        cursor.done, (unsigned long long)io->reads);
    return true;
}

static void hex(const void *data, size_t length)
{
    const unsigned char *bytes = data;
    for (size_t i = 0; i < length; ++i) {
        putchar(digits[bytes[i] >> 4]);
        putchar(digits[bytes[i] & 15]);
    }
}
static bool unhex(const char *hexdata, void *output, size_t length)
{
    unsigned char *bytes = output;
    for (size_t i = 0; i < length; ++i) {
        const char *hi = strchr(digits, hexdata[2 * i]), *lo = strchr(digits, hexdata[2 * i + 1]);
        if (!hi || !lo || !*hi || !*lo) { return false; }
        bytes[i] = (unsigned char)((hi - digits) * 16 + (lo - digits));
    }
    return true;
}

static bool validate(const struct ourfs_v7_volume *volume)
{
    bool pending;
    if (ourfs_v7_check(&volume->journal, &pending) != FS_OK || pending) {
        fputs("v7 transfer requires a clean journal. Check and recover a copy first.\n", stderr);
        return false;
    }
    size_t size = ourfs_v7_workspace(volume);
    void *workspace = size && size <= 256 * 1024 * 1024 ? malloc(size) : NULL;
    bool ok = workspace && ourfs_v7_validate(volume, workspace, size) == FS_OK;
    free(workspace);
    return ok;
}

static bool export_entry(const struct ourfs_v7_volume *, const char *, bool);
struct listing {
    const struct ourfs_v7_volume *volume;
    const char *path;
    bool ok;
};
static void export_child(const char *name, bool directory, size_t size, void *context)
{
    (void)size;
    struct listing *list = context;
    if (!list->ok) { return; }
    char path[RAMFS_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", list->path[1] ? list->path : "", name);
    list->ok = n > 0 && (size_t)n < sizeof(path) && export_entry(list->volume, path, directory);
}

static bool export_entry(const struct ourfs_v7_volume *volume, const char *path, bool directory)
{
    struct fs_metadata info;
    if (ourfs_v7_metadata(volume, path, &info) != FS_OK || info.links != 1) { return false; }
    printf(
        "%c %u %u %u %llu ", directory ? 'D' : 'F', info.mode & 07777, info.uid, info.gid,
        (unsigned long long)(directory ? 0 : info.bytes));
    const char *relative = path + export_prefix;
    if (!*relative) { relative = "/"; }
    hex(relative, strlen(relative));
    putchar('\n');
    if (directory) {
        struct listing list = {volume, path, true};
        return ourfs_v7_list(volume, path, export_child, &list) == FS_OK && list.ok;
    }
    struct sha256 hash;
    sha256_init(&hash);
    for (uint64_t at = 0; at < info.bytes; at += CHUNK) {
        unsigned char buffer[CHUNK];
        size_t length;
        bool allocated;
        if (ourfs_v7_read_block(volume, (unsigned)info.inode, at, buffer, &length, &allocated) != FS_OK ||
            length != (info.bytes - at < CHUNK ? info.bytes - at : CHUNK)) {
            return false;
        }
        sha256_update(&hash, buffer, length);
        if (allocated) {
            printf("B %llu ", (unsigned long long)at);
            hex(buffer, length);
            putchar('\n');
        }
    }
    unsigned char digest[32];
    sha256_final(&hash, digest);
    printf("H ");
    hex(digest, sizeof(digest));
    putchar('\n');
    return !ferror(stdout);
}

static bool metadata(
    const struct ourfs_v7_volume *volume, struct ourfs_v7_mutation *work, const char *path, unsigned mode, unsigned uid,
    unsigned gid)
{ return ourfs_v7_chown(volume, work, path, uid, gid) == FS_OK && ourfs_v7_chmod(volume, work, path, mode) == FS_OK; }

static bool restore_entries(const struct ourfs_v7_volume *volume, struct ourfs_v7_mutation *work, bool partial)
{
    char line[2 * CHUNK + 80], path[RAMFS_PATH_MAX] = {0};
    unsigned mode = 0, uid = 0, gid = 0, id = 0;
    unsigned long long size = 0, next = 0;
    bool root = partial;
    while (fgets(line, sizeof(line), stdin)) {
        size_t count = strlen(line);
        if (!count || line[count - 1] != '\n') { return false; }
        line[--count] = 0;
        if (line[0] == 'H') {
            unsigned char digest[32];
            if (!id || count != 66 || line[1] != ' ' || !unhex(line + 2, digest, sizeof(digest)) ||
                !metadata(volume, work, path, mode, uid, gid)) {
                return false;
            }
            id = 0;
        } else if (line[0] == 'B') {
            unsigned long long offset;
            int head = 0;
            if (!id || sscanf(line, "B %llu %n", &offset, &head) != 1 || !head || offset < next || offset >= size ||
                offset % CHUNK) {
                return false;
            }
            size_t bytes = size - offset < CHUNK ? (size_t)(size - offset) : CHUNK;
            unsigned char buffer[CHUNK];
            if (count != (size_t)head + 2 * bytes || !unhex(line + head, buffer, bytes) ||
                ourfs_v7_patch_inode(volume, work, id, (uint32_t)size, (uint32_t)offset, buffer, bytes) != FS_OK) {
                return false;
            }
            next = offset + bytes;
        } else {
            char type;
            int head = 0;
            if (id || sscanf(line, "%c %u %u %u %llu %n", &type, &mode, &uid, &gid, &size, &head) != 5 || !head ||
                (type != 'D' && type != 'F') || mode > 07777 || size > ourfs_v7_write_limit(volume) ||
                (type == 'D' && size)) {
                return false;
            }
            size_t chars = count - (size_t)head, bytes = chars / 2;
            if (!bytes || chars % 2 || bytes >= sizeof(path) || !unhex(line + head, path, bytes) ||
                memchr(path, 0, bytes) || path[0] != '/') {
                return false;
            }
            path[bytes] = 0;
            if (!root) {
                if (strcmp(path, "/") || type != 'D') { return false; }
                root = true;
            } else {
                bool directory;
                uint64_t present;
                if (ourfs_v7_stat(volume, path, &directory, &present) != FS_NOT_FOUND) { return false; }
                if (type == 'D') {
                    if (ourfs_v7_mkdir(volume, work, path) != FS_OK) { return false; }
                } else if (ourfs_v7_replace(volume, work, path, size, 0, NULL, 0, false) != FS_OK ||
                           ourfs_v7_file_id(volume, path, &id) != FS_OK) {
                    return false;
                }
            }
            next = 0;
            if (type == 'D' && !metadata(volume, work, path, mode, uid, gid)) { return false; }
        }
    }
    return root && !id && !ferror(stdin);
}

static void page_entry(const char *name, bool directory, size_t bytes, void *context)
{
    (void)context;
    printf("%c %llu ", directory ? 'D' : 'F', (unsigned long long)bytes);
    hex(name, strlen(name));
    putchar('\n');
}

int main(int argc, char **argv)
{
    bool fresh = argc == 5 && !strcmp(argv[1], "restore");
    bool restore = fresh || (argc == 5 && !strcmp(argv[1], "import"));
    bool path_export = argc == 6 && !strcmp(argv[1], "export-path");
    bool page = argc == 8 && !strcmp(argv[1], "page");
    bool snapshot = argc == 6 && !strcmp(argv[1], "export");
    bool scrub = argc == 7 && !strcmp(argv[1], "scrub");
    bool owners = argc == 6 && !strcmp(argv[1], "owners");
    if (!restore && !snapshot && !path_export && !page && !scrub && !owners &&
        (argc != 5 || strcmp(argv[1], "export"))) {
        return 2;
    }
    char *end;
    uint64_t first = strtoull(argv[3], &end, 10);
    if (*end || !first) { return 2; }
    uint64_t sectors = strtoull(argv[4], &end, 10);
    if (*end || !sectors || sectors > UINT64_MAX - first) { return 2; }
    FILE *image = (page || scrub) ? _fsopen(argv[2], "rb", _SH_DENYWR) : fopen(argv[2], restore ? "r+b" : "rb");
    if (!image) {
        int status = page && errno == EACCES ? 4 : 1;
        perror(argv[2]);
        return status;
    }
    struct _stat64 info;
    struct block_device device = {
        .context = image,
        .sectors = first + sectors,
        .capacity_known = true,
        .read = read_sector,
        .write = restore ? write_sector : NULL,
        .flush = restore ? sync_file : NULL};
    struct scrub_io io = {.file = image};
    if (scrub) {
        io.budget = strtoull(argv[5], &end, 10);
        if (*end || !io.budget) {
            fclose(image);
            return 2;
        }
        device.context = &io;
        device.read = scrub_read;
    }
    struct ourfs_v7_volume volume;
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
    bool ok = !_fstat64(_fileno(image), &info) && (info.st_mode & _S_IFMT) == _S_IFREG && info.st_size > 0 &&
        device.sectors <= (uint64_t)info.st_size / 512;
    if (fresh && ok) {
        ok = ourfs_v7_format(
                 &device, first, sectors, 32,
                 OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX) == FS_OK;
    }
    ok = ok && ourfs_v7_volume_open(&volume, &device, first) == FS_OK;
    if (ok && scrub) {
        ok = scrub_volume(&volume, &io, argv);
    } else if (scrub && !ok && !io.exhausted) {
        io.corrupt = true;
        fputs("Scrub failure: unreadable volume geometry or superblock\n", stderr);
    } else if (ok && page) {
        bool pending, done;
        unsigned long cursor = strtoul(argv[6], &end, 10);
        ok = !*end && ourfs_v7_check(&volume.journal, &pending) == FS_OK && !pending;
        unsigned long count = strtoul(argv[7], &end, 10);
        unsigned next = (unsigned)cursor;
        ok = ok && !*end && next == cursor && count <= 1024 &&
            ourfs_v7_dir_page(&volume, argv[5], &next, (unsigned)count, &done, page_entry, NULL) == FS_OK;
        if (ok) { printf("P %u %u\n", next, done); }
    } else if (ok && owners) {
        struct owner_query query = {.volume = &volume, .block = strtoull(argv[5], &end, 10)};
        bool pending;
        ok = !*end && query.block < volume.blocks && ourfs_v7_check(&volume.journal, &pending) == FS_OK && !pending;
        unsigned total = ok ? ourfs_v7_total_inodes(&volume) : 0;
        for (unsigned inode = 1; inode <= total; ++inode) {
            unsigned failed = 0;
            (void)ourfs_v7_inspect(&volume, inode, print_owner, &query, &failed);
        }
    } else if (ok && restore && validate(&volume)) {
        struct ourfs_v7_mutation *work = malloc(sizeof(*work));
        ok = work && restore_entries(&volume, work, !fresh) && validate(&volume);
        free(work);
    } else if (ok && !restore && validate(&volume)) {
        const char *path = snapshot || path_export ? argv[5] : "/";
        bool directory = true;
        uint64_t bytes;
        if (path_export) { ok = ourfs_v7_stat(&volume, path, &directory, &bytes) == FS_OK; }
        if (snapshot) {
            struct fs_metadata entry;
            struct ourfs_v7_inode_info inode;
            ok = path[0] == '/' && path[1] && path[strlen(path) - 1] != '/' &&
                ourfs_v7_metadata(&volume, path, &entry) == FS_OK &&
                ourfs_v7_inode_info(&volume, (unsigned)entry.inode, &inode) == FS_OK && inode.snapshot;
            if (ok) { export_prefix = strlen(path); }
        }
        ok = ok && export_entry(&volume, path, directory) && !fflush(stdout);
    } else {
        ok = false;
    }
    if (fclose(image)) { ok = false; }
    if (!ok) { fputs("Could not transfer the v7 namespace and payload.\n", stderr); }
    return ok ? 0 : io.corrupt ? 3 : 1;
}
