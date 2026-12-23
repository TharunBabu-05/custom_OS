#include "installer.h"
#include "app_args.h"
#include "console.h"
#include "crypto.h"
#include "dt_property.h"
#include "ecdsa.h"
#include "heap.h"
#include "ourfs_v7.h"
#include "package.h"
#include "package_format.h"
#include "sha256.h"
#include <string.h>

#if !defined(OUROS_HOST_TEST)
#include "vfs.h"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "qemu_peripherals.h"
#endif
#endif

enum {
    SLOT_STATE_SECTOR = 512,
    SLOT_STATE_BODY = 480,
    INSTALLER_MIN_FAT_SECTORS = 66688,
    INSTALLER_DIRECTORY_DEPTH = 6
};
enum { MIGRATION_NONE, MIGRATION_ADDITIVE, MIGRATION_AFTER_HEALTH };

static uint16_t u16_le(const unsigned char *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t u32_le(const unsigned char *p) { return (uint32_t)u16_le(p) | ((uint32_t)u16_le(p + 2) << 16); }
static void put16_le(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}
static void put32_le(unsigned char *p, uint32_t v)
{
    put16_le(p, (uint16_t)v);
    put16_le(p + 2, (uint16_t)(v >> 16));
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static int mem_diff(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) { return (int)x[i] - (int)y[i]; }
    }
    return 0;
}
static char *find_char(char *s, int c)
{
    while (*s && *s != (char)c) { ++s; }
    return *s == (char)c ? s : NULL;
}
static bool same_nocase(const char *a, const char *b)
{
    for (;;) {
        unsigned char x = (unsigned char)*a++, y = (unsigned char)*b++;
        if (x >= 'a' && x <= 'z') { x -= 32; }
        if (y >= 'a' && y <= 'z') { y -= 32; }
        if (x != y) { return false; }
        if (!x) { return true; }
    }
}

static void sha256_sum(const void *data, size_t bytes, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, data, bytes);
    sha256_final(&sum, out);
}

struct cut_context {
    const struct block_device *inner;
    unsigned remaining;
    bool tripped;
};

static enum block_result cut_read(void *ctx, uint64_t lba, unsigned char *sector)
{
    const struct cut_context *c = ctx;
    return c->tripped ? BLOCK_IO : block_read(c->inner, lba, sector);
}
static enum block_result cut_write(void *ctx, uint64_t lba, const unsigned char *sector)
{
    struct cut_context *c = ctx;
    if (c->tripped || !c->remaining) {
        c->tripped = true;
        return BLOCK_IO;
    }
    --c->remaining;
    return block_write(c->inner, lba, sector);
}
static enum block_result cut_flush(void *ctx)
{
    struct cut_context *c = ctx;
    return c->tripped ? BLOCK_IO : block_flush(c->inner);
}

static const struct block_device *maybe_wrap_cut(
    const struct block_device *target, unsigned cut_after, struct block_device *storage, struct cut_context *ctx)
{
    if (!cut_after) { return target; }
    *ctx = (struct cut_context){.inner = target, .remaining = cut_after, .tripped = false};
    *storage = (struct block_device){
        .name = target->name,
        .sectors = target->sectors,
        .capacity_known = target->capacity_known,
        .read = cut_read,
        .write = cut_write,
        .flush = cut_flush,
        .context = ctx};
    return storage;
}

static void autoboot_text(unsigned active_slot, char out[80], size_t *bytes_out)
{
    static const char a_first[] = "[all]\ntryboot_a_b=1\nboot_partition=1\n[tryboot]\nboot_partition=4\n";
    static const char b_first[] = "[all]\ntryboot_a_b=1\nboot_partition=4\n[tryboot]\nboot_partition=1\n";
    const char *src = (active_slot == 4) ? b_first : a_first;
    size_t n = str_len(src);
    memcpy(out, src, n);
    *bytes_out = n;
}

static enum fs_result state_from_sector(const unsigned char sector[SLOT_STATE_SECTOR], struct installer_slot_state *out)
{
    unsigned char hash[32];
    sha256_sum(sector, SLOT_STATE_BODY, hash);
    if (mem_diff(sector, INSTALLER_STATE_MAGIC, 8) || !crypto_equal(hash, sector + SLOT_STATE_BODY, 32)) {
        return FS_CORRUPT;
    }
    struct installer_slot_state st = {
        .version = u32_le(sector + 8),
        .state = u32_le(sector + 12),
        .generation = u32_le(sector + 16),
        .active_slot = u32_le(sector + 20),
        .staged_slot = u32_le(sector + 24),
        .pending_slot = u32_le(sector + 28),
        .attempts_left = u32_le(sector + 32),
        .active_sequence = u32_le(sector + 36),
        .staged_sequence = u32_le(sector + 40),
        .last_error = u32_le(sector + 44)};
    memcpy(st.active_digest, sector + 48, 32);
    memcpy(st.staged_digest, sector + 80, 32);
    st.migration = sector[112];
    if (sector[113] == 1) {
        memcpy(st.active_signer, sector + 114, 32);
        memcpy(st.staged_signer, sector + 146, 32);
    }
    if (st.version != 1 || st.state > BOOT_STATE_ARMED || !st.generation || !st.active_sequence ||
        (st.active_slot != 1 && st.active_slot != 4) ||
        (st.staged_slot && st.staged_slot != 1 && st.staged_slot != 4) ||
        (st.pending_slot && st.pending_slot != 1 && st.pending_slot != 4) || st.migration > MIGRATION_AFTER_HEALTH) {
        return FS_CORRUPT;
    }
    if ((st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_COMMITTING || st.state == BOOT_STATE_ARMED) &&
        (!st.pending_slot || st.pending_slot == st.active_slot || st.staged_slot != st.pending_slot ||
         st.staged_sequence < st.active_sequence || st.attempts_left > 1 ||
         (st.state == BOOT_STATE_COMMITTING && st.attempts_left) ||
         (st.state == BOOT_STATE_ARMED && !st.attempts_left))) {
        return FS_CORRUPT;
    }
    *out = st;
    return FS_OK;
}

static void state_to_sector(const struct installer_slot_state *st, unsigned char sector[SLOT_STATE_SECTOR])
{
    memset(sector, 0, SLOT_STATE_SECTOR);
    memcpy(sector, INSTALLER_STATE_MAGIC, 8);
    put32_le(sector + 8, st->version);
    put32_le(sector + 12, st->state);
    put32_le(sector + 16, st->generation);
    put32_le(sector + 20, st->active_slot);
    put32_le(sector + 24, st->staged_slot);
    put32_le(sector + 28, st->pending_slot);
    put32_le(sector + 32, st->attempts_left);
    put32_le(sector + 36, st->active_sequence);
    put32_le(sector + 40, st->staged_sequence);
    put32_le(sector + 44, st->last_error);
    memcpy(sector + 48, st->active_digest, 32);
    memcpy(sector + 80, st->staged_digest, 32);
    sector[112] = (unsigned char)st->migration;
    sector[113] = 1;
    memcpy(sector + 114, st->active_signer, 32);
    memcpy(sector + 146, st->staged_signer, 32);
    sha256_sum(sector, SLOT_STATE_BODY, sector + SLOT_STATE_BODY);
}

static enum fs_result best_slot_state(
    const struct fat32_volume *exch, const struct block_device *dev, struct installer_slot_state *out,
    unsigned *slot_idx_out)
{
    struct installer_slot_state best = {0};
    bool found = false;
    unsigned best_slot = 0;
    uint32_t reserved_lbas[2] = {exch->start + 2u, exch->start + 3u};
    for (unsigned i = 0; i < 2; ++i) {
        if (reserved_lbas[i] >= exch->fat_lba) { continue; }
        unsigned char sec[SLOT_STATE_SECTOR];
        struct installer_slot_state cand = {0};
        if (block_read(dev, reserved_lbas[i], sec) == BLOCK_OK && state_from_sector(sec, &cand) == FS_OK &&
            (!found || cand.generation > best.generation)) {
            best = cand;
            found = true;
            best_slot = i;
        }
    }
    struct fat32_volume ro = *exch;
    struct fat32_entry entry;
    if (fat32_lookup(&ro, INSTALLER_STATE_PATH, &entry) == FS_OK && !entry.directory &&
        entry.size == SLOT_STATE_SECTOR) {
        unsigned char sec[SLOT_STATE_SECTOR];
        size_t got = 0;
        struct installer_slot_state cand = {0};
        if (fat32_read(&ro, &entry, 0, sec, sizeof(sec), &got) == FS_OK && got == sizeof(sec) &&
            state_from_sector(sec, &cand) == FS_OK && (!found || cand.generation > best.generation)) {
            best = cand;
            found = true;
        }
    }
    if (!found) { return FS_NOT_FOUND; }
    *out = best;
    if (slot_idx_out) { *slot_idx_out = best_slot; }
    return FS_OK;
}

