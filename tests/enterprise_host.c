#include "md_block.h"
#include "synth.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "host_assert.h"

enum { SECTORS = 16 };
struct disk {
    unsigned char bytes[SECTORS][512];
    bool read_error, write_error, flush_error;
};

static enum block_result read_sector(void *context, uint64_t lba, unsigned char *out)
{
    struct disk *disk = context;
    if (disk->read_error) { return BLOCK_IO; }
    memcpy(out, disk->bytes[lba], 512);
    return BLOCK_OK;
}

static enum block_result write_sector(void *context, uint64_t lba, const unsigned char *in)
{
    struct disk *disk = context;
    if (disk->write_error) { return BLOCK_IO; }
    memcpy(disk->bytes[lba], in, 512);
    return BLOCK_OK;
}

static enum block_result flush(void *context) { return ((struct disk *)context)->flush_error ? BLOCK_IO : BLOCK_OK; }

static struct block_device interface(struct disk *disk)
{
    return (struct block_device){
        .context = disk,
        .sectors = SECTORS,
        .capacity_known = true,
        .read = read_sector,
        .write = write_sector,
        .flush = flush};
}

static void arrays(void)
{
    struct disk first = {0}, second = {0};
    struct block_device a = interface(&first), b = interface(&second);
    struct md_block md;
    unsigned char sector[512];
    memset(sector, 0x53, sizeof(sector));
    assert(!md_block_init(&md, MD_STRIPE, &a, &a, 4));
    assert(!md_block_init(&md, MD_STRIPE, &a, &b, 3));
    assert(md_block_init(&md, MD_STRIPE, &a, &b, 4));
    assert(md.device.sectors == 32);
    assert(block_write(&md.device, 7, sector) == BLOCK_OK);
    assert(!memcmp(second.bytes[3], sector, 512) && first.bytes[3][0] == 0);
    assert(block_write(&md.device, 8, sector) == BLOCK_OK && !memcmp(first.bytes[4], sector, 512));
    second.read_error = true;
    assert(block_read(&md.device, 7, sector) == BLOCK_IO && md.online == 1);
    assert(block_read(&md.device, 8, sector) == BLOCK_NOT_READY);
    second.read_error = false;
    assert(md_block_init(&md, MD_MIRROR, &a, &b, 0) && md.online == 1);
    second.flush_error = true;
    assert(md_block_rebuild(&md, 1) == BLOCK_IO && md.online == 1);
    second.flush_error = false;
    assert(md_block_rebuild(&md, 1) == BLOCK_OK && md.online == 3);
    memset(sector, 0x29, sizeof(sector));
    first.write_error = true;
    assert(block_write(&md.device, 6, sector) == BLOCK_OK && md.online == 2);
    memset(sector, 0, sizeof(sector));
    assert(block_flush(&md.device) == BLOCK_OK && block_read(&md.device, 6, sector) == BLOCK_OK && sector[0] == 0x29);
    first.write_error = false;
    assert(
        md_block_rebuild(&md, 0) == BLOCK_OK && md.online == 3 &&
        !memcmp(first.bytes, second.bytes, sizeof(first.bytes)));
    puts("PASS: striped sector writes, failed mirror flush, degraded writes and replacement rebuild.");
}

static void audio(void)
{
    unsigned char mono[] = {0xe8, 3, 0, 0, 0x11, 0x99, 0x77};
    const int16_t expected[] = {1000, 1001, 1002, 1001, 1000, 1011, 1041};
    int16_t output[64];
    assert(ima_decode(mono, sizeof(mono), 1, output, 7) == 7);
    assert(!memcmp(output, expected, sizeof(expected)));
    assert(!ima_decode(mono, sizeof(mono), 1, output, 6));
    mono[2] = 89;
    assert(!ima_decode(mono, sizeof(mono), 1, output, 7));
    unsigned char stereo[16] = {1, 0, 0, 0, 0xff, 0xff, 0, 0, 0x11, 0x11, 0x11, 0x11, 0x99, 0x99, 0x99, 0x99};
    assert(ima_decode(stereo, sizeof(stereo), 2, output, 9) == 9);
    for (unsigned i = 0; i < 9; ++i) { assert(output[2 * i] == (int)i + 1 && output[2 * i + 1] == -(int)i - 1); }
    struct synth synth = {.rate = 48000, .length = 64, .fm = true};
    assert(synth_note(&synth, 330) && synth_note(&synth, 440) && !synth_note(&synth, 7000));
    struct synth copy = synth;
    int16_t separate[64];
    synth_render(&synth, output, 64);
    synth_render(&copy, separate, 19);
    synth_render(&copy, separate + 19, 45);
    assert(!memcmp(separate, output, sizeof(separate)) && output[0] == 0 && output[63] == 0);
    assert(output[12] != 0 && output[12] != output[26]);
    puts("PASS: IMA predictor/index compatibility, stereo ordering, and deterministic FM rendering.");
}

int main(void)
{
    arrays();
    audio();
    return 0;
}
