#include "accounts.h"
#include "app_args.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "rng200.h"
#include "vfs.h"
#include "process.h"
#include "keyring.h"
#include "security_audit.h"
#include <string.h>

enum { ACCOUNT_LIMIT = 8, ACCOUNT_DISABLED = 1 };
static const char path[] = "/data/.passwd";
struct record {
    char name[UOS_ACCOUNT_NAME];
    uint32_t uid, gid, capabilities, reserved;
    unsigned char salt[16], digest[32];
};
struct database {
    char magic[8];
    struct record records[ACCOUNT_LIMIT];
};
_Static_assert(sizeof(struct record) == 88, "account database record layout");
static uint64_t next_attempt;
static const char homes[] = "/data/home";
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool accounts_name_valid(const char *s)
{
    unsigned i = 0;
    for (; i < UOS_ACCOUNT_NAME && s[i]; ++i) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || c == '_' || (i && c >= '0' && c <= '9'))) { return false; }
    }
    return i && i < UOS_ACCOUNT_NAME;
}

static bool load(struct database *db, bool allow_empty)
{
    size_t bytes = 0;
    unsigned uid, gid;
    fs_get_identity(&uid, &gid);
    vfs_identity(0, 0);
    vfs_account_edit(true);
    enum fs_result result = vfs_read(path, 0, db, sizeof(*db), &bytes);
    uint32_t file_bytes = 0;
    if (result == FS_OK) { result = vfs_file_size(path, &file_bytes); }
    vfs_account_edit(false);
    vfs_identity(uid, gid);
    if (result == FS_NOT_FOUND && allow_empty) {
        *db = (struct database){.magic = {'O', 'U', 'R', 'O', 'S', 'A', 'C', '1'}};
        return true;
    }
    if (result != FS_OK || file_bytes != sizeof(*db) || bytes != sizeof(*db) ||
        !crypto_equal(db->magic, "OUROSAC1", 8)) {
        return false;
    }
    for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
        const struct record *r = &db->records[i];
        if (!r->name[0]) {
            if (!crypto_equal(r, &(struct record){0}, sizeof(*r))) { return false; }
            continue;
        }
        if (!accounts_name_valid(r->name) || !r->uid || !r->gid || r->reserved & ~ACCOUNT_DISABLED ||
            r->capabilities & ~UOS_POLICY_ALL) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (same(r->name, db->records[j].name) || r->uid == db->records[j].uid) { return false; }
        }
    }
    return true;
}

bool accounts_empty(void)
{
    struct database db;
    bool empty = load(&db, true);
    if (empty) {
        for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
            if (db.records[i].uid) {
                empty = false;
                break;
            }
        }
    }
    crypto_wipe(&db, sizeof(db));
    return empty;
}

bool accounts_authenticate(const char *username, const void *pass, size_t bytes, struct uos_credentials *out)
{
    uint64_t now = timer_ticks(), hz = timer_frequency();
    if (!hz || now < next_attempt || !out || !accounts_name_valid(username)) { return false; }
    next_attempt = now + hz;
    struct database db;
    unsigned char digest[32], dummy[16] = {0};
    const struct record *match = NULL;
    if (load(&db, false)) {
        for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
            if (same(username, db.records[i].name)) {
                match = &db.records[i];
                break;
            }
        }
    }
    bool ok = account_password_hash(pass, bytes, match ? match->salt : dummy, digest) && match &&
        crypto_equal(digest, match->digest, sizeof(digest)) && !(match->reserved & ACCOUNT_DISABLED);
    if (ok) {
        *out = (struct uos_credentials){.uid = match->uid, .gid = match->gid, .capabilities = match->capabilities};
    }
    crypto_wipe(digest, sizeof(digest));
    crypto_wipe(&db, sizeof(db));
    return ok;
}

bool accounts_lookup(const char *username, struct uos_credentials *out)
{
    struct database db = {0};
    bool found = false;
    if (accounts_name_valid(username) && load(&db, false)) {
        for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
            const struct record *r = &db.records[i];
            if (!same(r->name, username) || (r->reserved & ACCOUNT_DISABLED)) { continue; }
            *out = (struct uos_credentials){.uid = r->uid, .gid = r->gid, .capabilities = r->capabilities};
            found = true;
            break;
        }
    }
    crypto_wipe(&db, sizeof(db));
    return found;
}