enum fs_result installer_read_state(const struct block_device *device, struct installer_slot_state *out)
{
    if (!device || !out) { return FS_BAD_ARGUMENT; }
    struct fat32_volume exch;
    enum fs_result r = fat32_mount_exchange(&exch, device);
    if (r != FS_OK) { return r; }
    return best_slot_state(&exch, device, out, NULL);
}

static enum fs_result publish_state_file(
    struct fat32_volume *exch, const struct block_device *device, const unsigned char sector[SLOT_STATE_SECTOR])
{
    struct fat32_entry entry;
    enum fs_result r = fat32_lookup(exch, INSTALLER_STATE_PATH, &entry);
    if (r == FS_OK && !entry.directory && entry.size == SLOT_STATE_SECTOR) {
        if (entry.cluster < 2 || entry.cluster - 2 >= exch->clusters) { return FS_CORRUPT; }
        unsigned char previous[SLOT_STATE_SECTOR];
        uint32_t lba = exch->data_lba + (entry.cluster - 2u) * exch->spc;
        if (block_read(device, lba, previous) != BLOCK_OK) { return FS_IO; }
        if (!mem_diff(previous, sector, sizeof(previous))) { return FS_OK; }
        return block_write(device, lba, sector) == BLOCK_OK && block_flush(device) == BLOCK_OK ? FS_OK : FS_IO;
    }
    if (r != FS_OK && r != FS_NOT_FOUND) { return r; }
    r = fat32_enable_writes(exch);
    return r == FS_OK
        ? fat32_replace(exch, INSTALLER_STATE_PATH, SLOT_STATE_SECTOR, 0, sector, SLOT_STATE_SECTOR, false)
        : r;
}

static enum fs_result write_state(const struct block_device *device, struct installer_slot_state *st)
{
    struct fat32_volume exch;
    enum fs_result r = fat32_mount_exchange(&exch, device);
    if (r != FS_OK) { return r; }
    struct installer_slot_state prev = {0};
    unsigned prev_slot = 0;
    bool has_prev = (best_slot_state(&exch, device, &prev, &prev_slot) == FS_OK);
    if (has_prev && st->generation <= prev.generation) { st->generation = prev.generation; }
    if (st->generation == UINT32_MAX) { return FS_NO_SPACE; }
    ++st->generation;
    st->version = 1;
    unsigned char sector[SLOT_STATE_SECTOR];
    state_to_sector(st, sector);
    unsigned next_slot = has_prev ? (prev_slot ^ 1u) : 0u;
    uint32_t mirror_lba = exch.start + 2u + next_slot;
    if (mirror_lba < exch.fat_lba) {
        if (block_write(device, mirror_lba, sector) != BLOCK_OK || block_flush(device) != BLOCK_OK) { return FS_IO; }
    }
    r = publish_state_file(&exch, device, sector);
    if (r != FS_OK) { return r; }
    struct installer_slot_state check = {0};
    r = installer_read_state(device, &check);
    if (r != FS_OK) { return r; }
    return check.generation == st->generation && check.state == st->state ? FS_OK : FS_IO;
}

static enum fs_result
hash_fat_file(struct fat32_volume *vol, const char *path, unsigned char out[32], uint32_t *size_out)
{
    struct fat32_entry entry;
    enum fs_result r = fat32_lookup(vol, path, &entry);
    if (r != FS_OK) { return r; }
    struct fat32_stream stream;
    r = fat32_stream_open(vol, &entry, &stream);
    if (r != FS_OK) { return r; }
    struct sha256 sum;
    sha256_init(&sum);
    unsigned char buffer[1024];
    while (stream.remaining) {
        size_t bytes = stream.remaining;
        if (bytes > sizeof(buffer)) { bytes = sizeof(buffer); }
        r = fat32_stream_read(&stream, buffer, bytes);
        if (r != FS_OK) { return r; }
        sha256_update(&sum, buffer, bytes);
    }
    sha256_final(&sum, out);
    if (size_out) { *size_out = entry.size; }
    return FS_OK;
}

