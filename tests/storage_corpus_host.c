#include "host_assert.h"
#include "cpu.h"
#include "fat32.h"
#include "fuse.h"
#include "iso9660.h"
#include "ourfs_v7.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CASES = 50000, SECTOR = 512, V7_SECTORS = 4096, FAT_SECTORS = 70000 };
static unsigned char *media;
static unsigned sectors;
static uint32_t random_state = 0x68c49732;
static const struct vfs_virtual_ops *fuse_ops;

uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 1000; }
void fs_get_identity(unsigned *uid, unsigned *gid) { *uid = *gid = 0; }
bool vfs_mounted_aux(unsigned type) { return type == VFS_FUSE && fuse_ops; }
enum fs_result vfs_mount_aux(unsigned type, const struct vfs_virtual_ops *ops)
{
    assert(type == VFS_FUSE);
    fuse_ops = ops;
    return FS_OK;
}
enum fs_result vfs_unmount_aux(unsigned type)
{
    assert(type == VFS_FUSE);
    fuse_ops = NULL;
    return FS_OK;
}

static uint32_t random_word(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}
static void mutate(unsigned char *data, size_t bytes, unsigned mode)
{
    unsigned limit = 1 + mode % 5;
    for (unsigned i = 0; i < limit; ++i) {
        size_t offset = random_word() % bytes;
        data[offset] ^= (unsigned char)(1 + random_word() % 255);
    }
}
static enum block_result read_sector(void *ignored, uint64_t lba, unsigned char *bytes)
{
    (void)ignored;
    if (lba >= sectors) { return BLOCK_RANGE; }
    memcpy(bytes, media + lba * SECTOR, SECTOR);
    return BLOCK_OK;
}
static enum block_result write_sector(void *ignored, uint64_t lba, const unsigned char *bytes)
{
    (void)ignored;
    if (lba >= sectors) { return BLOCK_RANGE; }
    memcpy(media + lba * SECTOR, bytes, SECTOR);
    return BLOCK_OK;
}
static enum block_result flush(void *ignored)
{
    (void)ignored;
    return BLOCK_OK;
}
static struct block_device media_init(unsigned count)
{
    sectors = count;
    media = calloc(count, SECTOR);
    assert(media);
    return (struct block_device){
        .sectors = count, .capacity_known = true, .read = read_sector, .write = write_sector, .flush = flush};
}
static void v7_cases(void)
{
    struct block_device disk = media_init(V7_SECTORS);
    struct ourfs_v7_volume volume;
    assert(
        ourfs_v7_format(&disk, 0, sectors, 32, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX) == FS_OK);
    assert(ourfs_v7_volume_open(&volume, &disk, 0) == FS_OK);
    static struct ourfs_v7_mutation work;
    unsigned char block[4096];
    static unsigned char multi_extent[9 * 4096];
    memset(multi_extent, 0xaa, sizeof(multi_extent));
    assert(ourfs_v7_mkdir(&volume, &work, "/tree") == FS_OK);
    assert(
        ourfs_v7_replace(
            &volume, &work, "/tree/file", sizeof(multi_extent), 0, multi_extent, sizeof(multi_extent), false) == FS_OK);
    uint64_t extent;
    memcpy(&extent, media + (volume.inodes + 2) * 4096 + 24, sizeof(extent));
    assert(extent >= volume.data && extent < volume.blocks);
    uint64_t targets[] = {
        0, volume.inodes * 8, (volume.inodes + 1) * 8, (volume.inodes + 2) * 8, volume.bitmap * 8, extent * 8};
    size_t capacity = ourfs_v7_workspace(&volume);
    void *workspace = malloc(capacity);
    assert(workspace && ourfs_v7_validate(&volume, workspace, capacity) == FS_OK);
    unsigned char *parent = media + (volume.inodes + 1) * 4096 + 8;
    parent[0] = 2;
    assert(ourfs_v7_validate(&volume, workspace, capacity) == FS_CORRUPT);
    parent[0] = 1;
    unsigned char *depth = media + extent * 4096 + 8;
    unsigned char original = *depth;
    *depth = 0xff;
    assert(ourfs_v7_validate(&volume, workspace, capacity) == FS_CORRUPT);
    *depth = original;
    for (unsigned i = 0; i < CASES; ++i) {
        unsigned char *target = media + targets[i % (sizeof(targets) / sizeof(*targets))] * SECTOR;
        unsigned char saved[SECTOR];
        memcpy(saved, target, SECTOR);
        mutate(target, SECTOR, i);
        struct ourfs_v7_volume current;
        if (ourfs_v7_volume_open(&current, &disk, 0) == FS_OK) {
            (void)ourfs_v7_validate(&current, workspace, capacity);
            size_t count = 0;
            enum fs_result r = ourfs_v7_read(&current, "/tree/file", 0, block, sizeof(block), &count);
            assert(r != FS_OK || count <= sizeof(block));
        }
        memcpy(target, saved, SECTOR);
    }
    free(workspace);
    free(media);
}
static void fat_cases(void)
{
    struct block_device disk = media_init(FAT_SECTORS);
    unsigned char *mbr = media + 446;
    mbr[4] = 12;
    mbr[8] = 1;
    uint32_t length = sectors - 1;
    memcpy(mbr + 12, &length, 4);
    media[510] = 0x55;
    media[511] = 0xaa;
    assert(fat32_format(&disk, 1, length, "OUROSBOOT  ") == FS_OK);
    struct fat32_volume clean;
    assert(fat32_mount(&clean, &disk) == FS_OK && fat32_enable_writes(&clean) == FS_OK);
    assert(fat32_mkdir(&clean, "/tree") == FS_OK);
    assert(fat32_replace(&clean, "/tree/sample.bin", 3, 0, "yes", 3, false) == FS_OK);
    struct fat32_entry file, dir;
    assert(fat32_lookup(&clean, "/tree", &dir) == FS_OK && fat32_lookup(&clean, "/tree/sample.bin", &file) == FS_OK);
    struct fat32_volume readonly;
    assert(fat32_mount(&readonly, &disk) == FS_OK);
    size_t needed = fat32_check_workspace(&readonly);
    void *check = malloc(needed);
    assert(check && fat32_check(&readonly, check, needed, false) == FS_OK);
    size_t mirror = (size_t)(readonly.fat_lba + readonly.fat_sectors) * SECTOR;
    memset(media + mirror + 4 * file.cluster, 0, 4); /* Torn update in the second FAT. */
    assert(fat32_check(&readonly, check, needed, false) == FS_CORRUPT);
    assert(fat32_check(&readonly, check, needed, true) == FS_OK);
    assert(fat32_check(&readonly, check, needed, false) == FS_OK);
    free(check);
    uint32_t targets[] = {
        1, clean.fat_lba, clean.fat_lba + clean.fat_sectors, clean.data_lba + (dir.cluster - 2) * clean.spc,
        clean.data_lba};
    for (unsigned i = 0; i < CASES; ++i) {
        unsigned char *target = media + targets[i % (sizeof(targets) / sizeof(*targets))] * SECTOR;
        unsigned char saved[SECTOR];
        memcpy(saved, target, SECTOR);
        mutate(target, SECTOR, i);
        struct fat32_volume volume;
        if (fat32_mount(&volume, &disk) == FS_OK && fat32_lookup(&volume, "/tree/sample.bin", &file) == FS_OK &&
            !file.directory) {
            unsigned char chunk[128];
            size_t count = 0;
            enum fs_result r = fat32_read(&volume, &file, 0, chunk, sizeof(chunk), &count);
            assert(r != FS_OK || count <= sizeof(chunk));
        }
        memcpy(target, saved, SECTOR);
    }
    free(media);
}
static enum fs_result iso_read_buffer(void *ignored, uint64_t offset, void *bytes, size_t size)
{
    (void)ignored;
    if (offset > (uint64_t)sectors * SECTOR || size > (uint64_t)sectors * SECTOR - offset) { return FS_IO; }
    memcpy(bytes, media + offset, size);
    return FS_OK;
}
static void iso_cases(const char *path)
{
    (void)media_init(24 * 4);
    FILE *fixture = fopen(path, "rb");
    assert(fixture && fread(media, 1, sectors * SECTOR, fixture) == sectors * SECTOR);
    fclose(fixture);
    struct iso_volume clean;
    assert(iso_mount(&clean, sectors * SECTOR, iso_read_buffer, NULL) == FS_OK);
    struct iso_node node;
    assert(iso_lookup(&clean, "/LINK", &node) == FS_OK);
    static const unsigned targets[] = {16 * 4, 17 * 4, 20 * 4, 22 * 4};
    for (unsigned i = 0; i < CASES; ++i) {
        unsigned char *target = media + targets[i % 4] * SECTOR;
        unsigned char saved[SECTOR];
        memcpy(saved, target, SECTOR);
        mutate(target, SECTOR, i);
        struct iso_volume volume;
        if (iso_mount(&volume, sectors * SECTOR, iso_read_buffer, NULL) == FS_OK) {
            (void)iso_lookup(&volume, "/LINK", &node);
            if (iso_lookup(&volume, "/Mixed-Case.txt", &node) == FS_OK && !node.directory) {
                unsigned char chunk[128];
                size_t count = 0;
                enum fs_result r = iso_read(&volume, &node, 0, chunk, sizeof(chunk), &count);
                assert(r != FS_OK || count <= sizeof(chunk));
            }
        }
        memcpy(target, saved, SECTOR);
    }
    free(media);
}
static void fuse_cases(void)
{
    assert(fuse_ioctl(1, UOS_IOCTL_FUSE_MOUNT, NULL, 0) == FS_OK);
    for (unsigned i = 0; i < CASES; ++i) {
        struct uos_fuse_message message;
        struct vfs_virtual_node info;
        struct uos_entry entry = {.type = UOS_FILE, .bytes = 4, .name = "item"};
        unsigned char buffer[16] = {0};
        bool found = false;
        size_t count = 0;
        fuse_begin(2, i);
        enum fs_result r;
        switch (i % 4) {
            case 0: r = fuse_ops->lookup("/mnt/fuse/file", &info); break;
            case 1: r = fuse_readdir("/mnt/fuse", 0, &entry, &found); break;
            case 2: r = fuse_ops->read("/mnt/fuse/file", 2, 0, buffer, sizeof(buffer), &count); break;
            default: r = fuse_ops->write("/mnt/fuse/file", 2, 0, buffer, sizeof(buffer), &count); break;
        }
        assert(r == FS_AGAIN && fuse_end());
        assert(fuse_ioctl(1, UOS_IOCTL_FUSE_NEXT, &message, sizeof(message)) == FS_OK);
        message.type = UOS_FILE;
        message.size = 4;
        if (i % 4 == 1) {
            message.bytes = sizeof(entry);
            memcpy(message.data, &entry, sizeof(entry));
        }
        struct uos_fuse_message original = message;
        if (i % 4 == 1 && i % 8 == 1) {
            mutate(message.data, sizeof(entry), i);
        } else {
            mutate((unsigned char *)&message, offsetof(struct uos_fuse_message, path), i);
        }
        r = fuse_ioctl(1, UOS_IOCTL_FUSE_REPLY, &message, sizeof(message));
        assert(r == FS_OK || r == FS_BAD_ARGUMENT || r == FS_NOT_FOUND);
        if (r == FS_OK) {
            fuse_begin(2, i);
            if (i % 4 == 0) { (void)fuse_ops->lookup("/mnt/fuse/file", &info); }
            if (i % 4 == 1) { (void)fuse_readdir("/mnt/fuse", 0, &entry, &found); }
            if (i % 4 == 2) { (void)fuse_ops->read("/mnt/fuse/file", 2, 0, buffer, sizeof(buffer), &count); }
            if (i % 4 == 3) { (void)fuse_ops->write("/mnt/fuse/file", 2, 0, buffer, sizeof(buffer), &count); }
            assert(!fuse_end() && count <= sizeof(buffer));
        } else {
            assert(fuse_ioctl(1, UOS_IOCTL_FUSE_REPLY, &original, sizeof(original)) == FS_OK);
        }
        fuse_cancel(2);
    }
    assert(fuse_ioctl(1, UOS_IOCTL_FUSE_UNMOUNT, NULL, 0) == FS_OK);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    v7_cases();
    puts("PASS: 50,000 OurFS v7 mutations.");
    fat_cases();
    puts("PASS: 50,000 FAT32 mutations.");
    iso_cases(argv[1]);
    puts("PASS: 50,000 ISO9660 mutations.");
    fuse_cases();
    puts("PASS: 50,000 FUSE reply mutations.");
    return 0;
}
