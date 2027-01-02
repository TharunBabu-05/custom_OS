/* usync's decisions (task 709) on in-memory trees. Each plan is checked
 * against the actions a one-way sync must take by construction; after a
 * real run the target must equal the source and a second run must do
 * nothing. Digests and path normalisation match Python's hashlib and
 * posixpath.normpath. */
#include "sync_plan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NODES = 4096 };
struct node {
    bool live;
    enum sp_side side;
    unsigned kind;
    char path[2 * SP_PATH_BYTES];
    unsigned char *data;
    size_t bytes;
};
static struct node nodes[NODES];
static unsigned node_count;
static unsigned long reads, read_bytes;
static bool dry, refuse_mkdir;
static char log_text[1 << 16];
static size_t log_used;

static struct node *find(enum sp_side side, const char *path)
{
    for (unsigned i = 0; i < node_count; ++i) {
        if (nodes[i].live && nodes[i].side == side && !strcmp(nodes[i].path, path)) { return &nodes[i]; }
    }
    return NULL;
}

static void put(enum sp_side side, const char *path, unsigned kind, const void *data, size_t bytes)
{
    struct node *n = find(side, path);
    if (!n) {
        if (node_count == NODES) {
            puts("node table full");
            exit(2);
        }
        n = &nodes[node_count++];
    } else {
        free(n->data);
    }
    *n = (struct node){true, side, kind, "", NULL, bytes};
    snprintf(n->path, sizeof(n->path), "%s", path);
    if (kind == SP_FILE) {
        n->data = malloc(bytes ? bytes : 1);
        if (bytes) { memcpy(n->data, data, bytes); }
    }
}
static void dir(enum sp_side side, const char *path) { put(side, path, SP_DIRECTORY, NULL, 0); }
static void text(enum sp_side side, const char *path, const char *data)
{ put(side, path, SP_FILE, data, strlen(data)); }

static void reset(void)
{
    for (unsigned i = 0; i < node_count; ++i) { free(nodes[i].data); }
    node_count = 0;
    log_used = 0;
    log_text[0] = 0;
    reads = read_bytes = 0;
    dry = refuse_mkdir = false;
}

static bool parent_is(const char *path, const char *parent)
{
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 0;
    return *path && strlen(parent) == n && !strncmp(path, parent, n);
}

static void fill(struct sp_entry *entry, const struct node *n)
{
    const char *slash = strrchr(n->path, '/');
    snprintf(entry->name, sizeof(entry->name), "%s", slash ? slash + 1 : n->path);
    entry->kind = n->kind;
    entry->bytes = n->bytes;
}

static int mem_stat(void *context, enum sp_side side, const char *path, struct sp_entry *entry)
{
    (void)context;
    const struct node *n = find(side, path);
    if (!n) {
        *entry = (struct sp_entry){0, SP_MISSING, ""};
        return 0;
    }
    fill(entry, n);
    return 0;
}

static int mem_list(void *context, enum sp_side side, const char *path, unsigned index, struct sp_entry *entry)
{
    (void)context;
    const struct node *self = find(side, path);
    if (!self || self->kind != SP_DIRECTORY) { return -1; }
    for (unsigned i = 0; i < node_count; ++i) {
        if (nodes[i].live && nodes[i].side == side && parent_is(nodes[i].path, path) && !index--) {
            fill(entry, &nodes[i]);
            return 1;
        }
    }
    return 0;
}

static int64_t
mem_read(void *context, enum sp_side side, const char *path, uint64_t offset, void *buffer, size_t capacity)
{
    (void)context;
    const struct node *n = find(side, path);
    if (!n || n->kind != SP_FILE) { return -1; }
    if (offset >= n->bytes) { return 0; }
    size_t count = n->bytes - offset < capacity ? n->bytes - (size_t)offset : capacity;
    memcpy(buffer, n->data + offset, count);
    ++reads;
    read_bytes += count;
    return (int64_t)count;
}

static bool has_children(enum sp_side side, const char *path)
{
    for (unsigned i = 0; i < node_count; ++i) {
        if (nodes[i].live && nodes[i].side == side && parent_is(nodes[i].path, path)) { return true; }
    }
    return false;
}

