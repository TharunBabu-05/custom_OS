#include "package_internal.h"
#include "console.h"
#include "crypto.h"
#include "ecdsa.h"
#include "package_format.h"
#include "sha256.h"
#include "trust_time.h"
#include "vfs.h"
#include "security_audit.h"

/* Package signing trust has three sources:
 *  - built-in pins compiled into the kernel (build.ps1 -PackageTrustPin),
 *    which cannot be removed at run time;
 *  - the persisted store /data/.pkg/trust on the mounted data volume;
 *  - session pins entered for this boot while no store exists.
 * The store is read again for every decision instead of being cached, so
 * pins from one data volume never apply after another volume is mounted.
 * In a build with built-in pins, trust grows only by signed rotation:
 * manual set/add are refused. See docs/security-threat-model.md. */
#ifdef OUROS_PACKAGE_ANCHOR_HEADER
#include "package-anchors.h"
#else
enum { BUILTIN_PACKAGE_PINS = 0 };
static const unsigned char builtin_package_pins[1][32];
#endif

static const char root[] = "/data/.pkg", trust_path[] = "/data/.pkg/trust", rotation_path[] = "/data/.pkg/rotation";
enum { TRUST_PINS = 4 };
struct pkg_trust_file {
    char magic[8];
    uint32_t version, count;
    uint64_t epoch;
    unsigned char pins[TRUST_PINS][32];
};
_Static_assert(sizeof(struct pkg_trust_file) == 152, "trust store layout");
struct trust_set {
    unsigned char pins[TRUST_PINS][32];
    unsigned count;
    uint64_t epoch;
    bool persisted;
};
static struct trust_set session;
static uint64_t last_epoch;

uint64_t package_trust_epoch(void) { return last_epoch; }
unsigned package_trust_builtin_count(void) { return BUILTIN_PACKAGE_PINS; }
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static void copy(void *to, const void *from, size_t n)
{
    unsigned char *a = to;
    const unsigned char *b = from;
    while (n--) { *a++ = *b++; }
}
static void digest(const void *p, size_t n, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, p, n);
    sha256_final(&sum, out);
}
static unsigned set_index(const struct trust_set *set, const unsigned char pin[32])
{
    for (unsigned i = 0; i < set->count; ++i) {
        if (crypto_equal(set->pins[i], pin, 32)) { return i; }
    }
    return set->count;
}
static bool builtin_pin(const unsigned char pin[32])
{
    bool found = false;
    for (unsigned i = 0; i < package_trust_builtin_count(); ++i) {
        found |= crypto_equal(builtin_package_pins[i], pin, 32);
    }
    return found;
}
static void wipe_set(struct trust_set *set) { crypto_wipe(set, sizeof(*set)); }

/* Current trust: the store when /data holds one, otherwise this boot's
 * session pins. A malformed store fails closed. */
