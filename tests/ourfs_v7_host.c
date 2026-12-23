#include "ourfs_v7.h"
#include "sha256.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define START UINT64_C(9000000)
#define HOME (START + OURFS_V7_LOG_SECTORS + 32)
enum { TRACKED = OURFS_V7_LOG_SECTORS + 2 };
struct media {
    unsigned char durable[TRACKED][OURFS_V7_SECTOR], cache[TRACKED][OURFS_V7_SECTOR];
    unsigned pending, steps, cut, survives;
    bool dead;
};
static unsigned slot(uint64_t lba)
{
    if (lba >= START && lba < START + OURFS_V7_LOG_SECTORS) { return (unsigned)(lba - START); }
    assert(lba == HOME || lba == HOME + 1);
    return OURFS_V7_LOG_SECTORS + (unsigned)(lba - HOME);
}
static void persist(struct media *disk, unsigned mask)
{
    unsigned written = disk->pending & mask;
    for (unsigned i = 0; i < TRACKED; ++i) {
        if (written & (1u << i)) { memcpy(disk->durable[i], disk->cache[i], OURFS_V7_SECTOR); }
    }
    disk->pending &= ~written;
}
static enum block_result power_step(struct media *disk)
{
    if (disk->dead || ++disk->steps == disk->cut) {
        persist(disk, disk->survives);
        disk->dead = true;
        return BLOCK_IO;
    }
    return BLOCK_OK;
}
static enum block_result fetch(void *context, uint64_t lba, unsigned char *data)
{
    const struct media *disk = context;
    if (disk->dead) { return BLOCK_IO; }
    unsigned i = slot(lba);
    memcpy(data, disk->pending & (1u << i) ? disk->cache[i] : disk->durable[i], OURFS_V7_SECTOR);
    return BLOCK_OK;
}
static enum block_result store(void *context, uint64_t lba, const unsigned char *data)
{
    struct media *disk = context;
    unsigned i = slot(lba);
    if (disk->dead) { return BLOCK_IO; }
    memcpy(disk->cache[i], data, OURFS_V7_SECTOR);
    disk->pending |= 1u << i;
    return power_step(disk);
}
static enum block_result drain(void *context)
{
    struct media *disk = context;
    enum block_result result = power_step(disk);
    if (result == BLOCK_OK) { persist(disk, ~0u); }
    return result;
}
static void restart(struct media *disk)
{
    disk->pending = 0;
    disk->dead = false;
    disk->steps = 0;
    disk->cut = 0;
}
static void seed(struct media *disk, unsigned cut, unsigned survives)
{
    *disk = (struct media){.cut = cut, .survives = survives};
    memset(disk->durable[slot(HOME)], 17, OURFS_V7_SECTOR);
    memset(disk->durable[slot(HOME + 1)], 18, OURFS_V7_SECTOR);
}
static void verify_blocks(struct media *disk, const struct ourfs_v7_edit *changes, bool newer)
{
    unsigned char want[OURFS_V7_SECTOR];
    for (unsigned i = 0; i < 2; ++i) {
        memset(want, 17 + i, sizeof(want));
        assert(!memcmp(newer ? changes[i].bytes : want, disk->durable[slot(HOME + i)], sizeof(want)));
    }
}
enum { VOL_SECTORS = 16384, VOL_START = 64, VOL_HOME = 72 };
static unsigned char volume_disk[VOL_SECTORS][512];
static unsigned writes_until_cut;
static bool cut_enabled;
static uint64_t read_fail_lba;
static enum block_result volume_read(void *unused, uint64_t lba, unsigned char *data)
{
    (void)unused;
    assert(lba < VOL_SECTORS);
    if (read_fail_lba && lba == read_fail_lba) { return BLOCK_IO; }
    memcpy(data, volume_disk[lba], 512);
    return BLOCK_OK;
}
static enum block_result volume_write(void *unused, uint64_t lba, const unsigned char *data)
{
    (void)unused;
    if (cut_enabled && !writes_until_cut--) { return BLOCK_IO; }
    assert(lba < VOL_SECTORS);
    memcpy(volume_disk[lba], data, 512);
    return BLOCK_OK;
}
static enum block_result volume_flush(void *unused)
{
    (void)unused;
    return BLOCK_OK;
}
static void field(unsigned char *sector, unsigned offset, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) { sector[offset + i] = (unsigned char)(value >> (i * 8)); }
}
static uint64_t read_field(const unsigned char *sector, unsigned offset);
static void volume_test(void)
{
    struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    struct ourfs_v7_volume volume;
    struct ourfs_v7_journal log = {
        .device = &device, .home_first = VOL_HOME, .home_count = VOL_SECTORS - VOL_HOME, .log_sectors = 33};
    unsigned char *super = volume_disk[VOL_START];
    memcpy(super, "OUROSFV7", 8);
    field(super, 8, 24);
    field(super, 16, 1);
    field(super, 24, 5);
    field(super, 32, 6);
    field(super, 40, 4);
    field(volume_disk[72], 0, 2);
    field(volume_disk[72], 8, 1);
    unsigned char *bitmap = volume_disk[104];
    bitmap[0] = 0x3f;
    unsigned char scratch[64];
    assert(ourfs_v7_volume_open(&volume, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_OK);
    struct ourfs_v7_edit edits[16] = {0};
    for (unsigned i = 0; i < 16; ++i) { edits[i].lba = 140 + i; }
    edits[0].lba = 104;
    edits[0].bytes[0] = 0xff;
    edits[0].bytes[1] = 0x03;
    edits[1].lba = 80;
    field(edits[1].bytes, 0, 1);
    field(edits[1].bytes, 8, 1);
    field(edits[1].bytes, 16, 8192);
    field(edits[1].bytes, 24, 6);
    memcpy(edits[1].bytes + 32, "work", 5);
    edits[2].lba = 112;
    field(edits[2].bytes, 0, 7);
    field(edits[2].bytes, 8, 1);
    field(edits[2].bytes, 24, 8);
    field(edits[2].bytes, 32, 1);
    edits[3].lba = 120;
    field(edits[3].bytes, 8, 1);
    field(edits[3].bytes, 16, 1);
    field(edits[3].bytes, 24, 9);
    field(edits[3].bytes, 32, 1);
    cut_enabled = true;
    writes_until_cut = 20;
    assert(ourfs_v7_commit(&log, edits, 16) == FS_IO);
    cut_enabled = false;
    assert(ourfs_v7_replay(&log) == FS_OK);
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_OK);
    uint64_t high_block = UINT64_C(1) << 20;
    field(volume_disk[80], 16, (high_block + 1) * 4096);
    field(volume_disk[120], 16, high_block);
    memcpy(volume_disk[136], "high", 4);
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_OK);
    char payload[4];
    size_t got = 0;
    assert(ourfs_v7_read(&volume, "/work", high_block * 4096, payload, sizeof(payload), &got) == FS_OK);
    assert(got == sizeof(payload) && !memcmp(payload, "high", 4));
    assert(ourfs_v7_read(&volume, "/work", high_block * 4096 - 4, payload, sizeof(payload), &got) == FS_OK);
    assert(got == sizeof(payload) && !memcmp(payload, "\0\0\0\0", 4));
    field(volume_disk[80], 16, 8192);
    field(volume_disk[120], 16, 1);
    bitmap[1] ^= 4;
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_CORRUPT);
    bitmap[1] ^= 4;
    field(volume_disk[120], 24, 8);
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_CORRUPT);
    field(volume_disk[120], 24, 9);
    field(volume_disk[80], 8, 3);
    assert(ourfs_v7_validate(&volume, scratch, sizeof(scratch)) == FS_CORRUPT);
    puts(
        "PASS: expanded WAL replay, inode reachability, sparse reads past 4 GiB, duplicate ownership and bitmap verification.");
}

