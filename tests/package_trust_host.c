/* Host tests for kernel/core/package_trust.c against an in-memory /data.
 * Built twice: without built-in pins, and with OUROS_PACKAGE_ANCHOR_HEADER
 * pinning key A (the RFC 6979 A.2.5 test key). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "app_args.h"
#include "crypto.h"
#include "ecdsa.h"
#include "p256.h"
#include "package.h"
#include "package_format.h"
#include "package_internal.h"
#include "sha256.h"
#include "vfs.h"

/* ---- In-memory data volume ---- */
enum { FILES = 4, FILE_BYTES = 512 };
struct file {
    char path[64];
    unsigned char data[FILE_BYTES];
    uint32_t size;
    bool used;
};
struct volume {
    struct file files[FILES];
};
static struct volume volumes[2], *mounted;
static bool writable = true;
static unsigned audits;

static struct file *find(const char *path)
{
    if (!mounted) { return NULL; }
    for (unsigned i = 0; i < FILES; ++i) {
        if (mounted->files[i].used && !strcmp(mounted->files[i].path, path)) { return &mounted->files[i]; }
    }
    return NULL;
}
static void put(const char *path, const void *data, size_t bytes)
{
    struct file *f = find(path);
    for (unsigned i = 0; !f && i < FILES; ++i) {
        if (!mounted->files[i].used) { f = &mounted->files[i]; }
    }
    assert(f && bytes <= FILE_BYTES && strlen(path) < sizeof(f->path));
    strcpy(f->path, path);
    memcpy(f->data, data, bytes);
    f->size = (uint32_t)bytes;
    f->used = true;
}
bool vfs_data_mounted(void) { return mounted != NULL; }
void vfs_package_edit(bool on) { (void)on; }
enum fs_result vfs_file_size(const char *path, uint32_t *bytes)
{
    struct file *f = find(path);
    if (!f) { return FS_NOT_FOUND; }
    *bytes = f->size;
    return FS_OK;
}
enum fs_result vfs_read(const char *path, uint32_t offset, void *buffer, size_t capacity, size_t *count)
{
    struct file *f = find(path);
    if (!f) { return FS_NOT_FOUND; }
    size_t n = offset < f->size ? f->size - offset : 0;
    if (n > capacity) { n = capacity; }
    memcpy(buffer, f->data + offset, n);
    *count = n;
    return FS_OK;
}
enum fs_result vfs_write(const char *path, const void *data, size_t bytes)
{
    if (!mounted) { return FS_NOT_READY; }
    if (!writable) { return FS_READ_ONLY; }
    put(path, data, bytes);
    return FS_OK;
}
enum fs_result vfs_mkdir(const char *path)
{
    (void)path;
    return mounted ? FS_EXISTS : FS_NOT_READY;
}
enum fs_result vfs_remove(const char *path, bool directory)
{
    (void)directory;
    struct file *f = find(path);
    if (!f) { return FS_NOT_FOUND; }
    f->used = false;
    return FS_OK;
}
enum fs_result vfs_data_sync(void) { return mounted ? FS_OK : FS_NOT_READY; }
enum fs_result package_data_writable_volume(struct vfs_volume_info *out)
{
    (void)out;
    if (!mounted) { return FS_NOT_READY; }
    return writable ? FS_OK : FS_READ_ONLY;
}
void package_set_private_mode(const char *path, unsigned mode)
{
    (void)path;
    (void)mode;
}
void audit_record(unsigned kind, uint64_t pid, uint32_t uid, uint64_t argument)
{
    (void)kind;
    (void)pid;
    (void)uid;
    (void)argument;
    ++audits;
}
static char console_log[4096];
static size_t console_used;
void console_write(const char *text)
{
    size_t n = strlen(text);
    if (console_used + n < sizeof(console_log)) {
        memcpy(console_log + console_used, text, n);
        console_used += n;
        console_log[console_used] = 0;
    }
}
void console_putc(char c)
{
    char s[2] = {c, 0};
    console_write(s);
}
void console_u64(uint64_t value)
{
    char s[24];
    snprintf(s, sizeof(s), "%llu", (unsigned long long)value);
    console_write(s);
}
const char *ramfs_error(enum fs_result result)
{
    (void)result;
    return "error";
}

