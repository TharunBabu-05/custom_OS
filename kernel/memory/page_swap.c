#include "page_swap.h"
#include "aes_gcm.h"
#include "compress.h"
#include "console.h"
#include "crypto.h"
#include "kfile.h"
#include "memory.h"
#include "process.h"
#include "rng200.h"
#include "vfs.h"
#include <string.h>

/* Anonymous page swap (kernel plan task 535). Two tiers share one slot
 * space: slots 1..RAM_SLOT_LIMIT hold LZ4-compressed pages in RAM (pages for
 * them are taken on the first store and given back when the tier empties),
 * the rest are
 * 4 KiB slots in up to SWAP_AREAS files under /data, each at most the
 * volume's write limit. Every disk page is sealed with AES-128-GCM under a
 * per-boot key, a fresh 64-bit nonce and the slot number as associated
 * data; the tag and nonce stay in RAM, so a read checks the whole page and
 * nothing written survives a reboot in readable form. RAM-tier pages are
 * sealed too once swapon has seeded a key. Slot records live in PMM pages.
 * Boot-CPU VM broker only. */
enum { RAM_SLOT_BYTES = 1000, SWAP_AREAS = 8, AREA_SLOTS_MAX = 128 * 1024 * 1024 / PAGE_SIZE };
struct ram_slot {
    uint64_t nonce;
    uint32_t length;
    unsigned char tag[16];
    unsigned char bytes[RAM_SLOT_BYTES];
};
struct disk_slot {
    uint64_t nonce; /* zero: free */
    unsigned char tag[16];
};
enum {
    RAM_PER_PAGE = PAGE_SIZE / sizeof(struct ram_slot),
    DISK_PER_PAGE = PAGE_SIZE / sizeof(struct disk_slot),
    AREA_META_PAGES = (AREA_SLOTS_MAX + DISK_PER_PAGE - 1) / DISK_PER_PAGE,
    RAM_META_PAGES_MAX = 256,
    RAM_SLOT_LIMIT = RAM_META_PAGES_MAX * RAM_PER_PAGE,
    DEFAULT_SLOTS = 8
};
static const uint64_t owner = UINT64_MAX - 8;
static struct ram_slot *ram_pages[RAM_META_PAGES_MAX];
static unsigned ram_slots, ram_used, ram_hint;
static struct swap_area {
    uint64_t handle;
    unsigned slots, used, hint;
    char path[RAMFS_PATH_MAX];
    struct disk_slot *meta[AREA_META_PAGES];
} areas[SWAP_AREAS];
static unsigned area_count;
static unsigned char key[16], ram_key[16], buffer[PAGE_SIZE];
static bool keyed;
static uint64_t nonce, ram_out, disk_out, ram_in, disk_in, errors, last_error, runs;

static const char *after(const char *text, const char *prefix)
{
    while (*prefix) {
        if (*text++ != *prefix++) { return NULL; }
    }
    return text;
}

static bool equal(const char *text, const char *match)
{
    const char *end = after(text, match);
    return end && !*end;
}

/* The RAM tier is sized from RAM the first time it is used: one slot per
 * 256 managed pages and at least 64, in whole pages (at most
 * RAM_META_PAGES_MAX). */
static bool ram_ready(void)
{
    if (ram_slots) { return true; }
    if (!pages_stats().ready) { return false; }
    /* At least the prototype's 64 slots, more on larger machines. */
    unsigned slots = (unsigned)(pages_stats().managed_pages / 256);
    if (slots < 64) { slots = 64; }
    unsigned pages = (slots + RAM_PER_PAGE - 1) / RAM_PER_PAGE;
    if (pages > RAM_META_PAGES_MAX) { pages = RAM_META_PAGES_MAX; }
    for (unsigned i = 0; i < pages; ++i) {
        uint64_t physical;
        if (!page_alloc(&physical)) { break; }
        ram_pages[i] = (struct ram_slot *)(uintptr_t)physical;
        memset(ram_pages[i], 0, PAGE_SIZE);
        ram_slots += RAM_PER_PAGE;
    }
    /* Exactly the computed count (whole pages may hold a few more). */
    if (ram_slots > slots) { ram_slots = slots; }
    return ram_slots != 0;
}

static struct ram_slot *ram_at(unsigned i) { return &ram_pages[i / RAM_PER_PAGE][i % RAM_PER_PAGE]; }
static struct disk_slot *disk_at(struct swap_area *area, unsigned i)
{ return &area->meta[i / DISK_PER_PAGE][i % DISK_PER_PAGE]; }

