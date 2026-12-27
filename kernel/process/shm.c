/* Shared memory objects behind numbered descriptors (task 578).
 * shm_open names live in one table of SHM_NAMES entries; each name holds a
 * reference, as does each descriptor and each mapping, so an unlinked or
 * closed object lives on while anything still uses it. memfd objects have
 * no name. Objects are mapped with mmap(UOS_MAP_NUMBERED) and sized with
 * UOS_NFD_SHM_TRUNCATE; their pages are shared, never copied. */
#include "process_internal.h"
#include "user_vm.h"

enum { SHM_NAMES = 32, SHM_NAME_MAX = 32 };
static struct {
    char name[SHM_NAME_MAX];
    struct user_shm *shm;
    unsigned uid;
} names[SHM_NAMES];

static int64_t copy_name(struct process *p, uint64_t address, uint64_t length, char out[SHM_NAME_MAX])
{
    if (length < 2 || length >= SHM_NAME_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)length, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, out, (size_t)length, false);
    out[length] = 0;
    if (out[0] != '/') { return UOS_ERROR; }
    for (uint64_t i = 1; i < length; ++i) {
        if (out[i] == '/' || out[i] < ' ' || out[i] > '~') { return UOS_ERROR; }
    }
    return 0;
}

static int find(const char *name)
{
    for (int i = 0; i < SHM_NAMES; ++i) {
        if (!names[i].shm) { continue; }
        unsigned j = 0;
        while (name[j] && names[i].name[j] == name[j]) { ++j; }
        if (!name[j] && !names[i].name[j]) { return i; }
    }
    return -1;
}

static int64_t install(struct process *p, struct user_shm *shm, uint64_t flags)
{
    unsigned access = (flags & UOS_WRITE ? 0 : NUMBERED_NO_WRITE) | (flags & UOS_CLOEXEC ? UOS_CLOEXEC : 0);
    if (!user_shm_get(shm)) { return UOS_ENOSPC; }
    return proc_numbered_object(p, FD_SHM, (uintptr_t)shm, access); /* puts the reference on failure */
}

int64_t proc_shm_call(struct process *p, uint64_t operation, uint64_t a, uint64_t b, uint64_t flags)
{
    user_shm_set_release(proc_pi_forget);
    char name[SHM_NAME_MAX];
    int64_t r;
    switch (operation) {
        case UOS_NFD_SHM_OPEN: {
            if (!(flags & UOS_READ) ||
                (flags & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL | UOS_TRUNC | UOS_CLOEXEC)) ||
                ((flags & UOS_TRUNC) && !(flags & UOS_WRITE)) || ((flags & UOS_EXCL) && !(flags & UOS_CREATE))) {
                return UOS_ERROR;
            }
            if ((r = copy_name(p, a, b, name))) { return r; }
            int i = find(name);
            if (i >= 0) {
                if ((flags & UOS_EXCL)) { return UOS_EEXIST; }
                if (names[i].uid != p->uid && p->uid) { return UOS_EACCES; }
                if ((flags & UOS_TRUNC) && (r = user_shm_resize(names[i].shm, 0))) { return r; }
                return install(p, names[i].shm, flags);
            }
            if (!(flags & UOS_CREATE)) { return UOS_ENOENT; }
            for (i = 0; i < SHM_NAMES && names[i].shm; ++i) {}
            if (i == SHM_NAMES) { return UOS_ENOSPC; }
            struct user_shm *shm = user_shm_create();
            if (!shm) { return UOS_ENOMEM; }
            r = install(p, shm, flags);
            if (r < 0) {
                (void)user_shm_put(shm);
                return r;
            }
            proc_copy(names[i].name, name, sizeof(name));
            names[i].shm = shm; /* the creation reference becomes the name's */
            names[i].uid = p->uid;
            return r;
        }
        case UOS_NFD_SHM_UNLINK: {
            if (flags) { return UOS_ERROR; }
            if ((r = copy_name(p, a, b, name))) { return r; }
            int i = find(name);
            if (i < 0) { return UOS_ENOENT; }
            if (names[i].uid != p->uid && p->uid) { return UOS_EACCES; }
            struct user_shm *shm = names[i].shm;
            names[i].shm = NULL;
            return user_shm_put(shm) ? 0 : UOS_ERROR;
        }
        case UOS_NFD_MEMFD: {
            if (a || b || (flags & ~(uint64_t)UOS_CLOEXEC)) { return UOS_ERROR; }
            struct user_shm *shm = user_shm_create();
            if (!shm) { return UOS_ENOMEM; }
            r = install(p, shm, flags | UOS_WRITE);
            (void)user_shm_put(shm); /* the descriptor keeps it */
            return r;
        }
        case UOS_NFD_SHM_TRUNCATE: {
            if (flags) { return UOS_ERROR; }
            if (a >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
            struct numbered_fd fd = p->numbered[nospec_index(a, UOS_NUMBERED_FD_MAX)];
            if (fd.kind != FD_SHM) { return UOS_EBADF; }
            if (fd.flags & NUMBERED_NO_WRITE) { return UOS_EACCES; }
            return user_shm_resize((struct user_shm *)(uintptr_t)fd.token, b);
        }
        default: return UOS_ERROR;
    }
}