static bool mem_act(void *context, enum sp_action action, const char *path, const struct sp_entry *entry)
{
    (void)context;
    (void)entry;
    static const char *const verbs[] = {"mkdir", "copy", "update", "delete", "rmdir", "conflict"};
    log_used += (size_t)snprintf(
        log_text + log_used, sizeof(log_text) - log_used, "%s %s\n", verbs[action], *path ? path : ".");
    if (action == SP_MKDIR && refuse_mkdir) { return false; }
    if (dry || action == SP_CONFLICT) { return true; }
    struct node *target = find(SP_TARGET, path);
    const struct node *source = find(SP_SOURCE, path);
    switch (action) {
        case SP_MKDIR:
            if (target) { return false; }
            dir(SP_TARGET, path);
            return true;
        case SP_COPY:
        case SP_UPDATE:
            if ((action == SP_COPY) != !target || !source) { return false; }
            put(SP_TARGET, path, SP_FILE, source->data, source->bytes);
            return true;
        case SP_DELETE:
        case SP_RMDIR:
            /* A directory must already be empty, so removal is post-order. */
            if (!target || (action == SP_RMDIR) != (target->kind == SP_DIRECTORY) || has_children(SP_TARGET, path)) {
                return false;
            }
            target->live = false;
            return true;
        default: return false;
    }
}

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static struct sp_sync sync_state;
static enum sp_result run(bool delete_extra)
{
    const struct sp_source source = {mem_stat, mem_list, mem_read, mem_act, NULL};
    const struct sp_options options = {delete_extra};
    log_used = 0;
    log_text[0] = 0;
    sp_init(&sync_state, &options, &source);
    return sp_run(&sync_state);
}

static void plan(const char *name, bool delete_extra, const char *expected)
{
    enum sp_result result = run(delete_extra);
    bool ok = result == SP_OK && !strcmp(log_text, expected);
    check(name, ok);
    if (!ok) { printf("  result %d, got:\n%s  expected:\n%s", result, log_text, expected); }
}

/* Whether the target holds exactly the source's names, kinds and bytes. */
static bool mirrored(void)
{
    unsigned sources = 0, targets = 0;
    for (unsigned i = 0; i < node_count; ++i) {
        if (!nodes[i].live) { continue; }
        if (nodes[i].side == SP_TARGET) {
            ++targets;
            continue;
        }
        ++sources;
        const struct node *t = find(SP_TARGET, nodes[i].path);
        if (!t || t->kind != nodes[i].kind || t->bytes != nodes[i].bytes ||
            (t->bytes && memcmp(t->data, nodes[i].data, t->bytes))) {
            return false;
        }
    }
    return sources == targets;
}

static bool totals(
    unsigned long made, unsigned long copied, unsigned long updated, unsigned long deleted, unsigned long unchanged,
    unsigned long conflicts)
{
    const struct sp_totals *t = &sync_state.totals;
    return t->made == made && t->copied == copied && t->updated == updated && t->deleted == deleted &&
        t->unchanged == unchanged && t->conflicts == conflicts;
}

static void source_tree(void)
{
    dir(SP_SOURCE, "");
    text(SP_SOURCE, "b.txt", "bravo");
    dir(SP_SOURCE, "docs");
    text(SP_SOURCE, "docs/readme", "read me\n");
    dir(SP_SOURCE, "docs/deep");
    text(SP_SOURCE, "docs/deep/z", "");
    text(SP_SOURCE, "a.txt", "alpha");
    text(SP_SOURCE, ".hidden", "h");
}

static uint64_t rng_state;
static unsigned rng(unsigned n)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)((rng_state >> 33) % n);
}

static void random_side(enum sp_side side, const char *parent, unsigned depth)
{
    unsigned count = rng(6);
    for (unsigned i = 0; i < count; ++i) {
        char path[SP_PATH_BYTES], data[700];
        snprintf(path, sizeof(path), "%s%s%c", parent, *parent ? "/" : "", "abcdefg"[rng(7)]);
        if (find(side, path)) { continue; }
        if (depth < 3 && rng(3) == 0) {
            dir(side, path);
            random_side(side, path, depth + 1);
        } else {
            size_t bytes = rng(3) ? rng(4) : rng(sizeof(data));
            for (size_t k = 0; k < bytes; ++k) { data[k] = (char)('p' + rng(2)); }
            put(side, path, SP_FILE, data, bytes);
        }
    }
}

