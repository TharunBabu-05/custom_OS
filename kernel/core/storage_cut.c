#include "storage_cut.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "heap.h"
#include "ourfs_v7.h"
#include "sha256.h"

enum { CUT_FIRST = 2048, CUT_SECTORS = 2048 };
static const char media_magic[] = "OUROS-PI5-CUT-V1";
static const char marker[] = "OurOS spare transport recovery test\n";
static const char target[] = "/cut.bin";

static uint32_t little32(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

struct cut_point {
    enum ourfs_v7_transition point;
    bool stopped;
};

static bool cut_at(void *context, enum ourfs_v7_transition point, unsigned sector)
{
    struct cut_point *cut = context;
    if (point != cut->point || sector) { return false; }
    cut->stopped = true;
    return true;
}

static bool fixture_open(const struct block_device *device, struct ourfs_v7_volume *volume)
{
    unsigned char bytes[OURFS_V7_SECTOR];
    static const unsigned char empty_partitions[48];
    size_t got;
    return device->capacity_known && device->sectors >= CUT_FIRST + CUT_SECTORS && device->write && device->flush &&
        block_read(device, 0, bytes) == BLOCK_OK && crypto_equal(bytes, media_magic, sizeof(media_magic)) &&
        bytes[510] == 0x55 && bytes[511] == 0xaa && bytes[450] == 0xda && little32(bytes + 454) == CUT_FIRST &&
        little32(bytes + 458) == CUT_SECTORS && crypto_equal(bytes + 462, empty_partitions, sizeof(empty_partitions)) &&
        ourfs_v7_volume_open(volume, device, CUT_FIRST) == FS_OK &&
        volume->blocks == CUT_SECTORS / OURFS_V7_BLOCK_SECTORS && (volume->features & OURFS_V7_CHECKED) &&
        ourfs_v7_read(volume, "/cut-fixture", 0, bytes, sizeof(bytes), &got) == FS_OK && got == sizeof(marker) - 1 &&
        crypto_equal(bytes, marker, got);
}

static void print_hash(const char *medium, const char *status, const unsigned char *data, size_t size)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char digest[32];
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, size);
    sha256_final(&hash, digest);
    console_write(status);
    console_write(medium);
    console_write(" sha256=");
    for (unsigned i = 0; i < sizeof(digest); ++i) {
        console_putc(hex[digest[i] >> 4]);
        console_putc(hex[digest[i] & 15]);
    }
    console_write("\n");
}

bool storage_spare_roundtrip(const struct block_device *device, const char *medium)
{
    struct ourfs_v7_volume volume;
    if (!device || !fixture_open(device, &volume)) {
        console_write("Storage write refused: marked spare OurFS v7 fixture required.\n");
        return false;
    }
    unsigned char original[512], pattern[512], readback[512];
    /* The dedicated fixture reserves the gap before its only partition. */
    if (block_read(device, 1, original) != BLOCK_OK) { return false; }
    for (unsigned i = 0; i < sizeof(pattern); ++i) { pattern[i] = (unsigned char)(i * 29u + 7u); }
    bool ok = block_write(device, 1, pattern) == BLOCK_OK && block_flush(device) == BLOCK_OK &&
        block_read(device, 1, readback) == BLOCK_OK && crypto_equal(pattern, readback, sizeof(pattern));
    bool restored = block_write(device, 1, original) == BLOCK_OK && block_flush(device) == BLOCK_OK &&
        block_read(device, 1, readback) == BLOCK_OK && crypto_equal(original, readback, sizeof(original));
    if (ok && restored) { print_hash(medium, "PASS: spare transport roundtrip ", pattern, sizeof(pattern)); }
    return ok && restored;
}