bool accounts_uid_enabled(unsigned uid)
{
    if (!uid || !vfs_data_mounted()) { return true; }
    struct database db;
    bool enabled = load(&db, true);
    if (enabled) {
        /* Numeric service identities may exist without a login account. */
        for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
            if (db.records[i].uid == uid) {
                enabled = !(db.records[i].reserved & ACCOUNT_DISABLED);
                break;
            }
        }
    }
    crypto_wipe(&db, sizeof(db));
    return enabled;
}

static void home_path(char *out, const char *name)
{
    memcpy(out, homes, sizeof(homes) - 1);
    out += sizeof(homes) - 1;
    *out++ = '/';
    while (*name) { *out++ = *name++; }
    *out = 0;
}

static bool private_home(const char *home, unsigned uid, unsigned gid)
{
    struct fs_metadata metadata;
    return vfs_metadata(home, &metadata) == FS_OK && (metadata.mode & (FS_MODE_TYPE | 0777)) == (FS_MODE_DIR | 0700) &&
        metadata.uid == uid && metadata.gid == gid;
}

bool accounts_home(unsigned uid, unsigned gid, char *home)
{
    if (!uid || !vfs_data_ownership()) { return false; }
    struct database db;
    bool ok = false;
    if (load(&db, false)) {
        for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
            const struct record *r = &db.records[i];
            if (r->uid != uid || r->gid != gid) { continue; }
            home_path(home, r->name);
            unsigned prev_uid, prev_gid;
            fs_get_identity(&prev_uid, &prev_gid);
            vfs_identity(0, 0);
            ok = private_home(home, uid, gid);
            vfs_identity(prev_uid, prev_gid);
            break;
        }
    }
    crypto_wipe(&db, sizeof(db));
    return ok;
}

static bool create_home(const char *name, unsigned uid, unsigned gid)
{
    char home[RAMFS_PATH_MAX];
    if (!vfs_data_ownership()) { return false; }
    enum fs_result result = vfs_mkdir(homes);
    if (result == FS_OK && vfs_chmod(homes, 0755) != FS_OK) { return false; }
    struct fs_metadata parent;
    if ((result != FS_OK && result != FS_EXISTS) || vfs_metadata(homes, &parent) != FS_OK || parent.uid ||
        (parent.mode & (FS_MODE_TYPE | 0777)) != (FS_MODE_DIR | 0755)) {
        return false;
    }
    home_path(home, name);
    result = vfs_mkdir(home);
    if (result == FS_EXISTS) { return private_home(home, uid, gid); }
    if (result != FS_OK) { return false; }
    if (vfs_chmod(home, 0700) == FS_OK && vfs_chown(home, uid, gid) == FS_OK && private_home(home, uid, gid)) {
        return true;
    }
    (void)vfs_remove(home, true);
    return false;
}

static bool new_password(struct record *slot)
{
    unsigned char pass[UOS_PASSWORD_MAX], confirm[UOS_PASSWORD_MAX];
    size_t bytes = 0, again = 0;
    bool ok = false;
    if (platform_random_bytes(slot->salt, sizeof(slot->salt)) == BLOCK_OK) {
        console_write("New account password: ");
        bool first = console_read_secret(pass, sizeof(pass), &bytes);
        console_write(first ? "\nRepeat password: " : "\n");
        bool second = first && console_read_secret(confirm, sizeof(confirm), &again);
        if (first) { console_write("\n"); }
        ok = first && second && bytes >= 8 && bytes == again && crypto_equal(pass, confirm, bytes) &&
            account_password_hash(pass, bytes, slot->salt, slot->digest);
    }
    crypto_wipe(pass, sizeof(pass));
    crypto_wipe(confirm, sizeof(confirm));
    return ok;
}