static enum fs_result load_trust(struct trust_set *out)
{
    *out = session;
    out->persisted = false;
    if (!vfs_data_mounted()) {
        last_epoch = out->epoch;
        return FS_OK;
    }
    vfs_package_edit(true);
    uint32_t size = 0;
    size_t bytes = 0;
    struct pkg_trust_file store = {0};
    enum fs_result result = vfs_file_size(trust_path, &size);
    if (result == FS_OK) {
        if (size != sizeof(store)) {
            result = FS_CORRUPT;
        } else {
            result = vfs_read(trust_path, 0, &store, sizeof(store), &bytes);
        }
    }
    vfs_package_edit(false);
    if (result == FS_NOT_FOUND) {
        last_epoch = out->epoch;
        return FS_OK;
    }
    if (result == FS_OK &&
        (bytes != sizeof(store) || !crypto_equal(store.magic, "OUROSTR1", 8) || store.version != 1 ||
         store.count > TRUST_PINS)) {
        result = FS_CORRUPT;
    }
    unsigned char zero[32] = {0};
    for (unsigned i = 0; result == FS_OK && i < store.count; ++i) {
        for (unsigned j = 0; j < i; ++j) {
            if (crypto_equal(store.pins[i], store.pins[j], 32)) { result = FS_CORRUPT; }
        }
    }
    for (unsigned i = store.count; result == FS_OK && i < TRUST_PINS; ++i) {
        if (!crypto_equal(store.pins[i], zero, 32)) { result = FS_CORRUPT; }
    }
    if (result != FS_OK) {
        crypto_wipe(&store, sizeof(store));
        wipe_set(out);
        return result;
    }
    wipe_set(out);
    for (unsigned i = 0; i < store.count; ++i) { copy(out->pins[i], store.pins[i], 32); }
    out->count = store.count;
    out->epoch = store.epoch;
    out->persisted = true;
    last_epoch = out->epoch;
    crypto_wipe(&store, sizeof(store));
    return FS_OK;
}
static enum fs_result save_trust_store(struct trust_set *set)
{
    enum fs_result result = package_data_writable_volume(NULL);
    if (result != FS_OK) { return result; }
    struct pkg_trust_file store = {
        .magic = {'O', 'U', 'R', 'O', 'S', 'T', 'R', '1'}, .version = 1, .count = set->count, .epoch = set->epoch};
    for (unsigned i = 0; i < set->count; ++i) { copy(store.pins[i], set->pins[i], 32); }
    vfs_package_edit(true);
    result = vfs_mkdir(root);
    if (result == FS_OK || result == FS_EXISTS) {
        package_set_private_mode(root, 0700);
        result = vfs_write(trust_path, &store, sizeof(store));
        if (result == FS_OK) {
            package_set_private_mode(trust_path, 0600);
            result = vfs_data_sync();
        }
    }
    vfs_package_edit(false);
    crypto_wipe(&store, sizeof(store));
    if (result == FS_OK) {
        /* The store now holds these pins; drop the session copy so it cannot
         * resurface for another volume later this boot. */
        if (!set->persisted) { wipe_set(&session); }
        set->persisted = true;
        last_epoch = set->epoch;
    }
    return result;
}
/* Write back a changed set to wherever it was loaded from. */
static enum fs_result commit_set(struct trust_set *set)
{
    if (set->persisted) { return save_trust_store(set); }
    session = *set;
    session.persisted = false;
    last_epoch = set->epoch;
    return FS_OK;
}
static bool trusted_signature(
    const struct trust_set *set, const unsigned char *key, const unsigned char *body, size_t bytes,
    const unsigned char *signature)
{
    unsigned char hash[32];
    digest(key, 64, hash);
    if (!builtin_pin(hash) && set_index(set, hash) == set->count) { return false; }
    digest(body, bytes, hash);
    return ecdsa_p256_verify(key, hash, signature, signature + 32);
}

