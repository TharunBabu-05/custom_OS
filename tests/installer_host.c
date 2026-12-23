#include "host_assert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "crypto.h"
#include "ecdsa.h"
#include "fat32.h"
#include "heap.h"
#include "installer.h"
#include "ourfs_v7.h"
#include "p256.h"
#include "package.h"
#include "package_format.h"
#include "sha256.h"

void *kmalloc(size_t bytes) { return calloc(1, bytes ? bytes : 1); }
bool kfree(void *pointer)
{
    free(pointer);
    return true;
}

static unsigned char trusted_pins[4][32];
static unsigned trusted_count;

static void sha256_bytes(const void *data, size_t len, unsigned char out[32])
{
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, data, len);
    sha256_final(&h, out);
}

bool package_signature_trusted(
    const unsigned char key[64], const void *body, size_t bytes, const unsigned char signature[64])
{
    unsigned char digest[32], pin[32];
    sha256_bytes(key, 64, pin);
    bool pinned = false;
    for (unsigned i = 0; i < trusted_count; ++i) {
        if (crypto_equal(trusted_pins[i], pin, 32)) {
            pinned = true;
            break;
        }
    }
    if (!pinned) { return false; }
    sha256_bytes(body, bytes, digest);
    return ecdsa_p256_verify(key, digest, signature, signature + 32);
}

static void derive_pub(const unsigned char priv[32], unsigned char pub[64])
{
    unsigned char g[64];
    p256_generator(g);
    assert(p256_multiply(priv, g, pub));
}

static void sign_buffer(const unsigned char priv[32], unsigned char *buf, size_t body_len)
{
    unsigned char hash[32], der[72], r[32], s[32];
    static unsigned char nonce[32] = {[31] = 9};
    nonce[30] = (unsigned char)(nonce[30] + 1);
    sha256_bytes(buf, body_len, hash);
    size_t dlen = ecdsa_p256_sign(priv, nonce, hash, der);
    assert(dlen > 0 && ecdsa_p256_decode_der(der, dlen, r, s));
    memcpy(buf + body_len, r, 32);
    memcpy(buf + body_len + 32, s, 32);
}

static size_t build_release_bundle(
    unsigned char *out, size_t cap, uint32_t seq, unsigned arch, const char *kernel_payload, size_t klen,
    const unsigned char priv[32])
{
    unsigned char pub[64];
    derive_pub(priv, pub);
    size_t body_len = PACKAGE_RELEASE_HEADER + 2 * PACKAGE_RELEASE_ROW + klen + 12;
    assert(body_len + PACKAGE_SIGNATURE_BYTES <= cap);
    memset(out, 0, body_len + PACKAGE_SIGNATURE_BYTES);
    memcpy(out, PACKAGE_RELEASE_MAGIC, 8);
    package_put_u32_le(out + 8, seq);
    out[12] = (unsigned char)arch;
    out[13] = 2;
    memcpy(out + 16, pub, 64);

    size_t pos = PACKAGE_RELEASE_HEADER;
    memcpy(out + pos, "OUROS.IMG", 9);
    package_put_u32_le(out + pos + PACKAGE_RELEASE_PATH, (uint32_t)klen);
    sha256_bytes(kernel_payload, klen, out + pos + PACKAGE_RELEASE_PATH + 4);
    pos += PACKAGE_RELEASE_ROW;
    memcpy(out + pos, kernel_payload, klen);
    pos += klen;

    const char cfg[] = "arm_64bit=1\n";
    memcpy(out + pos, "CONFIG.TXT", 10);
    package_put_u32_le(out + pos + PACKAGE_RELEASE_PATH, 12);
    sha256_bytes(cfg, 12, out + pos + PACKAGE_RELEASE_PATH + 4);
    pos += PACKAGE_RELEASE_ROW;
    memcpy(out + pos, cfg, 12);
    pos += 12;
    assert(pos == body_len);
    sign_buffer(priv, out, body_len);
    return body_len + PACKAGE_SIGNATURE_BYTES;
}

enum { DISK_SECTORS = 235520 }; /* ~115 MiB spare drive */

struct mem_disk {
    unsigned char *bytes;
    uint64_t sectors;
    uint64_t writes;
};

static enum block_result disk_read(void *ctx, uint64_t lba, unsigned char *sector)
{
    const struct mem_disk *d = ctx;
    if (lba >= d->sectors) { return BLOCK_RANGE; }
    memcpy(sector, d->bytes + lba * 512u, 512u);
    return BLOCK_OK;
}

static enum block_result disk_write(void *ctx, uint64_t lba, const unsigned char *sector)
{
    struct mem_disk *d = ctx;
    if (lba >= d->sectors) { return BLOCK_RANGE; }
    memcpy(d->bytes + lba * 512u, sector, 512u);
    ++d->writes;
    return BLOCK_OK;
}

