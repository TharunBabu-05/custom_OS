#include "foreign_fs.h"
#include "host_assert.h"
#include "partition.h"
#include <stdio.h>
#include <string.h>

static enum block_result sector(void *context, uint64_t lba, unsigned char *out)
{
    FILE *file = context;
    return !fseek(file, (long)(lba * 512), SEEK_SET) && fread(out, 1, 512, file) == 512 ? BLOCK_OK : BLOCK_IO;
}
static enum fs_result read_bytes(void *context, uint64_t offset, void *out, size_t bytes)
{
    FILE *file = context;
    return !fseek(file, (long)offset, SEEK_SET) && fread(out, 1, bytes, file) == bytes ? FS_OK : FS_IO;
}
static FILE *open_image(const char *path, uint64_t *bytes)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long n = ftell(file);
    assert(n > 0);
    *bytes = (uint64_t)n;
    return file;
}
static void name(const char *entry, bool directory, size_t size, void *context)
{
    assert(!strcmp(entry, "hello.txt") && !directory && size == 14);
    ++*(unsigned *)context;
}
static void foreign_test(const char *path, enum foreign_kind kind)
{
    uint64_t bytes;
    FILE *file = open_image(path, &bytes);
    struct foreign_fs fs = {0};
    assert(foreign_mount(&fs, read_bytes, file, bytes) == FS_OK && fs.kind == kind);
    unsigned entries = 0;
    assert(foreign_list(&fs, "/", name, &entries) == FS_OK && entries == 1);
    struct foreign_node node;
    assert(foreign_lookup(&fs, kind == FOREIGN_EXFAT ? "/HELLO.TXT" : "/hello.txt", &node) == FS_OK);
    unsigned char result[32];
    size_t n = 0;
    assert(
        foreign_read_file(&fs, &node, 0, result, sizeof(result), &n) == FS_OK && n == 14 &&
        !memcmp(result, "storage-proof\n", 14));
    assert(foreign_lookup(&fs, "/missing", &node) == FS_NOT_FOUND);
    fclose(file);
}
static void count_partition(const struct disk_partition *part, void *context)
{
    (void)part;
    ++*(unsigned *)context;
}

int main(int argc, char **argv)
{
    assert(argc == 9);
    struct block_device disk[6] = {0};
    for (unsigned i = 0; i < 6; ++i) {
        uint64_t bytes;
        FILE *file = open_image(argv[i + 1], &bytes);
        disk[i] =
            (struct block_device){.context = file, .sectors = bytes / 512, .capacity_known = true, .read = sector};
    }
    struct partition_id id;
    assert(partition_parse_id("1d2c3b4a-1122-3344-8899-aabbccddeeff", &id));
    const struct block_device *order[] = {&disk[1], &disk[0]};
    struct disk_partition found;
    size_t index = 0;
    assert(partition_find(order, 2, &id, &index, &found) == PARTITION_OK && index == 1 && found.first == 40);
    order[0] = &disk[0];
    order[1] = &disk[1];
    assert(partition_find(order, 2, &id, &index, &found) == PARTITION_OK && index == 0);
    order[1] = &disk[0];
    assert(partition_find(order, 2, &id, &index, &found) == PARTITION_AMBIGUOUS);
    order[0] = &disk[2];
    assert(partition_find(order, 1, &id, &index, &found) == PARTITION_OK && index == 0);
    unsigned partitions = 0;
    assert(partition_scan(&disk[3], count_partition, &partitions) == PARTITION_INVALID && !partitions);
    assert(partition_scan(&disk[4], count_partition, &partitions) == PARTITION_INVALID && !partitions);
    assert(partition_parse_id("1234abcd-01", &id));
    order[0] = &disk[5];
    assert(partition_find(order, 1, &id, &index, &found) == PARTITION_OK && found.first == 32);
    for (unsigned i = 0; i < 6; ++i) { fclose(disk[i].context); }
    foreign_test(argv[7], FOREIGN_EXT4);
    foreign_test(argv[8], FOREIGN_EXFAT);
    puts("PASS: GPT CRCs, backup recovery, overlaps, duplicate IDs and disk reorder; MBR ID, ext4 and exFAT reads.");
    return 0;
}