bool package_signature_trusted(
    const unsigned char key[64], const void *body, size_t bytes, const unsigned char signature[64])
{
    struct trust_set set;
    if (!key || !body || !signature || load_trust(&set) != FS_OK) { return false; }
    bool trusted = trusted_signature(&set, key, body, bytes, signature);
    wipe_set(&set);
    return trusted;
}
enum fs_result package_trust_info(unsigned char pins_out[4][32], unsigned *count_out, uint64_t *epoch_out)
{
    struct trust_set set;
    enum fs_result r = load_trust(&set);
    if (r != FS_OK) { return r; }
    if (pins_out) {
        for (unsigned i = 0; i < TRUST_PINS; ++i) { copy(pins_out[i], set.pins[i], 32); }
    }
    if (count_out) { *count_out = set.count; }
    if (epoch_out) { *epoch_out = set.epoch; }
    wipe_set(&set);
    return FS_OK;
}
enum fs_result package_trust_update(unsigned op, const unsigned char pin[32])
{
    if ((op == PACKAGE_TRUST_SET || op == PACKAGE_TRUST_ADD || op == PACKAGE_TRUST_DROP) && !pin) {
        return FS_BAD_ARGUMENT;
    }
    if (op != PACKAGE_TRUST_SAVE && op != PACKAGE_TRUST_CLEAR && op != PACKAGE_TRUST_SET && op != PACKAGE_TRUST_ADD &&
        op != PACKAGE_TRUST_DROP) {
        return FS_BAD_ARGUMENT;
    }
    /* With built-in anchors, only signed rotations may add trust. */
    if (BUILTIN_PACKAGE_PINS && (op == PACKAGE_TRUST_SET || op == PACKAGE_TRUST_ADD)) { return FS_ACCESS; }
    struct trust_set set;
    enum fs_result r = load_trust(&set);
    if (r != FS_OK) { return r; }
    if (op == PACKAGE_TRUST_SAVE) {
        r = save_trust_store(&set);
        wipe_set(&set);
        return r;
    }
    if (op == PACKAGE_TRUST_CLEAR) {
        crypto_wipe(set.pins, sizeof(set.pins));
        set.count = 0;
    } else if (op == PACKAGE_TRUST_SET) {
        crypto_wipe(set.pins, sizeof(set.pins));
        copy(set.pins[0], pin, 32);
        set.count = 1;
    } else if (op == PACKAGE_TRUST_ADD) {
        if (set_index(&set, pin) == set.count) {
            if (set.count == TRUST_PINS) {
                wipe_set(&set);
                return FS_NO_NODES;
            }
            copy(set.pins[set.count++], pin, 32);
        }
    } else {
        unsigned at = set_index(&set, pin);
        if (at == set.count) {
            wipe_set(&set);
            return builtin_pin(pin) ? FS_ACCESS : FS_NOT_FOUND;
        }
        --set.count;
        if (at != set.count) { copy(set.pins[at], set.pins[set.count], 32); }
        crypto_wipe(set.pins[set.count], 32);
    }
    r = commit_set(&set);
    wipe_set(&set);
    return r;
}
struct rotation {
    uint32_t sequence;
    unsigned old_index, new_index;
    unsigned char new_pin[32];
    bool retire;
};

static enum fs_result
verify_rotation(const unsigned char *raw, size_t bytes, const struct trust_set *set, struct rotation *rotation)
{
    uint32_t seq = 0, flags = 0;
    if (!package_rotate_format_valid(raw, bytes, &seq, &flags)) { return FS_CORRUPT; }
    if (seq <= set->epoch) { return FS_ACCESS; }
    const unsigned char *old_key = raw + PACKAGE_ROTATE_HEADER, *new_key = raw + PACKAGE_ROTATE_HEADER + 64;
    const unsigned char *old_sig = raw + PACKAGE_ROTATE_BODY, *new_sig = raw + PACKAGE_ROTATE_BODY + 64;
    unsigned char old_pin[32], body_hash[32];
    digest(old_key, 64, old_pin);
    digest(new_key, 64, rotation->new_pin);
    if (crypto_equal(old_pin, rotation->new_pin, 32)) { return FS_CORRUPT; }
    unsigned old_idx = set_index(set, old_pin);
    bool old_builtin = builtin_pin(old_pin);
    if (old_idx == set->count && !old_builtin) { return FS_ACCESS; }
    digest(raw, PACKAGE_ROTATE_BODY, body_hash);
    if (!ecdsa_p256_verify(old_key, body_hash, old_sig, old_sig + 32) ||
        !ecdsa_p256_verify(new_key, body_hash, new_sig, new_sig + 32)) {
        return FS_CORRUPT;
    }
    bool retire = (flags & PACKAGE_ROTATE_RETIRE_OLD) != 0;
    /* A built-in pin stays trusted until the kernel is rebuilt, so a rotation
     * from it can only add the new key. */
    if (retire && old_idx == set->count) { return FS_ACCESS; }
    unsigned new_idx = set_index(set, rotation->new_pin);
    if (!retire && new_idx == set->count && set->count == TRUST_PINS) { return FS_NO_NODES; }
    rotation->sequence = seq;
    rotation->old_index = old_idx;
    rotation->new_index = new_idx;
    rotation->retire = retire;
    return FS_OK;
}

