#include "keyring.h"
#include "aes.h"
#include "app_args.h"
#include "console.h"
#include "crypto.h"
#include "ecdsa.h"
#include "p256.h"
#include "rng200.h"
#include "user_abi.h"
#include "vfs.h"
#include <string.h>

enum { KEYS = 24, UID_KEYS = 6 };
struct key {
    uint64_t id, owner;
    uint32_t uid, type;
    char name[UOS_KEY_NAME];
    unsigned char secret[32];
};
static struct key keys[KEYS];
static struct aes256_xts disk_key;
static uint64_t serial;
static uint64_t generated, imported, removed, cleanup, entropy_denied;

static bool good_name(const char *s)
{
    for (unsigned i = 0; i < UOS_KEY_NAME; ++i) {
        unsigned char ch = s[i];
        if (!ch) { return i != 0; }
        if ((ch < 'a' || ch > 'z') && (ch < 'A' || ch > 'Z') && (ch < '0' || ch > '9') && ch != '_' && ch != '-' &&
            ch != '.') {
            return false;
        }
    }
    return false;
}

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static unsigned hex_digit(unsigned char ch)
{
    if (ch >= '0' && ch <= '9') { return ch - '0'; }
    if (ch >= 'a' && ch <= 'f') { return ch - 'a' + 10; }
    if (ch >= 'A' && ch <= 'F') { return ch - 'A' + 10; }
    return 16;
}

static bool entered_secret(unsigned char key[32])
{
    unsigned char encoded[65];
    size_t used = 0;
    console_write("Enter the 64 hex digits of the P-256 private scalar (input hidden):\n");
    bool ok = console_read_secret(encoded, sizeof(encoded), &used) && used == 64;
    if (ok) {
        for (unsigned i = 0; i < 32; ++i) {
            unsigned high = hex_digit(encoded[2 * i]), low = hex_digit(encoded[2 * i + 1]);
            ok &= high < 16 && low < 16;
            key[i] = (unsigned char)(high << 4 | low);
        }
    }
    crypto_wipe(encoded, sizeof(encoded));
    return ok;
}

static bool visible(struct key_identity who, const struct key *key)
{ return key->id && key->uid == who.uid && (key->owner ? key->owner == who.owner : !who.private_only); }

static struct key *lookup(struct key_identity who, uint64_t id)
{
    for (unsigned i = 0; id && i < KEYS; ++i) {
        if (keys[i].id == id && visible(who, &keys[i])) { return &keys[i]; }
    }
    return NULL;
}

int64_t keyring_find(struct key_identity who, const char name[UOS_KEY_NAME])
{
    if (!good_name(name)) { return UOS_ERROR; }
    uint64_t shared = 0;
    for (unsigned i = 0; i < KEYS; ++i) {
        const struct key *k = &keys[i];
        if (!visible(who, k) || !equal(k->name, name)) { continue; }
        if (k->owner) { return (int64_t)k->id; }
        shared = k->id;
    }
    return shared ? (int64_t)shared : UOS_ENOENT;
}

static bool random_key(unsigned char key[32], bool scalar)
{
    for (unsigned i = 0; i < 8; ++i) {
        if (platform_random_bytes(key, 32) != BLOCK_OK) { break; }
        if (!scalar || p256_scalar_valid(key)) { return true; }
    }
    crypto_wipe(key, 32);
    return false;
}