static void nonce_bytes(uint64_t value, unsigned char out[12])
{
    memset(out, 0, 12);
    for (unsigned i = 0; i < 8; ++i) { out[i] = (unsigned char)(value >> (8 * i)); }
}

static bool
seal(const unsigned char secret[16], uint64_t number, uint64_t slot, void *data, size_t bytes, unsigned char tag[16])
{
    unsigned char iv[12];
    nonce_bytes(number, iv);
    return aes128_gcm_seal(secret, iv, &slot, sizeof(slot), data, bytes, tag);
}

static bool open_sealed(
    const unsigned char secret[16], uint64_t number, uint64_t slot, void *data, size_t bytes,
    const unsigned char tag[16])
{
    unsigned char iv[12];
    nonce_bytes(number, iv);
    return aes128_gcm_open(secret, iv, &slot, sizeof(slot), data, bytes, tag);
}

static uint64_t disk_base(unsigned area)
{
    uint64_t base = RAM_SLOT_LIMIT;
    for (unsigned i = 0; i < area; ++i) { base += areas[i].slots; }
    return base;
}

/* Slot number to area and index; false for RAM or out-of-range slots. */
static bool locate(unsigned slot, unsigned *area, unsigned *index)
{
    if (slot <= RAM_SLOT_LIMIT) { return false; }
    uint64_t at = (uint64_t)slot - RAM_SLOT_LIMIT - 1;
    for (unsigned i = 0; i < area_count; ++i) {
        if (at < areas[i].slots) {
            *area = i;
            *index = (unsigned)at;
            return true;
        }
        at -= areas[i].slots;
    }
    return false;
}

unsigned page_swap_pages(void)
{
    unsigned pages = (ram_slots + RAM_PER_PAGE - 1) / RAM_PER_PAGE;
    for (unsigned a = 0; a < area_count; ++a) { pages += (areas[a].slots + DISK_PER_PAGE - 1) / DISK_PER_PAGE; }
    return pages;
}

bool page_swap_has_disk(void) { return area_count != 0; }
bool page_swap_is_disk(unsigned slot)
{
    unsigned area, index;
    return locate(slot, &area, &index);
}

bool page_swap_available(void)
{
    /* An unallocated RAM tier counts: its pages are taken on first store. */
    if (!ram_slots || ram_used < ram_slots) { return true; }
    for (unsigned i = 0; i < area_count; ++i) {
        if (areas[i].used < areas[i].slots) { return true; }
    }
    return false;
}

static unsigned store_ram(const void *page)
{
    if (!ram_ready() || ram_used == ram_slots || (keyed && nonce == UINT64_MAX)) { return 0; }
    for (unsigned n = 0; n < ram_slots; ++n) {
        unsigned i = (ram_hint + n) % ram_slots;
        struct ram_slot *slot = ram_at(i);
        if (slot->length) { continue; }
        size_t bytes;
        if (!lz4_pack(page, PAGE_SIZE, slot->bytes, RAM_SLOT_BYTES, &bytes) || !bytes) { return 0; }
        slot->nonce = 0;
        if (keyed && !seal(ram_key, slot->nonce = ++nonce, i + 1, slot->bytes, bytes, slot->tag)) {
            crypto_wipe(slot, sizeof(*slot));
            ++errors;
            return 0;
        }
        slot->length = (uint32_t)bytes;
        ++ram_used;
        ram_hint = i + 1;
        ++ram_out;
        return i + 1;
    }
    return 0;
}

static unsigned store_disk(const void *page)
{
    for (unsigned a = 0; a < area_count && nonce < UINT64_MAX; ++a) {
        struct swap_area *area = &areas[a];
        for (unsigned n = 0; area->used < area->slots && n < area->slots; ++n) {
            unsigned i = (area->hint + n) % area->slots;
            struct disk_slot *slot = disk_at(area, i);
            if (slot->nonce) { continue; }
            uint64_t number = disk_base(a) + i + 1, sealed = ++nonce;
            memcpy(buffer, page, PAGE_SIZE);
            size_t written = 0;
            bool ok = seal(key, sealed, number, buffer, PAGE_SIZE, slot->tag);
            if (ok) {
                unsigned uid, gid;
                fs_get_identity(&uid, &gid);
                vfs_identity(0, 0);
                /* No sync: swap is discarded at boot and every page is
                 * authenticated when it is read back. */
                enum fs_result result =
                    kfile_pwrite(owner, area->handle, buffer, PAGE_SIZE, (uint64_t)i * PAGE_SIZE, &written);
                ok = result == FS_OK && written == PAGE_SIZE;
                if (!ok) { last_error = (uint64_t)result + 1000 * (written != PAGE_SIZE); }
                vfs_identity(uid, gid);
            }
            crypto_wipe(buffer, sizeof(buffer));
            if (!ok) {
                ++errors;
                return 0;
            }
            slot->nonce = sealed;
            ++area->used;
            area->hint = i + 1;
            ++disk_out;
            return (unsigned)number;
        }
    }
    return 0;
}