static enum fs_result rotate_set(struct trust_set *set, const unsigned char *raw, size_t bytes)
{
    struct rotation rotation;
    enum fs_result r = verify_rotation(raw, bytes, set, &rotation);
    if (r != FS_OK) { return r; }
    unsigned old_idx = rotation.old_index, new_idx = rotation.new_index;
    if (rotation.retire) {
        if (new_idx == set->count) {
            copy(set->pins[old_idx], rotation.new_pin, 32);
        } else {
            --set->count;
            if (old_idx != set->count) { copy(set->pins[old_idx], set->pins[set->count], 32); }
            crypto_wipe(set->pins[set->count], 32);
        }
    } else if (new_idx == set->count) {
        copy(set->pins[set->count++], rotation.new_pin, 32);
    }
    set->epoch = rotation.sequence;
    r = save_trust_store(set);
    if (r == FS_OK) { audit_record(UOS_AUDIT_TRUST_ROTATION, 0, 0, (set->epoch << 8) | (rotation.retire ? 3u : 2u)); }
    return r;
}

enum fs_result package_rotate_bytes(const unsigned char *raw, size_t bytes)
{
    enum fs_result r = package_data_writable_volume(NULL);
    if (r != FS_OK) { return r; }
    struct trust_set set;
    r = load_trust(&set);
    if (r == FS_OK) { r = rotate_set(&set, raw, bytes); }
    wipe_set(&set);
    return r;
}
static enum fs_result rotation_read(const char *path, unsigned char raw[PACKAGE_ROTATE_BYTES])
{
    if (!path) { return FS_BAD_ARGUMENT; }
    uint32_t size = 0;
    size_t got = 0;
    enum fs_result r = vfs_file_size(path, &size);
    if (r != FS_OK) { return r; }
    if (size != PACKAGE_ROTATE_BYTES) { return FS_CORRUPT; }
    r = vfs_read(path, 0, raw, PACKAGE_ROTATE_BYTES, &got);
    return r == FS_OK && got != PACKAGE_ROTATE_BYTES ? FS_IO : r;
}
enum fs_result package_rotate_file(const char *path)
{
    unsigned char buf[PACKAGE_ROTATE_BYTES];
    enum fs_result r = rotation_read(path, buf);
    if (r == FS_OK) { r = package_rotate_bytes(buf, sizeof(buf)); }
    crypto_wipe(buf, sizeof(buf));
    return r;
}

enum fs_result package_rotation_stage(const char *source)
{
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    enum fs_result r = package_data_writable_volume(NULL);
    if (r == FS_OK) { r = rotation_read(source, raw); }
    struct trust_set set = {0};
    struct rotation rotation;
    if (r == FS_OK) { r = load_trust(&set); }
    if (r == FS_OK) { r = verify_rotation(raw, sizeof(raw), &set, &rotation); }
    if (r == FS_OK && (!set.persisted || (rotation.retire && rotation.new_index == set.count))) { r = FS_ACCESS; }
    wipe_set(&set);
    if (r != FS_OK) {
        crypto_wipe(raw, sizeof(raw));
        return r;
    }
    vfs_package_edit(true);
    r = vfs_write(rotation_path, raw, sizeof(raw));
    if (r == FS_OK) { r = vfs_data_sync(); }
    vfs_package_edit(false);
    if (r == FS_OK) { audit_record(UOS_AUDIT_TRUST_ROTATION, 0, 0, ((uint64_t)rotation.sequence << 8) | 1); }
    crypto_wipe(raw, sizeof(raw));
    return r;
}