bool storage_cut_run(const struct block_device *raw, const char *medium, enum storage_cut_case mode)
{
    if (!raw) { return false; }
    struct block_device bounded = *raw;
    bounded.sectors = CUT_FIRST + CUT_SECTORS;
    bounded.cached = false;
    struct ourfs_v7_volume volume;
    if (!raw->capacity_known || raw->sectors < bounded.sectors || !raw->write || !raw->flush ||
        !fixture_open(&bounded, &volume)) {
        console_write("Storage cut refused: marked spare OurFS v7 fixture required.\n");
        return false;
    }
    bool pending;
    if (ourfs_v7_check(&volume.journal, &pending) != FS_OK) {
        console_write("FAIL: storage cut fixture has an invalid journal.\n");
        return false;
    }
    unsigned char data[4096];
    for (unsigned i = 0; i < sizeof(data); ++i) { data[i] = (unsigned char)(i * 29u + 7u); }
    if (mode == STORAGE_CUT_RECOVER_OLD || mode == STORAGE_CUT_RECOVER_NEW) {
        unsigned char readback[sizeof(data)];
        size_t bytes, need = ourfs_v7_workspace(&volume);
        void *workspace = need ? kmalloc(need) : NULL;
        bool ok = workspace && ourfs_v7_replay(&volume.journal) == FS_OK && fixture_open(&bounded, &volume) &&
            ourfs_v7_validate(&volume, workspace, need) == FS_OK;
        if (ok) {
            enum fs_result result = ourfs_v7_read(&volume, target, 0, readback, sizeof(readback), &bytes);
            struct fs_metadata metadata;
            ok = mode == STORAGE_CUT_RECOVER_OLD
                ? !pending && result == FS_NOT_FOUND
                : result == FS_OK && bytes == sizeof(data) && crypto_equal(data, readback, bytes) &&
                    ourfs_v7_metadata(&volume, target, &metadata) == FS_OK && !metadata.uid && !metadata.gid;
        }
        if (workspace) { (void)kfree(workspace); }
        if (!ok) {
            console_write("FAIL: storage cut journal recovery or payload verification.\n");
            return false;
        }
        if (mode == STORAGE_CUT_RECOVER_OLD) {
            console_write("PASS: unpublished storage checkpoint absent.\n");
        } else {
            print_hash(
                medium, pending ? "PASS: storage cut replayed " : "PASS: storage cut retained ", readback, bytes);
        }
        return true;
    }
    struct cut_point cut = {
        .point = mode == STORAGE_CUT_BEFORE ? OURFS_V7_BEFORE_PUBLICATION
            : mode == STORAGE_CUT_REPLAY    ? OURFS_V7_REPLAY_HOME_SECTOR
                                            : OURFS_V7_AFTER_PUBLICATION};
    volume.journal.interrupt = cut_at;
    volume.journal.interrupt_context = &cut;
    enum fs_result result;
    if (mode == STORAGE_CUT_REPLAY) {
        result = ourfs_v7_replay(&volume.journal);
    } else {
        bool directory;
        uint64_t size;
        if (pending || ourfs_v7_stat(&volume, target, &directory, &size) != FS_NOT_FOUND) {
            console_write("Storage cut refused: use a freshly prepared spare fixture.\n");
            return false;
        }
        struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
        if (!work) {
            console_write("FAIL: no storage cut workspace.\n");
            return false;
        }
        volume.umask = 022;
        result = ourfs_v7_replace(&volume, work, target, sizeof(data), 0, data, sizeof(data), false);
        (void)kfree(work);
    }
    if (result != FS_IO || !cut.stopped || ourfs_v7_check(&volume.journal, &pending) != FS_OK ||
        pending != (mode != STORAGE_CUT_BEFORE)) {
        console_write("FAIL: storage cut did not reach the requested journal transition.\n");
        return false;
    }
    if (mode == STORAGE_CUT_BEFORE) {
        console_write("CUT READY: before-publication.\n");
    } else if (mode == STORAGE_CUT_REPLAY) {
        console_write("CUT READY: replay-home-sector=0.\n");
    } else {
        print_hash(medium, "CUT READY: ", data, sizeof(data));
        console_write("Committed journal flushed. Disconnect power now.\n");
    }
    cpu_halt();
    __builtin_unreachable();
}

bool storage_cut_test(const struct block_device *raw, const char *medium, bool recover)
{ return storage_cut_run(raw, medium, recover ? STORAGE_CUT_RECOVER_NEW : STORAGE_CUT_COMMITTED); }
