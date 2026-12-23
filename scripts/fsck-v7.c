#include "ourfs_v7.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <io.h>

static bool number(const char *text, uint64_t *result)
{
    if (*text < '0' || *text > '9') { return false; }
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno || *end) { return false; }
    *result = value;
    return true;
}
static bool seek(FILE *file, uint64_t lba)
{ return lba <= INT64_MAX / OURFS_V7_SECTOR && !_fseeki64(file, (int64_t)lba * OURFS_V7_SECTOR, SEEK_SET); }
static enum block_result read_sector(void *file, uint64_t lba, unsigned char *bytes)
{ return seek(file, lba) && fread(bytes, 1, OURFS_V7_SECTOR, file) == OURFS_V7_SECTOR ? BLOCK_OK : BLOCK_IO; }
static enum block_result write_sector(void *file, uint64_t lba, const unsigned char *bytes)
{ return seek(file, lba) && fwrite(bytes, 1, OURFS_V7_SECTOR, file) == OURFS_V7_SECTOR ? BLOCK_OK : BLOCK_IO; }
static enum block_result sync_file(void *file)
{ return !fflush(file) && !_commit(_fileno(file)) ? BLOCK_OK : BLOCK_IO; }

struct ownership {
    const struct ourfs_v7_volume *volume;
    uint64_t block, owners;
    bool filter;
};
static void extent_owner(unsigned id, uint64_t physical, uint64_t logical, bool data, void *context)
{
    struct ownership *query = context;
    if (query->filter && physical != query->block) { return; }
    struct ourfs_v7_inode_info info;
    const char *name = ourfs_v7_inode_info(query->volume, id, &info) == FS_OK ? info.name : "?";
    printf(
        "inode=%u name=%s block=%llu logical=%llu role=%s\n", id, name, (unsigned long long)physical,
        (unsigned long long)logical, data ? "data" : "extent");
    ++query->owners;
}

static enum fs_result inspect(const struct ourfs_v7_volume *volume, unsigned inode, uint64_t block, bool filter)
{
    if (filter) {
        if (block >= volume->blocks) { return FS_BAD_ARGUMENT; }
        uint64_t sector = block * OURFS_V7_BLOCK_SECTORS;
        uint64_t journal = volume->journal.start - volume->first;
        const char *role = sector < journal + volume->journal.log_sectors && sector + OURFS_V7_BLOCK_SECTORS > journal
            ? "journal"
            : block >= volume->bitmap && block - volume->bitmap < volume->bitmap_blocks ? "bitmap"
            : block < volume->data                                                      ? "reserved metadata"
                                                                                        : "allocatable";
        unsigned char bitmap[512];
        uint64_t lba = volume->first + volume->bitmap * OURFS_V7_BLOCK_SECTORS + block / 4096;
        if (block_read(volume->device, lba, bitmap) != BLOCK_OK) { return FS_IO; }
        printf(
            "block=%llu lba=%llu region=%s bitmap=%s\n", (unsigned long long)block,
            (unsigned long long)(volume->first + sector), role,
            bitmap[(block % 4096) / 8] & (1u << (block % 8)) ? "allocated" : "free");
    } else {
        struct ourfs_v7_inode_info info;
        enum fs_result r = ourfs_v7_inode_info(volume, inode, &info);
        if (r != FS_OK || !info.present) { return r == FS_OK ? FS_NOT_FOUND : r; }
        printf("inode=%u parent=%llu name=%s\n", inode, (unsigned long long)info.parent, info.name);
    }
    struct ownership query = {volume, block, 0, filter};
    unsigned failed = 0;
    enum fs_result r = ourfs_v7_inspect(volume, inode, extent_owner, &query, &failed);
    if (r != FS_OK && failed) { fprintf(stderr, "fsck-v7: first invalid extent owner inode=%u (%d)\n", failed, r); }
    if (r == FS_OK && filter) {
        printf("extent_owners=%llu shared=%s\n", (unsigned long long)query.owners, query.owners > 1 ? "yes" : "no");
    }
    return r;
}