static bool account_manage(const char *line)
{
    static const char *const verbs[] = {"accountpasswd", "accountdisable", "accountenable", "accountrevoke"};
    unsigned action = 0;
    for (; action < sizeof(verbs) / sizeof(*verbs); ++action) {
        const char *p = line, *v = verbs[action];
        while (*v && *v == *p) {
            ++v;
            ++p;
        }
        if (!*v && (!*p || *p == ' ')) { break; }
    }
    if (action == sizeof(verbs) / sizeof(*verbs)) { return false; }
    struct app_args args;
    struct database db;
    if (!app_args_parse(line, &args) || args.count != 2 || !accounts_name_valid(args.bytes + args.offset[1])) {
        console_write("Account operation refused.\n");
        return true;
    }
    if (!load(&db, false)) {
        crypto_wipe(&db, sizeof(db));
        console_write("Account operation refused.\n");
        return true;
    }
    struct record *slot = NULL;
    for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
        if (same(db.records[i].name, args.bytes + args.offset[1])) {
            slot = &db.records[i];
            break;
        }
    }
    bool ok = slot != NULL;
    if (ok && action == 0) { ok = new_password(slot); }
    if (ok && action == 1) { slot->reserved |= ACCOUNT_DISABLED; }
    if (ok && action == 2) { slot->reserved &= ~ACCOUNT_DISABLED; }
    if (ok && action != 3) {
        vfs_account_edit(true);
        ok = vfs_write(path, &db, sizeof(db)) == FS_OK && vfs_data_sync() == FS_OK;
        vfs_account_edit(false);
    }
    if (ok) {
        unsigned revoked = 0;
        if (action != 2) {
            revoked = process_revoke_uid(slot->uid);
            keyring_drop_uid(slot->uid);
        }
        audit_record(UOS_AUDIT_ACCOUNT, 0, slot->uid, ((uint64_t)(action + 1) << 32) | revoked);
    }
    crypto_wipe(&db, sizeof(db));
    console_write(ok ? "Account operation complete.\n" : "Account operation refused.\n");
    return true;
}

bool accounts_command(const char *line)
{
    if (account_manage(line)) { return true; }
    static const char provision[] = "accounthome ";
    unsigned prefix = 0;
    while (provision[prefix] && line[prefix] == provision[prefix]) { ++prefix; }
    if (!provision[prefix]) {
        const char *name = line + sizeof(provision) - 1;
        struct uos_credentials account;
        bool ok =
            accounts_lookup(name, &account) && create_home(name, account.uid, account.gid) && vfs_data_sync() == FS_OK;
        console_write(ok ? "Account home ready.\n" : "Account home unavailable.\n");
        return true;
    }
    const char *verb = "accountadd", *end = line;
    while (*verb && *verb == *end) {
        ++verb;
        ++end;
    }
    if (*verb || (*end && *end != ' ')) { return false; }
    struct app_args args;
    unsigned uid, gid, capabilities;
    if (!app_args_parse(line, &args) || args.count != 5 || !accounts_name_valid(args.bytes + args.offset[1]) ||
        !app_args_uint(args.bytes + args.offset[2], UINT32_MAX, &uid) || !uid ||
        !app_args_uint(args.bytes + args.offset[3], UINT32_MAX, &gid) || !gid ||
        !app_args_uint(args.bytes + args.offset[4], UOS_POLICY_ALL, &capabilities)) {
        console_write("Usage: accountadd NAME UID GID CAPABILITY_MASK\n");
        return true;
    }
    struct database db;
    if (!vfs_data_mounted() || !load(&db, true)) {
        console_write("Account database unavailable or invalid.\n");
        return true;
    }
    const char *name = args.bytes + args.offset[1];
    struct record *slot = NULL;
    for (unsigned i = 0; i < ACCOUNT_LIMIT; ++i) {
        struct record *r = &db.records[i];
        if (!r->name[0] && !slot) { slot = r; }
        if (r->uid == uid || same(r->name, name)) {
            crypto_wipe(&db, sizeof(db));
            console_write("Account name or UID already in use.\n");
            return true;
        }
    }
    bool ok = false;
    if (slot && new_password(slot)) {
        for (unsigned i = 0; name[i]; ++i) { slot->name[i] = name[i]; }
        slot->uid = uid;
        slot->gid = gid;
        slot->capabilities = capabilities;
        vfs_account_edit(true);
        ok = (!vfs_data_ownership() || create_home(name, uid, gid)) && vfs_write(path, &db, sizeof(db)) == FS_OK &&
            vfs_data_sync() == FS_OK;
        vfs_account_edit(false);
    }
    crypto_wipe(&db, sizeof(db));
    console_write(ok ? "Account added.\n" : "Account creation failed.\n");
    return true;
}
