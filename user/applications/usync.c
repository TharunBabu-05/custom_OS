/* usync [-n] [--delete] SOURCE TARGET (task 709): makes TARGET a copy of
 * the directory SOURCE. New and changed files (by size, then SHA-256) are
 * copied, a changed file through a temporary file published over it;
 * --delete removes what SOURCE lacks; -n only reports. A second run
 * copies nothing. The decisions are in user/runtime/sync_plan.c. */
#include "libc.h"
#include "sync_plan.h"
#include "user.h"

static struct sp_sync plan;
static char roots[2][SP_PATH_BYTES];
static bool dry;
static bool failed_action;

/* One file stays open per side while it is hashed. */
static struct {
    int64_t handle;
    char path[SP_PATH_BYTES];
} open_files[2] = {{-1, ""}, {-1, ""}};

static void close_files(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (open_files[i].handle >= 0) { (void)uos_close((uint64_t)open_files[i].handle); }
        open_files[i].handle = -1;
    }
}

static bool join(enum sp_side side, const char *path, char out[SP_PATH_BYTES])
{
    const char *root = roots[side];
    size_t n = strlen(root);
    bool slash = *path && n && root[n - 1] != '/';
    int written = snprintf(out, SP_PATH_BYTES, "%s%s%s", root, slash ? "/" : "", path);
    return written > 0 && written < SP_PATH_BYTES;
}

static int os_kind(const struct uos_entry *from, struct sp_entry *to)
{
    size_t n = strnlen(from->name, sizeof(from->name));
    if (n >= sizeof(to->name) || (from->type != UOS_FILE && from->type != UOS_DIRECTORY)) { return -1; }
    memcpy(to->name, from->name, n);
    to->name[n] = 0;
    to->bytes = from->bytes;
    to->kind = from->type == UOS_DIRECTORY ? SP_DIRECTORY : SP_FILE;
    return 0;
}

static int os_stat(void *context, enum sp_side side, const char *path, struct sp_entry *entry)
{
    (void)context;
    char full[SP_PATH_BYTES];
    struct uos_entry found;
    if (!join(side, path, full)) { return -1; }
    if (uos_stat(full, &found)) {
        *entry = (struct sp_entry){0, SP_MISSING, ""};
        return 0;
    }
    return os_kind(&found, entry);
}

static int os_list(void *context, enum sp_side side, const char *path, unsigned index, struct sp_entry *entry)
{
    (void)context;
    char full[SP_PATH_BYTES];
    struct uos_entry found;
    if (!join(side, path, full)) { return -1; }
    int64_t r = uos_readdir(full, index, &found);
    if (r <= 0) { return r < 0 ? -1 : 0; }
    return os_kind(&found, entry) ? -1 : 1;
}

static int64_t
os_read(void *context, enum sp_side side, const char *path, uint64_t offset, void *buffer, size_t capacity)
{
    (void)context;
    if (open_files[side].handle < 0 || strcmp(open_files[side].path, path)) {
        char full[SP_PATH_BYTES];
        if (open_files[side].handle >= 0) { (void)uos_close((uint64_t)open_files[side].handle); }
        open_files[side].handle = join(side, path, full) ? uos_open(full, UOS_READ) : -1;
        if (open_files[side].handle < 0) { return -1; }
        strlcpy(open_files[side].path, path, sizeof(open_files[side].path));
    }
    int64_t n = uos_pread((uint64_t)open_files[side].handle, buffer, capacity, offset);
    return n < 0 ? -1 : n;
}

/* Copies a changed file next to its target, then publishes it over it. */
static bool replace(const char *source, const char *target)
{
    char temporary[SP_PATH_BYTES];
    const char *slash = strrchr(target, '/');
    size_t n = slash ? (size_t)(slash - target + 1) : 0;
    if (n + sizeof(".usync.tmp") > sizeof(temporary)) { return false; }
    memcpy(temporary, target, n);
    memcpy(temporary + n, ".usync.tmp", sizeof(".usync.tmp"));
    (void)uos_remove(temporary, 0);
    if (uos_copy(source, temporary) < 0) { return false; }
    if (uos_publish(temporary, target)) {
        (void)uos_remove(temporary, 0);
        return false;
    }
    return true;
}

static bool perform(enum sp_action action, const char *path)
{
    char source[SP_PATH_BYTES], target[SP_PATH_BYTES];
    if (!join(SP_SOURCE, path, source) || !join(SP_TARGET, path, target)) { return false; }
    close_files();
    switch (action) {
        case SP_MKDIR: return uos_mkdir(target) == 0;
        case SP_COPY: return uos_copy(source, target) >= 0;
        case SP_UPDATE: return replace(source, target);
        case SP_DELETE: return uos_remove(target, 0) == 0;
        case SP_RMDIR: return uos_remove(target, 1) == 0;
        default: return true;
    }
}

static bool os_act(void *context, enum sp_action action, const char *path, const struct sp_entry *entry)
{
    (void)context;
    (void)entry;
    static const char *const verbs[] = {"mkdir", "copy", "update", "delete", "rmdir", "conflict"};
    printf("%s %s\n", verbs[action], *path ? path : ".");
    if (dry || action == SP_CONFLICT || perform(action, path)) { return true; }
    printf("usync: %s %s failed\n", verbs[action], *path ? path : ".");
    failed_action = true;
    return false;
}

static int usage(void)
{
    uos_puts("Usage: usync [-n] [--delete] SOURCE TARGET\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct sp_options options = {0};
    unsigned count = 0;
    char arg[SP_PATH_BYTES];
    for (unsigned at = 1; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0) { return usage(); }
        if (!strcmp(arg, "-n")) {
            dry = true;
        } else if (!strcmp(arg, "--delete")) {
            options.delete_extra = true;
        } else if (arg[0] == '-' || count == 2) {
            return usage();
        } else {
            strlcpy(roots[count++], arg, sizeof(roots[0]));
        }
    }
    if (count != 2) { return usage(); }
    char cwd[SP_PATH_BYTES] = "", normal[2][SP_PATH_BYTES];
    if (uos_getcwd(cwd, sizeof(cwd) - 1) < 0 || !sp_normalize(cwd, roots[0], normal[0]) ||
        !sp_normalize(cwd, roots[1], normal[1])) {
        uos_puts("usync: path too long\n");
        return 1;
    }
    if (sp_nested(normal[0], normal[1])) {
        uos_puts("usync: SOURCE and TARGET overlap\n");
        return 2;
    }
    const struct sp_source source = {os_stat, os_list, os_read, os_act, NULL};
    sp_init(&plan, &options, &source);
    enum sp_result result = sp_run(&plan);
    close_files();
    const struct sp_totals *t = &plan.totals;
    switch (result) {
        case SP_OK: break;
        case SP_NOT_DIRECTORY: printf("usync: %s: not a directory\n", roots[0]); return 1;
        case SP_READ: uos_puts("usync: cannot read a directory or file\n"); return 1;
        case SP_LIMIT: uos_puts("usync: too many entries or a path too long\n"); return 1;
        case SP_STOPPED:
            if (!failed_action) { uos_puts("usync: output failed\n"); }
            return 1;
    }
    printf(
        "usync: %lu copied, %lu updated, %lu deleted, %lu unchanged", t->copied, t->updated, t->deleted, t->unchanged);
    if (t->conflicts) { printf(", %lu conflicting (use --delete)", t->conflicts); }
    uos_puts(dry ? " (dry run)\n" : "\n");
    return t->conflicts ? 1 : 0;
}