enum fs_result package_rotation_staged(bool commit)
{
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    vfs_package_edit(true);
    enum fs_result r = rotation_read(rotation_path, raw);
    vfs_package_edit(false);
    if (r != FS_OK) { return r; }
    struct trust_set set;
    struct rotation rotation;
    r = load_trust(&set);
    if (r == FS_OK) { r = verify_rotation(raw, sizeof(raw), &set, &rotation); }
    if (r == FS_OK && rotation.retire && rotation.new_index == set.count) { r = FS_ACCESS; }
    if (r == FS_OK && !commit) {
        console_write("Rotation staged epoch=");
        console_u64(rotation.sequence);
        console_write(rotation.retire ? " action=retire\n" : " action=overlap\n");
    } else if (r == FS_OK) {
        r = rotate_set(&set, raw, sizeof(raw));
        if (r == FS_OK) {
            vfs_package_edit(true);
            (void)vfs_remove(rotation_path, false);
            vfs_package_edit(false);
        }
    }
    wipe_set(&set);
    crypto_wipe(raw, sizeof(raw));
    return r;
}
static void print_pin(const unsigned char pin[32], const char *suffix)
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned j = 0; j < 32; ++j) {
        console_putc(hex[pin[j] >> 4]);
        console_putc(hex[pin[j] & 15]);
    }
    console_write(suffix);
}
static void report(enum fs_result r, const char *done)
{
    if (r == FS_ACCESS && BUILTIN_PACKAGE_PINS) {
        console_write("Refused: this kernel has built-in package keys; trust changes only by signed rotation.\n");
        return;
    }
    console_write(r == FS_OK ? done : ramfs_error(r));
    if (r != FS_OK) { console_write("\n"); }
}
bool package_trust_command(const struct app_args *args)
{
    struct trust_set set;
    if (load_trust(&set) != FS_OK) { return false; }
    const char *verb = args->bytes, *text = verb;
    if (!args->count || (args->count == 1 && same(verb, "list"))) {
        for (unsigned i = 0; i < package_trust_builtin_count(); ++i) {
            print_pin(builtin_package_pins[i], " built-in\n");
        }
        if (!set.count && !BUILTIN_PACKAGE_PINS) { console_write("No package signing keys pinned.\n"); }
        for (unsigned i = 0; i < set.count; ++i) { print_pin(set.pins[i], "\n"); }
        if (set.persisted || set.epoch) {
            console_write("Trust store epoch=");
            console_u64(set.epoch);
            console_write(set.persisted ? " persisted=yes\n" : " persisted=no\n");
        }
        if (!BUILTIN_PACKAGE_PINS) {
            console_write("Note: no built-in package key; trust comes from /data or this boot's pkgtrust entries.\n");
        }
        wipe_set(&set);
        return true;
    }
    wipe_set(&set);
    if (args->count == 1 && same(verb, "save")) {
        report(package_trust_update(PACKAGE_TRUST_SAVE, NULL), "Package trust store saved.\n");
        return true;
    }
    if (args->count == 1 && same(verb, "clear")) {
        report(package_trust_update(PACKAGE_TRUST_CLEAR, NULL), "Package key pin cleared.\n");
        return true;
    }
    bool add = args->count == 2 && same(verb, "add"), drop = args->count == 2 && same(verb, "drop");
    if (add || drop) {
        text = args->bytes + args->offset[1];
    } else if (args->count != 1) {
        return false;
    }
    unsigned char pin[32];
    if (!trust_parse_digest(text, pin)) { return false; }
    if (drop) {
        enum fs_result r = package_trust_update(PACKAGE_TRUST_DROP, pin);
        if (r == FS_NOT_FOUND) {
            console_write("Package signing key was not pinned.\n");
            return true;
        }
        if (r == FS_ACCESS && builtin_pin(pin)) {
            console_write("Built-in package keys cannot be removed.\n");
            return true;
        }
        report(r, "Package signing key removed.\n");
    } else {
        enum fs_result r = package_trust_update(add ? PACKAGE_TRUST_ADD : PACKAGE_TRUST_SET, pin);
        if (r == FS_NO_NODES) {
            console_write("Package trust store is full.\n");
            return true;
        }
        report(r, "Package signing key pinned.\n");
    }
    return true;
}