static bool cut_at_transition(void *context, enum ourfs_v7_transition event, unsigned sector)
{ return event == *(enum ourfs_v7_transition *)context && sector == 0; }

static void checked_volume_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char baseline[sizeof(volume_disk)];
    struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    memset(volume_disk, 0, sizeof(volume_disk));
    unsigned char *super = volume_disk[VOL_START];
    memcpy(super, "OUROSFV7", 8);
    const uint64_t fields[] = {24, 5, 11, 12, 6, 8, 25, OURFS_V7_CHECKED | OURFS_V7_OWNERS};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) { field(super, (i + 1) * 8, fields[i]); }
    field(volume_disk[104], 0, 2);
    field(volume_disk[104], 8, 1);
    volume_disk[152][0] = 255;
    volume_disk[152][1] = 15;
    struct ourfs_v7_volume v;
    unsigned char validation[64], data[8];
    size_t got;
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/parent") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/parent/file", 4100, 4094, "before", 6, false) == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/parent/file", "/clone") == FS_OK);
    assert(ourfs_v7_chown(&v, &work, "/parent/file", 1001, 1002) == FS_OK);
    assert(ourfs_v7_chmod(&v, &work, "/parent/file", 0640) == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    assert(volume_disk[152][1] == 127);
    memcpy(baseline, volume_disk, sizeof(baseline));
    struct ourfs_v7_space expected[2];
    assert(ourfs_v7_space_info(&v, &expected[0]) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/parent/file", 4102, 4094, "after!", 6, true) == FS_OK);
    assert(ourfs_v7_space_info(&v, &expected[1]) == FS_OK);
    for (unsigned committed = 0; committed < 2; ++committed) {
        memcpy(volume_disk, baseline, sizeof(baseline));
        enum ourfs_v7_transition point = committed ? OURFS_V7_AFTER_PUBLICATION : OURFS_V7_BEFORE_PUBLICATION;
        v.journal.interrupt = cut_at_transition;
        v.journal.interrupt_context = &point;
        assert(ourfs_v7_replace(&v, &work, "/parent/file", 4102, 4094, "after!", 6, true) == FS_IO);
        if (committed) {
            point = OURFS_V7_REPLAY_HOME_SECTOR;
            assert(ourfs_v7_replay(&v.journal) == FS_IO);
        }
        for (unsigned boot = 0; boot < 2; ++boot) {
            assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
            assert(ourfs_v7_replay(&v.journal) == FS_OK);
            assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
            struct ourfs_v7_space observed;
            assert(ourfs_v7_space_info(&v, &observed) == FS_OK);
            assert(observed.allocated == expected[committed].allocated && observed.free == expected[committed].free);
            struct fs_metadata info;
            assert(ourfs_v7_metadata(&v, "/parent/file", &info) == FS_OK);
            assert(info.uid == 1001 && info.gid == 1002 && (info.mode & 0777) == 0640);
            assert(ourfs_v7_read(&v, "/parent/file", 4094, data, sizeof(data), &got) == FS_OK);
            assert(committed ? got == 8 && !memcmp(data, "after!\0\0", 8) : got == 6 && !memcmp(data, "before", 6));
        }
    }
    puts("PASS: named publication and replay cuts, two mounts, bytes, ownership and allocation.");
    unsigned scenarios = 0;
    for (unsigned cut = 0; cut < 32; ++cut) {
        memcpy(volume_disk, baseline, sizeof(baseline));
        cut_enabled = true;
        writes_until_cut = cut;
        enum fs_result result = ourfs_v7_replace(&v, &work, "/parent/file", 4102, 4094, "after!", 6, true);
        cut_enabled = false;
        assert(result == FS_OK || result == FS_IO);
        bool pending;
        assert(ourfs_v7_check(&v.journal, &pending) == FS_OK);
        if (pending) {
            cut_enabled = true;
            writes_until_cut = 1;
            assert(ourfs_v7_replay(&v.journal) == FS_IO);
            cut_enabled = false;
            ++scenarios;
        }
        assert(ourfs_v7_replay(&v.journal) == FS_OK);
        assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
        assert(ourfs_v7_read(&v, "/clone", 4094, data, sizeof(data), &got) == FS_OK);
        assert(got == 6 && !memcmp(data, "before", 6));
        assert(ourfs_v7_read(&v, "/parent/file", 4094, data, sizeof(data), &got) == FS_OK);
        assert((got == 6 && !memcmp(data, "before", 6)) || (got == 8 && !memcmp(data, "after!\0\0", 8)));
        ++scenarios;
    }
    assert(scenarios > 32);
    assert(ourfs_v7_rename(&v, &work, "/parent/file", "/parent/new", false) == FS_OK);
    assert(ourfs_v7_unlink(&v, &work, "/parent", true) == FS_NOT_EMPTY);
    assert(ourfs_v7_replace(&v, &work, "/parent/new", 3, 0, "end", 3, true) == FS_OK);
    assert(ourfs_v7_unlink(&v, &work, "/parent/new", false) == FS_OK);
    assert(ourfs_v7_unlink(&v, &work, "/parent", true) == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    struct fs_metadata clone;
    assert(ourfs_v7_metadata(&v, "/clone", &clone) == FS_OK);
    uint64_t leaf = read_field(volume_disk[VOL_START + (v.inodes + clone.inode - 1) * 8], 24);
    uint64_t sector = VOL_START + read_field(volume_disk[VOL_START + leaf * 8], 24) * 8;
    volume_disk[sector][100] ^= 1;
    assert(ourfs_v7_read(&v, "/clone", 0, data, 1, &got) == FS_CORRUPT);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_CORRUPT);
    volume_disk[sector][100] ^= 1;
    assert(ourfs_v7_unlink(&v, &work, "/clone", false) == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    assert(volume_disk[152][1] == 15);
    printf(
        "PASS: checked v7 mutations, reflink CoW, block SHA-256 and %u commit/replay interruption outcomes.\n",
        scenarios);

    memcpy(volume_disk, baseline, sizeof(volume_disk));
    for (unsigned cut = 0; cut < 7; ++cut) {
        memcpy(volume_disk, baseline, sizeof(volume_disk));
        cut_enabled = true;
        writes_until_cut = cut;
        enum fs_result result = ourfs_v7_snapshot(&v, &work, "/parent", "/snapshot");
        cut_enabled = false;
        assert(result == FS_OK || result == FS_IO);
        assert(ourfs_v7_replay(&v.journal) == FS_OK);
        assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
        bool directory;
        uint64_t bytes;
        result = ourfs_v7_stat(&v, "/snapshot", &directory, &bytes);
        if (result == FS_OK) {
            assert(directory);
            assert(ourfs_v7_read(&v, "/snapshot/file", 4094, data, sizeof(data), &got) == FS_OK);
            assert(got == 6 && !memcmp(data, "before", 6));
        } else {
            assert(result == FS_NOT_FOUND);
        }
        assert(volume_disk[152][1] == 127);
    }
    assert(ourfs_v7_replace(&v, &work, "/parent/file", 3, 0, "end", 3, false) == FS_OK);
    assert(ourfs_v7_read(&v, "/snapshot/file", 4094, data, sizeof(data), &got) == FS_OK);
    assert(got == 6 && !memcmp(data, "before", 6));
    puts(
        "PASS: v7 snapshot publication is atomic across seven interruption points and shares the original extent leaf.");
}

static void find_second_leaf(unsigned inode, uint64_t physical, uint64_t logical, bool data, void *context)
{
    (void)inode;
    (void)logical;
    struct {
        unsigned seen;
        uint64_t second;
    } *state = context;
    if (!data && ++state->seen == 2) { state->second = physical; }
}

static void chained_extents(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char source[2 * 1024 * 1024];
    const struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    memset(volume_disk, 0, sizeof(volume_disk));
    unsigned char *super = volume_disk[VOL_START];
    memcpy(super, "OUROSFV7", 8);
    const uint64_t fields[] = {(VOL_SECTORS - VOL_START) / 8, 5, 11, 12, 6, 8, 25, OURFS_V7_CHECKED};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) { field(super, (i + 1) * 8, fields[i]); }
    field(volume_disk[104], 0, 2);
    field(volume_disk[104], 8, 1);
    volume_disk[152][0] = 255;
    volume_disk[152][1] = 15;
    struct ourfs_v7_volume v;
    unsigned char validation[1024], chunk[4097];
    size_t got;
    for (size_t at = 0; at < sizeof(source); ++at) { source[at] = (unsigned char)(at % 251); }
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/large", sizeof(source), 0, source, sizeof(source), false) == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/large", "/clone") == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/large", 1, 0, "x", 1, false) == FS_OK);
    for (size_t at = 0; at < sizeof(source); at += got) {
        assert(ourfs_v7_read(&v, "/clone", at, chunk, sizeof(chunk), &got) == FS_OK && got);
        assert(!memcmp(chunk, source + at, got));
    }
    unsigned clone_id = 0, failed_inode = 0;
    assert(ourfs_v7_file_id(&v, "/clone", &clone_id) == FS_OK && clone_id);
    struct {
        unsigned seen;
        uint64_t second;
    } leaf_scan = {0};
    assert(ourfs_v7_inspect(&v, clone_id, find_second_leaf, &leaf_scan, &failed_inode) == FS_OK && leaf_scan.second);
    struct ourfs_v7_scrub scrub = {.inode = clone_id};
    unsigned char scrub_buf[4096];
    read_fail_lba = VOL_START + leaf_scan.second * 8;
    enum fs_result sr = FS_OK;
    while (sr == FS_OK && scrub.inode == clone_id && !scrub.done) { sr = ourfs_v7_scrub_step(&v, &scrub, scrub_buf); }
    assert(sr == FS_IO && scrub.failed_block == leaf_scan.second);
    read_fail_lba = 0;
    assert(ourfs_v7_unlink(&v, &work, "/clone", false) == FS_OK);
    assert(ourfs_v7_unlink(&v, &work, "/large", false) == FS_OK);
    assert(ourfs_v7_validate(&v, validation, sizeof(validation)) == FS_OK);
    assert(volume_disk[152][1] == 15);
    puts("PASS: checked v7 published a 2 MiB extent chain, retained its reflink, and reclaimed every block.");
}