enum { RUN_MAX = 16 };
static unsigned char run_buffer[RUN_MAX * PAGE_SIZE];

/* The first index of count free slots in a row, searching from the hint. */
static bool free_run(const struct swap_area *area, unsigned count, unsigned *first)
{
    for (unsigned n = 0; n < area->slots;) {
        unsigned i = (area->hint + n) % area->slots, k = 0;
        if (i + count > area->slots) {
            n += area->slots - i;
            continue;
        }
        while (k < count && !area->meta[(i + k) / DISK_PER_PAGE][(i + k) % DISK_PER_PAGE].nonce) { ++k; }
        if (k == count) {
            *first = i;
            return true;
        }
        n += k + 1;
    }
    return false;
}

unsigned page_swap_store_run(const uint64_t *physical, unsigned count)
{
    if (count < 2 || count > RUN_MAX || nonce > UINT64_MAX - count) { return 0; }
    for (unsigned a = 0; a < area_count; ++a) {
        struct swap_area *area = &areas[a];
        unsigned first;
        if (area->slots - area->used < count || !free_run(area, count, &first)) { continue; }
        uint64_t base = disk_base(a) + first + 1, nonces[RUN_MAX];
        unsigned char tags[RUN_MAX][16];
        bool ok = true;
        for (unsigned k = 0; ok && k < count; ++k) {
            memcpy(run_buffer + k * PAGE_SIZE, (const void *)(uintptr_t)physical[k], PAGE_SIZE);
            nonces[k] = ++nonce;
            ok = seal(key, nonces[k], base + k, run_buffer + k * PAGE_SIZE, PAGE_SIZE, tags[k]);
        }
        size_t written = 0;
        if (ok) {
            unsigned uid, gid;
            fs_get_identity(&uid, &gid);
            vfs_identity(0, 0);
            enum fs_result result = kfile_pwrite(
                owner, area->handle, run_buffer, (size_t)count * PAGE_SIZE, (uint64_t)first * PAGE_SIZE, &written);
            vfs_identity(uid, gid);
            ok = result == FS_OK && written == (size_t)count * PAGE_SIZE;
            if (!ok) { last_error = (uint64_t)result + 1000 * (written != (size_t)count * PAGE_SIZE); }
        }
        crypto_wipe(run_buffer, (size_t)count * PAGE_SIZE);
        if (!ok) {
            ++errors;
            return 0;
        }
        for (unsigned k = 0; k < count; ++k) {
            struct disk_slot *slot = disk_at(area, first + k);
            slot->nonce = nonces[k];
            memcpy(slot->tag, tags[k], sizeof(slot->tag));
        }
        area->used += count;
        area->hint = first + count;
        disk_out += count;
        ++runs;
        return (unsigned)base;
    }
    return 0;
}

unsigned page_swap_store(const void *page)
{
    unsigned slot = store_ram(page);
    return slot ? slot : store_disk(page);
}

bool page_swap_load(unsigned slot, void *page)
{
    bool valid = false;
    unsigned area, index;
    if (slot && slot <= ram_slots) {
        struct ram_slot *entry = ram_at(slot - 1);
        size_t length = entry->length, actual = 0;
        const unsigned char *source = entry->bytes;
        if (length && entry->nonce) {
            memcpy(buffer, entry->bytes, length);
            source = buffer;
        }
        valid = length && (!entry->nonce || open_sealed(ram_key, entry->nonce, slot, buffer, length, entry->tag)) &&
            lz4_unpack(source, length, page, PAGE_SIZE, &actual) && actual == PAGE_SIZE;
        crypto_wipe(buffer, length);
        if (valid) { ++ram_in; }
    } else if (locate(slot, &area, &index)) {
        const struct disk_slot *entry = disk_at(&areas[area], index);
        size_t actual = 0;
        unsigned uid, gid;
        fs_get_identity(&uid, &gid);
        vfs_identity(0, 0);
        valid = entry->nonce &&
            kfile_pread(owner, areas[area].handle, buffer, PAGE_SIZE, (uint64_t)index * PAGE_SIZE, &actual) == FS_OK &&
            actual == PAGE_SIZE;
        vfs_identity(uid, gid);
        valid = valid && open_sealed(key, entry->nonce, slot, buffer, PAGE_SIZE, entry->tag);
        if (valid) {
            memcpy(page, buffer, PAGE_SIZE);
            ++disk_in;
        }
        crypto_wipe(buffer, sizeof(buffer));
    }
    if (!valid) { ++errors; }
    return valid;
}

