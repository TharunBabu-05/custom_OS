#include "page_swap.h"
#include "compress.h"
#include "console.h"
#include "crypto.h"
#include "kfile.h"
#include "memory.h"
#include "process.h"
#include "rng200.h"
#include "sha256.h"
#include "vfs.h"
#include <string.h>

enum { RAM_SLOTS = 64, RAM_SLOT_BYTES = 1024, DISK_SLOTS = 8 };
static const uint64_t owner = UINT64_MAX - 8;
static struct {
    uint64_t nonce;
    unsigned length;
    unsigned char bytes[RAM_SLOT_BYTES];
} compressed[RAM_SLOTS];
static struct {
    uint64_t nonce;
    unsigned char digest[32];
} disk[DISK_SLOTS];
static unsigned char key[32], ram_key[32], buffer[PAGE_SIZE];
static bool ram_encrypted;
static uint64_t handle, nonce, ram_nonce, ram_out, disk_out, ram_in, disk_in, errors;
static char path[RAMFS_PATH_MAX];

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

static void digest(const void *data, size_t bytes, unsigned char out[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, bytes);
    sha256_final(&hash, out);
}

/* A boot-local key and a distinct nonce per write keep abandoned swap files
 * from retaining plaintext after a reset. Integrity tags stay in RAM. */
static void crypt_bytes(const unsigned char secret[32], unsigned char *data, size_t bytes, uint64_t generation)
{
    uint64_t input[] = {generation, 0};
    const struct crypto_span counter = {input, sizeof(input)};
    for (size_t offset = 0; offset < bytes; offset += 32) {
        unsigned char stream[32];
        (void)hmac_sha256(secret, 32, &counter, 1, stream);
        size_t count = bytes - offset < sizeof(stream) ? bytes - offset : sizeof(stream);
        for (size_t i = 0; i < count; ++i) { data[offset + i] ^= stream[i]; }
        crypto_wipe(stream, sizeof(stream));
        ++input[1];
    }
}

bool page_swap_has_disk(void) { return handle != 0; }
bool page_swap_is_disk(unsigned slot) { return slot > RAM_SLOTS && slot <= RAM_SLOTS + DISK_SLOTS; }

bool page_swap_available(void)
{
    for (unsigned i = 0; i < RAM_SLOTS; ++i) {
        if (!compressed[i].length) { return true; }
    }
    for (unsigned i = 0; handle && i < DISK_SLOTS; ++i) {
        if (!disk[i].nonce) { return true; }
    }
    return false;
}

unsigned page_swap_store(const void *page)
{
    for (unsigned i = 0; i < RAM_SLOTS; ++i) {
        if (compressed[i].length) { continue; }
        if (ram_encrypted && ram_nonce == UINT64_MAX) { break; }
        size_t bytes;
        if (!lz4_pack(page, PAGE_SIZE, compressed[i].bytes, RAM_SLOT_BYTES, &bytes)) { break; }
        if (ram_encrypted) {
            compressed[i].nonce = ++ram_nonce;
            crypt_bytes(ram_key, compressed[i].bytes, bytes, ram_nonce);
        }
        compressed[i].length = (unsigned)bytes;
        ++ram_out;
        return i + 1;
    }
    for (unsigned i = 0; handle && nonce < UINT64_MAX && i < DISK_SLOTS; ++i) {
        if (disk[i].nonce) { continue; }
        size_t written;
        memcpy(buffer, page, PAGE_SIZE);
        crypt_bytes(key, buffer, PAGE_SIZE, ++nonce);
        unsigned uid, gid;
        fs_get_identity(&uid, &gid);
        vfs_identity(0, 0);
        enum fs_result result = kfile_pwrite(owner, handle, buffer, PAGE_SIZE, i * PAGE_SIZE, &written);
        if (result == FS_OK && written == PAGE_SIZE) { result = vfs_data_sync(); }
        vfs_identity(uid, gid);
        crypto_wipe(buffer, sizeof(buffer));
        if (result != FS_OK || written != PAGE_SIZE) {
            ++errors;
            return 0;
        }
        digest(page, PAGE_SIZE, disk[i].digest);
        disk[i].nonce = nonce;
        ++disk_out;
        return RAM_SLOTS + i + 1;
    }
    return 0;
}

bool page_swap_load(unsigned slot, void *page)
{
    if (!slot || slot > RAM_SLOTS + DISK_SLOTS) { return false; }
    unsigned i = slot - 1;
    size_t actual = 0;
    bool valid;
    if (i < RAM_SLOTS) {
        const unsigned char *source = compressed[i].bytes;
        size_t length = compressed[i].length;
        if (compressed[i].nonce) {
            memcpy(buffer, source, length);
            crypt_bytes(ram_key, buffer, length, compressed[i].nonce);
            source = buffer;
        }
        valid = length && lz4_unpack(source, length, page, PAGE_SIZE, &actual) && actual == PAGE_SIZE;
        if (source == buffer) { crypto_wipe(buffer, length); }
    } else {
        i -= RAM_SLOTS;
        unsigned uid, gid;
        fs_get_identity(&uid, &gid);
        vfs_identity(0, 0);
        valid = handle && disk[i].nonce &&
            kfile_pread(owner, handle, buffer, PAGE_SIZE, i * PAGE_SIZE, &actual) == FS_OK && actual == PAGE_SIZE;
        vfs_identity(uid, gid);
        if (valid) {
            unsigned char hash[32];
            crypt_bytes(key, buffer, PAGE_SIZE, disk[i].nonce);
            digest(buffer, PAGE_SIZE, hash);
            valid = crypto_equal(hash, disk[i].digest, sizeof(hash));
            if (valid) { memcpy(page, buffer, PAGE_SIZE); }
        }
        crypto_wipe(buffer, sizeof(buffer));
    }
    if (valid) {
        if (page_swap_is_disk(slot)) {
            ++disk_in;
        } else {
            ++ram_in;
        }
    } else {
        ++errors;
    }
    return valid;
}