int64_t keyring_add(struct key_identity who, const struct uos_key_spec *spec, bool generate)
{
    bool scalar = spec->type == UOS_KEY_P256;
    if ((!scalar && spec->type != UOS_KEY_HMAC) || !good_name(spec->name) ||
        (spec->scope != UOS_KEY_PROCESS && spec->scope != UOS_KEY_UID) ||
        (!who.owner && spec->scope == UOS_KEY_PROCESS)) {
        return UOS_ERROR;
    }
    if (who.private_only && spec->scope == UOS_KEY_UID) { return UOS_EACCES; }
    uint64_t owner = spec->scope == UOS_KEY_PROCESS ? who.owner : 0;
    struct key *slot = NULL;
    unsigned charged = 0;
    for (unsigned i = 0; i < KEYS; ++i) {
        struct key *k = &keys[i];
        if (!k->id) {
            if (!slot) { slot = k; }
            continue;
        }
        if (k->uid != who.uid) { continue; }
        ++charged;
        if (k->owner == owner && equal(k->name, spec->name)) { return UOS_EEXIST; }
    }
    if (!slot || charged >= UID_KEYS || serial == INT64_MAX) { return UOS_ENOSPC; }
    if (generate) {
        if (!random_key(slot->secret, scalar)) {
            ++entropy_denied;
            return UOS_EAGAIN;
        }
    } else {
        if (scalar && !p256_scalar_valid(spec->secret)) { return UOS_ERROR; }
        memcpy(slot->secret, spec->secret, sizeof(slot->secret));
    }
    memcpy(slot->name, spec->name, sizeof(slot->name));
    slot->type = spec->type;
    slot->owner = owner;
    slot->uid = who.uid;
    slot->id = ++serial;
    if (generate) {
        ++generated;
    } else {
        ++imported;
    }
    return (int64_t)slot->id;
}

int64_t keyring_prepare(struct key_identity who, uint64_t id, const unsigned char hash[32], struct keyring_job *job)
{
    const struct key *key = lookup(who, id);
    if (!key || key->type != UOS_KEY_P256) { return UOS_ENOENT; }
    *job = (struct keyring_job){.sign = hash != NULL};
    if (hash) {
        if (!random_key(job->nonce, true)) {
            ++entropy_denied;
            crypto_wipe(job, sizeof(*job));
            return UOS_EAGAIN;
        }
        for (unsigned i = 0; i < 32; ++i) { job->hash[i] = hash[i]; }
    }
    for (unsigned i = 0; i < 32; ++i) { job->secret[i] = key->secret[i]; }
    return 0;
}

void keyring_run(void *argument)
{
    struct keyring_job *job = argument;
    if (job->sign) {
        job->bytes = ecdsa_p256_sign(job->secret, job->nonce, job->hash, job->output);
        job->ok = job->bytes != 0;
    } else {
        p256_generator(job->output);
        job->ok = p256_multiply(job->secret, job->output, job->output);
        job->bytes = job->ok ? 64 : 0;
    }
    crypto_wipe(job->secret, sizeof(job->secret));
    crypto_wipe(job->nonce, sizeof(job->nonce));
}

int64_t keyring_public(struct key_identity who, uint64_t id, unsigned char out[64])
{
    struct keyring_job job;
    int64_t result = keyring_prepare(who, id, NULL, &job);
    if (result) { return result; }
    keyring_run(&job);
    for (unsigned i = 0; i < 64; ++i) { out[i] = job.output[i]; }
    result = job.ok ? 0 : UOS_ERROR;
    crypto_wipe(&job, sizeof(job));
    return result;
}

int64_t keyring_sign(struct key_identity who, uint64_t id, const unsigned char hash[32], unsigned char der[72])
{
    struct keyring_job job;
    int64_t result = keyring_prepare(who, id, hash, &job);
    if (result) { return result; }
    keyring_run(&job);
    for (unsigned i = 0; i < job.bytes; ++i) { der[i] = job.output[i]; }
    result = job.ok ? (int64_t)job.bytes : UOS_EAGAIN;
    crypto_wipe(&job, sizeof(job));
    return result;
}

int64_t keyring_mac(struct key_identity who, uint64_t id, const void *message, size_t bytes, unsigned char out[32])
{
    const struct key *key = lookup(who, id);
    if (!key || key->type != UOS_KEY_HMAC) { return UOS_ENOENT; }
    struct crypto_span span = {message, bytes};
    return hmac_sha256(key->secret, sizeof(key->secret), &span, 1, out) ? 0 : UOS_ERROR;
}

