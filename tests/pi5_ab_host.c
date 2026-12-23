#include "fat32.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static enum block_result read_image(void *image, uint64_t lba, unsigned char *sector)
{ return fseek(image, (long)(lba * 512), SEEK_SET) || fread(sector, 1, 512, image) != 512 ? BLOCK_IO : BLOCK_OK; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *image = fopen(argv[1], "rb");
    assert(image && !fseek(image, 0, SEEK_END));
    long bytes = ftell(image);
    assert(bytes > 0 && !(bytes % 512));
    struct block_device disk = {
        .name = "ab-image",
        .sectors = (uint64_t)bytes / 512,
        .capacity_known = true,
        .read = read_image,
        .context = image};
    struct fat32_volume a, b, exchange;
    struct fat32_entry entry;
    assert(fat32_mount(&a, &disk) == FS_OK && !a.writable);
    assert(fat32_mount_boot_slot(&b, &disk, 4) == FS_OK && !b.writable && b.start > a.start);
    assert(fat32_mount_exchange(&exchange, &disk) == FS_OK && exchange.start > a.start && exchange.start < b.start);
    assert(fat32_lookup(&a, "/autoboot.txt", &entry) == FS_OK);
    assert(fat32_lookup(&b, "/autoboot.txt", &entry) != FS_OK);
    assert(fat32_lookup(&exchange, "/ouros.img", &entry) != FS_OK);
    assert(fat32_lookup(&a, "/ouros.img", &entry) == FS_OK && entry.size > 64);
    assert(fat32_lookup(&b, "/ouros.img", &entry) == FS_OK && entry.size > 64);
    assert(fat32_mount_boot_slot(&a, &disk, 3) == FS_UNSUPPORTED);
    assert(!fclose(image));
    puts("PASS: kernel FAT32 parser selects both A/B boot slots and the separate exchange volume.");
    return 0;
}
