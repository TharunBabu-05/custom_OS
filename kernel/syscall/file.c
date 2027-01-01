#include "../process/process_internal.h"

int64_t proc_string_out(struct process *p, uint64_t address, uint64_t capacity, const char *text)
{
    size_t n = proc_length(text);
    if (capacity > 512 || capacity <= n) { return UOS_ERROR; }
    if (!proc_user_range(p, address, n + 1, true)) { return UOS_EFAULT; }
    proc_user_copy(p, address, (void *)text, n + 1, true);
    return (int64_t)n;
}

static void directory_entry(const char *name, bool dir, size_t bytes, void *context)
{
    struct directory_query *q = context;
    if (q->index++ != q->wanted) { return; }
    size_t n = proc_length(name);
    if (n >= sizeof(q->entry.name)) {
        q->bad = true;
        return;
    }
    q->found = true;
    q->entry.bytes = bytes;
    q->entry.type = dir ? UOS_DIRECTORY : UOS_FILE;
    proc_copy(q->entry.name, name, n + 1);
}

static void rooted_directory_entry(const char *name, bool dir, size_t bytes, void *context)
{
    if (proc_length(name) != 4 || !net_equal((const uint8_t *)name, (const uint8_t *)"proc", 4)) {
        directory_entry(name, dir, bytes, context);
    }
}

static int64_t path_call(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1),
             out = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_READDIR ? ARCH_SYSCALL_ARG(f, 3) : ARCH_SYSCALL_ARG(f, 2);
    if (!b || b >= RAMFS_PATH_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p, a, (size_t)b, false)) { return UOS_EFAULT; }
    if (ARCH_SYSCALL_NUMBER(f) != UOS_SYS_CHDIR && !proc_user_range(p, out, sizeof(struct uos_entry), true)) {
        return UOS_EFAULT;
    }
    char requested[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
    bool dir;
    proc_user_copy(p, a, requested, (size_t)b, false);
    for (size_t i = 0; i < b; ++i) {
        if (!requested[i]) { return UOS_ERROR; }
    }
    requested[b] = 0;
    const char *root = process_root(p);
    if (vfs_resolve_in(root, p->cwd, requested, absolute, &dir, true) != FS_OK) { return UOS_ERROR; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHDIR) {
        if (!dir) { return UOS_ERROR; }
        proc_set_cwd(p, absolute);
        return 0;
    }
    struct directory_query q = {0};
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STAT) {
        uint64_t bytes = 0;
        if (!dir && vfs_file_bytes(absolute, &bytes) != FS_OK) { return UOS_ERROR; }
        q.entry.bytes = bytes;
        q.entry.type = dir ? UOS_DIRECTORY : UOS_FILE;
    } else {
        _Static_assert((int)UOS_DIRECTORY_ENTRIES == (int)DATA_EXTENT_NODES, "extent directory bound");
        bool v7 = vfs_on_v7(absolute);
        if (!dir ||
            ARCH_SYSCALL_ARG(f, 2) > (v7 ? UOS_V7_DIRECTORY_ENTRIES
                                          : vfs_on_extents(absolute) ? UOS_DIRECTORY_ENTRIES
                                                                     : 1023)) {
            return UOS_ERROR;
        }
        q.wanted = ARCH_SYSCALL_ARG(f, 2);
        bool root_listing = root && proc_length(root) == proc_length(absolute) && proc_ancestor(root, absolute);
        if (root_listing) { directory_entry("proc", true, 0, &q); }
        if (v7 && !root_listing) {
            unsigned index = (unsigned)q.wanted;
            q.wanted = 0;
            enum fs_result r = vfs_v7_readdir(absolute, index, directory_entry, &q);
            if (r != FS_OK && r != FS_NOT_FOUND) { return UOS_ERROR; }
            if (q.bad) { return UOS_ERROR; }
        } else if (fuse_path(absolute)) {
            if (fuse_readdir(absolute, q.wanted, &q.entry, &q.found) != FS_OK) { return UOS_ERROR; }
        } else if (vfs_list(absolute, root_listing ? rooted_directory_entry : directory_entry, &q) != FS_OK || q.bad) {
            return UOS_ERROR;
        }
        if (!q.found) { return 0; }
    }
    proc_user_copy(p, out, &q.entry, sizeof(q.entry), true);
    return ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STAT ? 0 : 1;
}

