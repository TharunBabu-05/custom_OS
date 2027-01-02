#include "process_internal.h"

static const struct descriptor_ops fd_ops[FD_KIND_COUNT];

void proc_close_sockets(uint64_t owner)
{
    (void)packet_capture_stop(owner);
    udp_close_owner(owner);
    tcp_close_owner(owner, proc_ticks_ms(timer_ticks(), timer_frequency()));
}

uint64_t proc_numbered_owner(uint64_t owner) { return owner | (1ULL << 60); }

bool proc_numbered_socket(unsigned kind) { return kind == FD_UDP || kind == FD_TCP || kind == FD_TCP_LISTENER; }

bool proc_numbered_socket_token(const struct process *p, uint64_t token, bool udp)
{
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = p->numbered[i];
        if (fd.token == token && (udp ? fd.kind == FD_UDP : fd.kind == FD_TCP || fd.kind == FD_TCP_LISTENER)) {
            return true;
        }
    }
    return false;
}

bool proc_numbered_timer_token(const struct process *p, uint64_t token)
{
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        if (p->numbered[i].kind == FD_TIMER && p->numbered[i].token == token) { return true; }
    }
    return false;
}

bool proc_numbered_ipc(unsigned kind) { return kind == FD_IPC_LISTENER || kind == FD_IPC_CHANNEL; }

bool proc_numbered_ipc_token(const struct process *p, uint64_t token)
{
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = p->numbered[i];
        if (proc_numbered_ipc(fd.kind) && fd.token == token) { return true; }
    }
    return false;
}

void proc_close_process_files(uint64_t owner)
{
    fuse_cancel(proc_numbered_owner(owner));
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    ourhv_close_owner(proc_numbered_owner(owner));
    tunnel_release(owner);
    tunnel_release(proc_numbered_owner(owner));
#endif
    fb_desktop_canvas_release(owner);
    fb_desktop_canvas_release(proc_numbered_owner(owner));
    (void)kfile_close_owner(owner);
    (void)kfile_close_owner(proc_numbered_owner(owner));
}

struct byte_pipe *proc_descriptor_pipe(const struct process *p, unsigned kind)
{
    if (!proc_channel.proc_active || !p->pipe_stage) { return NULL; }
    if (kind == FD_INPUT && p->pipe_stage > 1) { return &proc_channel.rings[p->pipe_stage - 2]; }
    if (kind == FD_OUTPUT && p->pipe_stage < proc_channel.count) { return &proc_channel.rings[p->pipe_stage - 1]; }
    return NULL;
}

uint64_t proc_descriptor_file(const struct process *p, struct numbered_fd fd, uint64_t *owner)
{
    *owner = p->owner;
    if (fd.kind == FD_INPUT) { return p->stdin_handle; }
    if (fd.kind == FD_OUTPUT) { return p->stdout_handle; }
    if (fd.kind != FD_FILE) { return 0; }
    *owner = proc_numbered_owner(p->owner);
    return fd.token;
}

uint64_t proc_fd_owner(const struct process *p, struct numbered_fd fd)
{ return fd.object ? fd.object->owner : p->owner; }

static void fd_object_close(uint64_t owner, uint64_t token, unsigned kind)
{
    if (kind == FD_TIMER) {
        (void)user_timer_close(owner, token);
    } else if (kind == FD_UDP) {
        (void)udp_close(owner, token);
    } else if (kind == FD_WATCH) {
        vfs_watch_close((void *)(uintptr_t)token);
    } else if (kind == FD_PRESSURE) {
        (void)token; /* nothing outside the reference */
    } else if (kind == FD_SHM) {
        (void)user_shm_put((struct user_shm *)(uintptr_t)token);
    } else {
        (void)tcp_close(owner, token, proc_ticks_ms(timer_ticks(), timer_frequency()));
    }
}

bool proc_fd_reference_get(struct fd_reference *object)
{
    if (object->refs == UINT32_MAX) { return false; }
    ++object->refs;
    return true;
}

void proc_fd_reference_put(struct fd_reference *object)
{
    if (--object->refs) { return; }
    fd_object_close(object->owner, object->token, object->kind);
    (void)kfree(object);
}

static void ipc_fd_close(struct process *p, struct numbered_fd fd) { (void)proc_ipc_close(p, fd.token); }

static void stream_fd_close(struct process *p, struct numbered_fd fd)
{
    struct byte_pipe *pipe = proc_descriptor_pipe(p, fd.kind);
    if (pipe) {
        if (fd.kind == FD_INPUT) {
            byte_pipe_close_reader(pipe);
        } else {
            byte_pipe_close_writer(pipe);
        }
    }
    uint64_t owner, token = proc_descriptor_file(p, fd, &owner);
    if (token) { (void)kfile_close(owner, token); }
    if (fd.kind == FD_INPUT) { p->stdin_handle = 0; }
    if (fd.kind == FD_OUTPUT) { p->stdout_handle = 0; }
}

void proc_numbered_close(struct process *p, unsigned slot)
{
    bool shared;
    struct numbered_fd old = fd_table_detach(p->numbered, UOS_NUMBERED_FD_MAX, slot, FD_LOCAL, &shared);
    if (!old.kind) { return; }
    ++p->fd_generation[slot];
    if (old.object) {
        proc_fd_reference_put(old.object);
        return;
    }
    if (old.kind == FD_LOCAL) {
        local_socket_close(old.token);
        return;
    }
    if (shared) { return; }
    const struct descriptor_ops *ops = &fd_ops[old.kind];
    if (ops->close) { ops->close(p, old); }
}

/* Worker CPUs closed or replaced these entries in the round that just
 * ended; no slice can still be using them. */
static uint64_t fd_drained;
void proc_fd_drain(struct process *space)
{
    struct fd_deferred done = space->fd_deferred;
    space->fd_deferred.count = 0;
    for (unsigned i = 0; i < done.count; ++i) {
        const struct descriptor_ops *ops = &fd_ops[done.entries[i].kind];
        if (ops->close) { ops->close(space, done.entries[i]); }
    }
    fd_drained += done.count;
}

uint64_t proc_fd_drained(void) { return fd_drained; }

static int64_t pipe_transfer(struct process *p, bool reading, bool *blocked)
{
    *blocked = false;
    size_t n = 0;
    enum byte_pipe_result r;
    struct byte_pipe *ring = &proc_channel.rings[p->pipe_stage - 1 - (reading ? 1u : 0u)];
    if (reading) {
        if (!proc_user_range(p, p->pipe_address, p->pipe_bytes, true)) { return UOS_EFAULT; }
        r = byte_pipe_read(ring, p->pipe_buffer, p->pipe_bytes, &n);
    } else {
        r = byte_pipe_write(ring, p->pipe_buffer, p->pipe_bytes);
        n = p->pipe_bytes;
    }
    if (r == BYTE_PIPE_AGAIN) {
        *blocked = true;
        return 0;
    }
    if (r != BYTE_PIPE_OK) {
        if (p->pipe_legacy) { p->io_failed = true; }
        return r == BYTE_PIPE_BROKEN ? UOS_EPIPE : UOS_ERROR;
    }
    if (reading) {
        proc_user_copy(p, p->pipe_address, p->pipe_buffer, n, true);
        proc_pipe_read += n;
    } else {
        proc_pipe_written += n;
    }
    return (int64_t)n;
}

void proc_pipeline_cancel(void)
{
    for (unsigned i = 0; i < proc_channel.count; ++i) {
        struct process *p = proc_task_at(proc_channel.slots[i]);
        if (proc_live(p)) { proc_stop_process(p, CANCELLED, 130, UOS_SIGINT); }
    }
}