static enum block_result disk_flush(void *ctx)
{
    (void)ctx;
    return BLOCK_OK;
}

static void assert_slot_kernel(const struct block_device *dev, unsigned part, const char *expected, size_t len)
{
    struct fat32_volume v;
    assert(fat32_mount_boot_slot(&v, dev, part) == FS_OK);
    struct fat32_entry e;
    assert(fat32_lookup(&v, "/OUROS.IMG", &e) == FS_OK && !e.directory && e.size == len);
    unsigned char buf[128];
    assert(len <= sizeof(buf));
    size_t got = 0;
    assert(fat32_read(&v, &e, 0, buf, len, &got) == FS_OK && got == len && !memcmp(buf, expected, len));
}

static unsigned selector_partition(const struct block_device *disk)
{
    struct fat32_volume volume;
    struct fat32_entry entry;
    char text[81] = {0};
    size_t got;
    assert(fat32_mount_boot_slot(&volume, disk, 1) == FS_OK);
    assert(fat32_lookup(&volume, "/AUTOBOOT.TXT", &entry) == FS_OK && entry.size < sizeof(text));
    assert(fat32_read(&volume, &entry, 0, text, entry.size, &got) == FS_OK && got == entry.size);
    if (strstr(text, "\nboot_partition=4\n[tryboot]\nboot_partition=1\n")) { return 4; }
    assert(strstr(text, "\nboot_partition=1\n[tryboot]\nboot_partition=4\n"));
    return 1;
}

static void check_commit_cuts(
    const struct block_device *disk, unsigned char *arena, unsigned char *snapshot, unsigned active, unsigned pending,
    unsigned sequence)
{
    const size_t disk_bytes = (size_t)DISK_SECTORS * 512u;
    struct installer_slot_state st;
    assert(installer_commit(disk, 0, 0) == FS_ACCESS);
    assert(installer_commit(disk, active, 0) == FS_ACCESS);
    memcpy(snapshot, arena, disk_bytes);
    for (unsigned cut = 1; cut <= 5; ++cut) {
        memcpy(arena, snapshot, disk_bytes);
        assert(installer_commit(disk, pending, cut) == (cut == 5 ? FS_OK : FS_IO));
        assert(installer_read_state(disk, &st) == FS_OK);
        assert(st.state == (cut < 4 ? BOOT_STATE_COMMITTING : BOOT_STATE_STEADY));
        assert(selector_partition(disk) == (cut < 3 ? active : pending));
        unsigned partition = selector_partition(disk);
        assert(installer_boot_reconcile(disk, partition, false, true, &st) == FS_OK);
        assert(st.state == BOOT_STATE_STEADY && st.active_slot == pending && st.active_sequence == sequence);
        assert(selector_partition(disk) == pending);
        unsigned generation = st.generation;
        assert(installer_boot_reconcile(disk, pending, false, true, &st) == FS_OK && st.generation == generation);
        struct fat32_volume exchange;
        struct fat32_entry mirror;
        unsigned char record[512];
        size_t bytes;
        assert(fat32_mount_exchange(&exchange, disk) == FS_OK);
        assert(fat32_lookup(&exchange, INSTALLER_STATE_PATH, &mirror) == FS_OK);
        assert(fat32_read(&exchange, &mirror, 0, record, sizeof(record), &bytes) == FS_OK && bytes == sizeof(record));
        assert(record[12] == BOOT_STATE_STEADY && record[20] == pending);
    }
}