static int64_t file_operation(struct process *p, struct exception_frame *f)
{
    bool copying = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_COPY, dir;
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2),
             d = ARCH_SYSCALL_ARG(f, 3);
    if (!b || b >= RAMFS_PATH_MAX || (copying && (!d || d >= RAMFS_PATH_MAX))) { return UOS_ERROR; }
    if (!proc_user_range(p, a, (size_t)b, false) || !proc_user_range(p, c, copying ? (size_t)d : 32, !copying)) {
        return UOS_EFAULT;
    }
    char source[RAMFS_PATH_MAX], target[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
    proc_user_copy(p, a, source, (size_t)b, false);
    for (size_t i = 0; i < b; ++i) {
        if (!source[i]) { return UOS_ERROR; }
    }
    source[b] = 0;
    if (copying) {
        proc_user_copy(p, c, target, (size_t)d, false);
        for (size_t i = 0; i < d; ++i) {
            if (!target[i]) { return UOS_ERROR; }
        }
        target[d] = 0;
        if (target[d - 1] == '/' ||
            vfs_resolve_in(process_root(p), p->cwd, target, absolute, &dir, true) != FS_NOT_FOUND ||
            vfs_prepare_in(process_root(p), p->cwd, target, absolute) != FS_OK) {
            return UOS_ERROR;
        }
    }
    uint64_t h = 0, verify = 0;
    uint32_t bytes = 0;
    unsigned char buffer[512], digest[32];
    size_t n;
    int64_t result = UOS_ERROR;
    char resolved[RAMFS_PATH_MAX];
    enum fs_result resolved_result = vfs_resolve_in(process_root(p), p->cwd, source, resolved, &dir, true);
    if (resolved_result == FS_NOT_FOUND) { return UOS_ENOENT; }
    size_t limit = copying ? vfs_write_limit(absolute) : VFS_BOOT_FILE_MAX;
    if (copying && limit > OURFS_V7_WRITE_MAX) { limit = OURFS_V7_WRITE_MAX; }
    if (resolved_result != FS_OK || dir || vfs_file_size(resolved, &bytes) != FS_OK || bytes > limit) {
        return UOS_ERROR;
    }
    if (kfile_open(p->owner, "/", resolved, KFILE_READ, &h) != FS_OK) { return UOS_ERROR; }
    if (copying && bytes > sizeof(process_io.file) && vfs_on_v7(absolute)) {
        enum fs_result copy = vfs_v7_copy_from(p->owner, h, absolute, bytes);
        if (kfile_close(p->owner, h) != FS_OK) { return UOS_ERROR; }
        return copy == FS_OK ? (int64_t)bytes : proc_numbered_error(copy);
    }
    if (!copying && bytes > 4096 && !proc_service_slice) {
        struct file_hash_job *job = kmalloc(sizeof(*job));
        if (!job) {
            (void)kfile_close(p->owner, h);
            return UOS_ENOMEM;
        }
        job->handle = h;
        job->output = c;
        job->remaining = bytes;
        job->buffered = 0;
        sha256_init(&job->hash);
        p->file_hash = job;
        ++proc_hashes_pending;
        proc_set_status(p, HASH_WAIT);
        return 0;
    }
    unsigned char *contents = process_io.file;
    if (copying && bytes > sizeof(process_io.file)) {
        contents = kvmalloc(bytes);
        if (!contents) {
            (void)kfile_close(p->owner, h);
            return UOS_ENOMEM;
        }
    }
    struct sha256 hash;
    sha256_init(&hash);
    for (uint32_t at = 0; at < bytes;) {
        size_t wanted = bytes - at;
        if (wanted > sizeof(buffer)) { wanted = sizeof(buffer); }
        if (kfile_read(p->owner, h, buffer, wanted, &n) != FS_OK || n != wanted) { goto done; }
        if (copying) {
            proc_copy(contents + at, buffer, n);
        } else {
            sha256_update(&hash, buffer, n);
        }
        at += (uint32_t)n;
    }
    if (!copying) {
        sha256_final(&hash, digest);
        proc_user_copy(p, c, digest, 32, true);
        result = 0;
        goto done;
    }
    /* Kernel calls are serialized with IRQs masked. Existence check, complete
     * source read and destination publication cannot race another process. */
    if (vfs_write(absolute, contents, bytes) != FS_OK ||
        kfile_open(p->owner, "/", absolute, KFILE_READ, &verify) != FS_OK) {
        goto done;
    }
    for (uint32_t at = 0; at < bytes;) {
        size_t wanted = bytes - at;
        if (wanted > sizeof(buffer)) { wanted = sizeof(buffer); }
        if (kfile_read(p->owner, verify, buffer, wanted, &n) != FS_OK || n != wanted) { goto done; }
        for (size_t i = 0; i < n; ++i) {
            if (buffer[i] != contents[at + i]) { goto done; }
        }
        at += (uint32_t)n;
    }
    result = bytes;
done:
    if (verify && kfile_close(p->owner, verify) != FS_OK) { result = UOS_ERROR; }
    if (kfile_close(p->owner, h) != FS_OK) { result = UOS_ERROR; }
    if (contents != process_io.file) {
        proc_zero(contents, bytes);
        if (!kfree(contents)) { result = UOS_ERROR; }
    }
    proc_zero(process_io.file, sizeof(process_io.file));
    proc_zero(buffer, sizeof(buffer));
    proc_zero(digest, sizeof(digest));
    proc_zero(&hash, sizeof(hash));
    return result;
}

