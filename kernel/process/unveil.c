/* Unveiled paths and exec-time syscall filters (task 577). A process with
 * an unveil list may touch only paths below its entries, with the rights
 * each grants; everything else is refused with EACCES and audited. Paths
 * are checked after resolution, so ".." and namespace roots cannot step
 * outside an entry. Lists are shared by reference and copied on change;
 * children always see them locked. */
#include "process_internal.h"
#include "security_audit.h"
#include "syscall_policy.h"

struct proc_unveil {
    unsigned refs, count;
    bool locked;
    struct {
        char path[RAMFS_PATH_MAX];
        uint8_t rights;
    } entry[UOS_UNVEIL_MAX];
};

void proc_unveil_inherit(struct process *child, const struct process *parent)
{
    child->unveil = parent->unveil;
    if (child->unveil) {
        ++child->unveil->refs;
        child->unveil->locked = true;
    }
    child->exec_filter = parent->exec_filter;
}

void proc_unveil_release(struct process *p)
{
    struct proc_unveil *u = p->unveil;
    p->unveil = NULL;
    if (u && !--u->refs) { (void)kfree(u); }
}

static bool same_path(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool below(const char *base, const char *path)
{
    size_t n = proc_length(base);
    if (n == 1 && base[0] == '/') { return true; }
    for (size_t i = 0; i < n; ++i) {
        if (base[i] != path[i]) { return false; }
    }
    return path[n] == 0 || path[n] == '/';
}

bool proc_unveil_allows(const struct process *p, const char *absolute, unsigned rights)
{
    const struct proc_unveil *u = p->unveil;
    if (!u || !u->count) { return true; }
    size_t best = 0;
    unsigned granted = 0;
    bool found = false;
    for (unsigned i = 0; i < u->count; ++i) {
        size_t n = proc_length(u->entry[i].path);
        if (below(u->entry[i].path, absolute) && (!found || n > best)) {
            best = n;
            granted = u->entry[i].rights;
            found = true;
        }
    }
    if (found && (granted & rights) == rights) { return true; }
    audit_record(UOS_AUDIT_UNVEIL, process_pid(p), p->uid, rights);
    proc_secmon((struct process *)p, SECMON_DENIAL, 0, 0, rights, NULL); /* task 597 */
    return false;
}

/* Resolve as the file calls do; a path that does not exist yet is checked
 * where it would be created. Unresolvable paths are left to the caller. */
int64_t proc_unveil_path(const struct process *p, const char *requested, unsigned rights)
{
    if (!p->unveil || !p->unveil->count) { return 0; }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(process_root(p), p->cwd, requested, absolute, &directory, true);
    if (r == FS_NOT_FOUND) { r = vfs_prepare_in(process_root(p), p->cwd, requested, absolute); }
    if (r != FS_OK) { return 0; }
    return proc_unveil_allows(p, absolute, rights) ? 0 : UOS_EACCES;
}

int64_t proc_unveil_user(const struct process *p, uint64_t address, uint64_t length, unsigned rights)
{
    if (!p->unveil || !p->unveil->count) { return 0; }
    char requested[RAMFS_PATH_MAX];
    if (!length || length >= sizeof(requested) ||
        !proc_user_range((struct process *)p, address, (size_t)length, false)) {
        return 0;
    }
    proc_user_copy((struct process *)p, address, requested, (size_t)length, false);
    requested[length] = 0;
    return proc_unveil_path(p, requested, rights);
}

bool proc_unveiled(const struct process *p) { return p->unveil && p->unveil->count; }

int64_t proc_unveil_call(struct process *p, uint64_t address, uint64_t length, uint64_t rights)
{
    struct proc_unveil *u = p->unveil;
    if (!address && !length && !rights) {
        if (!u) { return UOS_ERROR; } /* nothing to lock */
        if (u->locked) { return 0; }
    } else {
        if (u && u->locked) { return UOS_EACCES; }
        if (!rights || rights > (UOS_UNVEIL_READ | UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE | UOS_UNVEIL_EXEC)) {
            return UOS_ERROR;
        }
        if (!length || length >= RAMFS_PATH_MAX || !proc_user_range(p, address, (size_t)length, false)) {
            return UOS_EFAULT;
        }
    }
    char requested[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
    bool directory;
    if (length) {
        proc_user_copy(p, address, requested, (size_t)length, false);
        requested[length] = 0;
        if (vfs_resolve_in(process_root(p), p->cwd, requested, absolute, &directory, true) != FS_OK) {
            return UOS_ENOENT;
        }
    }
    /* Copy on write: children may still share the old list. */
    struct proc_unveil *next = u;
    if (!u || u->refs > 1) {
        next = kmalloc(sizeof(*next));
        if (!next) { return UOS_ENOMEM; }
        if (u) {
            proc_copy(next, u, sizeof(*next));
        } else {
            proc_zero(next, sizeof(*next));
        }
        next->refs = 1;
        if (u) { --u->refs; }
        p->unveil = next;
    }
    if (!length) {
        next->locked = true;
        return 0;
    }
    for (unsigned i = 0; i < next->count; ++i) {
        if (same_path(next->entry[i].path, absolute)) {
            next->entry[i].rights = (uint8_t)rights;
            return 0;
        }
    }
    if (next->count == UOS_UNVEIL_MAX) { return UOS_ENOSPC; }
    proc_copy(next->entry[next->count].path, absolute, proc_length(absolute) + 1);
    next->entry[next->count++].rights = (uint8_t)rights;
    return 0;
}

int64_t proc_exec_filter_call(struct process *p, uint64_t address, uint64_t bytes)
{
    struct uos_syscall_filter update = {0};
    if (!syscall_filter_size_valid(bytes)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, bytes, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &update, bytes, false);
    return syscall_filter_merge(&p->exec_filter, &update);
}
