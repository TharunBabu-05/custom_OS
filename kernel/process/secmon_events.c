/* Security monitor events from processes (task 597). Each event carries
 * the caller's PID, effective UID and two flags: root, and "service": the
 * nearest process up the parent chain that holds a network socket (a
 * service slot, a TCP listener or an accepted connection) is not the SSH
 * server, whose sessions are expected to start shells. */
#include "process_internal.h"
#include "secmon_kernel.h"

static bool holds_network(const struct process *p)
{
    if (p->slot >= SERVICE_SLOT_BASE || p->net_server) { return true; }
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        if (p->numbered[i].kind == FD_TCP_LISTENER) { return true; }
    }
    return false;
}

static bool image_is_ssh(const struct process *p)
{
    static const char ssh[] = "/boot/SSH.ELF";
    const char *path = p->args.bytes;
    unsigned i = 0;
    while (ssh[i] && (path[i] == ssh[i] || (path[i] >= 'a' && path[i] <= 'z' && path[i] - 32 == ssh[i]))) { ++i; }
    return !ssh[i] && !path[i];
}

static unsigned flags_of(struct process *p)
{
    const struct process *q = proc_address_space(p);
    unsigned flags = q->uid ? 0 : SECMON_ROOT;
    for (unsigned depth = 0; q && depth < 16; ++depth) {
        if (holds_network(q)) { return flags | (image_is_ssh(q) ? 0 : SECMON_SERVICE); }
        if (q->parent >= proc_total) { break; }
        const struct process *parent = proc_task_at(q->parent);
        if (!parent || parent == q || !proc_live(parent)) { break; }
        q = proc_address_space((struct process *)parent);
    }
    return flags;
}

void proc_secmon(struct process *p, unsigned kind, unsigned flags, unsigned detail, uint64_t value, const char *path)
{
    if (!secmon_active()) { return; }
    struct process *space = proc_address_space(p);
    struct secmon_event e = {
        .kind = kind,
        .flags = flags | flags_of(p),
        .detail = detail,
        .uid = space->uid,
        .pid = process_pid(space),
        .value = value};
    for (unsigned i = 0; path && path[i] && i + 1 < sizeof(e.path); ++i) { e.path[i] = path[i]; }
    secmon_report(&e);
}

static bool watched_start(const char *path)
{
    static const char *const starts[] = {"/boot", "/data/.passwd", "/data/.audit"};
    for (unsigned s = 0; s < 3; ++s) {
        unsigned i = 0;
        while (starts[s][i] && path[i] == starts[s][i]) { ++i; }
        if (!starts[s][i]) { return true; }
    }
    for (unsigned i = 0; path[i]; ++i) {
        if (path[i] == '.' && path[i + 1] == '.') { return true; }
    }
    return false;
}

/* Only paths that could name /boot, the account file or the audit log are
 * resolved, so ordinary file calls stay cheap. */
void proc_secmon_path(struct process *p, const char *requested, unsigned rights)
{
    if (!secmon_active() || !rights) { return; }
    struct process *space = proc_address_space(p);
    if (requested[0] == '/' ? !watched_start(requested) : !watched_start(space->cwd) && !watched_start(requested)) {
        return;
    }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(process_root(space), space->cwd, requested, absolute, &directory, true);
    if (r == FS_NOT_FOUND) { r = vfs_prepare_in(process_root(space), space->cwd, requested, absolute); }
    /* Protected files (the accounts and the audit log) may refuse to resolve
     * at all; an absolute request then speaks for itself. */
    const char *path = r == FS_OK ? absolute : requested[0] == '/' ? requested : NULL;
    if (!path || !watched_start(path)) { return; }
    proc_secmon(p, SECMON_FILE, 0, 0, rights, path);
}

void proc_secmon_user_path(struct process *p, uint64_t address, uint64_t length, unsigned rights)
{
    if (!secmon_active() || !length || length >= RAMFS_PATH_MAX ||
        !proc_user_range(p, address, (size_t)length, false)) {
        return;
    }
    char requested[RAMFS_PATH_MAX];
    proc_user_copy(p, address, requested, (size_t)length, false);
    requested[length] = 0;
    proc_secmon_path(p, requested, rights);
}