/* ---- Keys and signed records ---- */
struct key {
    unsigned char secret[32], public_key[64], pin[32];
};
static struct key a, b, c, d;

static void sha(const void *data, size_t bytes, unsigned char out[32])
{
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, data, bytes);
    sha256_final(&h, out);
}
static void make_key(struct key *k, const char *secret_hex)
{
    for (unsigned i = 0; i < 32; ++i) {
        unsigned v;
        assert(sscanf(secret_hex + 2 * i, "%2x", &v) == 1);
        k->secret[i] = (unsigned char)v;
    }
    p256_generator(k->public_key);
    assert(p256_multiply(k->secret, k->public_key, k->public_key));
    sha(k->public_key, 64, k->pin);
}
static void sign_raw(const struct key *k, const void *body, size_t bytes, unsigned char signature[64])
{
    unsigned char hash[32], der[72];
    sha(body, bytes, hash);
    size_t n = ecdsa_p256_sign(k->secret, NULL, hash, der);
    assert(n && ecdsa_p256_decode_der(der, n, signature, signature + 32));
}
static const unsigned char body[] = "package body";
static bool trusted(const struct key *k)
{
    unsigned char signature[64];
    sign_raw(k, body, sizeof(body), signature);
    return package_signature_trusted(k->public_key, body, sizeof(body), signature);
}
static void rotation(
    unsigned char raw[PACKAGE_ROTATE_BYTES], const struct key *old, const struct key *new_key, uint32_t sequence,
    bool retire)
{
    memset(raw, 0, PACKAGE_ROTATE_BYTES);
    memcpy(raw, PACKAGE_ROTATE_MAGIC, 8);
    for (unsigned i = 0; i < 4; ++i) {
        raw[8 + i] = (unsigned char)(sequence >> (8 * i));
        raw[12 + i] = (unsigned char)((retire ? 1u : 0u) >> (8 * i));
    }
    memcpy(raw + PACKAGE_ROTATE_HEADER, old->public_key, 64);
    memcpy(raw + PACKAGE_ROTATE_HEADER + 64, new_key->public_key, 64);
    sign_raw(old, raw, PACKAGE_ROTATE_BODY, raw + PACKAGE_ROTATE_BODY);
    sign_raw(new_key, raw, PACKAGE_ROTATE_BODY, raw + PACKAGE_ROTATE_BODY + 64);
}
static void store(const struct key *const *keys, unsigned count, uint64_t epoch)
{
    struct {
        char magic[8];
        uint32_t version, count;
        uint64_t epoch;
        unsigned char pins[4][32];
    } file;
    memset(&file, 0, sizeof(file));
    memcpy(file.magic, "OUROSTR1", 8);
    file.version = 1;
    file.count = count;
    file.epoch = epoch;
    for (unsigned i = 0; i < count; ++i) { memcpy(file.pins[i], keys[i]->pin, 32); }
    put("/data/.pkg/trust", &file, sizeof(file));
}
static unsigned listed(void)
{
    unsigned count = 99;
    assert(package_trust_info(NULL, &count, NULL) == FS_OK);
    return count;
}