int main(int argc, char **argv)
{
    bool replay = false, repair = false, volume_selected = false;
    uint64_t first = 0, block = 0, inode = 0;
    bool block_query = false;
    const char *quota = NULL;
    struct ourfs_v7_journal log = {0};
    if (argc < 5 || !number(argv[2], &log.start) || !number(argv[3], &log.home_first) ||
        !number(argv[4], &log.home_count)) {
        goto usage;
    }
    for (int i = 5; i < argc; ++i) {
        uint64_t value;
        if (!strcmp(argv[i], "--replay") && !replay) {
            replay = true;
        } else if (!strcmp(argv[i], "--repair") && !repair) {
            repair = true;
        } else if (!strcmp(argv[i], "--journal-sectors") && !log.log_sectors && i + 1 < argc &&
                   number(argv[++i], &value) && value >= 2 && value <= OURFS_V7_TX_MAX + 1) {
            log.log_sectors = (unsigned)value;
        } else if (!strcmp(argv[i], "--volume") && !volume_selected && i + 1 < argc && number(argv[++i], &first)) {
            volume_selected = true;
        } else if (!strcmp(argv[i], "--block") && !block_query && i + 1 < argc && number(argv[++i], &block)) {
            block_query = true;
        } else if (!strcmp(argv[i], "--inode") && !inode && i + 1 < argc && number(argv[++i], &inode) && inode &&
                   inode <= UINT32_MAX) {
            /* Validated against the actual table below. */
        } else if (!strcmp(argv[i], "--quota") && !quota && i + 1 < argc) {
            quota = argv[++i];
        } else {
            goto usage;
        }
    }
    if ((!!inode + block_query + !!quota) > 1 ||
        ((inode || block_query || quota) && (!volume_selected || replay || repair))) {
        goto usage;
    }
    if (repair && !volume_selected) {
        fputs("fsck-v7: --repair requires --volume LBA\n", stderr);
        return 2;
    }
    struct _stat64 info;
    if (_stat64(argv[1], &info) || (info.st_mode & _S_IFMT) != _S_IFREG || info.st_size <= 0 ||
        info.st_size % OURFS_V7_SECTOR) {
        fputs("fsck-v7: expected a regular sector-aligned image file\n", stderr);
        return 1;
    }
    bool writable = replay || repair;
    FILE *image = fopen(argv[1], writable ? "r+b" : "rb");
    if (!image) {
        perror("fsck-v7");
        return 1;
    }
    if (_fstat64(_fileno(image), &info) || (info.st_mode & _S_IFMT) != _S_IFREG || info.st_size <= 0 ||
        info.st_size % OURFS_V7_SECTOR) {
        fclose(image);
        return 1;
    }
    struct block_device device = {
        .sectors = (uint64_t)info.st_size / OURFS_V7_SECTOR,
        .capacity_known = true,
        .context = image,
        .read = read_sector,
        .write = writable ? write_sector : NULL,
        .flush = writable ? sync_file : NULL};
    log.device = &device;
    struct ourfs_v7_volume volume;
    if (volume_selected &&
        (ourfs_v7_volume_open(&volume, &device, first) != FS_OK || volume.journal.start != log.start ||
         volume.journal.home_first != log.home_first || volume.journal.home_count != log.home_count ||
         volume.journal.log_sectors != (log.log_sectors ? log.log_sectors : OURFS_V7_LOG_SECTORS))) {
        fputs("fsck-v7: journal geometry does not match the volume superblock\n", stderr);
        fclose(image);
        return 1;
    }
    if (repair) {
        struct ourfs_v7_repair_report report = {0};
        bool resumed_journal = false;
        enum fs_result result = FS_NO_SPACE;
        if (volume.features & OURFS_V7_LARGE_INDEX) {
            bool pending = false;
            result = ourfs_v7_check(&log, &pending);
            if (result == FS_OK && pending) { result = ourfs_v7_replay(&log); }
            struct ourfs_v7_mutation *work = malloc(sizeof(*work));
            if (result == FS_OK) { result = work ? ourfs_v7_resume(&volume, work) : FS_NO_MEMORY; }
            free(work);
            if (result != FS_OK) {
                fprintf(stderr, "fsck-v7: recovery failed (%d)\n", result);
                fclose(image);
                return 1;
            }
            resumed_journal = pending;
            result = FS_NO_SPACE;
        }
        for (unsigned attempt = 0; attempt < 2 && result == FS_NO_SPACE; ++attempt) {
            size_t required = ourfs_v7_workspace(&volume);
            void *workspace = required && required <= 256 * 1024 * 1024 ? malloc(required) : NULL;
            result = workspace ? ourfs_v7_repair(&volume, workspace, required, &report) : FS_NO_SPACE;
            free(workspace);
        }
        report.journal_replayed += resumed_journal;
        int closed = fclose(image);
        if (result != FS_OK || closed) {
            fprintf(stderr, "fsck-v7: volume repair failed (%d)\n", result);
            return 1;
        }
        printf(
            "Volume repaired (journal_replayed=%u journal_cleared=%u staging_reclaimed=%u "
            "inodes_cleared=%u inode_blocks_reclaimed=%u extent_errors_cleared=%u bitmap_fixed=%u).\n",
            report.journal_replayed, report.journal_cleared, report.staging_reclaimed, report.inodes_cleared,
            report.inode_blocks_reclaimed, report.extent_errors_cleared, report.bitmap_fixed);
        return 0;
    }
    bool committed = false;
    enum fs_result result = ourfs_v7_check(&log, &committed);
    if (result == FS_OK && committed && replay) { result = ourfs_v7_replay(&log); }
    if (result == FS_OK && volume_selected) {
        if (committed && !replay) {
            fputs("fsck-v7: volume check requires the committed journal to be replayed first\n", stderr);
            fclose(image);
            return 1;
        }
        if (replay && (volume.features & OURFS_V7_LARGE_INDEX)) {
            struct ourfs_v7_mutation *work = malloc(sizeof(*work));
            result = work ? ourfs_v7_resume(&volume, work) : FS_NO_MEMORY;
            free(work);
        }
        size_t required = ourfs_v7_workspace(&volume);
        void *workspace = required && required <= 256 * 1024 * 1024 ? malloc(required) : NULL;
        if (result == FS_OK) { result = workspace ? ourfs_v7_validate(&volume, workspace, required) : FS_NO_SPACE; }
        if (result == FS_OK && replay) {
            struct ourfs_v7_mutation *work = malloc(sizeof(*work));
            result = work ? ourfs_v7_reap_all(&volume, work) : FS_NO_MEMORY;
            free(work);
            if (result == FS_OK) { result = ourfs_v7_validate(&volume, workspace, required); }
        }
        free(workspace);
        if (inode || block_query) {
            enum fs_result ownership = inspect(&volume, (unsigned)inode, block, block_query);
            if (result == FS_OK) { result = ownership; }
        }
        if (result == FS_OK && quota) {
            struct ourfs_v7_quota info;
            result = ourfs_v7_quota(&volume, NULL, quota, &info, false);
            if (result == FS_OK) {
                printf(
                    "Quota nodes=%llu/%llu logical_blocks=%llu/%llu\n", (unsigned long long)info.nodes,
                    (unsigned long long)info.max_nodes, (unsigned long long)info.blocks,
                    (unsigned long long)info.max_blocks);
            }
        }
        if (result != FS_OK) {
            fprintf(stderr, "fsck-v7: volume validation or inspection failed (%d)\n", result);
            fclose(image);
            return 1;
        }
        puts("Volume inode reachability, extent ownership and allocation bitmap verified.");
        if (volume.features & OURFS_V7_CHECKED) { puts("Shared extent leaves and data-block SHA-256 verified."); }
        struct ourfs_v7_space space;
        if (ourfs_v7_space_info(&volume, &space) != FS_OK) {
            fclose(image);
            return 1;
        }
        printf(
            "v7 blocks reserved=%llu allocated=%llu free=%llu\n", (unsigned long long)space.reserved,
            (unsigned long long)space.allocated, (unsigned long long)space.free);
    }
    int closed = fclose(image);
    if (result != FS_OK || closed) {
        fprintf(
            stderr, "fsck-v7: %s\n", result == FS_CORRUPT ? "corrupt redo record" : "journal geometry or I/O failure");
        return 1;
    }
    puts(committed ? (replay ? "Journal replayed and cleared." : "Valid committed redo record.") : "Journal empty.");
    return 0;
usage:
    fputs(
        "Usage: fsck-v7 IMAGE JOURNAL_LBA HOME_FIRST_LBA HOME_SECTORS [--journal-sectors N] [--volume LBA] [--replay|--repair|--inode ID|--block N|--quota /DIR]\n",
        stderr);
    return 2;
}