static enum fs_result ensure_parent_dir(struct fat32_volume *vol, const char *rel_path, char full_path[RAMFS_PATH_MAX])
{
    const char *slash = find_char((char *)rel_path, '/');
    if (slash) {
        size_t dlen = (size_t)(slash - rel_path);
        if (!dlen || dlen > 12) { return FS_INVALID_PATH; }
        char dir[32];
        dir[0] = '/';
        memcpy(dir + 1, rel_path, dlen);
        dir[dlen + 1] = 0;
        enum fs_result r = fat32_mkdir(vol, dir);
        if (r != FS_OK && r != FS_EXISTS) { return r; }
    }
    size_t len = str_len(rel_path);
    if (len + 2 > RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
    full_path[0] = '/';
    memcpy(full_path + 1, rel_path, len + 1);
    return FS_OK;
}

static enum fs_result write_fat_verified(
    struct fat32_volume *vol, const char *rel_path, const void *data, size_t bytes,
    const unsigned char expected_digest[32])
{
    char full[RAMFS_PATH_MAX];
    enum fs_result r = ensure_parent_dir(vol, rel_path, full);
    if (r != FS_OK) { return r; }
    r = fat32_replace(vol, full, (uint32_t)bytes, 0, data, bytes, false);
    if (r != FS_OK) { return r; }
    unsigned char actual[32], want[32];
    if (expected_digest) {
        memcpy(want, expected_digest, 32);
    } else {
        sha256_sum(data, bytes, want);
    }
    uint32_t read_size = 0;
    r = hash_fat_file(vol, full, actual, &read_size);
    if (r != FS_OK) { return r; }
    return read_size == bytes && crypto_equal(actual, want, 32) ? FS_OK : FS_IO;
}

struct release_entry {
    char path[PACKAGE_RELEASE_PATH];
    uint32_t bytes;
    unsigned char digest[32];
    const unsigned char *payload;
};
struct parsed_release {
    uint32_t sequence;
    unsigned arch, count, migration;
    struct release_entry entries[PACKAGE_RELEASE_FILES];
    bool has_kernel, has_data_contract;
    uint32_t data_format, data_features;
    unsigned char kernel_digest[32], signer[32];
};

static enum fs_result parse_release_bundle(const unsigned char *raw, size_t bytes, struct parsed_release *out)
{
    if (!raw || !out) { return FS_BAD_ARGUMENT; }
    if (bytes < PACKAGE_RELEASE_HEADER + PACKAGE_SIGNATURE_BYTES || bytes > PACKAGE_RELEASE_MAX_BYTES) {
        return FS_FILE_TOO_LARGE;
    }
    if (mem_diff(raw, PACKAGE_RELEASE_MAGIC, 8) || raw[14] || raw[15]) { return FS_CORRUPT; }
    uint32_t seq = u32_le(raw + 8);
    unsigned arch = raw[12], count = raw[13];
    if (!seq || !count || count > PACKAGE_RELEASE_FILES || arch > PACKAGE_ARCH_MAX) { return FS_CORRUPT; }
    if (arch != PACKAGE_ARCH_ANY && arch != package_host_arch()) { return FS_UNSUPPORTED; }
    size_t signed_len = bytes - PACKAGE_SIGNATURE_BYTES;
    if (!package_signature_trusted(raw + 16, raw, signed_len, raw + signed_len)) { return FS_ACCESS; }
    memset(out, 0, sizeof(*out));
    sha256_sum(raw + 16, 64, out->signer);
    out->sequence = seq;
    out->arch = arch;
    out->count = count;
    size_t pos = PACKAGE_RELEASE_HEADER;
    for (unsigned i = 0; i < count; ++i) {
        if (pos + PACKAGE_RELEASE_ROW > signed_len) { return FS_CORRUPT; }
        struct release_entry *e = &out->entries[i];
        memcpy(e->path, raw + pos, PACKAGE_RELEASE_PATH);
        e->bytes = u32_le(raw + pos + PACKAGE_RELEASE_PATH);
        memcpy(e->digest, raw + pos + PACKAGE_RELEASE_PATH + 4, 32);
        pos += PACKAGE_RELEASE_ROW;
        e->payload = NULL;
        size_t plen = str_len(e->path);
        for (size_t z = plen + 1; z < PACKAGE_RELEASE_PATH; ++z) {
            if (e->path[z]) { return FS_CORRUPT; }
        }
        if (!package_release_path_valid(e->path, PACKAGE_RELEASE_PATH) || !e->bytes || e->bytes > signed_len - pos) {
            return FS_CORRUPT;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (same_nocase(e->path, out->entries[j].path)) { return FS_CORRUPT; }
        }
        e->payload = raw + pos;
        pos += e->bytes;
        unsigned char hash[32];
        sha256_sum(e->payload, e->bytes, hash);
        if (!crypto_equal(hash, e->digest, 32)) { return FS_CORRUPT; }
        if (same_nocase(e->path, "OUROS.IMG")) {
            if (arch == PACKAGE_ARCH_AARCH64 && (e->bytes < 64 || mem_diff(e->payload + 56, "ARM\x64", 4))) {
                return FS_CORRUPT;
            }
            out->has_kernel = true;
            memcpy(out->kernel_digest, e->digest, 32);
        }
        if (same_nocase(e->path, "MIGRATE.BIN")) {
            if (e->bytes != 9 || mem_diff(e->payload, "OUROSMG1", 8) ||
                (e->payload[8] != 'A' && e->payload[8] != 'C')) {
                return FS_UNSUPPORTED;
            }
            out->migration = e->payload[8] == 'A' ? MIGRATION_ADDITIVE : MIGRATION_AFTER_HEALTH;
        }
        if (same_nocase(e->path, "DATAFMT.BIN")) {
            if (e->bytes != 16 || mem_diff(e->payload, "OUROSDF1", 8)) { return FS_UNSUPPORTED; }
            out->has_data_contract = true;
            out->data_format = u32_le(e->payload + 8);
            out->data_features = u32_le(e->payload + 12);
        }
    }
    return pos == signed_len ? FS_OK : FS_CORRUPT;
}

struct copy_stream {
    struct fat32_stream reader;
    struct sha256 digest;
};

static enum fs_result copy_bytes(void *context, void *buffer, size_t bytes)
{
    struct copy_stream *copy = context;
    enum fs_result r = fat32_stream_read(&copy->reader, buffer, bytes);
    if (r == FS_OK) { sha256_update(&copy->digest, buffer, bytes); }
    return r;
}

static enum fs_result
copy_file(struct fat32_volume *src, const struct fat32_entry *entry, struct fat32_volume *dst, const char *path)
{
    struct copy_stream copy;
    enum fs_result r = fat32_stream_open(src, entry, &copy.reader);
    if (r != FS_OK) { return r; }
    sha256_init(&copy.digest);
    r = fat32_replace_from(dst, path, entry->size, copy_bytes, &copy);
    if (r != FS_OK) { return r; }
    unsigned char expected[32], actual[32];
    uint32_t size = 0;
    sha256_final(&copy.digest, expected);
    r = hash_fat_file(dst, path, actual, &size);
    if (r != FS_OK) { return r; }
    return size == entry->size && crypto_equal(expected, actual, 32) ? FS_OK : FS_IO;
}

struct copy_directory {
    struct fat32_volume *source, *target;
    const char *path;
    unsigned depth;
    enum fs_result result;
};

static enum fs_result copy_fat_dir(struct fat32_volume *, struct fat32_volume *, const char *, unsigned);

static bool copy_entry(const struct fat32_entry *entry, void *context)
{
    struct copy_directory *copy = context;
    if (!copy->depth && (same_nocase(entry->alias, "AUTOBOOT.TXT") || same_nocase(entry->alias, "SLOTSTAT.BIN"))) {
        return true;
    }
    char path[RAMFS_PATH_MAX];
    size_t prefix = str_len(copy->path);
    size_t name = str_len(entry->name);
    if (prefix + (copy->depth != 0) + name >= sizeof(path)) {
        copy->result = FS_PATH_TOO_LONG;
        return false;
    }
    memcpy(path, copy->path, prefix);
    if (copy->depth) { path[prefix++] = '/'; }
    memcpy(path + prefix, entry->name, name + 1);
    if (entry->directory) {
        copy->result = fat32_mkdir(copy->target, path);
        if (copy->result == FS_OK) { copy->result = copy_fat_dir(copy->source, copy->target, path, copy->depth + 1); }
    } else {
        copy->result = copy_file(copy->source, entry, copy->target, path);
    }
    return copy->result == FS_OK;
}

static enum fs_result copy_fat_dir(struct fat32_volume *src, struct fat32_volume *dst, const char *path, unsigned depth)
{
    if (depth > INSTALLER_DIRECTORY_DEPTH) { return FS_PATH_TOO_LONG; }
    struct copy_directory copy = {.source = src, .target = dst, .path = path, .depth = depth, .result = FS_OK};
    enum fs_result r = fat32_list(src, path, copy_entry, &copy);
    return r == FS_OK ? copy.result : r;
}

static enum fs_result write_release_files(struct fat32_volume *dst, const struct parsed_release *rel)
{
    enum fs_result r = FS_OK;
    for (unsigned i = 0; r == FS_OK && i < rel->count; ++i) {
        const struct release_entry *e = &rel->entries[i];
        if (same_nocase(e->path, "AUTOBOOT.TXT") || same_nocase(e->path, "SLOTSTAT.BIN")) { continue; }
        r = write_fat_verified(dst, e->path, e->payload, e->bytes, e->digest);
    }
    return r;
}

static enum fs_result sync_slot_core_files(struct fat32_volume *src, struct fat32_volume *dst)
{
    static const char *const files[] = {"/OUROS.IMG", "/CONFIG.TXT", "/CMDLINE.TXT"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        struct fat32_entry entry;
        enum fs_result r = fat32_lookup(src, files[i], &entry);
        if (r == FS_NOT_FOUND && i > 0) { continue; }
        if (r != FS_OK) { return r; }
        if (!entry.size) { return FS_CORRUPT; }
        r = copy_file(src, &entry, dst, files[i]);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

/* Staging writes the primary FAT before its mirror. On a known interrupted
 * staging retry, finish an interrupted mirror write on the inactive slot.
 * Other damage is left for explicit recovery. */
static enum fs_result resume_inactive_fat(struct fat32_volume *slot)
{
    if (slot->fats != 2) { return FS_UNSUPPORTED; }
    unsigned char primary[512], mirror[512], saved[512];
    uint32_t repair = 0;
    for (uint32_t sector = 0; sector < slot->fat_sectors; ++sector) {
        uint32_t lba = slot->fat_lba + sector;
        if (block_read(&slot->device, lba, primary) != BLOCK_OK ||
            block_read(&slot->device, lba + slot->fat_sectors, mirror) != BLOCK_OK) {
            return FS_IO;
        }
        if (!mem_diff(primary, mirror, sizeof(primary))) { continue; }
        if (repair) { return FS_CORRUPT; }
        repair = lba + slot->fat_sectors;
        memcpy(saved, primary, sizeof(saved));
    }
    if (!repair) { return FS_OK; }
    if (block_write(&slot->device, repair, saved) != BLOCK_OK || block_flush(&slot->device) != BLOCK_OK ||
        block_read(&slot->device, repair, mirror) != BLOCK_OK || mem_diff(saved, mirror, sizeof(saved))) {
        return FS_IO;
    }
    return FS_OK;
}

static enum fs_result update_autoboot(const struct block_device *device, unsigned active_slot)
{
    struct fat32_volume slot_a;
    enum fs_result r = fat32_mount_boot_slot(&slot_a, device, 0);
    if (r != FS_OK) { return r; }
    char text[80];
    size_t bytes = 0;
    autoboot_text(active_slot, text, &bytes);
    /* The installer preallocates the selector. Publish its entire fixed-size
     * contents in one sector without changing the FAT or directory entry. */
    struct fat32_entry entry;
    r = fat32_lookup(&slot_a, "/AUTOBOOT.TXT", &entry);
    if (r != FS_OK) { return r; }
    if (entry.directory || entry.size != bytes) { return FS_CORRUPT; }
    unsigned char existing[512], sector[512] = {0};
    size_t got = 0;
    r = fat32_read(&slot_a, &entry, 0, existing, bytes, &got);
    if (r != FS_OK || got != bytes) { return r == FS_OK ? FS_IO : r; }
    if (!mem_diff(existing, text, bytes)) { return block_flush(device) == BLOCK_OK ? FS_OK : FS_IO; }
    if (entry.cluster < 2 || entry.cluster - 2 >= slot_a.clusters) { return FS_CORRUPT; }
    uint32_t selector_lba = slot_a.data_lba + (entry.cluster - 2) * slot_a.spc;
    memcpy(sector, text, bytes);
    if (block_write(device, selector_lba, sector) != BLOCK_OK || block_flush(device) != BLOCK_OK ||
        block_read(device, selector_lba, existing) != BLOCK_OK || mem_diff(existing, sector, sizeof(sector))) {
        return FS_IO;
    }
    return FS_OK;
}

enum fs_result installer_install_spare(
    const struct block_device *target_raw, struct fat32_volume *source_boot, const unsigned char *bundle,
    size_t bundle_bytes, unsigned fault_after_writes)
{
    if (!target_raw || !target_raw->capacity_known || !target_raw->write || !target_raw->flush) {
        return FS_BAD_ARGUMENT;
    }
    if (!source_boot && !bundle) { return FS_BAD_ARGUMENT; }
    struct parsed_release *rel = NULL;
    if (bundle) {
        rel = kmalloc(sizeof(*rel));
        if (!rel) { return FS_NO_MEMORY; }
        enum fs_result pr = parse_release_bundle(bundle, bundle_bytes, rel);
        if (pr != FS_OK || rel->migration) {
            (void)kfree(rel);
            return pr != FS_OK ? pr : FS_UNSUPPORTED;
        }
    }
    enum fs_result r = FS_OK;
    if (target_raw->sectors < 225280) {
        r = FS_NO_SPACE;
        goto out;
    }
    uint32_t data_sectors = target_raw->sectors >= 262144 ? 32768u : 16384u;
    uint32_t fat_sectors = (uint32_t)((target_raw->sectors - 2048u - data_sectors) / 3u);
    if (fat_sectors < INSTALLER_MIN_FAT_SECTORS) {
        r = FS_NO_SPACE;
        goto out;
    }
    uint32_t p0_start = 2048u;
    uint32_t p1_start = p0_start + fat_sectors;
    uint32_t p2_start = p1_start + data_sectors;
    uint32_t p3_start = p2_start + fat_sectors;

    struct cut_context cut = {0};
    struct block_device cut_dev = {0};
    const struct block_device *target = maybe_wrap_cut(target_raw, fault_after_writes, &cut_dev, &cut);

    r = fat32_format(target, p0_start, fat_sectors, "OUROSA     ");
    if (r != FS_OK) { goto out; }
    r = ourfs_v7_format(target, p1_start, data_sectors, 64, OURFS_V7_CHECKED | OURFS_V7_OWNERS);
    if (r != FS_OK) { goto out; }
    r = fat32_format(target, p2_start, fat_sectors, "OUROSEXCHNG");
    if (r != FS_OK) { goto out; }
    r = fat32_format(target, p3_start, fat_sectors, "OUROSB     ");
    if (r != FS_OK) { goto out; }

    unsigned char mbr[512] = {0};
    put32_le(mbr + 440, 0x4f55524fu);
    const struct {
        uint8_t boot, type;
        uint32_t start, len;
    } rows[4] = {
        {0x80, 0x0c, p0_start, fat_sectors},
        {0x00, 0xda, p1_start, data_sectors},
        {0x00, 0x0c, p2_start, fat_sectors},
        {0x00, 0x0c, p3_start, fat_sectors}};
    for (unsigned i = 0; i < 4; ++i) {
        unsigned char *e = mbr + 446 + i * 16;
        e[0] = rows[i].boot;
        e[1] = 0xfe;
        e[2] = 0xff;
        e[3] = 0xff;
        e[4] = rows[i].type;
        e[5] = 0xfe;
        e[6] = 0xff;
        e[7] = 0xff;
        put32_le(e + 8, rows[i].start);
        put32_le(e + 12, rows[i].len);
    }
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    if (block_write(target, 0, mbr) != BLOCK_OK || block_flush(target) != BLOCK_OK) {
        r = FS_IO;
        goto out;
    }

    struct fat32_volume slot_a, slot_b;
    r = fat32_mount_boot_slot(&slot_a, target, 0);
    if (r == FS_OK) { r = fat32_enable_writes(&slot_a); }
    if (r == FS_OK) { r = fat32_mount_boot_slot(&slot_b, target, 4); }
    if (r == FS_OK) { r = fat32_enable_writes(&slot_b); }
    if (r != FS_OK) { goto out; }

    if (source_boot) {
        r = copy_fat_dir(source_boot, &slot_a, "/", 0);
        if (r == FS_OK) { r = copy_fat_dir(source_boot, &slot_b, "/", 0); }
        if (r != FS_OK) { goto out; }
    }
    if (rel) {
        r = write_release_files(&slot_a, rel);
        if (r == FS_OK) { r = write_release_files(&slot_b, rel); }
        if (r != FS_OK) { goto out; }
    }
    char autoboot[80];
    size_t ab_bytes = 0;
    autoboot_text(1, autoboot, &ab_bytes);
    r = write_fat_verified(&slot_a, "AUTOBOOT.TXT", autoboot, ab_bytes, NULL);
    if (r != FS_OK) { goto out; }

    unsigned char digest_a[32] = {0}, digest_b[32] = {0};
    r = hash_fat_file(&slot_a, "/OUROS.IMG", digest_a, NULL);
    if (r == FS_OK) { r = hash_fat_file(&slot_b, "/OUROS.IMG", digest_b, NULL); }
    if (r == FS_OK && !crypto_equal(digest_a, digest_b, 32)) { r = FS_IO; }
    if (r != FS_OK) { goto out; }

    struct installer_slot_state init_state = {
        .version = 1,
        .state = BOOT_STATE_STEADY,
        .generation = 0,
        .active_slot = 1,
        .active_sequence = rel ? rel->sequence : 1u};
    memcpy(init_state.active_digest, digest_a, 32);
    if (rel && rel->has_kernel) { memcpy(init_state.active_signer, rel->signer, 32); }
    r = write_state(target, &init_state);
out:
    if (rel) { (void)kfree(rel); }
    return r;
}

static enum fs_result open_plain_data(const struct block_device *disk, struct block_device *partition, uint64_t *start)
{
    unsigned char mbr[512], crypt[512];
    if (block_read(disk, 0, mbr) != BLOCK_OK || block_read(disk, 1, crypt) != BLOCK_OK) { return FS_IO; }
    uint64_t first = u32_le(mbr + 470), sectors = u32_le(mbr + 474), end = first + sectors;
    if (!disk->capacity_known || mbr[462 + 4] != 0xda || first < 2048 || !sectors || end > disk->sectors ||
        mbr[510] != 0x55 || mbr[511] != 0xaa || !mem_diff(crypt, "OURCRYP1", 8)) {
        return FS_UNSUPPORTED;
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 1) { continue; }
        const unsigned char *part = mbr + 446 + i * 16;
        uint64_t from = u32_le(part + 8), size = u32_le(part + 12);
        if (part[4] && (!size || from + size > disk->sectors || (from < end && first < from + size))) {
            return FS_CORRUPT;
        }
    }
    *partition = *disk;
    partition->sectors = end;
    partition->cached = false;
    *start = first;
    return FS_OK;
}

static enum fs_result check_data_contract(const struct block_device *disk, const struct parsed_release *release)
{
    struct block_device device;
    uint64_t first;
    enum fs_result r = open_plain_data(disk, &device, &first);
    if (r != FS_OK) { return r; }
    if (release->data_format != 7) { return FS_UNSUPPORTED; }
    struct ourfs_v7_volume volume;
    r = ourfs_v7_volume_open(&volume, &device, first);
    if (r != FS_OK) { return r; }
    if (volume.features & ~release->data_features) { return FS_UNSUPPORTED; }
    bool pending;
    r = ourfs_v7_check(&volume.journal, &pending);
    return r == FS_OK && pending ? FS_BUSY : r;
}

/* Keep the v1 config so the original slot can still read its own schema. */
static enum fs_result migrate_config(const struct block_device *disk, bool publish)
{
    struct block_device device;
    uint64_t first;
    enum fs_result r = open_plain_data(disk, &device, &first);
    if (r != FS_OK) { return r; }
    struct ourfs_v7_volume volume;
    r = ourfs_v7_volume_open(&volume, &device, first);
    if (r != FS_OK) { return r; }
    if (!(volume.features & OURFS_V7_CHECKED)) { return FS_UNSUPPORTED; }
    if (publish) {
        r = ourfs_v7_replay(&volume.journal);
        if (r != FS_OK) { return r; }
    } else {
        bool pending;
        r = ourfs_v7_check(&volume.journal, &pending);
        if (r != FS_OK || pending) { return r == FS_OK ? FS_BUSY : r; }
    }
    static const char prefix[] = "OUROS-CONFIG-2\n", destination[] = "/app-v2.conf";
    unsigned char expected[1024 + sizeof(prefix) - 1], existing[sizeof(expected) + 1];
    memcpy(expected, prefix, sizeof(prefix) - 1);
    size_t length, old;
    struct fs_metadata metadata;
    r = ourfs_v7_metadata(&volume, "/app.conf", &metadata);
    if (r != FS_OK) { return r; }
    /* v2 is a system config. Do not publish a private user's file as root-owned data. */
    if (metadata.uid || metadata.gid || (metadata.mode & 0777) != 0644) { return FS_ACCESS; }
    if (metadata.bytes > 1024) { return FS_FILE_TOO_LARGE; }
    r = ourfs_v7_read(&volume, "/app.conf", 0, expected + sizeof(prefix) - 1, 1024, &length);
    if (r != FS_OK) { return r; }
    length += sizeof(prefix) - 1;
    r = ourfs_v7_read(&volume, destination, 0, existing, sizeof(existing), &old);
    if (r == FS_OK) {
        r = ourfs_v7_metadata(&volume, destination, &metadata);
        if (r != FS_OK) { return r; }
        return !metadata.uid && !metadata.gid && (metadata.mode & 0777) == 0644 && old == length &&
                !mem_diff(existing, expected, length)
            ? FS_OK
            : FS_EXISTS;
    }
    if (r != FS_NOT_FOUND) { return r; }
    if (!publish) { return FS_OK; }
    volume.umask = 022;
    struct ourfs_v7_mutation *work = kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    r = ourfs_v7_replace(&volume, work, destination, length, 0, expected, length, false);
    (void)kfree(work);
    return r;
}

enum fs_result installer_stage_update(
    const struct block_device *target_raw, const unsigned char *bundle, size_t bundle_bytes,
    unsigned fault_after_writes)
{
    if (!target_raw || !target_raw->write || !target_raw->flush) { return FS_BAD_ARGUMENT; }
    struct parsed_release *rel = kmalloc(sizeof(*rel));
    if (!rel) { return FS_NO_MEMORY; }
    enum fs_result r = parse_release_bundle(bundle, bundle_bytes, rel);
    if (r != FS_OK) {
        (void)kfree(rel);
        return r;
    }

    struct installer_slot_state st = {0};
    r = installer_read_state(target_raw, &st);
    if (r != FS_OK) {
        (void)kfree(rel);
        return r;
    }
    if (st.state == BOOT_STATE_STAGING || st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_COMMITTING ||
        st.state == BOOT_STATE_ARMED) {
        (void)kfree(rel);
        return FS_BUSY;
    }
    if (rel->sequence <= st.active_sequence) {
        (void)kfree(rel);
        return FS_ACCESS;
    }
    if (rel->has_data_contract) {
        r = check_data_contract(target_raw, rel);
        if (r != FS_OK) {
            (void)kfree(rel);
            return r;
        }
    }
    if (rel->migration) {
        r = migrate_config(target_raw, false);
        if (r != FS_OK) {
            (void)kfree(rel);
            return r;
        }
    }

    unsigned inactive = (st.active_slot == 1) ? 4u : 1u;
    if (st.state == BOOT_STATE_RECOVERED && st.last_error == FS_IO) {
        struct fat32_volume slot;
        r = fat32_mount_boot_slot(&slot, target_raw, inactive == 4u ? 4u : 0u);
        if (r == FS_OK) { r = resume_inactive_fat(&slot); }
        if (r != FS_OK) {
            (void)kfree(rel);
            return r;
        }
    }
    struct cut_context cut = {0};
    struct block_device cut_dev = {0};
    const struct block_device *target = maybe_wrap_cut(target_raw, fault_after_writes, &cut_dev, &cut);

    st.state = BOOT_STATE_STAGING;
    st.staged_slot = inactive;
    st.pending_slot = 0;
    st.attempts_left = 0;
    st.staged_sequence = rel->sequence;
    st.migration = rel->migration;
    if (rel->has_kernel) {
        memcpy(st.staged_digest, rel->kernel_digest, 32);
        memcpy(st.staged_signer, rel->signer, 32);
    } else {
        memcpy(st.staged_digest, st.active_digest, 32);
        memcpy(st.staged_signer, st.active_signer, 32);
    }
    r = write_state(target, &st);
    if (r != FS_OK) {
        (void)kfree(rel);
        return r;
    }

    struct fat32_volume dst;
    r = fat32_mount_boot_slot(&dst, target, inactive == 4u ? 4u : 0u);
    if (r == FS_OK) { r = fat32_enable_writes(&dst); }
    if (r == FS_OK) { r = write_release_files(&dst, rel); }
    if (r == FS_OK) {
        unsigned char kdigest[32];
        r = hash_fat_file(&dst, "/OUROS.IMG", kdigest, NULL);
        if (r == FS_OK && rel->has_kernel && !crypto_equal(kdigest, rel->kernel_digest, 32)) { r = FS_IO; }
        if (r == FS_OK) { memcpy(st.staged_digest, kdigest, 32); }
    }
    if (r == FS_OK) {
        st.state = BOOT_STATE_TRIAL;
        st.pending_slot = inactive;
        st.attempts_left = 1;
        st.last_error = 0;
        r = write_state(target, &st);
    }
    (void)kfree(rel);
    return r;
}

static enum fs_result finish_commit(const struct block_device *target, struct installer_slot_state *st)
{
    struct fat32_volume volume;
    enum fs_result r = fat32_mount_boot_slot(&volume, target, st->pending_slot);
    if (r != FS_OK) { return r; }
    unsigned char hash[32];
    r = hash_fat_file(&volume, "/OUROS.IMG", hash, NULL);
    if (r != FS_OK) { return r; }
    if (!crypto_equal(hash, st->staged_digest, 32)) { return FS_CORRUPT; }
    if (st->migration) {
        r = migrate_config(target, true);
        if (r != FS_OK) { return r; }
    }
    r = update_autoboot(target, st->pending_slot);
    if (r != FS_OK) { return r; }
    st->state = st->staged_sequence == st->active_sequence ? BOOT_STATE_RECOVERED : BOOT_STATE_STEADY;
    st->active_slot = st->pending_slot;
    st->active_sequence = st->staged_sequence;
    memcpy(st->active_digest, hash, 32);
    memcpy(st->active_signer, st->staged_signer, 32);
    memset(st->staged_signer, 0, 32);
    st->staged_slot = 0;
    st->pending_slot = 0;
    st->attempts_left = 0;
    st->last_error = 0;
    st->migration = MIGRATION_NONE;
    return write_state(target, st);
}

enum fs_result installer_recover(const struct block_device *target, bool resync_inactive)
{
    if (!target || !target->write || !target->flush) { return FS_BAD_ARGUMENT; }
    struct installer_slot_state st = {0};
    enum fs_result r = installer_read_state(target, &st);
    if (r != FS_OK) { return r; }
    if (st.state == BOOT_STATE_COMMITTING) { return finish_commit(target, &st); }
    struct fat32_volume active_vol, inactive_vol;
    unsigned active_part = (st.active_slot == 4u) ? 4u : 0u;
    unsigned inactive_part = (active_part == 4u) ? 0u : 4u;
    r = fat32_mount_boot_slot(&active_vol, target, active_part);
    if (r != FS_OK) { return r; }
    unsigned char kdigest[32];
    r = hash_fat_file(&active_vol, "/OUROS.IMG", kdigest, NULL);
    if (r != FS_OK) { return r; }
    if (!crypto_equal(kdigest, st.active_digest, 32)) { return FS_CORRUPT; }