static void ownership(void)
{
    static struct ourfs_v7_mutation work;
    struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    memset(volume_disk, 0, sizeof(volume_disk));
    unsigned char *super = volume_disk[VOL_START];
    memcpy(super, "OUROSFV7", 8);
    const uint64_t fields[] = {24, 5, 11, 12, 6, 8, 25, OURFS_V7_CHECKED | OURFS_V7_OWNERS};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) { field(super, (i + 1) * 8, fields[i]); }
    field(volume_disk[104], 0, 2);
    field(volume_disk[104], 8, 1);
    volume_disk[152][0] = 255;
    volume_disk[152][1] = 15;
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    v.uid = 70001;
    v.gid = 80001;
    v.umask = 0077;
    assert(ourfs_v7_mkdir(&v, &work, "/private") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/private/item", 4, 0, "data", 4, false) == FS_OK);
    assert(ourfs_v7_chmod(&v, &work, "/private/item", 0640) == FS_OK);
    assert(ourfs_v7_rename(&v, &work, "/private/item", "/private/renamed", false) == FS_OK);
    v.uid = 0;
    assert(ourfs_v7_snapshot(&v, &work, "/private", "/copy") == FS_OK);
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    unsigned char workspace[1024], data[4];
    size_t got;
    assert(ourfs_v7_validate(&v, workspace, sizeof(workspace)) == FS_OK);
    struct fs_metadata info;
    assert(ourfs_v7_metadata(&v, "/copy/renamed", &info) == FS_OK);
    assert(info.uid == 70001 && info.gid == 80001 && info.mode == (FS_MODE_FILE | 0640));
    v.uid = 70002;
    v.gid = 80001;
    assert(ourfs_v7_read(&v, "/private/renamed", 0, data, sizeof(data), &got) == FS_ACCESS);
    assert(ourfs_v7_unlink(&v, &work, "/private/renamed", false) == FS_ACCESS);
    assert(ourfs_v7_rename(&v, &work, "/private/renamed", "/stolen", false) == FS_ACCESS);
    v.uid = 70001;
    assert(ourfs_v7_chmod(&v, &work, "/private", 0750) == FS_OK);
    v.uid = 70002;
    assert(ourfs_v7_read(&v, "/private/renamed", 0, data, sizeof(data), &got) == FS_OK && got == 4);
    assert(!memcmp(data, "data", 4));
    assert(ourfs_v7_replace(&v, &work, "/private/renamed", 1, 0, "x", 1, false) == FS_ACCESS);
    assert(ourfs_v7_chmod(&v, &work, "/private/renamed", 0777) == FS_ACCESS);
    assert(ourfs_v7_chown(&v, &work, "/private/renamed", 70002, 80002) == FS_ACCESS);
    assert(ourfs_v7_unlink(&v, &work, "/private/renamed", false) == FS_ACCESS);

    /* Root ourfs_v7_chown and fresh volume creation via ourfs_v7_format. */
    v.uid = 0;
    v.gid = 0;
    assert(ourfs_v7_chown(&v, &work, "/private/renamed", 70002, 80002) == FS_OK);
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_metadata(&v, "/private/renamed", &info) == FS_OK);
    assert(info.uid == 70002 && info.gid == 80002);

    memset(volume_disk, 0, sizeof(volume_disk));
    assert(
        ourfs_v7_format(&device, VOL_START, VOL_SECTORS - VOL_START, 32, OURFS_V7_CHECKED | OURFS_V7_OWNERS) == FS_OK);
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(v.features == (OURFS_V7_CHECKED | OURFS_V7_OWNERS));
    assert(ourfs_v7_validate(&v, workspace, sizeof(workspace)) == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/alice") == FS_OK);
    assert(ourfs_v7_chown(&v, &work, "/alice", 1001, 1001) == FS_OK);
    assert(ourfs_v7_chmod(&v, &work, "/alice", 0700) == FS_OK);
    v.uid = 1002;
    v.gid = 1002;
    assert(ourfs_v7_mkdir(&v, &work, "/alice/secret") == FS_ACCESS);
    v.uid = 1001;
    v.gid = 1001;
    assert(ourfs_v7_replace(&v, &work, "/alice/note", 6, 0, "secret", 6, false) == FS_OK);
    assert(ourfs_v7_chmod(&v, &work, "/alice/note", 0600) == FS_OK);
    v.uid = 1002;
    assert(ourfs_v7_read(&v, "/alice/note", 0, data, sizeof(data), &got) == FS_ACCESS);
    v.uid = 0;
    puts(
        "PASS: v7 ownership, chown, ourfs_v7_format, mode, umask, snapshot inheritance, remount and credential denials.");
}