void page_swap_release(unsigned slot)
{
    if (slot && slot <= RAM_SLOTS) {
        crypto_wipe(&compressed[slot - 1], sizeof(compressed[0]));
    } else if (slot > RAM_SLOTS && slot <= RAM_SLOTS + DISK_SLOTS) {
        disk[slot - RAM_SLOTS - 1].nonce = 0;
    }
}

static void swap_info(void)
{
    unsigned ram_used = 0, disk_used = 0;
    for (unsigned i = 0; i < RAM_SLOTS; ++i) { ram_used += compressed[i].length != 0; }
    for (unsigned i = 0; i < DISK_SLOTS; ++i) { disk_used += disk[i].nonce != 0; }
    console_write("Swap RAM used=");
    console_u64(ram_used);
    console_write(" disk_enabled=");
    console_u64(handle != 0);
    console_write(" disk_used=");
    console_u64(disk_used);
    console_write(" compressed_out=");
    console_u64(ram_out);
    console_write(" disk_out=");
    console_u64(disk_out);
    console_write(" compressed_in=");
    console_u64(ram_in);
    console_write(" disk_in=");
    console_u64(disk_in);
    console_write(" errors=");
    console_u64(errors);
    console_write(" ram_encrypted=");
    console_u64(ram_encrypted);
    console_write("\n");
}

static void swap_on(const char *name, uintptr_t dtb)
{
    const char *leaf = after(name, "/data/");
    size_t bytes = 0;
    if (leaf) {
        while (leaf[bytes] && leaf[bytes] != '/' && bytes < RAMFS_NAME_MAX) { ++bytes; }
    }
    if (handle || !bytes || leaf[bytes] || equal(leaf, ".") || equal(leaf, "..") || !vfs_data_mounted() ||
        vfs_write_limit(name) < DISK_SLOTS * PAGE_SIZE) {
        console_write("swapon needs writable /data and a new file directly under it.\n");
        return;
    }
    if (!platform_rng_prepare(dtb) || platform_random_bytes(key, sizeof(key)) != BLOCK_OK) {
        console_write("swapon needs a working platform RNG.\n");
        return;
    }
    if (!ram_encrypted) {
        if (platform_random_bytes(ram_key, sizeof(ram_key)) != BLOCK_OK) {
            crypto_wipe(key, sizeof(key));
            crypto_wipe(ram_key, sizeof(ram_key));
            console_write("swapon could not seed RAM swap encryption.\n");
            return;
        }
        for (unsigned i = 0; i < RAM_SLOTS; ++i) {
            if (!compressed[i].length) { continue; }
            compressed[i].nonce = ++ram_nonce;
            crypt_bytes(ram_key, compressed[i].bytes, compressed[i].length, ram_nonce);
        }
        ram_encrypted = true;
    }
    vfs_file_defaults(077, 0);
    enum fs_result result = kfile_open(owner, "/", name, KFILE_READ | KFILE_WRITE | KFILE_CREATE | KFILE_EXCL, &handle);
    vfs_file_defaults(0, 0);
    if (result != FS_OK) {
        handle = 0;
        crypto_wipe(key, sizeof(key));
        console_write("swapon could not create the swap file exclusively.\n");
        return;
    }
    if (kfile_truncate(owner, handle, DISK_SLOTS * PAGE_SIZE) != FS_OK || vfs_data_sync() != FS_OK) {
        (void)kfile_close(owner, handle);
        handle = 0;
        (void)vfs_remove(name, false);
        crypto_wipe(key, sizeof(key));
        console_write("swapon could not reserve and sync swap space.\n");
        return;
    }
    memcpy(path, name, 6 + bytes + 1);
    nonce = 0;
    console_write("Disk swap enabled.\n");
}

static void swap_off(void)
{
    if (!handle) {
        console_write("Disk swap already disabled.\n");
        return;
    }
    if (!process_restore_disk_swap()) {
        console_write("Disk swap still enabled. Could not restore all swapped pages.\n");
        return;
    }
    for (unsigned i = 0; i < DISK_SLOTS; ++i) {
        if (disk[i].nonce) {
            console_write("Disk swap busy. Swapped mappings still hold slots.\n");
            return;
        }
    }
    (void)kfile_close(owner, handle);
    handle = 0;
    crypto_wipe(key, sizeof(key));
    bool removed = vfs_remove(path, false) == FS_OK;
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