    r = update_autoboot(target, st.active_slot);
    if (r != FS_OK) { return r; }
    if (resync_inactive) {
        r = fat32_mount_boot_slot(&inactive_vol, target, inactive_part);
        if (r == FS_OK) { r = fat32_enable_writes(&inactive_vol); }
        if (r == FS_OK) { r = sync_slot_core_files(&active_vol, &inactive_vol); }
        if (r != FS_OK) {
            /* Slot A carries the firmware selector even when B is active. */
            if (!inactive_part) { return r; }
            unsigned char mbr[512];
            if (block_read(target, 0, mbr) != BLOCK_OK) { return FS_IO; }
            unsigned mbr_idx = (inactive_part == 4u) ? 3u : 0u;
            uint32_t pstart = u32_le(mbr + 446u + mbr_idx * 16u + 8u);
            uint32_t ptotal = u32_le(mbr + 446u + mbr_idx * 16u + 12u);
            r = fat32_format(target, pstart, ptotal, inactive_part == 4u ? "OUROSB     " : "OUROSA     ");
            if (r == FS_OK) { r = fat32_mount_boot_slot(&inactive_vol, target, inactive_part); }
            if (r == FS_OK) { r = fat32_enable_writes(&inactive_vol); }
            if (r == FS_OK) { r = sync_slot_core_files(&active_vol, &inactive_vol); }
            if (r != FS_OK) { return r; }
        }
    }
    uint32_t prior = st.state;
    if (prior == BOOT_STATE_RECOVERED && !resync_inactive) { return FS_OK; }
    st.state = BOOT_STATE_RECOVERED;
    st.staged_slot = 0;
    memset(st.staged_signer, 0, 32);
    st.pending_slot = 0;
    st.attempts_left = 0;
    st.migration = MIGRATION_NONE;
    st.last_error = (prior == BOOT_STATE_STAGING)
        ? (uint32_t)FS_IO
        : (prior == BOOT_STATE_TRIAL || prior == BOOT_STATE_ARMED ? (uint32_t)FS_BUSY : 0u);
    return write_state(target, &st);
}

enum fs_result installer_boot_reconcile(
    const struct block_device *device, unsigned booted_partition, bool trial, bool write_changes,
    struct installer_slot_state *state_out)
{
    struct installer_slot_state st = {0};
    enum fs_result r = installer_read_state(device, &st);
    if (r != FS_OK) { return r; }
    if (write_changes) {
        if (st.state == BOOT_STATE_COMMITTING) {
            r = finish_commit(device, &st);
        } else if (st.state == BOOT_STATE_STAGING) {
            r = installer_recover(device, false);
            if (r == FS_OK) { r = installer_read_state(device, &st); }
        } else if (st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_ARMED) {
            if (trial && booted_partition == st.pending_slot && st.attempts_left) {
                if (st.migration == MIGRATION_ADDITIVE) {
                    r = migrate_config(device, true);
                    if (r != FS_OK) { return r; }
                }
                st.state = BOOT_STATE_TRIAL;
                --st.attempts_left;
                r = write_state(device, &st);
            } else if (!st.attempts_left || st.state == BOOT_STATE_ARMED) {
                r = installer_recover(device, false);
                if (r == FS_OK) { r = installer_read_state(device, &st); }
            }
        } else {
            struct fat32_volume exch;
            r = fat32_mount_exchange(&exch, device);
            if (r == FS_OK) {
                unsigned char sector[SLOT_STATE_SECTOR];
                state_to_sector(&st, sector);
                r = publish_state_file(&exch, device, sector);
            }
        }
    }
    if (r == FS_OK && state_out) { *state_out = st; }
    return r;
}

enum fs_result
installer_commit(const struct block_device *target_raw, unsigned observed_trial_partition, unsigned fault_after_writes)
{
    if (!target_raw || !target_raw->write || !target_raw->flush) { return FS_BAD_ARGUMENT; }
    struct installer_slot_state st = {0};
    enum fs_result r = installer_read_state(target_raw, &st);
    if (r != FS_OK) { return r; }
    if (st.state != BOOT_STATE_TRIAL || !st.pending_slot) { return FS_BAD_ARGUMENT; }
    if (observed_trial_partition != st.pending_slot || st.attempts_left) { return FS_ACCESS; }
    struct fat32_volume pending_vol;
    r = fat32_mount_boot_slot(&pending_vol, target_raw, st.pending_slot);
    if (r != FS_OK) { return r; }
    unsigned char kdigest[32];
    r = hash_fat_file(&pending_vol, "/OUROS.IMG", kdigest, NULL);
    if (r != FS_OK) { return r; }
    if (!crypto_equal(kdigest, st.staged_digest, 32)) { return FS_CORRUPT; }
    struct cut_context cut = {0};
    struct block_device cut_dev = {0};
    const struct block_device *target = maybe_wrap_cut(target_raw, fault_after_writes, &cut_dev, &cut);
    st.state = BOOT_STATE_COMMITTING;
    r = write_state(target, &st);
    return r == FS_OK ? finish_commit(target, &st) : r;
}

bool installer_trial_ready(const struct block_device *device, unsigned active_partition)
{
    struct installer_slot_state st;
    return installer_read_state(device, &st) == FS_OK &&
        (st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_ARMED) && st.active_slot == active_partition &&
        st.attempts_left != 0;
}

enum fs_result installer_arm_trial(const struct block_device *device, unsigned active_partition)
{
    struct installer_slot_state st;
    enum fs_result r = installer_read_state(device, &st);
    if (r != FS_OK) { return r; }
    if (st.active_slot != active_partition || !st.attempts_left) { return FS_ACCESS; }
    if (st.state == BOOT_STATE_ARMED) { return FS_OK; }
    if (st.state != BOOT_STATE_TRIAL) { return FS_BAD_ARGUMENT; }
    st.state = BOOT_STATE_ARMED;
    return write_state(device, &st);
}

enum fs_result installer_rollback(const struct block_device *target)
{
    if (!target || !target->write || !target->flush) { return FS_BAD_ARGUMENT; }
    struct installer_slot_state st = {0};
    enum fs_result r = installer_read_state(target, &st);
    if (r != FS_OK) { return r; }
    if (st.state == BOOT_STATE_COMMITTING) { return FS_BUSY; }
    if (st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_STAGING || st.state == BOOT_STATE_ARMED) {
        return installer_recover(target, false);
    }
    unsigned other = (st.active_slot == 1u) ? 4u : 1u;
    struct fat32_volume other_vol;
    r = fat32_mount_boot_slot(&other_vol, target, other == 4u ? 4u : 0u);
    if (r != FS_OK) { return r; }
    unsigned char kdigest[32];
    r = hash_fat_file(&other_vol, "/OUROS.IMG", kdigest, NULL);
    if (r != FS_OK) { return r; }
    st.state = BOOT_STATE_COMMITTING;
    st.pending_slot = st.staged_slot = other;
    st.staged_sequence = st.active_sequence;
    st.migration = MIGRATION_NONE;
    memset(st.staged_signer, 0, 32);
    if (crypto_equal(kdigest, st.active_digest, 32)) { memcpy(st.staged_signer, st.active_signer, 32); }
    memcpy(st.staged_digest, kdigest, 32);
    r = write_state(target, &st);
    return r == FS_OK ? finish_commit(target, &st) : r;
}

bool installer_boot_slot_from_autoboot(const struct block_device *device, unsigned *partition_out)
{
    if (!device || !partition_out) { return false; }
    struct installer_slot_state st = {0};
    if (installer_read_state(device, &st) == FS_OK && st.state != BOOT_STATE_COMMITTING) {
        unsigned want = ((st.state == BOOT_STATE_TRIAL || st.state == BOOT_STATE_ARMED) && st.attempts_left > 0)
            ? st.pending_slot
            : st.active_slot;
        if (want == 4u) {
            struct fat32_volume slot_b;
            if (fat32_mount_boot_slot(&slot_b, device, 4) == FS_OK) {
                *partition_out = 4;
                return true;
            }
        }
        *partition_out = 0;
        return true;
    }
    struct fat32_volume slot_a;
    if (fat32_mount_boot_slot(&slot_a, device, 0) != FS_OK) { return false; }
    struct fat32_entry e;
    if (fat32_lookup(&slot_a, "/AUTOBOOT.TXT", &e) != FS_OK || e.directory || !e.size || e.size > 256) { return false; }
    char buf[257] = {0};
    size_t got = 0;
    if (fat32_read(&slot_a, &e, 0, buf, e.size, &got) != FS_OK || got != e.size) { return false; }
    bool in_all = false;
    for (char *p = buf; *p;) {
        char *eol = find_char(p, '\n');
        if (eol) { *eol++ = 0; }
        size_t len = str_len(p);
        if (len && p[len - 1] == '\r') { p[--len] = 0; }
        if (same(p, "[all]")) {
            in_all = true;
        } else if (p[0] == '[') {
            in_all = false;
        } else if (in_all && same(p, "boot_partition=4")) {
            struct fat32_volume slot_b;
            if (fat32_mount_boot_slot(&slot_b, device, 4) == FS_OK) {
                *partition_out = 4;
                return true;
            }
            return false;
        } else if (in_all && same(p, "boot_partition=1")) {
            *partition_out = 0;
            return true;
        }
        p = eol ? eol : p + len;
    }
    return false;
}

#ifndef OUROS_HOST_TEST
static const char *state_name(uint32_t state)
{
    static const char *const names[] = {"steady", "staging", "trial", "recovered", "committing", "armed"};
    return state <= BOOT_STATE_ARMED ? names[state] : "unknown";
}
static void print_hex(const unsigned char hash[32])
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        console_putc(digits[hash[i] >> 4]);
        console_putc(digits[hash[i] & 15]);
    }
}