static uint64_t read_field(const unsigned char *sector, unsigned offset)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) { n |= (uint64_t)sector[offset + i] << (8 * i); }
    return n;
}

static void sha256_bytes(const void *data, size_t len, unsigned char out[32])
{
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, data, len);
    sha256_final(&h, out);
}

static void init_checked_vol(unsigned blocks, unsigned inodes, unsigned features)
{
    memset(volume_disk, 0, sizeof(volume_disk));
    unsigned char *super = volume_disk[VOL_START];
    memcpy(super, "OUROSFV7", 8);
    unsigned bitmap = 10 + inodes, data = bitmap + 1;
    const uint64_t fields[] = {blocks, 10, bitmap, data, inodes, 8, 33, features};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) { field(super, (i + 1) * 8, fields[i]); }
    field(volume_disk[VOL_START + 10 * 8], 0, 2);
    field(volume_disk[VOL_START + 10 * 8], 8, 1);
    for (unsigned b = 0; b < data; ++b) {
        volume_disk[VOL_START + bitmap * 8][b / 8] |= (unsigned char)(1u << (b % 8));
    }
}

static void indexed_tree_and_sparse_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char buf[299008], readback[299008]; /* 73 blocks -> level 2 index tree */
    const struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    init_checked_vol((VOL_SECTORS - VOL_START) / 8, 6, OURFS_V7_CHECKED);
    struct ourfs_v7_volume v;
    unsigned char ws[1024];
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    for (size_t i = 0; i < sizeof(buf); ++i) { buf[i] = (unsigned char)((i * 37 + 11) & 0xff); }
    assert(ourfs_v7_replace(&v, &work, "/tree", sizeof(buf), 0, buf, sizeof(buf), false) == FS_OK);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);

    /* Confirm root is an L2 index node, patch at block 70 preserving data, then shrink through L1 and leaf. */
    uint64_t root_blk = read_field(volume_disk[VOL_START + 11 * 8], 24);
    assert(!memcmp(volume_disk[VOL_START + root_blk * 8], "OURIDX7\x80", 8));
    assert(read_field(volume_disk[VOL_START + root_blk * 8], 8) == 2);
    assert(ourfs_v7_replace(&v, &work, "/tree", sizeof(buf), 4096 * 70 + 100, "PATCHED!", 8, true) == FS_OK);
    memcpy(buf + 4096 * 70 + 100, "PATCHED!", 8);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    size_t got = 0;
    assert(ourfs_v7_read(&v, "/tree", 0, readback, sizeof(readback), &got) == FS_OK && got == sizeof(buf));
    assert(!memcmp(readback, buf, sizeof(buf)));

    /* Corrupt L2 index child digest, verify read & validate fail, then restore. */
    root_blk = read_field(volume_disk[VOL_START + 11 * 8], 24);
    volume_disk[VOL_START + root_blk * 8][32 + 16] ^= 1;
    assert(ourfs_v7_read(&v, "/tree", 4096 * 70, readback, 16, &got) == FS_CORRUPT);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_CORRUPT);
    volume_disk[VOL_START + root_blk * 8][32 + 16] ^= 1;
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);

    /* Truncate L2 -> L1 (9 blocks) -> single leaf (2 blocks) -> 0 bytes. */
    assert(ourfs_v7_replace(&v, &work, "/tree", 9 * 4096, 0, NULL, 0, true) == FS_OK);
    root_blk = read_field(volume_disk[VOL_START + 11 * 8], 24);
    assert(!memcmp(volume_disk[VOL_START + root_blk * 8], "OURIDX7\x80", 8));
    assert(read_field(volume_disk[VOL_START + root_blk * 8], 8) == 1);
    assert(ourfs_v7_read(&v, "/tree", 0, readback, 9 * 4096, &got) == FS_OK && got == 9 * 4096);
    assert(!memcmp(readback, buf, 9 * 4096));
    assert(ourfs_v7_replace(&v, &work, "/tree", 2 * 4096, 0, NULL, 0, true) == FS_OK);
    root_blk = read_field(volume_disk[VOL_START + 11 * 8], 24);
    assert(memcmp(volume_disk[VOL_START + root_blk * 8], "OURIDX7\x80", 8) != 0);
    assert(ourfs_v7_unlink(&v, &work, "/tree", false) == FS_OK);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);

    /* Construct a sparse 4-level (max depth) extent tree with a logical block past 4 GiB. */
    assert(ourfs_v7_replace(&v, &work, "/sparse", 4, 0, "zero", 4, false) == FS_OK);
    uint64_t orig_leaf = read_field(volume_disk[VOL_START + 11 * 8], 24);
    assert(ourfs_v7_unlink(&v, &work, "/sparse", false) == FS_OK);
    (void)orig_leaf;
    uint64_t b = v.data;
    uint64_t d_blk = b, leaf_blk = b + 1, l1_blk = b + 2, l2_blk = b + 3, l3_blk = b + 4, l4_blk = b + 5;
    uint64_t high_logical = UINT64_C(1) << 20;
    unsigned char data4k[4096] = {0};
    memcpy(data4k, "DEEP4G", 6);
    for (unsigned s = 0; s < 8; ++s) { memcpy(volume_disk[VOL_START + d_blk * 8 + s], data4k + s * 512, 512); }
    unsigned char d_dig[32], dig[32];
    sha256_bytes(data4k, sizeof(data4k), d_dig);
    unsigned char *leaf = volume_disk[VOL_START + leaf_blk * 8];
    memset(leaf, 0, 512);
    field(leaf, 8, 1);
    field(leaf, 16, high_logical);
    field(leaf, 24, d_blk);
    field(leaf, 32, 1);
    memcpy(leaf + 40, d_dig, 32);
    sha256_bytes(leaf, 512, dig);
    uint64_t chain_blks[4] = {l1_blk, l2_blk, l3_blk, l4_blk};
    uint64_t child = leaf_blk;
    for (unsigned lvl = 1; lvl <= 4; ++lvl) {
        unsigned char *node = volume_disk[VOL_START + chain_blks[lvl - 1] * 8];
        memset(node, 0, 512);
        memcpy(node, "OURIDX7\x80", 8);
        field(node, 8, lvl);
        field(node, 16, 1);
        field(node, 32, high_logical);
        field(node, 40, child);
        memcpy(node + 48, dig, 32);
        sha256_bytes(node, 512, dig);
        child = chain_blks[lvl - 1];
    }
    unsigned char *ino2 = volume_disk[VOL_START + 11 * 8];
    memset(ino2, 0, 512);
    field(ino2, 0, 1);
    field(ino2, 8, 1);
    field(ino2, 16, (high_logical + 1) * 4096);
    field(ino2, 24, l4_blk);
    memcpy(ino2 + 32, "deep4g", 7);
    for (uint64_t x = d_blk; x <= l4_blk; ++x) {
        volume_disk[VOL_START + v.bitmap * 8][x / 8] |= (unsigned char)(1u << (x % 8));
    }
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    char check[8] = {0};
    assert(ourfs_v7_read(&v, "/deep4g", 0, check, 4, &got) == FS_OK && got == 4 && !memcmp(check, "\0\0\0\0", 4));
    assert(ourfs_v7_read(&v, "/deep4g", high_logical * 4096 - 4, check, 8, &got) == FS_OK && got == 8);
    assert(!memcmp(check, "\0\0\0\0DEEP", 8));
    volume_disk[VOL_START + l3_blk * 8][48] ^= 1;
    assert(ourfs_v7_read(&v, "/deep4g", high_logical * 4096, check, 4, &got) == FS_CORRUPT);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_CORRUPT);
    volume_disk[VOL_START + l3_blk * 8][48] ^= 1;
    assert(ourfs_v7_unlink(&v, &work, "/deep4g", false) == FS_OK);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    assert(volume_disk[VOL_START + v.bitmap * 8][b / 8] == (unsigned char)((1u << (v.data % 8)) - 1));
    puts(
        "PASS: L1/L2/L4 indexed extent trees, sparse 4 GiB reads, CoW patching, checksum failure, and full reclamation.");
}