/* All pipe progress/collection runs under the canonical kernel root. */
void proc_pipeline_refresh(void)
{
    if (!proc_channel.proc_active) { return; }
    struct process *parent = proc_task_at(proc_channel.parent);
    if (!proc_live(parent)) {
        proc_pipeline_cancel();
    } else if (proc_channel.stopped && !proc_channel.cancelled) {
        return;
    }
    for (unsigned i = 0; i + 1 < proc_channel.count; ++i) {
        struct byte_pipe *ring = &proc_channel.rings[i];
        if (!proc_live(proc_task_at(proc_channel.slots[i])) && ring->writer) { byte_pipe_close_writer(ring); }
        if (!proc_live(proc_task_at(proc_channel.slots[i + 1])) && ring->reader) { byte_pipe_close_reader(ring); }
    }
    for (unsigned round = 0; round < 2; ++round) {
        for (unsigned i = 0; i < proc_channel.count; ++i) {
            struct process *p = proc_task_at(proc_channel.slots[i]);
            if (p->status != PIPE_READ_WAIT && p->status != PIPE_WRITE_WAIT) { continue; }
            if (p->worker_pipe_wait) {
                unsigned slot = p->worker_pipe_slot;
                struct byte_pipe *ring = proc_descriptor_pipe(p, p->numbered[slot].kind);
                if (!ring || p->worker_pipe_generation != p->fd_generation[slot]) {
                    proc_wait_complete(p, UOS_EBADF);
                    continue;
                }
                bool reading = p->status == PIPE_READ_WAIT;
                if (ring->reader && ring->writer &&
                    (reading ? !ring->count : p->pipe_bytes > BYTE_PIPE_CAPACITY - ring->count)) {
                    continue;
                }
                /* Resume at the SVC on its scheduled lane. The scheduler
                 * observes readiness only after all workers have quiesced. */
                arch_frame_restart_syscall(&p->context);
                proc_set_status(p, READY);
                ++p->wakes;
                continue;
            }
            bool blocked;
            int64_t result = pipe_transfer(p, p->status == PIPE_READ_WAIT, &blocked);
            if (!blocked) {
                ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)result;
                proc_set_status(p, READY);
                p->pipe_bytes = 0;
                proc_zero(p->pipe_buffer, sizeof(p->pipe_buffer));
            }
        }
    }
    for (unsigned i = 0; i < proc_channel.count; ++i) {
        if (proc_live(proc_task_at(proc_channel.slots[i]))) { return; }
    }
    proc_pipe_left_code = proc_task_at(proc_channel.slots[0])->code;
    proc_pipe_right_code = proc_task_at(proc_channel.slots[proc_channel.count - 1])->code;
    int result = 0;
    bool clean = true;
    bool retain = proc_channel.managed && !proc_channel.attached && proc_live(parent);
    struct process *leader = proc_task_at(proc_channel.slots[0]);
    for (unsigned i = 0; i < proc_channel.count; ++i) {
        struct process *stage = proc_task_at(proc_channel.slots[i]);
        if (stage->code) { result = stage->code; }
        if (!i && retain) { continue; }
        if (!proc_reap_process(stage)) { clean = false; }
        if (!proc_free_task(proc_channel.slots[i])) { clean = false; }
    }
    if (proc_channel.cancelled) { result = 130; }
    if (!clean) {
        proc_child_cleanup_failed = true;
        result = 126;
    }
    if (proc_channel.staged_output) {
        uint64_t handle = proc_channel.staged_output;
        if (!result && !proc_live(parent)) { result = 130; }
        if (!result) {
            vfs_identity(parent->uid, parent->gid);
            vfs_identity_groups(parent->cred.groups, parent->cred.group_count);
            if (kfile_publish_stage(PROCESS_PIPE_OUTPUT_OWNER, handle) != FS_OK) { result = 74; }
            vfs_identity(0, 0);
        }
        if (kfile_close(PROCESS_PIPE_OUTPUT_OWNER, handle) != FS_OK && !result) { result = 74; }
    }
    proc_children_reaped += proc_channel.count - (unsigned)retain;
    proc_child_last_code = result;
    ++proc_pipe_completions;
    if (retain) {
        leader->pipe_stage = 0;
        leader->suspended_at = 0;
        leader->code = result;
    } else if (proc_live(parent)) {
        parent->wait_child = SERVICE_SLOT_BASE;
        ARCH_SYSCALL_RESULT(&parent->context) = (uint64_t)result;
        proc_set_status(parent, READY);
        proc_input_clear_on(parent->vt);
    }
    proc_zero(&proc_channel, sizeof(proc_channel));
}

static unsigned socket_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)now;
    if (!(p->permissions & UOS_ALLOW_NETWORK)) { return UOS_EVENT_ERROR; }
    uint64_t owner = proc_fd_owner(p, fd);
    return fd.kind == FD_UDP ? udp_ready(owner, fd.token) : tcp_ready(owner, fd.token);
}

unsigned proc_timer_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    struct uos_timer_info_us info;
    if (user_timer_info(proc_fd_owner(p, fd), fd.token, proc_ticks_us(now, timer_frequency()), &info)) {
        return UOS_EVENT_HANGUP;
    }
    return info.pending ? UOS_EVENT_READ : 0;
}

static unsigned stream_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)now;
    struct byte_pipe *pipe = proc_descriptor_pipe(p, fd.kind);
    if (pipe) {
        if (fd.kind == FD_INPUT) {
            return (pipe->count || !pipe->writer ? UOS_EVENT_READ : 0) | (!pipe->writer ? UOS_EVENT_HANGUP : 0);
        }
        return !pipe->reader ? UOS_EVENT_HANGUP : pipe->count < BYTE_PIPE_CAPACITY ? UOS_EVENT_WRITE : 0;
    }
    uint64_t owner, token = proc_descriptor_file(p, fd, &owner);
    if (token) {
        unsigned ready = kfile_ready(owner, token);
        return p->permissions & UOS_ALLOW_FILE_WRITE ? ready : ready & ~UOS_EVENT_WRITE;
    }
    if (fd.kind != FD_INPUT) {
        return proc_foreground_slot(p) < SERVICE_SLOT_BASE ? UOS_EVENT_WRITE : UOS_EVENT_HANGUP;
    }
    return proc_terminal_access(p) ? (proc_tty_available(p) ? UOS_EVENT_READ : 0) : UOS_EVENT_HANGUP;
}

unsigned proc_numbered_ready(struct process *space, unsigned slot, uint64_t now)
{
    if (slot >= UOS_NUMBERED_FD_MAX) { return UOS_EVENT_ERROR; }
    struct numbered_fd fd = space->numbered[nospec_index(slot, UOS_NUMBERED_FD_MAX)];
    const struct descriptor_ops *ops = &fd_ops[fd.kind];
    return ops->ready ? ops->ready(space, fd, now) : UOS_EVENT_ERROR;
}

int64_t proc_file_error(enum fs_result result, bool extended)
{
    if (result == FS_NO_SPACE) { return UOS_ENOSPC; }
    if (extended && result == FS_BAD_HANDLE) { return UOS_EBADF; }
    if (extended && result == FS_BUSY) { return UOS_EBUSY; }
    return UOS_ERROR;
}

_Static_assert(
    (int)UOS_EXCL == (int)KFILE_EXCL && (int)UOS_APPEND == (int)KFILE_APPEND && (int)UOS_CLOEXEC == (int)KFILE_CLOEXEC,
    "file handle ABI");