enum fs_result installer_boot_provenance(const struct block_device *device, unsigned partition, bool verify)
{
    struct fat32_volume volume;
    enum fs_result result = fat32_mount_boot_slot(&volume, device, partition == 4 ? 4 : 0);
    if (result != FS_OK) { return result; }
    struct installer_slot_state state;
    enum fs_result status = installer_read_state(device, &state);
    const unsigned char *expected = NULL, *signer = NULL;
    if (status == FS_OK && partition == state.active_slot) {
        expected = state.active_digest;
        signer = state.active_signer;
        console_write("OS active sequence=");
        console_u64(state.active_sequence);
        console_write("\n");
    } else if (status == FS_OK && partition == state.staged_slot) {
        expected = state.staged_digest;
        signer = state.staged_signer;
        console_write("OS staged sequence=");
        console_u64(state.staged_sequence);
        console_write("\n");
    }
    unsigned known = 0;
    if (signer) {
        for (unsigned i = 0; i < 32; ++i) { known |= signer[i]; }
    }
    console_write("OS kernel signer=");
    if (known) {
        print_hex(signer);
    } else {
        console_write("unknown");
    }
    console_write("\n");
    if (expected) {
        console_write("OS expected kernel sha256=");
        print_hex(expected);
        console_write("\n");
    }
    const char *const files[] = {"/OUROS.IMG", "/CONFIG.TXT", "/CMDLINE.TXT"};
    enum fs_result checked = expected ? FS_OK : status == FS_OK ? FS_NOT_FOUND : status;
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        unsigned char hash[32];
        result = hash_fat_file(&volume, files[i], hash, NULL);
        console_write(files[i]);
        console_write(" sha256=");
        if (result == FS_OK) {
            print_hex(hash);
        } else {
            console_write("unavailable");
        }
        if (verify && i == 0 && expected) {
            checked = result;
            if (checked == FS_OK && !crypto_equal(hash, expected, 32)) { checked = FS_CORRUPT; }
            console_write(checked == FS_OK ? " verified" : checked == FS_CORRUPT ? " MISMATCH" : " unreadable");
        }
        console_write("\n");
    }
    return verify ? checked : FS_OK;
}
static enum fs_result load_bundle_file(const char *path, unsigned char **buf_out, size_t *bytes_out)
{
    if (!path || !buf_out || !bytes_out) { return FS_BAD_ARGUMENT; }
    uint32_t size = 0;
    enum fs_result r = vfs_file_size(path, &size);
    if (r != FS_OK) { return r; }
    if (size < PACKAGE_RELEASE_HEADER + PACKAGE_SIGNATURE_BYTES || size > PACKAGE_RELEASE_MAX_BYTES) {
        return FS_FILE_TOO_LARGE;
    }
    unsigned char *buf = kmalloc(size);
    if (!buf) { return FS_NO_MEMORY; }
    size_t got = 0;
    r = vfs_read(path, 0, buf, size, &got);
    if (r == FS_OK && got != size) { r = FS_IO; }
    if (r != FS_OK) {
        (void)kfree(buf);
        return r;
    }
    *buf_out = buf;
    *bytes_out = size;
    return FS_OK;
}
static bool select_device(const char *target, struct block_device *out, bool *used_nvme)
{
    *used_nvme = false;
    if (!target || same(target, "boot")) { return storage_boot_device(out); }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (same(target, "nvme0")) {
        extern uintptr_t firmware_dtb __attribute__((weak));
        (void)firmware_dtb;
        /* Resolved via explicit dtb in caller when available. */
        return false;
    }
#endif
    return false;
}
static bool attach_target(const char *target, uintptr_t dtb, struct block_device *out, bool *used_nvme)
{
    *used_nvme = false;
    if (!target || same(target, "boot")) { return storage_boot_device(out); }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (same(target, "nvme0")) {
        if (qemu_nvme_attach(dtb, 0, out)) {
            *used_nvme = true;
            return true;
        }
    }
#endif
    (void)dtb;
    return false;
}
static void release_target(bool used_nvme)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (used_nvme) { (void)qemu_nvme_detach(0); }
#else
    (void)used_nvme;