static void dynamic_inode_expansion_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char ws[8192];
    const struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    /* Start with tiny 4-inode base table to force both direct (42 blocks) and indirect (>42 blocks, 2+ sectors) expansion. */
    init_checked_vol((VOL_SECTORS - VOL_START) / 8, 4, OURFS_V7_CHECKED | OURFS_V7_OWNERS);
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_total_inodes(&v) == 4);
    /* Create 10 parent directories and populate ~860 files (107 extension blocks + indirect block across 2 sectors). */
    for (unsigned d = 0; d < 10; ++d) {
        char path[32];
        snprintf(path, sizeof(path), "/d%u", d);
        assert(ourfs_v7_mkdir(&v, &work, path) == FS_OK);
    }
    const unsigned total_files = 850;
    for (unsigned i = 0; i < total_files; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/d%u/f%u", i % 10, i);
        assert(ourfs_v7_replace(&v, &work, path, 0, 0, NULL, 0, false) == FS_OK);
    }
    unsigned total = ourfs_v7_total_inodes(&v);
    assert(total >= 4 + 107 * 8);
    assert(read_field(volume_disk[VOL_START + 10 * 8], 168) != 0); /* ROOT_EXT_INDIRECT allocated */
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);

    /* Verify file write/read/rename/chmod on an inode sitting in sector 1 of the indirect extension table. */
    char last_path[64], renamed_path[64], payload[16] = {0};
    snprintf(last_path, sizeof(last_path), "/d%u/f%u", (total_files - 1) % 10, total_files - 1);
    snprintf(renamed_path, sizeof(renamed_path), "/d%u/renamed", (total_files - 1) % 10);
    assert(ourfs_v7_replace(&v, &work, last_path, 6, 0, "ext-hi", 6, false) == FS_OK);
    assert(ourfs_v7_chmod(&v, &work, last_path, 0640) == FS_OK);
    assert(ourfs_v7_rename(&v, &work, last_path, renamed_path, false) == FS_OK);
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_total_inodes(&v) == total);
    size_t got = 0;
    assert(
        ourfs_v7_read(&v, renamed_path, 0, payload, sizeof(payload), &got) == FS_OK && got == 6 &&
        !memcmp(payload, "ext-hi", 6));
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);

    /* Power-cut interruption right at direct->indirect expansion boundary (ext=42 -> 43). */
    static unsigned char snap_disk[sizeof(volume_disk)];
    assert(ourfs_v7_unlink(&v, &work, renamed_path, false) == FS_OK);
    for (unsigned i = total_files - 2; i >= 4 + 42 * 8 - 20; --i) {
        char path[64];
        snprintf(path, sizeof(path), "/d%u/f%u", i % 10, i);
        assert(ourfs_v7_unlink(&v, &work, path, false) == FS_OK);
        if (ourfs_v7_total_inodes(&v) == 4 + 42 * 8) {
            /* Fill remaining free slots in block 41 so the very next file crosses 42 -> 43. */
            unsigned rem = 0;
            for (unsigned slot = 0; slot < 8; ++slot) {
                char probe[64];
                snprintf(probe, sizeof(probe), "/d0/fill%u", slot);
                enum fs_result cr = ourfs_v7_replace(&v, &work, probe, 0, 0, NULL, 0, false);
                assert(cr == FS_OK);
                if (ourfs_v7_total_inodes(&v) > 4 + 42 * 8) {
                    assert(ourfs_v7_unlink(&v, &work, probe, false) == FS_OK);
                    assert(ourfs_v7_total_inodes(&v) == 4 + 42 * 8);
                    memcpy(snap_disk, volume_disk, sizeof(volume_disk));
                    for (unsigned cut = 0; cut < 16; ++cut) {
                        memcpy(volume_disk, snap_disk, sizeof(volume_disk));
                        cut_enabled = true;
                        writes_until_cut = cut;
                        enum fs_result mr = ourfs_v7_replace(&v, &work, "/d0/boundary", 0, 0, NULL, 0, false);
                        cut_enabled = false;
                        assert(mr == FS_OK || mr == FS_IO);
                        assert(ourfs_v7_replay(&v.journal) == FS_OK);
                        assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
                    }
                    rem = 1;
                    break;
                }
            }
            assert(rem == 1);
            /* Reclaim trailing slots down to base 4 inodes. */
            for (unsigned slot = 0; slot < 8; ++slot) {
                char probe[64];
                snprintf(probe, sizeof(probe), "/d0/fill%u", slot);
                (void)ourfs_v7_unlink(&v, &work, probe, false);
            }
            (void)ourfs_v7_unlink(&v, &work, "/d0/boundary", false);
            for (unsigned k = i - 1; k > 0; --k) {
                char path2[64];
                snprintf(path2, sizeof(path2), "/d%u/f%u", k % 10, k);
                assert(ourfs_v7_unlink(&v, &work, path2, false) == FS_OK);
            }
            assert(ourfs_v7_unlink(&v, &work, "/d0/f0", false) == FS_OK);
            break;
        }
    }
    for (unsigned d = 0; d < 10; ++d) {
        char path[32];
        snprintf(path, sizeof(path), "/d%u", d);
        assert(ourfs_v7_unlink(&v, &work, path, true) == FS_OK);
    }
    assert(ourfs_v7_total_inodes(&v) == 4);
    assert(read_field(volume_disk[VOL_START + 10 * 8], 168) == 0);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    puts("PASS: dynamic direct+indirect inode table expansion, boundary power cuts, and trailing block reclamation.");
}

