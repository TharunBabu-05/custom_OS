#include "native_dev.h"
#include "btree.h"

struct database {
    struct btree_data tree;
    unsigned char image[BTREE_IMAGE_BYTES];
    char path[DEV_PATH], lock[DEV_PATH];
    int64_t lease;
    bool transaction, dirty;
};

static bool load(struct database *db)
{
    struct uos_file_metadata info;
    int64_t status = uos_vfs_control(UOS_VFS_LSTAT, db->path, (uintptr_t)&info, 0);
    if (status == UOS_ENOENT) {
        db->tree.count = 0;
        db->tree.generation = 0;
        return true;
    }
    size_t bytes;
    return !status && (info.mode & 0170000) == 0100000 && info.links == 1 &&
        dev_read(db->path, db->image, sizeof(db->image), &bytes) && btree_decode(db->image, bytes, &db->tree);
}

static void rollback(struct database *db)
{
    if (db->lease >= 0) { (void)uos_close(db->lease); }
    db->lease = -1;
    db->transaction = false;
    db->dirty = false;
}

static bool begin(struct database *db)
{
    if (db->transaction) {
        uos_puts("ukv: transaction already active\n");
        return false;
    }
    db->lease = uos_open(db->lock, UOS_WRITE | UOS_CREATE);
    if (db->lease < 0) {
        uos_puts("ukv: cannot acquire writer lease\n");
        return false;
    }
    if (!load(db)) {
        rollback(db);
        uos_puts("ukv: cannot open or validate database\n");
        return false;
    }
    db->transaction = true;
    return true;
}

static bool commit(struct database *db)
{
    if (!db->transaction) {
        uos_puts("ukv: no transaction active\n");
        return false;
    }
    if (!db->dirty) {
        rollback(db);
        return true;
    }
    if (db->tree.generation == UINT64_MAX) {
        uos_puts("ukv: generation limit reached\n");
        return false;
    }
    ++db->tree.generation;
    size_t size = btree_encode(&db->tree, db->image, sizeof(db->image));
    bool published = size && uos_replace(db->path, db->image, size) == (int64_t)size;
    bool durable = published && uos_sync() == 0;
    if (durable) {
        printf("ukv: committed generation %llu\n", (unsigned long long)db->tree.generation);
    } else {
        uos_puts("ukv: commit failed; reopen to check the durable generation\n");
    }
    rollback(db);
    return durable;
}

static bool query(struct database *db, const char *key)
{
    if (!db->transaction && !load(db)) {
        uos_puts("ukv: cannot open or validate database\n");
        return false;
    }
    if (key) {
        const char *value = db->transaction ? btree_get(&db->tree, key)
            : db->tree.generation           ? btree_search(db->image, key)
                                            : NULL;
        if (!value) {
            uos_puts("ukv: key not found\n");
            return false;
        }
        printf("%s\n", value);
    } else {
        for (unsigned i = 0; i < db->tree.count; ++i) {
            printf("%s\t%s\n", db->tree.records[i].key, db->tree.records[i].value);
        }
    }
    return true;
}

static bool mutate(struct database *db, const char *key, const char *value)
{
    bool automatic = !db->transaction;
    if (automatic && !begin(db)) { return false; }
    bool ok = value ? btree_put(&db->tree, key, value) : btree_delete(&db->tree, key);
    if (!ok) {
        if (automatic) { rollback(db); }
        uos_puts("ukv: invalid entry, missing key, or database full\n");
        return false;
    }
    db->dirty = true;
    return !automatic || commit(db);
}

static bool command(struct database *db, const struct app_args *args, bool *quit)
{
    unsigned n = args->count;
    const char *cmd = args->bytes + args->offset[0];
    const char *key = args->bytes + args->offset[1], *value = args->bytes + args->offset[2];
    if (!n) { return true; }
    if (n == 1) {
        if (!strcmp(cmd, "list")) { return query(db, NULL); }
        if (!strcmp(cmd, "begin")) { return begin(db); }
        if (!strcmp(cmd, "commit")) { return commit(db); }
        if (!strcmp(cmd, "rollback")) {
            rollback(db);
            return true;
        }
        if (!strcmp(cmd, "quit")) {
            *quit = true;
            return true;
        }
    }
    if (n == 2 && !strcmp(cmd, "get")) { return query(db, key); }
    if (n == 2 && !strcmp(cmd, "del")) { return mutate(db, key, NULL); }
    if (n == 3 && !strcmp(cmd, "put")) { return mutate(db, key, value); }
    uos_puts("ukv: begin | commit | rollback | get KEY | put KEY VALUE | del KEY | list | quit\n");
    return n == 1 && !strcmp(cmd, "help");
}

int app_main(void)
{
    static struct database db;
    db.lease = -1;
    unsigned argc = uos_argc();
    if (argc < 2 || uos_arg(1, db.path, sizeof(db.path)) <= 0 || !dev_data_path(db.path) ||
        strlen(db.path) + sizeof(".kvlock") > sizeof(db.lock)) {
        uos_puts("Usage: ukv /data/DATABASE [get KEY | put KEY VALUE | del KEY | list]\n");
        return 2;
    }
    (void)snprintf(db.lock, sizeof(db.lock), "%s.kvlock", db.path);
    struct app_args args = {0};
    bool quit = false, ok = true;
    if (argc > 2) {
        for (unsigned i = 2; i < argc; ++i) {
            char text[DEV_PATH];
            if (uos_arg(i, text, sizeof(text)) < 0 || !dev_args_add(&args, text)) { return 2; }
        }
        ok = command(&db, &args, &quit) && !db.transaction;
    } else {
        char line[128];
        uos_puts("ukv: transaction shell. Type help for commands.\n");
        while (!quit) {
            uos_puts("ukv> ");
            int64_t count = uos_readline(line, sizeof(line));
            if (count == UOS_EOF || count == UOS_EINTR) { break; }
            if (count == UOS_ERROR) {
                uos_puts("ukv: input rejected\n");
                continue;
            }
            if (count < 0) {
                uos_puts("ukv: interactive input is unavailable\n");
                ok = false;
                break;
            }
            if (!count) { continue; }
            if (!app_args_parse(line, &args)) {
                uos_puts("ukv: malformed command\n");
                continue;
            }
            (void)command(&db, &args, &quit);
        }
    }
    rollback(&db);
    return ok ? 0 : 1;
}