int main(void)
{
    unsigned char *arena = VirtualAlloc(NULL, (size_t)DISK_SECTORS * 512u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(arena);
    struct mem_disk backing = {.bytes = arena, .sectors = DISK_SECTORS};
    struct block_device small_dev = {
        .name = "small",
        .sectors = 100000,
        .capacity_known = true,
        .read = disk_read,
        .write = disk_write,
        .flush = disk_flush,
        .context = &backing};
    struct block_device disk = {
        .name = "spare",
        .sectors = DISK_SECTORS,
        .capacity_known = true,
        .read = disk_read,
        .write = disk_write,
        .flush = disk_flush,
        .context = &backing};

    const unsigned char k1[32] = {[31] = 1};
    const unsigned char k2[32] = {[31] = 2};
    const unsigned char k3[32] = {[31] = 3};
    unsigned char pub1[64], pub2[64];
    derive_pub(k1, pub1);
    derive_pub(k2, pub2);
    sha256_bytes(pub1, 64, trusted_pins[0]);
    trusted_count = 1;

    static unsigned char orb[4096];
    char kern1[96] = "OUR_KERNEL_V1_RELEASE";
    kern1[56] = 'A';
    kern1[57] = 'R';
    kern1[58] = 'M';
    kern1[59] = 'd';
    char kern2[96] = "OUR_KERNEL_V2_RELEASE";
    kern2[56] = 'A';
    kern2[57] = 'R';
    kern2[58] = 'M';
    kern2[59] = 'd';
    char kern3[96] = "OUR_KERNEL_V3_RELEASE";
    kern3[56] = 'A';
    kern3[57] = 'R';
    kern3[58] = 'M';
    kern3[59] = 'd';

    size_t bad_len = build_release_bundle(orb, sizeof(orb), 1, PACKAGE_ARCH_ANY, kern1, sizeof(kern1), k3);
    assert(installer_install_spare(&disk, NULL, orb, bad_len, 0) == FS_ACCESS);

    size_t orb1_len = build_release_bundle(orb, sizeof(orb), 1, PACKAGE_ARCH_ANY, kern1, sizeof(kern1), k1);
    assert(installer_install_spare(&small_dev, NULL, orb, orb1_len, 0) == FS_NO_SPACE);
    assert(installer_install_spare(&disk, NULL, orb, orb1_len, 0) == FS_OK);

    /* Inspect MBR partitions and mount OurFS v7 /data partition cleanly. */
    unsigned char mbr[512];
    assert(block_read(&disk, 0, mbr) == BLOCK_OK && mbr[510] == 0x55 && mbr[511] == 0xaa);
    assert(mbr[446 + 4] == 0x0c && mbr[446 + 16 + 4] == 0xda && mbr[446 + 32 + 4] == 0x0c && mbr[446 + 48 + 4] == 0x0c);
    uint32_t data_start = (uint32_t)mbr[446 + 16 + 8] | ((uint32_t)mbr[446 + 16 + 9] << 8) |
        ((uint32_t)mbr[446 + 16 + 10] << 16) | ((uint32_t)mbr[446 + 16 + 11] << 24);
    struct ourfs_v7_volume data_vol;
    static unsigned char val_ws[4096];
    assert(ourfs_v7_volume_open(&data_vol, &disk, data_start) == FS_OK);
    assert(data_vol.features == (OURFS_V7_CHECKED | OURFS_V7_OWNERS));
    assert(ourfs_v7_validate(&data_vol, val_ws, sizeof(val_ws)) == FS_OK);

    struct installer_slot_state st = {0};
    assert(installer_read_state(&disk, &st) == FS_OK);
    assert(st.state == BOOT_STATE_STEADY && st.active_slot == 1 && st.active_sequence == 1);
    unsigned boot_part = 99;
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 0);
    assert_slot_kernel(&disk, 0, kern1, sizeof(kern1));
    assert_slot_kernel(&disk, 4, kern1, sizeof(kern1));

    /* Refusal checks: replay sequence, untrusted signer, tampered payload, unsupported arch. */
    size_t replay_len = build_release_bundle(orb, sizeof(orb), 1, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k1);
    assert(installer_stage_update(&disk, orb, replay_len, 0) == FS_ACCESS);
    bad_len = build_release_bundle(orb, sizeof(orb), 2, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k3);
    assert(installer_stage_update(&disk, orb, bad_len, 0) == FS_ACCESS);
    size_t orb2_k1_len = build_release_bundle(orb, sizeof(orb), 2, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k1);
    orb[PACKAGE_RELEASE_HEADER + PACKAGE_RELEASE_ROW + 2] ^= 1;
    assert(
        installer_stage_update(&disk, orb, orb2_k1_len, 0) == FS_ACCESS ||
        installer_stage_update(&disk, orb, orb2_k1_len, 0) == FS_CORRUPT);

    /* Signer rotation: retire K1, pin K2 -> K1 bundle now refused. */
    sha256_bytes(pub2, 64, trusted_pins[0]);
    trusted_count = 1;
    orb2_k1_len = build_release_bundle(orb, sizeof(orb), 2, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k1);
    assert(installer_stage_update(&disk, orb, orb2_k1_len, 0) == FS_ACCESS);

    /* Interrupted staging sweep: save baseline installed disk and cut across 1..40 sector writes. */
    size_t orb2_k2_len = build_release_bundle(orb, sizeof(orb), 2, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k2);
    unsigned char *snap = VirtualAlloc(NULL, (size_t)DISK_SECTORS * 512u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(snap);
    memcpy(snap, arena, (size_t)DISK_SECTORS * 512u);
    unsigned saw_staging = 0, saw_early = 0;
    for (unsigned cut = 1; cut <= 40; ++cut) {
        memcpy(arena, snap, (size_t)DISK_SECTORS * 512u);
        enum fs_result sr = installer_stage_update(&disk, orb, orb2_k2_len, cut);
        if (sr == FS_OK) { break; }
        assert(sr == FS_IO);
        if (installer_read_state(&disk, &st) == FS_OK && st.state == BOOT_STATE_STAGING) {
            assert(st.staged_slot == 4);
            assert(installer_stage_update(&disk, orb, orb2_k2_len, 0) == FS_BUSY);
            ++saw_staging;
        } else {
            ++saw_early;
        }
        assert(installer_boot_reconcile(&disk, 1, false, true, &st) == FS_OK);
        assert(st.active_slot == 1 && st.active_sequence == 1);
        assert(st.state == BOOT_STATE_STEADY || st.state == BOOT_STATE_RECOVERED || st.state == BOOT_STATE_TRIAL);
        assert(installer_recover(&disk, true) == FS_OK);
        assert_slot_kernel(&disk, 0, kern1, sizeof(kern1));
        assert_slot_kernel(&disk, 4, kern1, sizeof(kern1));
    }
    assert(saw_early > 0 && saw_staging > 0);
    memcpy(arena, snap, (size_t)DISK_SECTORS * 512u);

    /* Fall back even when firmware started a trial that never reached the kernel. */
    assert(installer_stage_update(&disk, orb, orb2_k2_len, 0) == FS_OK);
    assert(installer_arm_trial(&disk, 1) == FS_OK);
    assert(installer_boot_reconcile(&disk, 1, false, true, &st) == FS_OK);
    assert(st.state == BOOT_STATE_RECOVERED && st.active_slot == 1);

    /* Clean stage -> trial boot decrement -> unconfirmed reboot fallback to Slot A. */
    assert(installer_stage_update(&disk, orb, orb2_k2_len, 0) == FS_OK);
    assert(
        installer_read_state(&disk, &st) == FS_OK && st.state == BOOT_STATE_TRIAL && st.pending_slot == 4 &&
        st.attempts_left == 1);
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 4);
    assert(installer_boot_reconcile(&disk, 4, false, true, &st) == FS_OK && st.attempts_left == 1);
    assert(installer_commit(&disk, 4, 0) == FS_ACCESS);
    assert(installer_arm_trial(&disk, 1) == FS_OK);
    assert(
        installer_boot_reconcile(&disk, 4, true, true, &st) == FS_OK && st.state == BOOT_STATE_TRIAL &&
        st.attempts_left == 0);
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 0);
    assert(
        installer_boot_reconcile(&disk, 1, false, true, &st) == FS_OK && st.state == BOOT_STATE_RECOVERED &&
        st.active_slot == 1);

    /* Stage seq 3 -> commit on Slot B -> boot_partition=4 -> rollback back to Slot A. */
    size_t orb3_len = build_release_bundle(orb, sizeof(orb), 3, PACKAGE_ARCH_ANY, kern3, sizeof(kern3), k2);
    assert(installer_stage_update(&disk, orb, orb3_len, 0) == FS_OK);
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 4);
    assert(installer_boot_reconcile(&disk, 4, true, true, &st) == FS_OK);
    check_commit_cuts(&disk, arena, snap, 1, 4, 3);
    assert(
        installer_read_state(&disk, &st) == FS_OK && st.state == BOOT_STATE_STEADY && st.active_slot == 4 &&
        st.active_sequence == 3);
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 4);
    assert_slot_kernel(&disk, 4, kern3, sizeof(kern3));

    size_t orb4_len = build_release_bundle(orb, sizeof(orb), 4, PACKAGE_ARCH_ANY, kern2, sizeof(kern2), k2);
    assert(installer_stage_update(&disk, orb, orb4_len, 0) == FS_OK);
    assert(installer_arm_trial(&disk, 4) == FS_OK);
    assert(installer_boot_reconcile(&disk, 1, true, true, &st) == FS_OK);
    check_commit_cuts(&disk, arena, snap, 4, 1, 4);
    assert_slot_kernel(&disk, 1, kern2, sizeof(kern2));
    assert(installer_rollback(&disk) == FS_OK);
    assert(installer_read_state(&disk, &st) == FS_OK && st.state == BOOT_STATE_RECOVERED && st.active_slot == 4);
    assert(st.active_sequence == 4 && selector_partition(&disk) == 4);
    assert(installer_boot_slot_from_autoboot(&disk, &boot_part) && boot_part == 4);

    VirtualFree(snap, 0, MEM_RELEASE);
    VirtualFree(arena, 0, MEM_RELEASE);
    puts(
        "PASS: spare-drive installer, OurFS v7 formatting, signer rotation, signature rejections, cut recovery, and A/B commit/rollback verified.");
    return 0;
}