#ifdef OUROS_PACKAGE_ANCHOR_HEADER
static void anchored_tests(void)
{
    assert(package_trust_builtin_count() == 1);
    mounted = NULL;
    assert(trusted(&a) && !trusted(&b));
    /* Manual trust growth is refused; removal of the built-in pin too. */
    assert(package_trust_update(PACKAGE_TRUST_SET, b.pin) == FS_ACCESS);
    assert(package_trust_update(PACKAGE_TRUST_ADD, b.pin) == FS_ACCESS);
    assert(package_trust_update(PACKAGE_TRUST_DROP, a.pin) == FS_ACCESS);
    assert(package_trust_update(PACKAGE_TRUST_CLEAR, NULL) == FS_OK && trusted(&a));
    /* A store on /data cannot remove the built-in pin. */
    mounted = &volumes[0];
    const struct key *only_b[] = {&b};
    store(only_b, 1, 0);
    assert(trusted(&a) && trusted(&b));
    /* A rotation signed by the built-in key adds the new key... */
    memset(volumes, 0, sizeof(volumes));
    mounted = &volumes[0];
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    rotation(raw, &a, &c, 1, false);
    assert(!trusted(&c));
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_OK);
    assert(trusted(&a) && trusted(&c) && listed() == 1 && audits == 1);
    /* ...but cannot retire it. */
    rotation(raw, &a, &d, 2, true);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_ACCESS && !trusted(&d));
    console_used = 0;
    struct app_args list = {0};
    assert(package_trust_command(&list) && strstr(console_log, " built-in\n"));
    puts("PASS: built-in package pin, refused manual growth, rotation from built-in key.");
}
#else
static void unanchored_tests(void)
{
    assert(package_trust_builtin_count() == 0);
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    /* Nothing is trusted until a pin exists. */
    mounted = NULL;
    assert(!trusted(&a) && listed() == 0);
    /* Session pins apply while no store exists. */
    assert(package_trust_update(PACKAGE_TRUST_SET, a.pin) == FS_OK && trusted(&a) && !trusted(&b));
    assert(package_trust_update(PACKAGE_TRUST_DROP, b.pin) == FS_NOT_FOUND);
    /* A store on the mounted volume replaces the session pins... */
    mounted = &volumes[0];
    const struct key *only_b[] = {&b};
    store(only_b, 1, 0);
    assert(trusted(&b) && !trusted(&a));
    /* ...and never follows the device to another volume (stale-pin fix). */
    mounted = &volumes[1];
    assert(!trusted(&b) && trusted(&a));
    /* A corrupt store fails closed. */
    put("/data/.pkg/trust", "junk", 4);
    assert(!trusted(&a) && !trusted(&b));
    assert(package_trust_info(NULL, NULL, NULL) == FS_CORRUPT);
    /* Saving persists the session pins and clears the session copy. */
    memset(&volumes[1], 0, sizeof(volumes[1]));
    assert(package_trust_update(PACKAGE_TRUST_SAVE, NULL) == FS_OK && trusted(&a));
    mounted = NULL;
    assert(!trusted(&a) && listed() == 0);
    /* Changes to a persisted store are written back to it. */
    mounted = &volumes[1];
    assert(package_trust_update(PACKAGE_TRUST_ADD, b.pin) == FS_OK && listed() == 2);
    assert(trusted(&a) && trusted(&b));
    assert(package_trust_update(PACKAGE_TRUST_DROP, b.pin) == FS_OK && !trusted(&b) && listed() == 1);
    /* Rotation: overlap adds C, replay is refused, retire swaps C for D. */
    rotation(raw, &a, &c, 1, false);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_OK && trusted(&a) && trusted(&c));
    assert(package_trust_epoch() == 1);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_ACCESS);
    rotation(raw, &c, &d, 2, true);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_OK && trusted(&d) && !trusted(&c) && trusted(&a));
    /* An unpinned old key cannot rotate. */
    rotation(raw, &b, &c, 3, false);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_ACCESS);
    /* A read-only volume refuses rotation without changing trust. */
    writable = false;
    rotation(raw, &a, &b, 3, false);
    assert(package_rotate_bytes(raw, sizeof(raw)) == FS_READ_ONLY && !trusted(&b));
    writable = true;
    assert(audits == 2);
    puts("PASS: session and stored pins, no stale pins across volumes, fail-closed store, rotation.");
}
#endif

int main(void)
{
    make_key(&a, "C9AFA9D845BA75166B5C215767B1D6934E50C3DB36E89B127B8A622B120F6721");
    make_key(&b, "1111111111111111111111111111111111111111111111111111111111111111");
    make_key(&c, "2222222222222222222222222222222222222222222222222222222222222222");
    make_key(&d, "3333333333333333333333333333333333333333333333333333333333333333");
#ifdef OUROS_PACKAGE_ANCHOR_HEADER
    anchored_tests();
#else
    unanchored_tests();
#endif
    return 0;
}