int64_t keyring_revoke(struct key_identity who, uint64_t id)
{
    struct key *key = lookup(who, id);
    if (!key) { return UOS_ENOENT; }
    crypto_wipe(key, sizeof(*key));
    ++removed;
    return 0;
}

void keyring_drop(uint64_t owner)
{
    if (owner) {
        for (unsigned i = 0; i < KEYS; ++i) {
            if (keys[i].owner == owner) {
                crypto_wipe(&keys[i], sizeof(keys[i]));
                ++cleanup;
            }
        }
    }
}

void keyring_drop_uid(unsigned uid)
{
    if (!uid) { return; }
    for (unsigned i = 0; i < KEYS; ++i) {
        if (keys[i].id && keys[i].uid == uid) {
            crypto_wipe(&keys[i], sizeof(keys[i]));
            ++cleanup;
        }
    }
}

struct aes256_xts *keyring_disk_buffer(void) { return &disk_key; }
void keyring_disk_clear(void) { crypto_wipe(&disk_key, sizeof(disk_key)); }

bool keyring_command(const char *line)
{
    if (equal(line, "keyinfo")) {
        unsigned live = 0, private = 0;
        for (unsigned i = 0; i < KEYS; ++i) {
            if (keys[i].id) {
                ++live;
              private
                += keys[i].owner != 0;
            }
        }
        console_write("Keyring live=");
        console_u64(live);
        console_write(" process=");
        console_u64(private);
        console_write(" created=");
        console_u64(generated);
        console_write(" imported=");
        console_u64(imported);
        console_write(" revoked=");
        console_u64(removed);
        console_write(" cleaned=");
        console_u64(cleanup);
        console_write(" entropy_denials=");
        console_u64(entropy_denied);
        console_write("\n");
        return true;
    }
    const char *forget = "keyforget ", *arg = line;
    while (*forget && *forget == *arg) {
        ++forget;
        ++arg;
    }
    if (!*forget) {
        char name[UOS_KEY_NAME] = {0};
        unsigned n = 0;
        while (n < sizeof(name) && arg[n]) {
            name[n] = arg[n];
            ++n;
        }
        int64_t id = keyring_find((struct key_identity){0}, name);
        console_write(
            id > 0 && !keyring_revoke((struct key_identity){0}, (uint64_t)id) ? "Key revoked.\n"
                                                                              : "Key revoke refused.\n");
        return true;
    }
    const char *prefix = "keyload";
    unsigned i = 0;
    while (prefix[i] && prefix[i] == line[i]) { ++i; }
    if (prefix[i] || (line[i] && line[i] != ' ')) { return false; }
    struct app_args a;
    if (!app_args_parse(line, &a) || (a.count != 2 && a.count != 3)) {
        console_write("keyload NAME [PATH]    import a P-256 key for UID 0\n");
        return true;
    }
    struct uos_key_spec spec = {.type = UOS_KEY_P256, .scope = UOS_KEY_UID};
    const char *name = a.bytes + a.offset[1];
    for (i = 0; i < sizeof(spec.name) && name[i]; ++i) { spec.name[i] = name[i]; }
    bool ok = good_name(spec.name);
    if (ok && a.count == 2) {
        ok = entered_secret(spec.secret);
    } else if (ok) {
        char path[RAMFS_PATH_MAX];
        bool dir;
        uint32_t bytes;
        size_t got;
        ok = vfs_resolve("/", a.bytes + a.offset[2], path, &dir) == FS_OK && !dir &&
            vfs_file_size(path, &bytes) == FS_OK && bytes == sizeof(spec.secret) &&
            vfs_read(path, 0, spec.secret, sizeof(spec.secret), &got) == FS_OK && got == sizeof(spec.secret);
    }
    ok = ok && keyring_add((struct key_identity){0}, &spec, false) > 0;
    crypto_wipe(&spec, sizeof(spec));
    console_write(ok ? "P-256 key loaded for UID 0.\n" : "Key load refused.\n");
    return true;
}