static void multi_tx_snapshot_power_cut_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char baseline[sizeof(volume_disk)], ws[8192];
    const struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    init_checked_vol((VOL_SECTORS - VOL_START) / 8, 4, OURFS_V7_CHECKED | OURFS_V7_OWNERS);
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    v.uid = 0;
    v.gid = 500;
    v.umask = 0022;
    assert(ourfs_v7_mkdir(&v, &work, "/src") == FS_OK);
    for (unsigned s = 0; s < 3; ++s) {
        char dir[32];
        snprintf(dir, sizeof(dir), "/src/sub%u", s);
        assert(ourfs_v7_mkdir(&v, &work, dir) == FS_OK);
        for (unsigned f = 0; f < 10; ++f) {
            char fp[64], data[32];
            snprintf(fp, sizeof(fp), "/src/sub%u/file%u", s, f);
            snprintf(data, sizeof(data), "sub=%u file=%u", s, f);
            assert(ourfs_v7_replace(&v, &work, fp, strlen(data), 0, data, strlen(data), false) == FS_OK);
        }
    }
    /* Add a multi-block indexed file inside /src as well. */
    static unsigned char big[9 * 4096];
    for (size_t i = 0; i < sizeof(big); ++i) { big[i] = (unsigned char)(i % 199); }
    assert(ourfs_v7_replace(&v, &work, "/src/sub0/indexed", sizeof(big), 0, big, sizeof(big), false) == FS_OK);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    memcpy(baseline, volume_disk, sizeof(volume_disk));

    unsigned completed_cut = 0, repaired_cuts = 0;
    for (unsigned cut = 0; cut < 400; ++cut) {
        memcpy(volume_disk, baseline, sizeof(volume_disk));
        cut_enabled = true;
        writes_until_cut = cut;
        enum fs_result r = ourfs_v7_snapshot(&v, &work, "/src", "/snap");
        cut_enabled = false;
        if (r == FS_OK) {
            completed_cut = cut;
            break;
        }
        assert(r == FS_IO);
        assert(ourfs_v7_replay(&v.journal) == FS_OK);
        enum fs_result vr = ourfs_v7_validate(&v, ws, sizeof(ws));
        bool dir = false;
        uint64_t bytes = 0;
        if (vr == FS_CORRUPT) {
            struct ourfs_v7_repair_report rep;
            assert(ourfs_v7_repair(&v, ws, sizeof(ws), &rep) == FS_OK);
            assert(rep.staging_reclaimed > 0);
            assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
            assert(ourfs_v7_stat(&v, "/snap", &dir, &bytes) == FS_NOT_FOUND);
            ++repaired_cuts;
        } else {
            assert(vr == FS_OK);
            enum fs_result sr = ourfs_v7_stat(&v, "/snap", &dir, &bytes);
            assert(sr == FS_OK || sr == FS_NOT_FOUND);
        }
        /* Source data must always remain untouched and readable. */
        static unsigned char verify[9 * 4096];
        size_t got = 0;
        assert(ourfs_v7_read(&v, "/src/sub0/indexed", 0, verify, sizeof(verify), &got) == FS_OK && got == sizeof(big));
        assert(!memcmp(verify, big, sizeof(big)));
    }
    assert(completed_cut > 20 && repaired_cuts > 10);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    static unsigned char verify[9 * 4096];
    size_t got = 0;
    assert(ourfs_v7_read(&v, "/snap/sub0/indexed", 0, verify, sizeof(verify), &got) == FS_OK && got == sizeof(big));
    assert(!memcmp(verify, big, sizeof(big)));
    char small[32] = {0};
    assert(
        ourfs_v7_read(&v, "/snap/sub2/file9", 0, small, sizeof(small), &got) == FS_OK &&
        !memcmp(small, "sub=2 file=9", 12));

    /* Snapshot root "/" itself and ensure root's extension/staging metadata is not copied onto /rootsnap. */
    assert(ourfs_v7_snapshot(&v, &work, "/", "/rootsnap") == FS_OK);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    assert(
        ourfs_v7_read(&v, "/rootsnap/snap/sub2/file9", 0, small, sizeof(small), &got) == FS_OK &&
        !memcmp(small, "sub=2 file=9", 12));

    /* Verify mid-snapshot capacity exhaustion cleanly aborts staging without leaving orphans. */
    init_checked_vol(24, 4, OURFS_V7_CHECKED);
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/big") == FS_OK);
    for (unsigned i = 0; i < 22; ++i) {
        char fp[32];
        snprintf(fp, sizeof(fp), "/big/f%u", i);
        assert(ourfs_v7_replace(&v, &work, fp, 0, 0, NULL, 0, false) == FS_OK);
    }
    /* Total blocks = 24, data = 15, free = 9 blocks (3 ext blocks used already -> 6 free blocks).
     * Cloning 23 more nodes needs 3 more ext blocks; consume 4 blocks first so Phase 2 hits FS_NO_SPACE. */
    assert(
        ourfs_v7_replace(&v, &work, "/big/f0", 3 * 4096, 0, big, 3 * 4096, false) ==
        FS_OK); /* uses 1 leaf + 3 data = 4 blocks */
    struct ourfs_v7_space before, after;
    assert(ourfs_v7_space_info(&v, &before) == FS_OK);
    assert(ourfs_v7_snapshot(&v, &work, "/big", "/fail") == FS_NO_SPACE);
    assert(ourfs_v7_space_info(&v, &after) == FS_OK && before.free == after.free);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    bool dir = false;
    uint64_t bytes = 0;
    assert(ourfs_v7_stat(&v, "/fail", &dir, &bytes) == FS_NOT_FOUND);
    printf(
        "PASS: multi-transaction directory snapshots (%u cut points, %u staging repairs), root snapshot, and out-of-space rollback.\n",
        completed_cut, repaired_cuts);
}

struct scale_media {
    unsigned char *data;
    unsigned steps, cut;
};

static enum block_result scale_read(void *context, uint64_t lba, unsigned char *data)
{
    struct scale_media *media = context;
    memcpy(data, media->data + lba * 512, 512);
    return BLOCK_OK;
}

static enum block_result scale_flush(void *context)
{
    struct scale_media *media = context;
    return ++media->steps >= media->cut && media->cut ? BLOCK_IO : BLOCK_OK;
}

static enum block_result scale_write(void *context, uint64_t lba, const unsigned char *data)
{
    struct scale_media *media = context;
    enum block_result r = scale_flush(context);
    if (r == BLOCK_OK) { memcpy(media->data + lba * 512, data, 512); }
    return r;
}

static void read_exact(const struct ourfs_v7_volume *volume, const char *path, uint64_t offset, void *data, size_t size)
{
    size_t read = 0;
    assert(ourfs_v7_read(volume, path, offset, data, size, &read) == FS_OK && read == size);
}