void proc_file_defaults(unsigned mask)
{
    struct utc_sample at;
    vfs_file_defaults(mask, system_utc(&at) == UTC_OK ? at.seconds : 0);
}

enum fs_result proc_namespace_root(const struct process *p, const char *requested, char *root)
{
    bool directory;
    enum fs_result result = vfs_resolve_in(process_root(p), p->cwd, requested, root, &directory, true);
    if (result != FS_OK) { return result; }
    if (!directory) { return FS_NOT_DIR; }
    return !root[1] || vfs_virtual(root) ? FS_ACCESS : FS_OK;
}

bool process_namespace_directory_busy(const char *path)
{
    if (proc_ancestor(path, filesystem_cwd())) { return true; }
    for (const struct process *p = proc_tasks; p; p = p->next) {
        const char *root = process_root(p);
        if (proc_live(p) && ((root && proc_ancestor(path, root)) || proc_ancestor(path, p->cwd))) { return true; }
    }
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        const struct process *p = s->task;
        if (proc_live(p) &&
            (proc_ancestor(path, p->cwd) || (process_root(p) && proc_ancestor(path, process_root(p))))) {
            return true;
        }
    }
    return false;
}

static int64_t pivot_root(struct process *p, const char *requested)
{
    if (!p->namespaces.mount) { return UOS_EACCES; }
    if (proc_has_children() || user_vm_external(&p->vm)) { return UOS_EBUSY; }
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        if (proc_regions[i].creator == p->owner || proc_regions[i].peer == p->owner) { return UOS_EBUSY; }
    }
    for (const struct process *peer = proc_tasks; peer; peer = peer->next) {
        if (peer != p && proc_live(peer) && peer->namespaces.mount == p->namespaces.mount) { return UOS_EBUSY; }
    }
    char root[RAMFS_PATH_MAX];
    enum fs_result result = proc_namespace_root(p, requested, root);
    if (result != FS_OK) { return proc_numbered_error(result); }
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) { proc_numbered_close(p, i); }
    proc_close_process_files(p->owner);
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    p->stdin_handle = p->stdout_handle = 0;
    p->numbered[0] = (struct numbered_fd){.kind = FD_INPUT};
    p->numbered[1] = (struct numbered_fd){.kind = FD_OUTPUT};
    p->numbered[2] = (struct numbered_fd){.kind = FD_CONSOLE};
    p->namespaces.ipc = p->owner;
    proc_copy(p->namespaces.root, root, proc_length(root) + 1);
    proc_set_cwd(p, root);
    return 0;
}