void page_swap_release(unsigned slot)
{
    unsigned area, index;
    if (slot && slot <= ram_slots) {
        struct ram_slot *entry = ram_at(slot - 1);
        if (entry->length) { --ram_used; }
        crypto_wipe(entry, sizeof(*entry));
        /* With disk swap on, swapon sized the tier and it stays. */
        if (!ram_used && !area_count) {
            for (unsigned i = 0; i < RAM_META_PAGES_MAX && ram_pages[i]; ++i) {
                (void)page_free((uintptr_t)ram_pages[i]);
                ram_pages[i] = NULL;
            }
            ram_slots = ram_hint = 0;
        }
    } else if (locate(slot, &area, &index)) {
        struct disk_slot *entry = disk_at(&areas[area], index);
        if (entry->nonce) { --areas[area].used; }
        crypto_wipe(entry, sizeof(*entry));
    }
}

static void swap_info(void)
{
    unsigned disk_slots = 0, disk_used = 0;
    for (unsigned i = 0; i < area_count; ++i) {
        disk_slots += areas[i].slots;
        disk_used += areas[i].used;
    }
    /* The first nine fields keep the order earlier tools parse. */
    static const char *const names[] = {
        "RAM used=",    " disk_enabled=", " disk_used=",     " compressed_out=", " disk_out=",   " compressed_in=",
        " disk_in=",    " errors=",       " ram_encrypted=", " ram_slots=",      " disk_areas=", " disk_slots=",
        " last_error=", " runs="};
    const uint64_t values[] = {ram_used, area_count != 0, disk_used, ram_out,    disk_out,   ram_in,     disk_in,
                               errors,   keyed,           ram_slots, area_count, disk_slots, last_error, runs};
    console_write("Swap ");
    for (unsigned i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        console_write(names[i]);
        console_u64(values[i]);
    }
    console_write("\n");
}

static bool parse_mib(const char *text, unsigned *mib)
{
    unsigned value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || value > 100000) { return false; }
        value = value * 10 + (unsigned)(*text - '0');
    }
    *mib = value;
    return value != 0;
}

/* swapon /data/NAME [MIB]: add a swap file (default 8 slots, 32 KiB; at
 * most the volume's write limit and 128 MiB). The first swapon seeds the
 * keys. */