int64_t proc_descriptor_call(struct process *p, struct exception_frame *f)
{
    uint64_t handle = ARCH_SYSCALL_ARG(f, 0), arg = ARCH_SYSCALL_ARG(f, 1), value = ARCH_SYSCALL_ARG(f, 2);
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_FD_LIST) {
        if (!proc_user_range(p, handle, sizeof(struct uos_fd_table), true)) { return UOS_EFAULT; }
        struct kfile_entry entries[KFILE_LIMIT];
        struct uos_fd_table out = {0};
        out.count = (uint32_t)kfile_list_owner(p->owner, p->stdin_handle, p->stdout_handle, entries);
        if (out.count > UOS_FD_MAX) { out.count = UOS_FD_MAX; }
        for (unsigned i = 0; i < out.count; ++i) {
            const struct kfile_entry *e = &entries[i];
            out.entries[i] = (struct uos_fd_entry){
                e->token, e->status.bytes, e->status.offset, e->status.flags, e->descriptor_flags};
        }
        proc_user_copy(p, handle, &out, sizeof(out), true);
        return 0;
    }
    if (handle == p->stdin_handle || handle == p->stdout_handle) { return UOS_EBADF; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_FD_DUP) {
        if (arg > (UOS_READ | UOS_WRITE) || (value && value != UOS_CLOEXEC)) { return UOS_ERROR; }
        if (!proc_descriptor_room(p)) { return UOS_ENOSPC; }
        uint64_t duplicate;
        enum fs_result r = kfile_dup(p->owner, handle, (unsigned)arg, (unsigned)value, &duplicate);
        if (r == FS_NO_HANDLES) { return UOS_ENOSPC; }
        return r == FS_OK ? (int64_t)duplicate : proc_file_error(r, true);
    }
    if (value > 1 || (arg != UOS_CLOEXEC && arg != UOS_APPEND)) { return UOS_ERROR; }
    enum fs_result r = arg == UOS_CLOEXEC ? kfile_set_cloexec(p->owner, handle, value != 0)
                                          : kfile_set_append(p->owner, handle, value != 0);
    return r == FS_OK ? 0 : proc_file_error(r, true);
}

int64_t proc_numbered_error(enum fs_result r)
{
    switch (r) {
        case FS_BAD_HANDLE: return UOS_EBADF;
        case FS_NOT_FOUND: return UOS_ENOENT;
        case FS_EXISTS: return UOS_EEXIST;
        case FS_ACCESS: return UOS_EBADF;
        case FS_IS_DIR: return UOS_EISDIR;
        case FS_READ_ONLY: return UOS_EROFS;
        case FS_NO_HANDLES:
        case FS_NO_SPACE: return UOS_ENOSPC;
        case FS_BUSY: return UOS_EBUSY;
        case FS_NO_MEMORY: return UOS_ENOMEM;
        case FS_AGAIN: return UOS_EAGAIN;
        case FS_NOT_TTY: return UOS_ENOTTY;
        case FS_LOOP: return UOS_ELOOP;
        default: return UOS_ERROR;
    }
}

unsigned proc_descriptor_count(const struct process *p)
{
    unsigned used = kfile_count_owner(p->owner);
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        unsigned kind = p->numbered[i].kind;
        used += kind && kind != FD_INPUT && kind != FD_OUTPUT && kind != FD_CONSOLE;
    }
    return used;
}

unsigned proc_descriptor_room(const struct process *p)
{
    unsigned limit = p->descriptor_limit;
    uint64_t nofile = proc_address_space((struct process *)p)->limits[UOS_RLIMIT_NOFILE];
    if (nofile && (!limit || nofile < limit)) { limit = (unsigned)nofile; }
    if (!limit) { return UOS_NUMBERED_FD_MAX; }
    unsigned used = proc_descriptor_count(p);
    return used < limit ? limit - used : 0;
}

static unsigned numbered_free(const struct process *p)
{
    if (!proc_descriptor_room(p)) { return UOS_NUMBERED_FD_MAX; }
    unsigned slot = 0;
    while (slot < UOS_NUMBERED_FD_MAX && p->numbered[slot].kind) { ++slot; }
    return slot;
}

static int64_t numbered_install(struct process *p, unsigned slot, unsigned kind, int64_t token, unsigned flags)
{
    if (token < 0) { return token; }
    p->numbered[slot] =
        (struct numbered_fd){.token = (uint64_t)token, .kind = (uint8_t)kind, .flags = (uint8_t)(flags & UOS_CLOEXEC)};
    return slot;
}

static int64_t numbered_install_object(struct process *p, unsigned slot, unsigned kind, int64_t token, uint64_t owner)
{
    if (token < 0) { return token; }
    struct fd_reference *object = kmalloc(sizeof(*object));
    if (!object) {
        fd_object_close(owner, (uint64_t)token, kind);
        return UOS_ENOMEM;
    }
    *object = (struct fd_reference){owner, (uint64_t)token, kind, 1};
    (void)numbered_install(p, slot, kind, token, 0);
    p->numbered[slot].object = object;
    return slot;
}

/* Task 579: put a restored descriptor in the slot it had. Timers become
 * reference-counted objects as at open; the token is closed on failure. */
int64_t proc_numbered_restore(struct process *p, unsigned slot, unsigned kind, uint64_t token, unsigned flags)
{
    if (slot >= UOS_NUMBERED_FD_MAX || p->numbered[slot].kind) {
        if (kind == FD_TIMER) { fd_object_close(proc_numbered_owner(p->owner), token, kind); }
        return UOS_EBADF;
    }
    int64_t result = kind == FD_TIMER
        ? numbered_install_object(p, slot, kind, (int64_t)token, proc_numbered_owner(p->owner))
        : numbered_install(p, slot, kind, (int64_t)token, flags);
    if (result >= 0) { p->numbered[slot].flags = (uint8_t)flags; }
    return result;
}

/* Install an object in the lowest free slot; on failure the token is closed. */
int64_t proc_numbered_object(struct process *p, unsigned kind, uint64_t token, unsigned flags)
{
    unsigned slot = numbered_free(p);
    if (slot == UOS_NUMBERED_FD_MAX) {
        fd_object_close(p->owner, token, kind);
        return UOS_ENOSPC;
    }
    int64_t result = numbered_install_object(p, slot, kind, (int64_t)token, p->owner);
    if (result >= 0) { p->numbered[slot].flags = flags; }
    return result;
}

static int64_t numbered_pair(struct process *p, uint64_t output, uint64_t flags, bool terminal)
{
    if (flags && flags != UOS_CLOEXEC) { return UOS_ERROR; }
    if (!proc_user_range(p, output, 2 * sizeof(int), true)) { return UOS_EFAULT; }
    if (proc_descriptor_room(p) < 2) { return UOS_ENOSPC; }
    int slots[2];
    unsigned count = 0;
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX && count < 2; ++i) {
        if (!p->numbered[i].kind) { slots[count++] = (int)i; }
    }
    if (count < 2) { return UOS_ENOSPC; }
    uint64_t tokens[2];
    int64_t result = terminal ? local_socket_pty(p->owner, tokens) : local_socket_pair(p->owner, tokens);
    if (result) { return result; }
    for (unsigned i = 0; i < 2; ++i) {
        (void)numbered_install(p, (unsigned)slots[i], FD_LOCAL, (int64_t)tokens[i], (unsigned)flags);
        p->numbered[slots[i]].flags |=
            terminal ? NUMBERED_PTY : NUMBERED_PIPE | (i ? NUMBERED_NO_READ : NUMBERED_NO_WRITE);
    }
    proc_user_copy(p, output, slots, sizeof(slots), true);
    return 0;
}