int main(void)
{
    /* A missing target is made and filled, in name order. */
    reset();
    source_tree();
    plan(
        "fresh", false,
        "mkdir .\ncopy .hidden\ncopy a.txt\ncopy b.txt\nmkdir docs\nmkdir docs/deep\ncopy docs/deep/z\n"
        "copy docs/readme\n");
    check("fresh totals", totals(3, 5, 0, 0, 0, 0) && sync_state.totals.bytes == 19);
    check("fresh mirrored", mirrored());
    plan("second run", false, "");
    check("second run totals", totals(0, 0, 0, 0, 5, 0));
    /* Equal sizes are hashed; different sizes need no reading. */
    check("second run hashes", reads == 8 && read_bytes == 2 * 19);

    /* Changes: same size with other bytes, another size, an extra file and
     * an extra tree, kept without --delete and removed after their
     * contents with it. */
    reset();
    source_tree();
    dir(SP_TARGET, "");
    text(SP_TARGET, "a.txt", "alpha");
    text(SP_TARGET, "b.txt", "BRAVO");
    dir(SP_TARGET, "docs");
    text(SP_TARGET, "docs/readme", "old");
    text(SP_TARGET, "c.old", "x");
    dir(SP_TARGET, "zz");
    dir(SP_TARGET, "zz/in");
    text(SP_TARGET, "zz/in/f", "f");
    text(SP_TARGET, "zz/g", "g");
    text(SP_TARGET, "docs/extra", "e");
    reads = 0;
    plan("changes", false, "copy .hidden\nupdate b.txt\nmkdir docs/deep\ncopy docs/deep/z\nupdate docs/readme\n");
    check("changes totals", totals(1, 2, 2, 0, 1, 0));
    check("changes kept extras", find(SP_TARGET, "zz/in/f") && find(SP_TARGET, "c.old"));
    plan(
        "delete extras", true, "delete c.old\ndelete docs/extra\ndelete zz/g\ndelete zz/in/f\nrmdir zz/in\nrmdir zz\n");
    check("delete extras mirrored", mirrored());

    reset();
    source_tree();
    dir(SP_TARGET, "");
    text(SP_TARGET, "c.old", "x");
    dir(SP_TARGET, "zz");
    dir(SP_TARGET, "zz/in");
    text(SP_TARGET, "zz/in/f", "f");
    text(SP_TARGET, "zz/g", "g");
    plan(
        "delete", true,
        "copy .hidden\ncopy a.txt\ncopy b.txt\ndelete c.old\nmkdir docs\nmkdir docs/deep\ncopy docs/deep/z\n"
        "copy docs/readme\ndelete zz/g\ndelete zz/in/f\nrmdir zz/in\nrmdir zz\n");
    check("delete totals", totals(2, 5, 0, 5, 0, 0));
    check("delete mirrored", mirrored());
    plan("delete second run", true, "");

    /* A dry run reports the same plan each time and changes nothing. */
    reset();
    source_tree();
    dir(SP_TARGET, "");
    text(SP_TARGET, "a.txt", "ALPHA");
    text(SP_TARGET, "old", "o");
    dry = true;
    const char dry_plan[] = "copy .hidden\nupdate a.txt\ncopy b.txt\nmkdir docs\nmkdir docs/deep\n"
                            "copy docs/deep/z\ncopy docs/readme\ndelete old\n";
    plan("dry run", true, dry_plan);
    plan("dry run again", true, dry_plan);
    check("dry run changed nothing", find(SP_TARGET, "old") && !find(SP_TARGET, "docs"));
    dry = false;
    plan("real run", true, dry_plan);
    check("real run mirrored", mirrored());

    /* A file where the target has a directory, and the reverse. */
    reset();
    dir(SP_SOURCE, "");
    text(SP_SOURCE, "k", "file");
    dir(SP_SOURCE, "m");
    text(SP_SOURCE, "m/inside", "i");
    dir(SP_TARGET, "");
    dir(SP_TARGET, "k");
    text(SP_TARGET, "k/child", "c");
    text(SP_TARGET, "m", "was a file");
    plan("conflicts", false, "conflict k\nconflict m\n");
    check("conflict totals", totals(0, 0, 0, 0, 0, 2));
    plan("conflicts replaced", true, "delete k/child\nrmdir k\ncopy k\ndelete m\nmkdir m\ncopy m/inside\n");
    check("conflicts mirrored", mirrored());

    /* The target root itself is a file. */
    reset();
    source_tree();
    text(SP_TARGET, "", "file");
    plan("root conflict", false, "conflict .\n");
    plan(
        "root replaced", true,
        "delete .\nmkdir .\ncopy .hidden\ncopy a.txt\ncopy b.txt\nmkdir docs\nmkdir docs/deep\n"
        "copy docs/deep/z\ncopy docs/readme\n");
    check("root replaced mirrored", mirrored());

    /* The source must be a directory. */
    reset();
    check("source missing", run(false) == SP_NOT_DIRECTORY);
    text(SP_SOURCE, "", "file");
    check("source is a file", run(false) == SP_NOT_DIRECTORY);

    /* Files of several chunks differing only in the last byte. */
    reset();
    static unsigned char big[3000];
    for (unsigned i = 0; i < sizeof(big); ++i) { big[i] = (unsigned char)(i * 31); }
    dir(SP_SOURCE, "");
    dir(SP_TARGET, "");
    put(SP_SOURCE, "same", SP_FILE, big, sizeof(big));
    put(SP_TARGET, "same", SP_FILE, big, sizeof(big));
    put(SP_SOURCE, "tail", SP_FILE, big, sizeof(big));
    big[sizeof(big) - 1] ^= 1;
    put(SP_TARGET, "tail", SP_FILE, big, sizeof(big));
    plan("last byte", false, "update tail\n");
    check("last byte read in chunks", reads == 4 * 6 && read_bytes == 4 * sizeof(big));

    /* Digests against Python's hashlib. */
    reset();
    dir(SP_SOURCE, "");
    text(SP_SOURCE, "abc", "abc");
    static unsigned char pattern[1000];
    for (unsigned i = 0; i < sizeof(pattern); ++i) { pattern[i] = (unsigned char)(i * 7 + 3); }
    put(SP_SOURCE, "pattern", SP_FILE, pattern, sizeof(pattern));
    put(SP_SOURCE, "empty", SP_FILE, "", 0);
    const struct {
        const char *path;
        uint64_t bytes;
        const char *hex;
    } digests[] = {
        {"abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"pattern", 1000, "1e9bc38cbf860b9ec31918b065f9b52476c549a782e0e7990bed8ce3868d2371"},
        {"empty", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
    };
    for (unsigned i = 0; i < 3; ++i) {
        unsigned char digest[32];
        char hex[65];
        bool ok = sp_digest(&sync_state, SP_SOURCE, digests[i].path, digests[i].bytes, digest);
        for (unsigned k = 0; k < 32; ++k) { snprintf(hex + 2 * k, 3, "%02x", digest[k]); }
        check(digests[i].path, ok && !strcmp(hex, digests[i].hex));
    }
    unsigned char digest[32];
    check("short file refused", !sp_digest(&sync_state, SP_SOURCE, "abc", 4, digest));
    check("missing file refused", !sp_digest(&sync_state, SP_SOURCE, "none", 1, digest));

    /* A refused action stops the run. */
    reset();
    source_tree();
    refuse_mkdir = true;
    check("stopped", run(false) == SP_STOPPED && !strcmp(log_text, "mkdir .\n"));

    /* A path longer than SP_PATH_BYTES. */
    reset();
    dir(SP_SOURCE, "");
    char deep[2 * SP_PATH_BYTES] = "";
    for (unsigned i = 0; strlen(deep) + 12 < SP_PATH_BYTES; ++i) {
        size_t n = strlen(deep);
        snprintf(deep + n, sizeof(deep) - n, "%sdirectory%02u", n ? "/" : "", i);
        dir(SP_SOURCE, deep);
    }
    check("path limit", run(false) == SP_OK);
    size_t n = strlen(deep);
    snprintf(deep + n, sizeof(deep) - n, "/%.*s", (int)(SP_PATH_BYTES - n - 1), "0123456789abcdefghij");
    text(SP_SOURCE, deep, "x");
    check("path too long", strlen(deep) == SP_PATH_BYTES && run(false) == SP_LIMIT);

    /* Random trees: after a run with --delete the target mirrors the
     * source and a second run does nothing; without --delete every
     * source file that meets no conflict is copied and extras stay. */
    unsigned mirrored_runs = 0, kept_runs = 0;
    for (unsigned seed = 1; seed <= 300; ++seed) {
        reset();
        rng_state = seed;
        dir(SP_SOURCE, "");
        random_side(SP_SOURCE, "", 0);
        if (rng(4)) {
            dir(SP_TARGET, "");
            random_side(SP_TARGET, "", 0);
        }
        /* Some target files start as copies of the source. */
        for (unsigned i = 0; i < node_count; ++i) {
            if (nodes[i].side == SP_SOURCE && nodes[i].kind == SP_FILE && rng(2) && *nodes[i].path) {
                const char *slash = strrchr(nodes[i].path, '/');
                char parent[SP_PATH_BYTES];
                snprintf(parent, sizeof(parent), "%.*s", slash ? (int)(slash - nodes[i].path) : 0, nodes[i].path);
                const struct node *p = find(SP_TARGET, parent);
                if (p && p->kind == SP_DIRECTORY && !find(SP_TARGET, nodes[i].path)) {
                    struct node copy = nodes[i];
                    put(SP_TARGET, copy.path, SP_FILE, copy.data, copy.bytes);
                }
            }
        }
        bool delete_extra = seed % 2;
        if (run(delete_extra) != SP_OK) { continue; }
        if (delete_extra) {
            mirrored_runs +=
                mirrored() && run(true) == SP_OK && !log_used && totals(0, 0, 0, 0, sync_state.totals.unchanged, 0);
        } else {
            bool ok = true;
            unsigned long conflicts = sync_state.totals.conflicts;
            for (unsigned i = 0; i < node_count && ok; ++i) {
                if (!nodes[i].live || nodes[i].side != SP_SOURCE || nodes[i].kind != SP_FILE) { continue; }
                const struct node *t = find(SP_TARGET, nodes[i].path);
                ok = (t && t->kind == SP_FILE && t->bytes == nodes[i].bytes &&
                      (!t->bytes || !memcmp(t->data, nodes[i].data, t->bytes))) ||
                    conflicts;
            }
            kept_runs += ok && run(false) == SP_OK && !sync_state.totals.copied && !sync_state.totals.updated &&
                !sync_state.totals.deleted;
        }
    }
    check("random mirrored", mirrored_runs == 150);
    check("random without delete", kept_runs == 150);

    /* Path normalisation, against posixpath.normpath(posixpath.join(cwd, path)). */
    const char *const paths[][3] = {
        {"/data", "x", "/data/x"},
        {"/data", "../tmp/./y/", "/tmp/y"},
        {"/", "..", "/"},
        {"/a/b", "../../..", "/"},
        {"/a", "/tmp//q/./r/..", "/tmp/q"},
        {"/a/b", ".", "/a/b"},
        {"/data/s", "../s/t", "/data/s/t"},
        {NULL, "a/..", "."},
        {NULL, "../x", "../x"},
        {NULL, "a/../../b", "../b"},
        {NULL, "./", "."},
        {NULL, "x//y/", "x/y"},
        {NULL, "../..", "../.."},
    };
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        char out[SP_PATH_BYTES];
        bool ok = sp_normalize(paths[i][0], paths[i][1], out) && !strcmp(out, paths[i][2]);
        check(paths[i][1], ok);
        if (!ok) { printf("  got %s\n", out); }
    }
    check("nested same", sp_nested("/data/a", "/data/a"));
    check("nested inside", sp_nested("/data/a/b", "/data/a") && sp_nested("/data/a", "/data/a/b"));
    check("nested root", sp_nested("/", "/tmp"));
    check("not nested prefix", !sp_nested("/data/ab", "/data/a"));
    check("not nested siblings", !sp_nested("/tmp/x", "/data/x"));

    printf("%u of %u usync cases passed\n", total - failed, total);
    return failed != 0;
}