#endif
}

static uintptr_t cached_dtb;
enum fs_result installer_syscall_run(
    unsigned op, const char *target_name, const char *bundle_path, unsigned flags, unsigned cut_step,
    struct installer_slot_state *state_out)
{
    struct block_device dev = {0};
    bool nvme = false;
    if (!attach_target(target_name, cached_dtb, &dev, &nvme)) { return FS_NOT_READY; }
    enum fs_result r = FS_BAD_ARGUMENT;
    if (op == 8) {
        r = installer_read_state(&dev, state_out);
    } else if (op == 9) {
        if (!nvme) { return FS_ACCESS; }
        struct block_device boot_dev = {0};
        struct fat32_volume src_boot = {0}, *src_ptr = NULL;
        if (storage_boot_device(&boot_dev) &&
            fat32_mount_boot_slot(&src_boot, &boot_dev, storage_boot_partition()) == FS_OK) {
            src_ptr = &src_boot;
        }
        unsigned char *buf = NULL;
        size_t bytes = 0;
        r = FS_OK;
        if (bundle_path && bundle_path[0]) { r = load_bundle_file(bundle_path, &buf, &bytes); }
        if (r == FS_OK) { r = installer_install_spare(&dev, src_ptr, buf, bytes, cut_step); }
        if (buf) { (void)kfree(buf); }
    } else if (op == 10) {
        unsigned char *buf = NULL;
        size_t bytes = 0;
        r = load_bundle_file(bundle_path, &buf, &bytes);
        if (r == FS_OK) { r = installer_stage_update(&dev, buf, bytes, cut_step); }
        if (buf) { (void)kfree(buf); }
    } else if (op == 11) {
        r = nvme || flags || cut_step ? FS_ACCESS : installer_commit(&dev, storage_trial_partition(), 0);
    } else if (op == 12) {
        r = installer_rollback(&dev);
    } else if (op == 13) {
        r = installer_recover(&dev, (flags & 1) != 0);
    }
    if (r == FS_OK && state_out && op != 8) { (void)installer_read_state(&dev, state_out); }
    release_target(nvme);
    return r;
}