static void write_scale_test(void)
{
    enum { DISK_BYTES = 32 * 1024 * 1024, PAGE = 4096, BATCH = 64 * PAGE, FILE_BYTES = 16 * 1024 * 1024 };
    static struct ourfs_v7_mutation work;
    struct scale_media media = {.data = calloc(1, DISK_BYTES)};
    unsigned char *baseline = malloc(DISK_BYTES), *payload = malloc(FILE_BYTES), *actual = malloc(FILE_BYTES);
    assert(media.data && baseline && payload && actual);
    const struct block_device device = {
        .context = &media,
        .sectors = DISK_BYTES / 512,
        .capacity_known = true,
        .read = scale_read,
        .write = scale_write,
        .flush = scale_flush};
    struct ourfs_v7_volume volume;
    unsigned flags = OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW;
    assert(ourfs_v7_format(&device, 0, device.sectors, 32, flags) == FS_OK);
    assert(ourfs_v7_volume_open(&volume, &device, 0) == FS_OK);
    size_t workspace_size = ourfs_v7_workspace(&volume);
    unsigned char *workspace = malloc(workspace_size);
    assert(workspace);
    for (size_t i = 0; i < FILE_BYTES; ++i) { payload[i] = (unsigned char)(i * 17 + (i / PAGE) * 131); }
    for (size_t off = 0; off < FILE_BYTES; off += BATCH) {
        assert(ourfs_v7_replace(&volume, &work, "/large", off + BATCH, off, payload + off, BATCH, off != 0) == FS_OK);
    }
    assert(ourfs_v7_reflink(&volume, &work, "/large", "/clone") == FS_OK);
    memcpy(baseline, media.data, DISK_BYTES);
    unsigned char patch[PAGE], sample[PAGE], expected_hash[32], actual_hash[32];
    memset(patch, 0xa7, sizeof(patch));
    size_t pos = 2345 * PAGE;
    media.steps = 0;
    assert(ourfs_v7_replace(&volume, &work, "/clone", FILE_BYTES, pos, patch, PAGE, true) == FS_OK);
    unsigned bounded = media.steps;
    assert(bounded <= 32);
    for (unsigned cut = 1; cut <= bounded; ++cut) {
        memcpy(media.data, baseline, DISK_BYTES);
        media.steps = 0;
        media.cut = cut;
        assert(ourfs_v7_replace(&volume, &work, "/clone", FILE_BYTES, pos, patch, PAGE, true) == FS_IO);
        media.cut = 0;
        assert(ourfs_v7_replay(&volume.journal) == FS_OK);
        assert(ourfs_v7_validate(&volume, workspace, workspace_size) == FS_OK);
        read_exact(&volume, "/clone", 0, actual, FILE_BYTES);
        assert(!memcmp(actual, payload, pos));
        assert(!memcmp(actual + pos, patch, PAGE) || !memcmp(actual + pos, payload + pos, PAGE));
        assert(!memcmp(actual + pos + PAGE, payload + pos + PAGE, FILE_BYTES - pos - PAGE));
        read_exact(&volume, "/large", pos, sample, PAGE);
        assert(!memcmp(sample, payload + pos, PAGE));
    }
    for (unsigned i = 0; i < 4; ++i) {
        size_t offset = (3173 * i + 11) % 4096 * PAGE + 47;
        assert(ourfs_v7_replace(&volume, &work, "/large", FILE_BYTES, offset, patch, 31, true) == FS_OK);
        memcpy(payload + offset, patch, 31);
    }
    size_t short_size = FILE_BYTES / 2 + 119;
    assert(ourfs_v7_replace(&volume, &work, "/large", short_size, 0, NULL, 0, true) == FS_OK);
    assert(ourfs_v7_replace(&volume, &work, "/large", FILE_BYTES, 0, NULL, 0, true) == FS_OK);
    memset(payload + short_size, 0, FILE_BYTES - short_size);
    assert(ourfs_v7_volume_open(&volume, &device, 0) == FS_OK);
    assert(ourfs_v7_validate(&volume, workspace, workspace_size) == FS_OK);
    read_exact(&volume, "/large", 0, actual, FILE_BYTES);
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, payload, FILE_BYTES);
    sha256_final(&hash, expected_hash);
    sha256_init(&hash);
    sha256_update(&hash, actual, FILE_BYTES);
    sha256_final(&hash, actual_hash);
    assert(!memcmp(expected_hash, actual_hash, sizeof(actual_hash)));
    assert(ourfs_v7_unlink(&volume, &work, "/clone", false) == FS_OK);
    assert(ourfs_v7_unlink(&volume, &work, "/large", false) == FS_OK);
    struct ourfs_v7_space space;
    assert(
        ourfs_v7_space_info(&volume, &space) == FS_OK && !space.allocated &&
        space.total == space.reserved + space.free);
    assert(ourfs_v7_validate(&volume, workspace, workspace_size) == FS_OK);

    assert(ourfs_v7_format(&device, 0, 64 * 8, 4, flags) == FS_OK);
    assert(ourfs_v7_volume_open(&volume, &device, 0) == FS_OK);
    assert(ourfs_v7_replace(&volume, &work, "/full", PAGE, 0, patch, PAGE, false) == FS_OK);
    assert(ourfs_v7_space_info(&volume, &space) == FS_OK);
    assert(ourfs_v7_replace(&volume, &work, "/full", BATCH, PAGE, payload, BATCH - PAGE, true) == FS_NO_SPACE);
    struct ourfs_v7_space after;
    assert(ourfs_v7_space_info(&volume, &after) == FS_OK && space.free == after.free);
    assert(ourfs_v7_validate(&volume, workspace, workspace_size) == FS_OK);
    read_exact(&volume, "/full", 0, sample, PAGE);
    assert(!memcmp(sample, patch, PAGE));
    free(workspace);
    free(actual);
    free(payload);
    free(baseline);
    free(media.data);
    printf(
        "PASS: 16 MiB sequential writes, patches, sparse truncate/regrow, reopen hash and ENOSPC. One shared edit used %u sector writes/flushes across %u tested cuts.\n",
        bounded, bounded);
}