static int64_t numbered_open(struct process *p, uint64_t address, uint64_t bytes, uint64_t flags)
{
    if (!bytes || bytes >= RAMFS_PATH_MAX ||
        flags > (UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC | UOS_EXCL | UOS_APPEND | UOS_CLOEXEC)) {
        return UOS_ERROR;
    }
    if (!proc_user_range(p, address, (size_t)bytes, false)) { return UOS_EFAULT; }
    char path[RAMFS_PATH_MAX];
    proc_user_copy(p, address, path, (size_t)bytes, false);
    for (size_t i = 0; i < bytes; ++i) {
        if (!path[i]) { return UOS_ERROR; }
    }
    path[bytes] = 0;
    unsigned slot = numbered_free(p);
    if (slot == UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner = proc_numbered_owner(p->owner);
    char resolved[RAMFS_PATH_MAX];
    bool directory;
    if (vfs_resolve_in(process_root(p), p->cwd, path, resolved, &directory, true) == FS_OK && !directory &&
        net_equal((const uint8_t *)resolved, (const uint8_t *)"/dev/ptmx", sizeof("/dev/ptmx"))) {
        if ((flags & ~UOS_CLOEXEC) != (UOS_READ | UOS_WRITE)) { return UOS_EACCES; }
        int64_t result = numbered_install(p, slot, FD_LOCAL, local_socket_ptmx(owner), (unsigned)flags);
        if (result >= 0) { p->numbered[slot].flags |= NUMBERED_PTY; }
        return result;
    }
    if ((flags & UOS_WRITE) && !(p->permissions & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    unsigned rights = (flags & UOS_WRITE ? UOS_UNVEIL_WRITE : 0) | (flags & UOS_CREATE ? UOS_UNVEIL_CREATE : 0);
    int64_t veto = proc_unveil_path(p, path, rights ? rights : UOS_UNVEIL_READ); /* task 577 */
    if (veto) { return veto; }
    proc_secmon_path(p, path, rights ? rights : UOS_UNVEIL_READ); /* task 597: same bits */
    uint64_t token;
    enum fs_result r = kfile_open_in(owner, process_root(p), p->cwd, path, (unsigned)flags & ~UOS_CLOEXEC, &token);
    if (r != FS_OK) { return r == FS_ACCESS ? UOS_EACCES : proc_numbered_error(r); }
    return numbered_install(p, slot, FD_FILE, (int64_t)token, (unsigned)flags);
}

static int64_t numbered_object_open(struct process *p, uint64_t operation, uint64_t arg, uint64_t bytes, uint64_t pid)
{
    if (((operation >= UOS_NFD_UDP_OPEN && operation <= UOS_NFD_TCP_ACCEPT) ||
         operation == UOS_NFD_TCP_LISTEN_CONFIG) &&
        !(p->permissions & UOS_ALLOW_NETWORK)) {
        return UOS_EACCES;
    }
    unsigned slot = numbered_free(p);
    if (slot == UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner = proc_numbered_owner(p->owner);
    switch (operation) {
        case UOS_NFD_SOCKET:
            if (arg != UOS_AF_UNIX || bytes > UINT32_MAX || (pid && pid != UOS_CLOEXEC)) { return UOS_ERROR; }
            return numbered_install(
                p, slot, FD_LOCAL, local_socket_open_in(p->owner, (unsigned)bytes, p->namespaces.ipc), (unsigned)pid);
        case UOS_NFD_ACCEPT:
            if (arg >= UOS_NUMBERED_FD_MAX || p->numbered[arg].kind != FD_LOCAL) { return UOS_EBADF; }
            return numbered_install(p, slot, FD_LOCAL, local_socket_accept(p->numbered[arg].token), 0);
        case UOS_NFD_UDP_OPEN: {
            if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
            struct uos_udp_peer peer;
            if (!proc_user_range(p, arg, sizeof(peer), false)) { return UOS_EFAULT; }
            proc_user_copy(p, arg, &peer, sizeof(peer), false);
            return numbered_install_object(p, slot, FD_UDP, udp_open(owner, &peer), owner);
        }
        case UOS_NFD_TCP_OPEN: {
            struct uos_tcp_peer peer;
            if (!proc_user_range(p, arg, sizeof(peer), false)) { return UOS_EFAULT; }
            proc_user_copy(p, arg, &peer, sizeof(peer), false);
            proc_secmon(p, SECMON_NET, 0, SECMON_CONNECT, peer.port, NULL); /* task 597 */
            if (!proc_sandbox_tcp(p, &peer)) { return UOS_EACCES; }
            return numbered_install_object(
                p, slot, FD_TCP, tcp_open(owner, &peer, proc_ticks_ms(timer_ticks(), timer_frequency())), owner);
        }
        case UOS_NFD_TCP_LISTEN:
            bytes = pid = 0;
            /* fall through */
        case UOS_NFD_TCP_LISTEN_CONFIG:
            if (!arg || arg > 65535 || bytes > UINT32_MAX || pid > UINT32_MAX) { return UOS_ERROR; }
            return numbered_install_object(
                p, slot, FD_TCP_LISTENER,
                proc_service_listen(p, owner, (unsigned)arg, false, (unsigned)bytes, (unsigned)pid), owner);
        case UOS_NFD_TCP_ACCEPT:
            if (arg >= UOS_NUMBERED_FD_MAX || p->numbered[arg].kind != FD_TCP_LISTENER) { return UOS_EBADF; }
            owner = proc_fd_owner(p, p->numbered[arg]);
            proc_address_space(p)->net_server = true; /* task 597 */
            return numbered_install_object(p, slot, FD_TCP, tcp_accept(owner, p->numbered[arg].token), owner);
        case UOS_NFD_TIMER_OPEN: return numbered_install_object(p, slot, FD_TIMER, user_timer_open(owner), owner);
        case UOS_NFD_PRESSURE_OPEN:
            return numbered_install_object(p, slot, FD_PRESSURE, (int64_t)proc_memory_pressure_sequence(), owner);
        case UOS_NFD_PORT_LISTEN:
        case UOS_NFD_PORT_CONNECT: {
            bool listen = operation == UOS_NFD_PORT_LISTEN;
            return numbered_install(
                p, slot, listen ? FD_IPC_LISTENER : FD_IPC_CHANNEL, proc_ipc_open(p, arg, bytes, pid, listen), 0);
        }
        case UOS_NFD_PORT_ACCEPT:
            if (arg >= UOS_NUMBERED_FD_MAX || p->numbered[arg].kind != FD_IPC_LISTENER) { return UOS_EBADF; }
            return numbered_install(p, slot, FD_IPC_CHANNEL, proc_ipc_accept(p, p->numbered[arg].token), 0);
        default: return UOS_ERROR;
    }
}

int64_t proc_numbered_control(struct process *p, const struct exception_frame *f)
{
    uint64_t operation = ARCH_SYSCALL_ARG(f, 0), slot = ARCH_SYSCALL_ARG(f, 1), arg = ARCH_SYSCALL_ARG(f, 2),
             flags = ARCH_SYSCALL_ARG(f, 3);
    if (operation == UOS_NFD_WATCH) {
        if (!arg || arg >= RAMFS_PATH_MAX || flags > UINT32_MAX) { return UOS_ERROR; }
        if (!proc_user_range(p, slot, (size_t)arg, false)) { return UOS_EFAULT; }
        unsigned fd = numbered_free(p);
        if (fd == UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
        char path[RAMFS_PATH_MAX];
        proc_user_copy(p, slot, path, (size_t)arg, false);
        path[arg] = 0;
        if (proc_length(path) != arg) { return UOS_ERROR; }
        struct fs_watch *watch;
        int64_t veto = proc_unveil_path(p, path, UOS_UNVEIL_READ); /* task 577 */
        if (veto) { return veto; }
        enum fs_result r = vfs_watch_open_in(process_root(p), p->cwd, path, (unsigned)flags, &watch);
        if (r != FS_OK) { return proc_numbered_error(r); }
        int64_t result = numbered_install_object(p, fd, FD_WATCH, (intptr_t)watch, p->owner);
        if (result >= 0) { p->numbered[fd].flags = UOS_CLOEXEC; }
        return result;
    }
    if (operation == UOS_NFD_OPEN || operation == UOS_NFD_OPEN_MODE) { return numbered_open(p, slot, arg, flags); }
    if (operation >= UOS_NFD_SHM_OPEN && operation <= UOS_NFD_SHM_TRUNCATE) {
        return proc_shm_call(p, operation, slot, arg, flags);
    }
    if (operation == UOS_NFD_PIPE || operation == UOS_NFD_PTY) {
        return numbered_pair(p, slot, arg, operation == UOS_NFD_PTY);
    }
    if ((operation >= UOS_NFD_UDP_OPEN && operation <= UOS_NFD_TCP_ACCEPT) || operation == UOS_NFD_TIMER_OPEN ||
        (operation >= UOS_NFD_PORT_LISTEN && operation <= UOS_NFD_PORT_ACCEPT) || operation == UOS_NFD_SOCKET ||
        operation == UOS_NFD_ACCEPT || operation == UOS_NFD_TCP_LISTEN_CONFIG || operation == UOS_NFD_PRESSURE_OPEN) {
        return numbered_object_open(p, operation, slot, arg, flags);
    }
    if (slot >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    slot = nospec_index(slot, UOS_NUMBERED_FD_MAX);
    if (!p->numbered[slot].kind) { return UOS_EBADF; }
    struct numbered_fd fd = p->numbered[slot];
    if (operation == UOS_NFD_FSTAT && fd.kind == FD_SHM) {
        struct uos_file_info info = {
            .bytes = user_shm_bytes((const struct user_shm *)(uintptr_t)fd.token),
            .flags = UOS_READ | (fd.flags & NUMBERED_NO_WRITE ? 0 : UOS_WRITE)};
        if (flags) { return UOS_ERROR; }
        if (!proc_user_range(p, arg, sizeof(info), true)) { return UOS_EFAULT; }
        proc_user_copy(p, arg, &info, sizeof(info), true);
        return 0;
    }
    if (operation == UOS_NFD_FSTAT) {
        uint64_t owner, handle = proc_descriptor_file(p, fd, &owner);
        if (fd.kind != FD_FILE || !handle) { return UOS_EBADF; }
        if (flags) { return UOS_ERROR; }
        struct kfile_status stat;
        struct uos_file_info info;
        if (!proc_user_range(p, arg, sizeof(info), true)) { return UOS_EFAULT; }
        enum fs_result r = kfile_stat(owner, handle, &stat);
        if (r != FS_OK) { return proc_numbered_error(r); }
        info = (struct uos_file_info){.bytes = stat.bytes, .offset = stat.offset, .flags = stat.flags};
        if (fd.flags & NUMBERED_NO_WRITE) { info.flags &= ~UOS_WRITE; }
        proc_user_copy(p, arg, &info, sizeof(info), true);
        return 0;
    }
    if (operation == UOS_NFD_SYNC) {
        if (arg || flags) { return UOS_ERROR; }
        uint64_t owner, handle = proc_descriptor_file(p, fd, &owner);
        if (!handle) { return UOS_EBADF; }
        if (proc_current != p->slot) {
            enum fs_result result = kfile_sync(owner, handle);
            return result == FS_OK ? 0 : proc_numbered_error(result);
        }
        return proc_queue_writeback(p, owner, handle);
    }
    if (operation == UOS_NFD_LOCK) {
        if (fd.kind != FD_FILE) { return UOS_EBADF; }
        struct uos_file_lock lock;
        if (!proc_user_range(p, arg, sizeof(lock), false)) { return UOS_EFAULT; }
        proc_user_copy(p, arg, &lock, sizeof(lock), false);
        uint64_t owner = proc_numbered_owner(p->owner);
        int64_t result = kfile_lock_begin(owner, fd.token, &lock);
        if (result != UOS_EAGAIN || !lock.timeout_ms) { return result; }
        if (!proc_wait_arm(p, FILE_LOCK_WAIT, proc_wait_until(lock.timeout_ms))) {
            kfile_lock_cancel(owner);
            return UOS_ERROR;
        }
        return 0;
    }
    if (operation == UOS_NFD_IOCTL) {
        if ((fd.kind == FD_INPUT || fd.kind == FD_OUTPUT || fd.kind == FD_CONSOLE) &&
            !proc_descriptor_pipe(p, fd.kind) && proc_terminal_can_read(p) &&
            (fd.kind != FD_OUTPUT || !p->stdout_handle)) {
            if (arg == UOS_IOCTL_TTY_MODE && !flags && !ARCH_SYSCALL_ARG(f, 4)) {
                return proc_terminal_control(p, UOS_TERMINAL_GET_MODE, 0);
            }
            if (arg == UOS_IOCTL_TTY_SET_MODE && !ARCH_SYSCALL_ARG(f, 4)) {
                return proc_terminal_control(p, UOS_TERMINAL_SET_MODE, flags);
            }
            if (arg == UOS_IOCTL_TTY_SIZE && ARCH_SYSCALL_ARG(f, 4) == sizeof(struct uos_tty_size)) {
                if (!proc_user_range(p, flags, sizeof(struct uos_tty_size), true)) { return UOS_EFAULT; }
                unsigned columns = 80, rows = 24;
                (void)framebuffer_console_size(&columns, &rows);
                struct uos_tty_size size = {columns, rows};
                proc_user_copy(p, flags, &size, sizeof(size), true);
                return 0;
            }
        }
        if (fd.kind == FD_LOCAL) {
            struct uos_tty_size size;
            if (arg == UOS_IOCTL_PTY_PEER && !ARCH_SYSCALL_ARG(f, 4)) {
                unsigned peer = numbered_free(p);
                if (peer == UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
                int64_t result =
                    numbered_install(p, peer, FD_LOCAL, local_socket_pty_peer(fd.token, true), UOS_CLOEXEC);
                if (result >= 0) { p->numbered[peer].flags |= NUMBERED_PTY; }
                return result;
            }
            if (arg == UOS_IOCTL_TTY_MODE && !flags && !ARCH_SYSCALL_ARG(f, 4)) {
                return local_socket_pty_mode(fd.token, 0, false);
            }
            if (arg == UOS_IOCTL_TTY_SET_MODE && flags <= UOS_TTY_DEFAULT && !ARCH_SYSCALL_ARG(f, 4)) {
                return local_socket_pty_mode(fd.token, (unsigned)flags, true);
            }
            if (arg == UOS_IOCTL_PTY_EOF && !ARCH_SYSCALL_ARG(f, 4)) {
                return local_socket_pty_ioctl(fd.token, (unsigned)arg, NULL);
            }
            if ((arg != UOS_IOCTL_TTY_SIZE && arg != UOS_IOCTL_PTY_RESIZE) || ARCH_SYSCALL_ARG(f, 4) != sizeof(size)) {
                return UOS_ENOTTY;
            }
            bool read = arg == UOS_IOCTL_TTY_SIZE;
            if (!proc_user_range(p, flags, sizeof(size), read)) { return UOS_EFAULT; }
            if (!read) { proc_user_copy(p, flags, &size, sizeof(size), false); }
            int64_t result = local_socket_pty_ioctl(fd.token, (unsigned)arg, &size);
            if (read && !result) { proc_user_copy(p, flags, &size, sizeof(size), true); }
            if (!read && !result) { proc_pty_notify(fd.token); }
            return result;
        }
        if (fd.kind != FD_FILE || arg > UINT32_MAX) { return UOS_ENOTTY; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (arg >= UOS_IOCTL_TUN_ATTACH && arg <= UOS_IOCTL_TUN_WRITE) {
            union {
                struct uos_tun_io packet;
                struct uos_tun_config config;
            } data;
            size_t bytes = arg == UOS_IOCTL_TUN_ATTACH ? sizeof(data.config)
                : arg == UOS_IOCTL_TUN_DETACH          ? 0
                                                       : sizeof(data.packet);
            if (ARCH_SYSCALL_ARG(f, 4) != bytes ||
                (bytes && !proc_user_range(p, flags, bytes, arg == UOS_IOCTL_TUN_READ))) {
                return UOS_EFAULT;
            }
            proc_zero(&data, sizeof(data));
            if (bytes && arg != UOS_IOCTL_TUN_READ) { proc_user_copy(p, flags, &data, bytes, false); }
            enum fs_result r = kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, &data, bytes);
            if (r != FS_OK) { return proc_numbered_error(r); }
            if (arg == UOS_IOCTL_TUN_READ) { proc_user_copy(p, flags, &data, bytes, true); }
            return 0;
        }
        if (arg == UOS_IOCTL_HV) {
            struct uos_hv_call io;
            if (ARCH_SYSCALL_ARG(f, 4) != sizeof(io) || !proc_user_range(p, flags, sizeof(io), true)) {
                return UOS_EFAULT;
            }
            proc_user_copy(p, flags, &io, sizeof(io), false);
            uint64_t source_slot = io.a;
            if (io.op == HV_LOAD_SEGMENT) {
                if (source_slot >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
                source_slot = nospec_index(source_slot, UOS_NUMBERED_FD_MAX);
                if (p->numbered[source_slot].kind != FD_FILE) { return UOS_EBADF; }
                io.a = p->numbered[source_slot].token;
            }
            enum fs_result r = kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, &io, sizeof(io));
            if (r != FS_OK) { return proc_numbered_error(r); }
            if (io.op == HV_LOAD_SEGMENT) { io.a = source_slot; }
            proc_user_copy(p, flags, &io, sizeof(io), true);
            return 0;
        }
#endif
        if (arg >= UOS_IOCTL_FUSE_MOUNT && arg <= UOS_IOCTL_FUSE_UNMOUNT) {
            struct uos_fuse_message message;
            bool fetch = arg == UOS_IOCTL_FUSE_NEXT, reply = arg == UOS_IOCTL_FUSE_REPLY;
            size_t bytes = fetch || reply ? sizeof(message) : 0;
            if (ARCH_SYSCALL_ARG(f, 4) != bytes || (bytes && !proc_user_range(p, flags, bytes, fetch))) {
                return UOS_EFAULT;
            }
            if (reply) { proc_user_copy(p, flags, &message, bytes, false); }
            enum fs_result r = kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, &message, bytes);
            if (r != FS_OK) { return proc_numbered_error(r); }
            if (fetch) { proc_user_copy(p, flags, &message, bytes, true); }
            return 0;
        }
        if (arg == UOS_IOCTL_CANVAS_REGION) {
            struct canvas_region region;
            if (ARCH_SYSCALL_ARG(f, 4) != sizeof(region) || !proc_user_range(p, flags, sizeof(region), false)) {
                return UOS_EFAULT;
            }
            proc_user_copy(p, flags, &region, sizeof(region), false);
            enum fs_result result =
                kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, &region, sizeof(region));
            return result == FS_OK ? 0 : proc_numbered_error(result);
        }
        if (arg == UOS_IOCTL_AUDIO_CAPTURE) {
            uint32_t enable = 0;
            if (ARCH_SYSCALL_ARG(f, 4) != sizeof(enable) || !proc_user_range(p, flags, sizeof(enable), false)) {
                return UOS_EFAULT;
            }
            proc_user_copy(p, flags, &enable, sizeof(enable), false);
            enum fs_result r =
                kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, &enable, sizeof(enable));
            return r == FS_OK ? 0 : proc_numbered_error(r);
        }
        if (ARCH_SYSCALL_ARG(f, 4) > sizeof(struct uos_audio_info)) { return UOS_ENOTTY; }
        size_t bytes = (size_t)ARCH_SYSCALL_ARG(f, 4);
        if (!proc_user_range(p, flags, bytes, true)) { return UOS_EFAULT; }
        uint64_t data[(sizeof(struct uos_audio_info) + sizeof(uint64_t) - 1) / sizeof(uint64_t)] = {0};
        enum fs_result r = kfile_ioctl(proc_numbered_owner(p->owner), fd.token, (unsigned)arg, data, bytes);
        if (r != FS_OK) { return proc_numbered_error(r); }
        proc_user_copy(p, flags, data, bytes, true);
        return 0;
    }
    switch (operation) {
        case UOS_NFD_BIND:
        case UOS_NFD_CONNECT:
            return fd.kind == FD_LOCAL ? proc_local_name_call(p, fd.token, arg, flags, operation == UOS_NFD_BIND)
                                       : UOS_EBADF;
        case UOS_NFD_LISTEN:
            return fd.kind == FD_LOCAL && arg <= UINT32_MAX ? local_socket_listen(fd.token, (unsigned)arg) : UOS_EBADF;
        case UOS_NFD_SENDMSG:
        case UOS_NFD_RECVMSG: {
            if (fd.kind != FD_LOCAL || (fd.flags & NUMBERED_PIPE)) { return UOS_EBADF; }
            bool receive = operation == UOS_NFD_RECVMSG;
            if (flags > UOS_LOCAL_MSG_VECTOR) { return UOS_ERROR; }
            bool vector = flags == UOS_LOCAL_MSG_VECTOR;
            struct uos_local_msgvec message = {0};
            size_t size = vector ? sizeof(message) : sizeof(message.message);
            if (!proc_user_range(p, arg, size, receive)) { return UOS_EFAULT; }
            proc_user_copy(p, arg, &message, size, false);
            if (vector) {
                if (message.count > UOS_LOCAL_RIGHTS_MAX || message.reserved || message.message.fd != -1 ||
                    message.message.rights) {
                    return UOS_ERROR;
                }
            } else if (!receive) {
                if (message.message.fd < -1 || (message.message.fd == -1 && message.message.rights)) {
                    return UOS_ERROR;
                }
                if (message.message.fd >= 0) {
                    message.count = 1;
                    message.entries[0] = (struct uos_local_right){message.message.fd, message.message.rights};
                }
            } else {
                message.count = 1;
            }
            return receive ? proc_local_recvmsg(p, fd.token, arg, &message, vector)
                           : proc_local_sendmsg(p, fd.token, &message);
        }
        case UOS_NFD_CHANNEL_SEND:
        case UOS_NFD_CHANNEL_RECV:
            if (fd.kind != FD_IPC_CHANNEL) { return UOS_EBADF; }
            return proc_ipc_message_call(p, operation == UOS_NFD_CHANNEL_SEND, fd.token, 0, arg, flags);
        case UOS_NFD_TCP_SHUTDOWN:
            if (fd.kind != FD_TCP) { return UOS_EBADF; }
            return p->permissions & UOS_ALLOW_NETWORK ? tcp_shutdown_write(proc_fd_owner(p, fd), fd.token) : UOS_EACCES;
        case UOS_NFD_TIMER_ARM_US:
        case UOS_NFD_TIMER_DISARM: {
            if (fd.kind != FD_TIMER) { return UOS_EBADF; }
            uint64_t now = proc_ticks_us(timer_ticks(), timer_frequency());
            user_timers_expire(now, proc_timer_signal);
            uint64_t owner = proc_fd_owner(p, fd);
            return operation == UOS_NFD_TIMER_ARM_US ? user_timer_arm(owner, fd.token, now, arg, flags, false)
                                                     : user_timer_disarm(owner, fd.token);
        }
        case UOS_NFD_CLOSE: proc_numbered_close(p, (unsigned)slot); return 0;
        case UOS_NFD_DUP2:
            if (arg >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
            if (flags && flags != UOS_CLOEXEC) { return UOS_ERROR; }
            if (slot != arg) {
                unsigned kind = p->numbered[arg].kind;
                if ((!kind || kind == FD_INPUT || kind == FD_OUTPUT || kind == FD_CONSOLE) && fd.kind != FD_INPUT &&
                    fd.kind != FD_OUTPUT && fd.kind != FD_CONSOLE && !proc_descriptor_room(p)) {
                    return UOS_ENOSPC;
                }
                if ((fd.object && !proc_fd_reference_get(fd.object)) ||
                    (fd.kind == FD_LOCAL && !local_socket_retain(fd.token))) {
                    return UOS_ENOSPC;
                }
                proc_numbered_close(p, (unsigned)arg);
                fd.flags = (fd.flags & ~UOS_CLOEXEC) | (uint8_t)flags;
                p->numbered[arg] = fd;
            }
            return (int64_t)arg;
        case UOS_NFD_SEEK: {
            if (flags > UOS_SEEK_END) { return UOS_ERROR; }
            uint64_t owner, token = proc_descriptor_file(p, fd, &owner);
            if (!token) { return UOS_ERROR; }
            uint64_t offset;
            enum fs_result r = kfile_seek64(owner, token, (int64_t)arg, (enum kfile_whence)flags, &offset);
            return r == FS_OK ? (int64_t)offset : proc_numbered_error(r);
        }
        default: return UOS_ERROR;
    }
}

static int64_t
ipc_fd_transfer(struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    if (legacy && proc_foreground_slot(p) >= SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    uint64_t token = fd.token;
    struct process *peer;
    int64_t result = proc_ipc_target(p, 0, token, &peer);
    if (result) { return result; }
    if (!reading) {
        if (bytes > UOS_IPC_BYTES) { return UOS_EMSGSIZE; }
        struct uos_message message = {.bytes = (uint32_t)bytes};
        proc_user_copy(p, address, message.data, bytes, false);
        result = proc_ipc_enqueue(p, peer, &message, token);
        return result ? result : (int64_t)bytes;
    }
    unsigned i = proc_ipc_entry_index(p, 0, token);
    if (i == p->inbox_count) { return UOS_EAGAIN; }
    struct uos_message *message = &p->inbox[i].message;
    size_t count = message->bytes;
    if (message->handle || !count || bytes < count) { return UOS_EMSGSIZE; }
    proc_user_copy(p, address, message->data, count, true);
    proc_ipc_remove_entry(p, i);
    return (int64_t)count;
}

int64_t proc_socket_fd_transfer(
    struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    if (!(proc_address_space(p)->permissions & UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    if (legacy && proc_foreground_slot(p) >= SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (fd.kind == FD_TCP_LISTENER) { return UOS_EBADF; }
    if (fd.kind == FD_UDP && bytes > UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
    unsigned char buffer[512];
    uint64_t owner = proc_fd_owner(p, fd);
    if (reading) {
        int64_t result =
            fd.kind == FD_UDP ? udp_recv(owner, fd.token, buffer, bytes) : tcp_read(owner, fd.token, buffer, bytes);
        if (result > 0) { proc_user_copy(p, address, buffer, (size_t)result, true); }
        return result;
    }
    proc_user_copy(p, address, buffer, bytes, false);
    int64_t sent = fd.kind == FD_UDP
        ? udp_send(owner, fd.token, buffer, bytes, proc_ticks_ms(timer_ticks(), timer_frequency()))
        : tcp_write(owner, fd.token, buffer, bytes);
    if (sent > 0) { network_worker_kick_all(); }
    return sent;
}

static int64_t
timer_fd_transfer(struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes < sizeof(uint64_t)) { return UOS_EMSGSIZE; }
    uint64_t count, now = proc_ticks_us(timer_ticks(), timer_frequency());
    user_timers_expire(now, proc_timer_signal);
    int64_t result = user_timer_read(proc_fd_owner(p, fd), fd.token, now, &count);
    if (result) { return result; }
    proc_user_copy(p, address, &count, sizeof(count), true);
    return sizeof(count);
}

static int64_t
stream_fd_transfer(struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    if ((reading && (fd.kind == FD_OUTPUT || fd.kind == FD_CONSOLE)) || (!reading && fd.kind == FD_INPUT)) {
        return UOS_EBADF;
    }
    if (proc_descriptor_pipe(p, fd.kind)) {
        if (!bytes) { return 0; }
        p->pipe_address = address;
        p->pipe_bytes = bytes;
        p->pipe_legacy = legacy;
        if (!reading) { proc_user_copy(p, address, p->pipe_buffer, bytes, false); }
        bool blocked;
        int64_t result = pipe_transfer(p, reading, &blocked);
        if (blocked) {
            proc_set_status(p, reading ? PIPE_READ_WAIT : PIPE_WRITE_WAIT);
            if (reading) {
                ++proc_pipe_read_waits;
            } else {
                ++proc_pipe_write_waits;
            }
        } else {
            p->pipe_bytes = 0;
            proc_zero(p->pipe_buffer, sizeof(p->pipe_buffer));
        }
        return result;
    }
    unsigned char buffer[512];
    struct process *space = proc_address_space(p);
    uint64_t owner, token = proc_descriptor_file(space, fd, &owner);
    if (token) {
        if (!reading && !(space->permissions & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
        if (!reading) {
            proc_user_copy(p, address, buffer, (size_t)bytes, false);
            if (proc_queue_storage_write(
                    owner, token, buffer, bytes, 0, legacy ? STORAGE_WRITE_STDOUT : STORAGE_WRITE_NUMBERED)) {
                return 0;
            }
        }
        size_t count;
        enum fs_result r = reading ? kfile_read(owner, token, buffer, (size_t)bytes, &count)
                                   : kfile_write(owner, token, buffer, (size_t)bytes, &count);
        if (r != FS_OK || (!reading && count != bytes)) {
            if (legacy) {
                p->io_failed = true;
                return UOS_ERROR;
            }
            return proc_numbered_error(r);
        }
        if (reading) { proc_user_copy(p, address, buffer, count, true); }
        return (int64_t)count;
    }
    if (!reading) {
        if (proc_foreground_slot(p) >= SERVICE_SLOT_BASE) { return UOS_ENOTTY; }
        proc_user_copy(p, address, buffer, (size_t)bytes, false);
        proc_tty_output(p, buffer, (size_t)bytes);
        return (int64_t)bytes;
    }
    if (legacy || !proc_terminal_access(p)) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    p->tty_stream = true;
    size_t count = proc_tty_dequeue(p, buffer, (size_t)bytes);
    if (!count) { return UOS_EAGAIN; }
    proc_user_copy(p, address, buffer, count, true);
    return (int64_t)count;
}

static unsigned local_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)p;
    (void)now;
    unsigned ready = local_socket_ready(fd.token);
    if (fd.flags & NUMBERED_NO_READ) { ready &= ~UOS_EVENT_READ; }
    if (fd.flags & NUMBERED_NO_WRITE) { ready &= ~UOS_EVENT_WRITE; }
    return ready;
}

int64_t proc_local_fd_transfer(
    struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    (void)legacy;
    if (fd.flags & (reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE)) { return UOS_EBADF; }
    if (!bytes) { return 0; }
    if (reading) {
        struct local_packet packet;
        int64_t result = local_socket_peek(fd.token, &packet);
        if (result <= 0) { return result; }
        unsigned copied = bytes < packet.bytes ? (unsigned)bytes : packet.bytes;
        proc_user_copy(p, address, (void *)packet.data, copied, true);
        local_socket_consume(fd.token, copied);
        return copied;
    }
    unsigned char buffer[UOS_LOCAL_MSG_MAX];
    proc_user_copy(p, address, buffer, bytes, false);
    int64_t result = local_socket_send(fd.token, &(struct local_packet){.data = buffer, .bytes = (unsigned)bytes});
    if (result > 0 && (fd.flags & NUMBERED_PTY)) { proc_pty_notify(fd.token); }
    return result;
}

static unsigned watch_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)p;
    (void)now;
    const struct fs_watch *watch = (const void *)(uintptr_t)fd.token;
    return (vfs_watch_ready(watch) ? UOS_EVENT_READ : 0) | (vfs_watch_disconnected(watch) ? UOS_EVENT_HANGUP : 0);
}

static int64_t
watch_fd_read(struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes < sizeof(struct uos_fs_event)) { return UOS_EMSGSIZE; }
    struct uos_fs_event event;
    struct fs_watch *watch = (void *)(uintptr_t)fd.token;
    if (!vfs_watch_read(watch, &event)) { return vfs_watch_disconnected(watch) ? 0 : UOS_EAGAIN; }
    if (process_root(p)) {
        char *paths[] = {event.path, event.target};
        for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
            const char *view = proc_visible_path(p, paths[i]);
            size_t n = proc_length(view);
            proc_copy(paths[i], view, n);
            proc_zero(paths[i] + n, sizeof(event.path) - n);
        }
    }
    proc_user_copy(p, address, &event, sizeof(event), true);
    return sizeof(event);
}

/* Memory pressure (task 536). The reference's token is the sequence the
 * holder has seen; a read reports the current state and catches up. */
uint64_t proc_memory_pressure_sequence(void)
{
    struct page_reclaim_stats reclaim = page_reclaim_stats();
    return reclaim.direct_runs + reclaim.background_runs + reclaim.user_refusals + proc_oom.victims;
}

static unsigned pressure_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)p;
    (void)now;
    struct page_reclaim_stats reclaim = page_reclaim_stats();
    bool low = reclaim.low && reclaim.free < reclaim.low;
    return fd.object && (low || proc_memory_pressure_sequence() != fd.object->token) ? UOS_EVENT_READ : 0;
}

static int64_t
pressure_fd_read(struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy)
{
    (void)legacy;
    if (!reading || !fd.object) { return UOS_EBADF; }
    if (bytes != sizeof(struct uos_pressure_notice)) { return UOS_ERROR; }
    struct page_reclaim_stats reclaim = page_reclaim_stats();
    struct uos_pressure_notice notice = {
        .sequence = proc_memory_pressure_sequence(),
        .free_pages = reclaim.free,
        .min_pages = reclaim.min,
        .low_pages = reclaim.low,
        .reclaim_runs = reclaim.direct_runs + reclaim.background_runs,
        .oom_stops = proc_oom.victims};
    if (notice.sequence == fd.object->token && !(reclaim.low && reclaim.free < reclaim.low)) { return UOS_EAGAIN; }
    fd.object->token = notice.sequence;
    proc_user_copy(p, address, &notice, sizeof(notice), true);
    return (int64_t)sizeof(notice);
}

static const struct descriptor_ops fd_ops[FD_KIND_COUNT] = {
    [FD_FILE] = {stream_fd_transfer, stream_fd_ready, stream_fd_close},
    [FD_INPUT] = {stream_fd_transfer, stream_fd_ready, stream_fd_close},
    [FD_OUTPUT] = {stream_fd_transfer, stream_fd_ready, stream_fd_close},
    [FD_CONSOLE] = {stream_fd_transfer, stream_fd_ready, NULL},
    [FD_UDP] = {proc_socket_fd_transfer, socket_fd_ready, NULL},
    [FD_TCP] = {proc_socket_fd_transfer, socket_fd_ready, NULL},
    [FD_TCP_LISTENER] = {proc_socket_fd_transfer, socket_fd_ready, NULL},
    [FD_TIMER] = {timer_fd_transfer, proc_timer_fd_ready, NULL},
    [FD_IPC_LISTENER] = {NULL, proc_ipc_fd_ready, ipc_fd_close},
    [FD_IPC_CHANNEL] = {ipc_fd_transfer, proc_ipc_fd_ready, ipc_fd_close},
    [FD_LOCAL] = {proc_local_fd_transfer, local_fd_ready, NULL},
    [FD_WATCH] = {watch_fd_read, watch_fd_ready, NULL},
    [FD_PRESSURE] = {pressure_fd_read, pressure_fd_ready, NULL},
    [FD_SHM] = {NULL, NULL, NULL}};

int64_t
proc_descriptor_transfer(struct process *p, uint64_t slot, uint64_t address, uint64_t bytes, bool reading, bool legacy)
{
    if (slot >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    slot = nospec_index(slot, UOS_NUMBERED_FD_MAX);
    const struct process *space = proc_address_space(p);
    struct numbered_fd fd = space->numbered[slot];
    size_t limit = fd.kind == FD_WATCH ? sizeof(struct uos_fs_event)
        : fd.kind == FD_PRESSURE       ? sizeof(struct uos_pressure_notice)
                                       : sizeof(p->pipe_buffer);
    if (bytes > limit) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)bytes, reading)) { return UOS_EFAULT; }
    const struct descriptor_ops *ops = &fd_ops[fd.kind];
    return ops->transfer ? ops->transfer(p, fd, address, (size_t)bytes, reading, legacy) : UOS_EBADF;
}

int64_t proc_timer_call(struct process *p, const struct exception_frame *f)
{
    uint64_t operation = ARCH_SYSCALL_ARG(f, 0), token = ARCH_SYSCALL_ARG(f, 1), argument = ARCH_SYSCALL_ARG(f, 2);
    uint64_t now = proc_ticks_us(timer_ticks(), timer_frequency());
    user_timers_expire(now, proc_timer_signal);
    if (operation != UOS_TIMER_OPEN && proc_numbered_timer_token(p, token)) { return UOS_EBADF; }
    switch (operation) {
        case UOS_TIMER_OPEN: return user_timer_open(p->owner);
        case UOS_TIMER_CLOSE: return user_timer_close(p->owner, token);
        case UOS_TIMER_DISARM: return user_timer_disarm(p->owner, token);
        case UOS_TIMER_NOTIFY: return argument <= 1 ? user_timer_notify(p->owner, token, argument != 0) : UOS_ERROR;
        case UOS_TIMER_ARM_REL:
        case UOS_TIMER_ARM_ABS:
            if (argument > UINT64_MAX / 1000 || ARCH_SYSCALL_ARG(f, 3) > UOS_TIMER_MAX_MS) { return UOS_ERROR; }
            return user_timer_arm(
                p->owner, token, now - now % 1000, argument * 1000, ARCH_SYSCALL_ARG(f, 3) * 1000,
                operation == UOS_TIMER_ARM_ABS);
        case UOS_TIMER_ARM_REL_US:
        case UOS_TIMER_ARM_ABS_US:
            return user_timer_arm(
                p->owner, token, now, argument, ARCH_SYSCALL_ARG(f, 3), operation == UOS_TIMER_ARM_ABS_US);
        case UOS_TIMER_INFO:
        case UOS_TIMER_INFO_US: {
            struct uos_timer_info_us info;
            if (!proc_user_range(p, argument, sizeof(info), true)) { return UOS_EFAULT; }
            int64_t status = user_timer_info(p->owner, token, now, &info);
            if (status) { return status; }
            if (operation == UOS_TIMER_INFO_US) {
                proc_user_copy(p, argument, &info, sizeof(info), true);
            } else {
                struct uos_timer_info ms = {
                    info.deadline_us / 1000 + (info.deadline_us % 1000 != 0),
                    info.interval_us / 1000 + (info.interval_us % 1000 != 0), info.pending};
                proc_user_copy(p, argument, &ms, sizeof(ms), true);
            }
            return 0;
        }
        case UOS_TIMER_READ: {
            uint64_t count;
            if (!proc_user_range(p, argument, sizeof(count), true)) { return UOS_EFAULT; }
            int64_t status = user_timer_read(p->owner, token, now, &count);
            if (!status) { proc_user_copy(p, argument, &count, sizeof(count), true); }
            return status;
        }
        default: return UOS_ERROR;
    }
}