static int64_t vfs_control(struct process *p, const struct exception_frame *f)
{
    uint64_t op = ARCH_SYSCALL_ARG(f, 0), size = ARCH_SYSCALL_ARG(f, 2), arg = ARCH_SYSCALL_ARG(f, 3),
             bytes = ARCH_SYSCALL_ARG(f, 4);
    if (op == UOS_VFS_UMASK) {
        if (ARCH_SYSCALL_ARG(f, 1) > 0777) { return UOS_ERROR; }
        unsigned old = p->file_mask;
        p->file_mask = (unsigned)ARCH_SYSCALL_ARG(f, 1);
        return old;
    }
    if (!size || size >= RAMFS_PATH_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 1), (size_t)size, false)) { return UOS_EFAULT; }
    char source[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
    proc_user_copy(p, ARCH_SYSCALL_ARG(f, 1), source, (size_t)size, false);
    source[size] = 0;
    for (size_t i = 0; i < size; ++i) {
        if (!source[i]) { return UOS_ERROR; }
    }
    if (op == UOS_VFS_PIVOT_ROOT) { return arg || bytes ? UOS_ERROR : pivot_root(p, source); }
    if (op == UOS_VFS_OPEN_BENEATH) {
        if (process_root(p)) { return UOS_EACCES; }
        if (arg > 1 || bytes > UOS_VFS_PUBLIC_PATH || source[0] != '/') { return UOS_ERROR; }
        const char *root = arg ? "/data" : "/boot";
        size_t prefix = proc_length(root);
        if (prefix + size >= sizeof(absolute)) { return UOS_ERROR; }
        char full[RAMFS_PATH_MAX];
        proc_copy(full, root, prefix);
        proc_copy(full + prefix, source, (size_t)size + 1);
        bool directory;
        enum fs_result result = vfs_resolve("/", full, absolute, &directory);
        if (result != FS_OK) { return proc_numbered_error(result); }
        if (directory || !proc_ancestor(root, absolute)) { return UOS_EACCES; }
        if (bytes == UOS_VFS_PUBLIC_PATH) {
            for (const char *part = absolute + prefix; *part; ++part) {
                if (*part == '/' && part[1] == '.') { return UOS_EACCES; }
            }
        }
        uint64_t handle;
        result = kfile_open(p->owner, "/", absolute, KFILE_READ, &handle);
        return result == FS_OK ? (int64_t)handle : proc_numbered_error(result);
    }
    bool mutation = op == UOS_VFS_CHMOD || op == UOS_VFS_CHOWN || op == UOS_VFS_LINK || op == UOS_VFS_SYMLINK ||
        op == UOS_VFS_REFLINK || op == UOS_VFS_SNAPSHOT;
    if (mutation && !(p->permissions & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    enum fs_result r;
    if (op == UOS_VFS_LINK || op == UOS_VFS_SYMLINK || op == UOS_VFS_REFLINK || op == UOS_VFS_SNAPSHOT) {
        if (!bytes || bytes >= RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!proc_user_range(p, arg, (size_t)bytes, false)) { return UOS_EFAULT; }
        char target[RAMFS_PATH_MAX];
        proc_user_copy(p, arg, target, (size_t)bytes, false);
        target[bytes] = 0;
        for (size_t i = 0; i < bytes; ++i) {
            if (!target[i]) { return UOS_ERROR; }
        }
        const char *root = process_root(p);
        if (op == UOS_VFS_REFLINK) {
            r = vfs_clone_in(root, p->cwd, source, target);
        } else if (op == UOS_VFS_SNAPSHOT) {
            r = vfs_data_snapshot_in(root, p->cwd, source, target);
        } else {
            r = op == UOS_VFS_LINK ? vfs_link_in(root, p->cwd, source, target)
                                   : vfs_symlink_in(root, p->cwd, source, target);
        }
    } else {
        bool dir;
        r = vfs_resolve_in(
            process_root(p), p->cwd, source, absolute, &dir,
            op == UOS_VFS_STAT || op == UOS_VFS_CHMOD || op == UOS_VFS_CHOWN);
        if (r != FS_OK) { return r == FS_ACCESS ? UOS_EACCES : proc_numbered_error(r); }
        if (op == UOS_VFS_CHMOD) {
            if (arg > 0777) { return UOS_ERROR; }
            r = vfs_chmod(absolute, (unsigned)arg);
        } else if (op == UOS_VFS_CHOWN) {
            if (proc_address_space(p)->uid) { return UOS_EACCES; }
            if (arg > UINT32_MAX || bytes > UINT32_MAX) { return UOS_ERROR; }
            r = vfs_chown(absolute, (unsigned)arg, (unsigned)bytes);
        } else if (op == UOS_VFS_READLINK) {
            if (!bytes || bytes >= RAMFS_PATH_MAX) { return UOS_ERROR; }
            if (!proc_user_range(p, arg, (size_t)bytes, true)) { return UOS_EFAULT; }
            size_t actual;
            r = vfs_readlink(absolute, source, (size_t)bytes, &actual);
            if (r == FS_OK) {
                proc_user_copy(p, arg, source, actual, true);
                return (int64_t)actual;
            }
        } else if (op == UOS_VFS_STAT || op == UOS_VFS_LSTAT) {
            struct fs_metadata info;
            size_t result_bytes = bytes >= sizeof(struct uos_file_metadata) ? sizeof(struct uos_file_metadata)
                                                                            : offsetof(struct uos_file_metadata, uid);
            if (!proc_user_range(p, arg, result_bytes, true)) { return UOS_EFAULT; }
            r = vfs_metadata(absolute, &info);
            if (r == FS_OK) {
                struct uos_file_metadata result = {info.inode, info.bytes, info.created, info.modified,
                                                   info.mode,  info.links, info.uid,     info.gid};
                proc_user_copy(p, arg, &result, result_bytes, true);
            }
        } else {
            return UOS_ERROR;
        }
    }
    if (r == FS_ACCESS) { return UOS_EACCES; }
    if (r == FS_CROSS_DEVICE) { return UOS_EXDEV; }
    return r == FS_OK ? 0 : proc_numbered_error(r);
}

/* Task 577: paths of an unveiled process are checked before the call runs. */
static int64_t unveil_gate(struct process *p, const struct exception_frame *f)
{
    if (!proc_unveiled(p)) { return 0; }
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2),
             d = ARCH_SYSCALL_ARG(f, 3);
    int64_t r = 0;
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_STAT:
        case UOS_SYS_READDIR:
        case UOS_SYS_CHDIR:
        case UOS_SYS_STATFS:
        case UOS_SYS_FILEHASH: return proc_unveil_user(p, a, b, UOS_UNVEIL_READ);
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE: return proc_unveil_user(p, a, b, UOS_UNVEIL_CREATE);
        case UOS_SYS_REPLACE: return proc_unveil_user(p, a, b, UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE);
        case UOS_SYS_OPEN: {
            unsigned rights = (c & UOS_WRITE ? UOS_UNVEIL_WRITE : 0) | (c & UOS_CREATE ? UOS_UNVEIL_CREATE : 0);
            return proc_unveil_user(p, a, b, rights ? rights | (c & UOS_READ ? UOS_UNVEIL_READ : 0) : UOS_UNVEIL_READ);
        }
        case UOS_SYS_COPY:
            r = proc_unveil_user(p, a, b, UOS_UNVEIL_READ);
            return r ? r : proc_unveil_user(p, c, d, UOS_UNVEIL_CREATE);
        case UOS_SYS_RENAME:
        case UOS_SYS_PUBLISH:
            r = proc_unveil_user(p, a, b, UOS_UNVEIL_CREATE);
            return r ? r : proc_unveil_user(p, c, d, UOS_UNVEIL_CREATE);
        case UOS_SYS_VFS_CONTROL: return UOS_EACCES; /* no mounts or root changes */
        default: return 0;
    }
}