static void repair_tool_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char ws[8192];
    const struct block_device device = {
        .sectors = VOL_SECTORS,
        .capacity_known = true,
        .read = volume_read,
        .write = volume_write,
        .flush = volume_flush};
    init_checked_vol(64, 10, OURFS_V7_CHECKED | OURFS_V7_OWNERS);
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v, &device, VOL_START) == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/keep") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/keep/good", 4, 0, "good", 4, false) == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/keep/good", "/keep/clone") == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/cycA") == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/cycB") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/badhash", 4, 0, "hash", 4, false) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/cross", 4, 0, "xlnk", 4, false) == FS_OK);

    /* Lookup inode numbers directly via metadata. */
    struct fs_metadata meta;
    assert(ourfs_v7_metadata(&v, "/cycA", &meta) == FS_OK);
    unsigned cyca = (unsigned)meta.inode;
    assert(ourfs_v7_metadata(&v, "/cycB", &meta) == FS_OK);
    unsigned cycb = (unsigned)meta.inode;
    assert(ourfs_v7_metadata(&v, "/badhash", &meta) == FS_OK);
    unsigned badh = (unsigned)meta.inode;
    assert(ourfs_v7_metadata(&v, "/cross", &meta) == FS_OK);
    unsigned cross = (unsigned)meta.inode;
    assert(ourfs_v7_metadata(&v, "/keep/good", &meta) == FS_OK);
    unsigned good = (unsigned)meta.inode;
    /* Inject: (1) corrupt WAL header, (2) cycle cycA <-> cycB, (3) corrupt badhash data digest,
     * (4) cross-link cross onto good's leaf, (5) fake empty ext block + corrupt bitmap bit. */
    memcpy(volume_disk[VOL_START + 8], "OURWAL7\1", 8);
    volume_disk[VOL_START + 8][8] = 99; /* corrupt journal count */
    field(volume_disk[VOL_START + (10 + cyca - 1) * 8], 8, cycb);
    field(volume_disk[VOL_START + (10 + cycb - 1) * 8], 8, cyca);
    uint64_t bad_leaf = read_field(volume_disk[VOL_START + (10 + badh - 1) * 8], 24);
    volume_disk[VOL_START + bad_leaf * 8][40] ^= 1;
    uint64_t good_leaf = read_field(volume_disk[VOL_START + (10 + good - 1) * 8], 24);
    uint64_t cross_leaf = read_field(volume_disk[VOL_START + (10 + cross - 1) * 8], 24);
    uint64_t good_data = read_field(volume_disk[VOL_START + good_leaf * 8], 24);
    field(volume_disk[VOL_START + cross_leaf * 8], 24, good_data); /* cross-link data block with different root */
    unsigned char ddig[32], zero4k[4096] = {0};
    memcpy(zero4k, "good", 4);
    sha256_bytes(zero4k, 4096, ddig);
    memcpy(volume_disk[VOL_START + cross_leaf * 8] + 40, ddig, 32);
    /* Also inject trailing empty ext block (block 60) and corrupt bitmap byte 7. */
    field(volume_disk[VOL_START + 10 * 8], 160, 1);
    field(volume_disk[VOL_START + 10 * 8], 176, 60);
    volume_disk[VOL_START + v.bitmap * 8][7] ^= 0x80;

    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_CORRUPT);
    struct ourfs_v7_repair_report rep = {0};
    assert(ourfs_v7_repair(&v, ws, sizeof(ws), &rep) == FS_OK);
    assert(
        rep.journal_cleared == 1 && rep.inodes_cleared >= 2 && rep.extent_errors_cleared == 2 &&
        rep.inode_blocks_reclaimed >= 1 && rep.bitmap_fixed >= 1);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    char check[8] = {0};
    size_t got = 0;
    assert(ourfs_v7_read(&v, "/keep/good", 0, check, 4, &got) == FS_OK && !memcmp(check, "good", 4));
    assert(ourfs_v7_read(&v, "/keep/clone", 0, check, 4, &got) == FS_OK && !memcmp(check, "good", 4));
    bool dir = false;
    uint64_t bytes = 0;
    assert(ourfs_v7_stat(&v, "/cycA", &dir, &bytes) == FS_NOT_FOUND);
    assert(ourfs_v7_stat(&v, "/badhash", &dir, &bytes) == FS_NOT_FOUND);
    assert(ourfs_v7_stat(&v, "/cross", &dir, &bytes) == FS_NOT_FOUND);

    /* Verify journal_replayed when a pending WAL transaction expands total_inodes across repair. */
    for (unsigned k = 0; k < 6; ++k) {
        char p[16];
        snprintf(p, sizeof(p), "/fill%u", k);
        assert(ourfs_v7_mkdir(&v, &work, p) == FS_OK);
    }
    assert(ourfs_v7_total_inodes(&v) == 10);
    for (unsigned cut = 1;; ++cut) {
        static unsigned char pre_expand[sizeof(volume_disk)];
        if (cut == 1) {
            memcpy(pre_expand, volume_disk, sizeof(volume_disk));
        } else {
            memcpy(volume_disk, pre_expand, sizeof(volume_disk));
        }
        cut_enabled = true;
        writes_until_cut = cut;
        enum fs_result er = ourfs_v7_mkdir(&v, &work, "/f11");
        cut_enabled = false;
        assert(er == FS_IO || er == FS_OK);
        if (er == FS_OK) { assert(0 && "expected pending WAL cut before commit finished"); }
        bool pending = false;
        assert(ourfs_v7_check(&v.journal, &pending) == FS_OK);
        if (pending) { break; }
    }
    assert(ourfs_v7_repair(&v, ws, sizeof(ws), &rep) == FS_OK);
    assert(rep.journal_replayed == 1 && ourfs_v7_total_inodes(&v) == 18);
    assert(ourfs_v7_stat(&v, "/f11", &dir, &bytes) == FS_OK && dir);
    assert(ourfs_v7_validate(&v, ws, sizeof(ws)) == FS_OK);
    puts(
        "PASS: ourfs_v7_repair cleared corrupt WAL, cycles, bad extent hashes, cross-links, trailing ext blocks, and bitmap mismatches while preserving reflinks.");
}

int main(void)
{
    static struct media disk;
    struct block_device block = {
        .sectors = HOME + 2, .capacity_known = true, .read = fetch, .write = store, .flush = drain, .context = &disk};
    struct ourfs_v7_journal log = {.device = &block, .start = START, .home_first = HOME, .home_count = 2};
    struct ourfs_v7_edit changes[2] = {{.lba = HOME}, {.lba = HOME + 1}};
    memset(changes[0].bytes, 31, sizeof(changes[0].bytes));
    memset(changes[1].bytes, 32, sizeof(changes[1].bytes));
    bool committed;
    unsigned scenarios = 0;
    const unsigned important[] = {0, 1, 2, OURFS_V7_LOG_SECTORS, OURFS_V7_LOG_SECTORS + 1};
    for (unsigned bits = 0; bits < (1u << (sizeof(important) / sizeof(*important))); ++bits) {
        unsigned mask = 0;
        for (unsigned i = 0; i < sizeof(important) / sizeof(*important); ++i) {
            if (bits & (1u << i)) { mask |= 1u << important[i]; }
        }
        for (unsigned cut = 1; cut <= 10; ++cut) {
            seed(&disk, cut, mask);
            assert(ourfs_v7_commit(&log, changes, 2) == FS_IO);
            restart(&disk);
            assert(ourfs_v7_check(&log, &committed) == FS_OK);
            bool newer = committed || disk.durable[slot(HOME)][0] == 31;
            if (committed) {
                assert(ourfs_v7_commit(&log, changes, 2) == FS_BUSY);
                struct media at_restart = disk;
                for (unsigned second = 1; second <= 5; ++second) {
                    disk = at_restart;
                    disk.cut = second;
                    assert(ourfs_v7_replay(&log) == FS_IO);
                    restart(&disk);
                    assert(ourfs_v7_replay(&log) == FS_OK);
                    verify_blocks(&disk, changes, true);
                    ++scenarios;
                }
                disk = at_restart;
            }
            assert(ourfs_v7_replay(&log) == FS_OK);
            assert(ourfs_v7_check(&log, &committed) == FS_OK && !committed);
            verify_blocks(&disk, changes, newer);
            ++scenarios;
        }
    }
    seed(&disk, 6, 0);
    assert(ourfs_v7_commit(&log, changes, 2) == FS_IO);
    restart(&disk);
    assert(ourfs_v7_check(&log, &committed) == FS_OK && committed);
    disk.durable[2][20] ^= 1;
    assert(ourfs_v7_check(&log, &committed) == FS_CORRUPT);
    assert(ourfs_v7_replay(&log) == FS_CORRUPT);
    verify_blocks(&disk, changes, false);

    seed(&disk, 0, 0);
    changes[1].lba = HOME;
    assert(ourfs_v7_commit(&log, changes, 2) == FS_BAD_ARGUMENT && !disk.steps);
    changes[1].lba = START;
    assert(ourfs_v7_commit(&log, changes, 2) == FS_BAD_ARGUMENT && !disk.steps);
    changes[1].lba = HOME + 1;
    assert(ourfs_v7_commit(&log, changes, 2) == FS_OK);
    verify_blocks(&disk, changes, true);
    printf("PASS: v7 journal preserved atomic updates across %u commit/replay interruptions above 4 GiB.\n", scenarios);
    puts("PASS: read-only check, corruption refusal, journal reuse, and destination validation.");
    volume_test();
    checked_volume_test();
    chained_extents();
    ownership();
    indexed_tree_and_sparse_test();
    dynamic_inode_expansion_test();
    multi_tx_snapshot_power_cut_test();
    write_scale_test();
    repair_tool_test();
}