static void swap_on(const char *line, uintptr_t dtb)
{
    char name[RAMFS_PATH_MAX];
    unsigned mib = 0, n = 0;
    while (line[n] && line[n] != ' ' && n + 1 < sizeof(name)) {
        name[n] = line[n];
        ++n;
    }
    name[n] = 0;
    bool sized = line[n] == ' ';
    if (sized && !parse_mib(line + n + 1, &mib)) { mib = 0; }
    const char *leaf = after(name, "/data/");
    size_t bytes = 0;
    if (leaf) {
        while (leaf[bytes] && leaf[bytes] != '/' && bytes < RAMFS_NAME_MAX) { ++bytes; }
    }
    uint64_t size = sized ? (uint64_t)mib << 20 : DEFAULT_SLOTS * PAGE_SIZE;
    if (area_count == SWAP_AREAS || (sized && !mib) || size > (uint64_t)AREA_SLOTS_MAX * PAGE_SIZE || !bytes ||
        leaf[bytes] || equal(leaf, ".") || equal(leaf, "..") || !vfs_data_mounted() || vfs_write_limit(name) < size) {
        console_write(
            "swapon needs writable /data, a new file directly under it and 1..128 MiB within the "
            "volume's file size limit, with at most 8 swap files.\n");
        return;
    }
    /* Take the RAM tier now, not in the middle of later memory pressure. */
    if (!ram_ready()) {
        console_write("swapon could not allocate the RAM swap tier.\n");
        return;
    }
    if (!keyed) {
        if (!platform_rng_prepare(dtb) || platform_random_bytes(key, sizeof(key)) != BLOCK_OK ||
            platform_random_bytes(ram_key, sizeof(ram_key)) != BLOCK_OK) {
            crypto_wipe(key, sizeof(key));
            crypto_wipe(ram_key, sizeof(ram_key));
            console_write("swapon needs a working platform RNG.\n");
            return;
        }
        /* Seal what the RAM tier already holds under the new key. */
        for (unsigned i = 0; i < ram_slots; ++i) {
            struct ram_slot *slot = ram_at(i);
            if (slot->length && !seal(ram_key, slot->nonce = ++nonce, i + 1, slot->bytes, slot->length, slot->tag)) {
                ++errors;
            }
        }
        keyed = true;
    }
    struct swap_area *area = &areas[area_count];
    unsigned slots = (unsigned)(size / PAGE_SIZE), meta = (slots + DISK_PER_PAGE - 1) / DISK_PER_PAGE, got = 0;
    for (; got < meta; ++got) {
        uint64_t physical;
        if (!page_alloc(&physical)) { break; }
        area->meta[got] = (struct disk_slot *)(uintptr_t)physical;
        memset(area->meta[got], 0, PAGE_SIZE);
    }
    /* The file must be new. One left by an earlier boot holds only pages
     * sealed under that boot's key, which no longer exists. */
    vfs_file_defaults(077, 0);
    enum fs_result result = got == meta
        ? kfile_open(
              owner, "/", name, KFILE_READ | KFILE_WRITE | KFILE_CREATE | KFILE_EXCL | KFILE_DIRECT, &area->handle)
        : FS_NO_MEMORY;
    vfs_file_defaults(0, 0);
    const char *phase = got == meta ? "create" : "allocate metadata for";
    if (result == FS_OK) {
        phase = "reserve";
        result = kfile_truncate(owner, area->handle, size);
        if (result == FS_OK) {
            phase = "sync";
            result = vfs_data_sync();
        }
        if (result != FS_OK) {
            (void)kfile_close(owner, area->handle);
            (void)vfs_remove(name, false);
        }
    }
    if (result != FS_OK) {
        for (unsigned i = 0; i < got; ++i) { (void)page_free((uintptr_t)area->meta[i]); }
        *area = (struct swap_area){0};
        console_write("swapon could not ");
        console_write(phase);
        console_write(" the swap file: ");
        console_write(ramfs_error(result));
        console_write("\n");
        return;
    }
    area->slots = slots;
    memcpy(area->path, name, n + 1);
    ++area_count;
    console_write("Disk swap enabled.\n");
}

static void swap_off(void)
{
    if (!area_count) {
        console_write("Disk swap already disabled.\n");
        return;
    }
    if (!process_restore_disk_swap()) {
        console_write("Disk swap still enabled. Could not restore all swapped pages.\n");
        return;
    }
    for (unsigned a = 0; a < area_count; ++a) {
        if (areas[a].used) {
            console_write("Disk swap busy. Swapped mappings still hold slots.\n");
            return;
        }
    }
    bool removed = true;
    for (unsigned a = 0; a < area_count; ++a) {
        struct swap_area *area = &areas[a];
        /* Unlink while the file is still open. OurFS v7 then keeps it as
         * an orphan and the last close frees its blocks in bounded steps.
         * Copy-on-write spreads a long-used swap file across the volume:
         * a 768 MiB run left more bitmap sectors to free than one unlink
         * transaction can stage. Other volumes refuse to unlink an open
         * file, so they close first. */
        enum fs_result result = vfs_remove(area->path, false);
        (void)kfile_close(owner, area->handle);
        if (result == FS_BUSY) { result = vfs_remove(area->path, false); }
        removed &= result == FS_OK;
        for (unsigned i = 0; i < AREA_META_PAGES && area->meta[i]; ++i) { (void)page_free((uintptr_t)area->meta[i]); }
        *area = (struct swap_area){0};
    }
    area_count = 0;
    console_write(removed ? "Disk swap disabled.\n" : "Disk swap disabled. File removal failed.\n");
}

bool page_swap_command(const char *line, uintptr_t dtb)
{
    const char *name = after(line, "swapon ");
    if (equal(line, "swapinfo")) {
        swap_info();
    } else if (name) {
        swap_on(name, dtb);
    } else if (equal(line, "swapoff")) {
        swap_off();
    } else {
        return false;
    }
    return true;
}