void installer_print_slot_state(const struct installer_slot_state *st)
{
    console_write("OS slots: state=");
    console_write(state_name(st->state));
    console_write(" active=");
    console_putc(st->active_slot == 4 ? 'B' : 'A');
    console_write(" active_seq=");
    console_u64(st->active_sequence);
    console_write(" gen=");
    console_u64(st->generation);
    if (st->pending_slot) {
        console_write(" pending=");
        console_putc(st->pending_slot == 4 ? 'B' : 'A');
        console_write(" attempts=");
        console_u64(st->attempts_left);
        console_write(" staged_seq=");
        console_u64(st->staged_sequence);
    }
    if (st->state == BOOT_STATE_RECOVERED && st->last_error == FS_BUSY) {
        console_write(" recovery=uncommitted-trial");
    } else if (st->state == BOOT_STATE_RECOVERED && st->last_error == FS_IO) {
        console_write(" recovery=interrupted-staging");
    } else if (st->last_error) {
        console_write(" last_error=");
        console_write(ramfs_error((enum fs_result)st->last_error));
    }
    console_write("\nActive digest=");
    print_hex(st->active_digest);
    console_write("\n");
}

bool installer_command(const char *line, uintptr_t dtb)
{
    cached_dtb = dtb;
    (void)select_device;
    struct app_args args = {0};
    if (!app_args_parse(line, &args) || !args.count) { return false; }
    const char *verb = args.bytes;
    bool is_status = same(verb, "osstatus"), is_install = same(verb, "osinstall"), is_upgrade = same(verb, "osupgrade");
    bool is_commit = same(verb, "oscommit"), is_rollback = same(verb, "osrollback"),
         is_recover = same(verb, "osrecover");
    bool is_reconcile = same(verb, "osreconcile");
    if (!is_status && !is_install && !is_upgrade && !is_commit && !is_rollback && !is_recover && !is_reconcile) {
        return false;
    }

    const char *target = "boot";
    unsigned idx = 1;
    if (args.count > 1 && (same(args.bytes + args.offset[1], "boot") || same(args.bytes + args.offset[1], "nvme0"))) {
        target = args.bytes + args.offset[1];
        idx = 2;
    }
    struct block_device dev = {0};
    bool nvme = false;
    if (!attach_target(target, dtb, &dev, &nvme)) {
        console_write("OS installer target unavailable.\n");
        return true;
    }
    enum fs_result r = FS_BAD_ARGUMENT;
    if (is_status) {
        if (args.count != idx) { goto usage; }
        struct installer_slot_state st = {0};
        r = installer_read_state(&dev, &st);
        if (r == FS_OK) { installer_print_slot_state(&st); }
    } else if (is_reconcile) {
        if (args.count != idx) { goto usage; }
        struct installer_slot_state st = {0};
        /* Never charge another attempt during the same boot. */
        r = nvme ? FS_ACCESS : installer_read_state(&dev, &st);
        if (r == FS_OK) { installer_print_slot_state(&st); }
    } else if (is_install) {
        const char *bundle_arg = NULL;
        unsigned cut = 0;
        if (idx < args.count) { bundle_arg = args.bytes + args.offset[idx]; }
        if (idx + 2 == args.count && same(args.bytes + args.offset[idx], "cut") &&
            app_args_uint(args.bytes + args.offset[idx + 1], UINT32_MAX, &cut)) {
            bundle_arg = NULL;
        } else if (idx + 3 == args.count && same(args.bytes + args.offset[idx + 1], "cut") &&
                   app_args_uint(args.bytes + args.offset[idx + 2], UINT32_MAX, &cut)) {
        } else if (idx != args.count && idx + 1 != args.count) {
            goto usage;
        }
        if (same(target, "boot")) {
            console_write("osinstall refuses overwriting the active boot disk; target nvme0.\n");
            r = FS_BUSY;
            goto done;
        }
        struct block_device boot_dev = {0};
        struct fat32_volume src_boot = {0}, *src_ptr = NULL;
        if (storage_boot_device(&boot_dev) &&
            fat32_mount_boot_slot(&src_boot, &boot_dev, storage_boot_partition()) == FS_OK) {
            src_ptr = &src_boot;
        }
        unsigned char *buf = NULL;
        size_t bytes = 0;
        r = FS_OK;
        if (bundle_arg) { r = load_bundle_file(bundle_arg, &buf, &bytes); }
        if (r == FS_OK) { r = installer_install_spare(&dev, src_ptr, buf, bytes, cut); }
        if (buf) { (void)kfree(buf); }
        if (r == FS_OK) {
            struct installer_slot_state st = {0};
            if (installer_read_state(&dev, &st) == FS_OK) {
                console_write("Spare drive installed: ");
                installer_print_slot_state(&st);
            }
        }
    } else if (is_upgrade) {
        if (args.count < idx + 1 || args.count > idx + 3) { goto usage; }
        unsigned cut = 0;
        if (args.count > idx + 1) {
            if (args.count != idx + 3 || !same(args.bytes + args.offset[idx + 1], "cut") ||
                !app_args_uint(args.bytes + args.offset[idx + 2], UINT32_MAX, &cut) || !cut) {
                goto usage;
            }
        }
        unsigned char *buf = NULL;
        size_t bytes = 0;
        r = load_bundle_file(args.bytes + args.offset[idx], &buf, &bytes);
        if (r == FS_OK) { r = installer_stage_update(&dev, buf, bytes, cut); }
        if (buf) { (void)kfree(buf); }
        if (r == FS_OK) {
            struct installer_slot_state st = {0};
            if (installer_read_state(&dev, &st) == FS_OK) { installer_print_slot_state(&st); }
        }
    } else if (is_commit) {
        unsigned cut = 0;
        if (args.count != idx) {
            if (args.count != idx + 2 || !same(args.bytes + args.offset[idx], "cut") ||
                !app_args_uint(args.bytes + args.offset[idx + 1], UINT32_MAX, &cut) || !cut) {
                goto usage;
            }
        }
        r = nvme ? FS_ACCESS : installer_commit(&dev, storage_trial_partition(), cut);
        if (r == FS_OK) {
            struct installer_slot_state st = {0};
            if (installer_read_state(&dev, &st) == FS_OK) {
                console_write("OS boot slot committed: ");
                installer_print_slot_state(&st);
            }
        }
    } else if (is_rollback) {
        if (args.count != idx) { goto usage; }
        r = installer_rollback(&dev);
        if (r == FS_OK) {
            struct installer_slot_state st = {0};
            if (installer_read_state(&dev, &st) == FS_OK) {
                console_write("OS boot slot rolled back: ");
                installer_print_slot_state(&st);
            }
        }
    } else if (is_recover) {
        bool resync = false;
        if (args.count == idx + 1 && same(args.bytes + args.offset[idx], "sync")) {
            resync = true;
        } else if (args.count != idx) {
            goto usage;
        }
        r = installer_recover(&dev, resync);
        if (r == FS_OK) {
            struct installer_slot_state st = {0};
            if (installer_read_state(&dev, &st) == FS_OK) {
                console_write("OS boot recovered: ");
                installer_print_slot_state(&st);
            }
        }
    }
done:
    if (r != FS_OK) {
        console_write("OS installer failed: ");
        console_write(ramfs_error(r));
        console_write("\n");
    }
    release_target(nvme);
    return true;
usage:
    release_target(nvme);
    console_write(
        "Usage: osstatus [boot|nvme0] | osinstall nvme0 [RELEASE.ORB] | osupgrade [boot|nvme0] RELEASE.ORB [cut N]\n"
        "       oscommit [boot] [cut N] | osrollback [boot|nvme0] | osrecover [boot|nvme0] [sync]\n");
    return true;
}
#endif