/* Task 597: report file calls that could touch /boot, the accounts or the
 * audit log to the security monitor (rights as unveil uses them). */
static void secmon_gate(struct process *p, const struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2),
             d = ARCH_SYSCALL_ARG(f, 3);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE: proc_secmon_user_path(p, a, b, UOS_UNVEIL_CREATE); break;
        case UOS_SYS_REPLACE: proc_secmon_user_path(p, a, b, UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE); break;
        case UOS_SYS_OPEN: {
            unsigned rights = (c & UOS_WRITE ? UOS_UNVEIL_WRITE : 0) | (c & UOS_CREATE ? UOS_UNVEIL_CREATE : 0);
            proc_secmon_user_path(p, a, b, rights ? rights : UOS_UNVEIL_READ);
            break;
        }
        case UOS_SYS_COPY:
            proc_secmon_user_path(p, a, b, UOS_UNVEIL_READ);
            proc_secmon_user_path(p, c, d, UOS_UNVEIL_CREATE);
            break;
        case UOS_SYS_RENAME:
        case UOS_SYS_PUBLISH:
            proc_secmon_user_path(p, a, b, UOS_UNVEIL_CREATE);
            proc_secmon_user_path(p, c, d, UOS_UNVEIL_CREATE);
            break;
        default: break;
    }
}

int64_t syscall_file(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2);
    unsigned char buffer[512];
    size_t count = 0;
    enum fs_result r;
    secmon_gate(p, f);
    int64_t veto = unveil_gate(p, f);
    if (veto) { return veto; }
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_STATFS: {
            if (!b || b >= RAMFS_PATH_MAX) { return UOS_ERROR; }
            if (!proc_user_range(p, c, sizeof(struct uos_fs_info), true) || !proc_user_range(p, a, (size_t)b, false)) {
                return UOS_EFAULT;
            }
            char path[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
            proc_user_copy(p, a, path, (size_t)b, false);
            for (size_t i = 0; i < b; ++i) {
                if (!path[i]) { return UOS_ERROR; }
            }
            path[b] = 0;
            bool dir;
            r = vfs_resolve_in(process_root(p), p->cwd, path, absolute, &dir, true);
            if (r != FS_OK) { return r == FS_NOT_FOUND ? UOS_ENOENT : UOS_ERROR; }
            struct vfs_volume_info info;
            r = vfs_volume_info(absolute, &info);
            if (r != FS_OK) { return UOS_ERROR; }
            struct uos_fs_info out = {info.max_write_bytes, info.type, info.version, info.nodes, info.used, info.flags};
            proc_user_copy(p, c, &out, sizeof(out), true);
            return 0;
        }
        case UOS_SYS_SENDFILE: return proc_sendfile_call(p, a, b, c, ARCH_SYSCALL_ARG(f, 3));
        case UOS_SYS_IORING_SETUP:
        case UOS_SYS_IORING_ENTER: return proc_ioring_call(p, a, ARCH_SYSCALL_NUMBER(f) == UOS_SYS_IORING_SETUP, b, c);
        case UOS_SYS_RENAME:
        case UOS_SYS_PUBLISH: {
            uint64_t d = ARCH_SYSCALL_ARG(f, 3);
            if (!b || b >= RAMFS_PATH_MAX || !d || d >= RAMFS_PATH_MAX) { return UOS_ERROR; }
            if (!proc_user_range(p, a, (size_t)b, false) || !proc_user_range(p, c, (size_t)d, false)) {
                return UOS_EFAULT;
            }
            char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
            proc_user_copy(p, a, from, (size_t)b, false);
            proc_user_copy(p, c, to, (size_t)d, false);
            for (size_t i = 0; i < b; ++i) {
                if (!from[i]) { return UOS_ERROR; }
            }
            for (size_t i = 0; i < d; ++i) {
                if (!to[i]) { return UOS_ERROR; }
            }
            from[b] = 0;
            to[d] = 0;
            r = vfs_move_in(process_root(p), p->cwd, from, to, ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PUBLISH);
            switch (r) {
                case FS_OK: return 0;
                case FS_NOT_FOUND: return UOS_ENOENT;
                case FS_EXISTS: return UOS_EEXIST;
                case FS_BUSY: return UOS_EBUSY;
                case FS_CROSS_DEVICE: return UOS_EXDEV;
                case FS_READ_ONLY: return UOS_EROFS;
                case FS_IS_DIR: return UOS_EISDIR;
                case FS_ACCESS: return UOS_EACCES;
                default: return UOS_ERROR;
            }
        }
        case UOS_SYS_COPY:
        case UOS_SYS_FILEHASH: return file_operation(p, f);
        case UOS_SYS_SYNC: return user_vm_sync_files(&p->vm) && vfs_data_sync() == FS_OK ? 0 : UOS_ERROR;
        case UOS_SYS_PACKAGE_PATH: {
            if (process_root(p)) { return UOS_EACCES; }
            char name[17], path[RAMFS_PATH_MAX];
            if (!b || b >= sizeof(name)) { return UOS_ERROR; }
            if (!proc_user_range(p, a, (size_t)b, false)) { return UOS_EFAULT; }
            proc_user_copy(p, a, name, (size_t)b, false);
            for (size_t i = 0; i < b; ++i) {
                if (!name[i]) { return UOS_ERROR; }
            }
            name[b] = 0;
            r = package_path(name, path);
            return r == FS_OK       ? proc_string_out(p, c, ARCH_SYSCALL_ARG(f, 3), path)
                : r == FS_NOT_FOUND ? UOS_ENOENT
                                    : UOS_ERROR;
        }
        case UOS_SYS_VFS_CONTROL: return vfs_control(p, f);
        case UOS_SYS_STAT:
        case UOS_SYS_READDIR:
        case UOS_SYS_CHDIR: return path_call(p, f);
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_REPLACE: {
            if (!b || b >= RAMFS_PATH_MAX || (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_REMOVE && c > 1) ||
                (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_REPLACE && ARCH_SYSCALL_ARG(f, 3) > VFS_BOOT_FILE_MAX)) {
                return UOS_ERROR;
            }
            if (!proc_user_range(p, a, (size_t)b, false) ||
                (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_REPLACE &&
                 !proc_user_range(p, c, (size_t)ARCH_SYSCALL_ARG(f, 3), false))) {
                return UOS_EFAULT;
            }
            char requested[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
            bool dir;
            proc_user_copy(p, a, requested, (size_t)b, false);
            for (size_t i = 0; i < b; ++i) {
                if (!requested[i]) { return UOS_ERROR; }
            }
            requested[b] = 0;
            if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_REMOVE) {
                r = vfs_resolve_in(process_root(p), p->cwd, requested, absolute, &dir, false);
                if (r == FS_OK && c) {
                    if (proc_ancestor(absolute, filesystem_cwd())) { return UOS_ERROR; }
                    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
                        const struct process *peer = proc_task_at(proc_scheduled_slot(i));
                        if (proc_live(peer) && proc_ancestor(absolute, peer->cwd)) { return UOS_ERROR; }
                    }
                }
                if (r == FS_OK) { r = vfs_remove(absolute, c != 0); }
                return r == FS_OK ? 0 : r == FS_ACCESS ? UOS_EACCES : UOS_ERROR;
            }
            r = vfs_prepare_in(process_root(p), p->cwd, requested, absolute);
            if (r != FS_OK) { return UOS_ERROR; }
            if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MKDIR) {
                r = vfs_mkdir(absolute);
                return r == FS_OK ? 0 : proc_file_error(r, false);
            }
            size_t bytes = (size_t)ARCH_SYSCALL_ARG(f, 3);
            if (bytes > vfs_write_limit(absolute)) { return UOS_ERROR; }
            void *content = bytes <= sizeof(process_io.file) ? process_io.file : kvmalloc(bytes);
            if (!content) { return UOS_ENOMEM; }
            proc_user_copy(p, c, content, bytes, false);
            r = vfs_write(absolute, content, bytes);
            if (content == process_io.file) {
                proc_zero(content, bytes);
            } else {
                (void)kfree(content);
            }
            return r == FS_OK ? (int64_t)bytes : proc_file_error(r, false);
        }
        case UOS_SYS_FD_DUP:
        case UOS_SYS_FD_SET:
        case UOS_SYS_FD_LIST: return proc_descriptor_call(p, f);
        case UOS_SYS_OPEN:
            if (!b || b >= RAMFS_PATH_MAX ||
                c > (UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC | UOS_EXCL | UOS_APPEND | UOS_CLOEXEC)) {
                return UOS_ERROR;
            }
            if (!proc_descriptor_room(p)) { return UOS_ENOSPC; }
            if (!proc_user_range(p, a, (size_t)b, false)) { return UOS_EFAULT; }
            proc_user_copy(p, a, buffer, (size_t)b, false);
            for (size_t i = 0; i < b; ++i) {
                if (!buffer[i]) { return UOS_ERROR; }
            }
            buffer[b] = 0;
            {
                uint64_t handle;
                r = kfile_open_in(p->owner, process_root(p), p->cwd, (const char *)buffer, (unsigned)c, &handle);
                if (r == FS_ACCESS) { return UOS_EACCES; }
                if (r == FS_NO_HANDLES) { return UOS_ENOSPC; }
                if (r != FS_OK) { return r == FS_EXISTS && (c & UOS_EXCL) ? UOS_EEXIST : proc_file_error(r, false); }
                if (handle > INT64_MAX) {
                    (void)kfile_close(p->owner, handle);
                    return UOS_ERROR;
                }
                return (int64_t)handle;
            }
        case UOS_SYS_FSTAT: {
            if (!proc_user_range(p, b, sizeof(struct uos_file_info), true)) { return UOS_EFAULT; }
            struct kfile_status status;
            r = kfile_stat(p->owner, a, &status);
            if (r != FS_OK) { return proc_file_error(r, true); }
            struct uos_file_info out = {.bytes = status.bytes, .offset = status.offset, .flags = status.flags};
            proc_user_copy(p, b, &out, sizeof(out), true);
            return 0;
        }
        case UOS_SYS_READ:
        case UOS_SYS_PREAD: {
            bool positioned = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PREAD;
            if (c > sizeof(buffer)) { return UOS_ERROR; }
            if (!proc_user_range(p, b, (size_t)c, true)) { return UOS_EFAULT; }
            r = positioned ? kfile_pread(p->owner, a, buffer, (size_t)c, ARCH_SYSCALL_ARG(f, 3), &count)
                           : kfile_read(p->owner, a, buffer, (size_t)c, &count);
            if (r != FS_OK) { return proc_file_error(r, positioned); }
            proc_user_copy(p, b, buffer, count, true);
            return (int64_t)count;
        }
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE: {
            bool positioned = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PWRITE;
            if (c > UOS_V7_STREAM_BYTES || (c > sizeof(buffer) && !kfile_v7_stream(p->owner, a))) { return UOS_ERROR; }
            if (!proc_user_range(p, b, (size_t)c, false)) { return UOS_EFAULT; }
            void *payload = c <= sizeof(buffer) ? buffer : kvmalloc((size_t)c);
            if (!payload) { return UOS_ENOMEM; }
            proc_user_copy(p, b, payload, (size_t)c, false);
            uint64_t offset = ARCH_SYSCALL_ARG(f, 3);
            bool queued = proc_queue_storage_write(
                p->owner, a, payload, (size_t)c, offset, positioned ? STORAGE_WRITE_POSITIONED : STORAGE_WRITE_RAW);
            r = queued       ? FS_OK
                : positioned ? kfile_pwrite(p->owner, a, payload, (size_t)c, offset, &count)
                             : kfile_write(p->owner, a, payload, (size_t)c, &count);
            if (payload != buffer) { (void)kfree(payload); }
            if (queued) { return 0; }
            return r == FS_OK ? (int64_t)count : proc_file_error(r, positioned);
        }
        case UOS_SYS_FTRUNCATE: r = kfile_truncate(p->owner, a, b); return r == FS_OK ? 0 : proc_file_error(r, true);
        case UOS_SYS_SEEK: {
            uint64_t offset;
            if (c > 2) { return UOS_ERROR; }
            r = kfile_seek64(p->owner, a, (int64_t)b, (enum kfile_whence)c, &offset);
            return r == FS_OK ? (int64_t)offset : UOS_ERROR;
        }
        case UOS_SYS_CLOSE: return kfile_close(p->owner, a) == FS_OK ? 0 : UOS_ERROR;
        default: return UOS_ERROR;
    }
}
