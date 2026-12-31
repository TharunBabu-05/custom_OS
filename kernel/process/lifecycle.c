#include "process_internal.h"
#include "page_cache.h"
#include "page_swap.h"
#include "accounts.h"

static const struct uos_credentials *desktop_credentials;

void proc_close_shared_descriptors(struct process *p)
{
    for (unsigned slot = 0; slot < UOS_NUMBERED_FD_MAX; ++slot) {
        if (p->numbered[slot].kind == FD_LOCAL || p->numbered[slot].object) { proc_numbered_close(p, slot); }
    }
}

bool proc_release(struct process *p)
{
    proc_clear_file_hash(p);
    proc_pi_cleanup(p);
    run_queue_remove(&proc_runnable, &p->ready_link);
    deadline_remove(&p->wake);
    futex_remove(&proc_futex_waits, &p->futex_link);
    proc_poll_close(p);
    (void)kfree(p->signals);
    p->signals = NULL;
    proc_profile_free(p);
    if (p->thread_stack) {
        struct process *space = proc_address_space(p);
        bool good = true;
        if (space && space->tables.ready) {
            uint64_t base = p->thread_stack;
            if (user_vm_unmap(&space->vm, space->tables.root.entries, space->asid, base, THREAD_STACK_BYTES)) {
                good = false;
            } else {
                proc_word_unmapped(space, base, THREAD_STACK_BYTES);
                if (!proc_charge_image(space, space->map_count, &space->tables)) { good = false; }
            }
        }
        bool released = proc_resize_charge(p, 0);
        return good && released;
    }
    keyring_drop(p->owner);
    proc_close_shared_descriptors(p);
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    proc_close_process_files(p->owner);
    bool good = proc_release_memory(p);
    if (!proc_release_vm(p) || !good) { return false; }
    return proc_resize_charge(p, 0);
}

struct uos_fault_info proc_stop_info(const struct process *p)
{
    struct uos_fault_info out = {.pid = process_pid(p), .code = (uint32_t)p->code, .signal = p->stop_signal};
    switch (p->status) {
        case EXITED: out.reason = UOS_STOP_EXIT; break;
        case TIMED_OUT: out.reason = UOS_STOP_TIMEOUT; break;
        case CANCELLED: out.reason = UOS_STOP_SIGNAL; break;
        case OOM_KILLED: out.reason = UOS_STOP_OOM; break;
        case FAULTED:
            out.reason = p->has_exception ? UOS_STOP_FAULT : UOS_STOP_KERNEL;
            if (p->has_exception) {
                out.pc = p->pc;
                out.esr = p->esr;
                if (arch_syndrome_has_address(p->esr)) {
                    out.flags = UOS_FAULT_FAR_VALID;
                    out.far = p->far;
                }
            }
            break;
        default: break;
    }
    return out;
}

struct uos_process_event proc_describe_event(const struct process *p, unsigned event)
{
    bool service = proc_foreground_slot(p) == SERVICE_SLOT_BASE;
    uint64_t parent = p->parent < proc_total ? process_pid(proc_task_at(p->parent)) : 0;
    unsigned role = service ? UOS_PROCESS_ROLE_SERVICE
        : p->thread_stack   ? UOS_PROCESS_ROLE_THREAD
        : p->pipe_stage     ? UOS_PROCESS_ROLE_PIPE
        : parent            ? UOS_PROCESS_ROLE_CHILD
                            : UOS_PROCESS_ROLE_ROOT;
    struct uos_fault_info stop = proc_stop_info(p);
    return (struct uos_process_event){
        .uptime_ms = proc_ticks_ms(cpu_uptime_ticks(), timer_frequency()),
        .pid = stop.pid,
        .ppid = parent,
        .event = event,
        .role = role,
        .reason = stop.reason,
        .code = stop.code,
        .signal = stop.signal};
}

void proc_record_event(const struct process *p, unsigned kind, unsigned flags)
{
    struct uos_process_event event = proc_describe_event(p, kind);
    event.flags = flags;
    process_event_append(event.role == UOS_PROCESS_ROLE_SERVICE ? 0 : proc_epoch, event);
    proc_inventory_dirty = true;
}

static void adopt_children(const struct process *parent)
{
    struct process *init = proc_task_at(0);
    if (!proc_live(init) || init->owner != PROCESS_INIT_OWNER || parent == init || proc_pid_namespace(parent)) {
        return;
    }
    for (struct process *child = proc_tasks; child; child = child->next) {
        /* Threads and pipeline stages still depend on the original parent's
         * address space/channel. PID namespaces retain their own lifetime. */
        if (!proc_is_child(parent->slot, child) || child->thread_stack || child->pipe_stage ||
            proc_pid_namespace(child)) {
            continue;
        }
        child->parent = init->slot;
        if (!proc_live(child)) { proc_signal_child(child); }
    }
    proc_inventory_dirty = true;
}

void proc_stop_process(struct process *p, enum status status, int code, unsigned signal)
{
    deadline_remove(&p->wake);
    proc_set_status(p, status);
    proc_pi_cleanup(p);
    p->code = code;
    p->stop_signal = signal;
    keyring_drop(p->owner);
    user_timers_close_owner(p->owner);
    proc_record_event(p, UOS_PROCESS_EVENT_STOP, 0);
    adopt_children(p);
    proc_signal_child(p);
    if (p->owner && proc_pid_namespace(p) == p->owner) {
        for (struct process *child = proc_tasks; child; child = child->next) {
            if (child != p && proc_live(child) && proc_visible_pid(p, child)) {
                proc_stop_process(child, CANCELLED, 143, UOS_SIGTERM);
            }
        }
    }
}

bool proc_reap_process(struct process *p)
{
    if (p->oom_reaped) { return p->code == 137; }
    bool clean = proc_release(p);
    proc_record_event(p, UOS_PROCESS_EVENT_REAP, clean ? 0 : UOS_PROCESS_EVENT_CLEANUP_FAILED);
    return clean;
}

static int collect_record(struct process *child)
{
    if (proc_active(child)) { proc_stop_process(child, CANCELLED, 130, UOS_SIGINT); }
    unsigned slot = proc_foreground_slot(child);
    int code = child->code;
    if (!proc_reap_process(child)) {
        proc_child_cleanup_failed = true;
        code = 126;
    }
    if (!proc_free_task(slot)) {
        proc_child_cleanup_failed = true;
        code = 126;
    }
    ++proc_children_reaped;
    proc_child_last_code = code;
    return code;
}

int proc_collect_child(struct process *root)
{
    if (proc_active(root)) { proc_stop_process(root, CANCELLED, 130, UOS_SIGINT); }
    if (proc_channel.proc_active) {
        struct process *parent = proc_task_at(proc_channel.parent);
        if (proc_in_job(parent, root)) {
            if (proc_live(parent)) { proc_stop_process(parent, CANCELLED, 130, UOS_SIGINT); }
            proc_pipeline_refresh();
        }
    }
    /* Drain leaves while their parents still hold the address spaces.
     * The depth of the process tree does not consume kernel stack. */
    for (;;) {
        struct process *leaf = root;
        for (;;) {
            struct process *next = proc_tasks;
            while (next && !proc_is_child(leaf->slot, next)) { next = next->next; }
            if (!next) { break; }
            leaf = next;
        }
        if (leaf == root) { return collect_record(leaf); }
        (void)collect_record(leaf);
    }
}

static int64_t collect_waitpid(struct process *p, struct process *child, uint64_t address)
{
    if (address && !proc_user_range(p, address, sizeof(int), true)) { return UOS_EFAULT; }
    uint64_t pid = proc_visible_pid(p, child);
    unsigned signal = child->stop_signal;
    if (child->status == FAULTED) { signal = 11; }
    int code = proc_collect_child(child);
    int status = signal ? (int)signal : (code & 255) << 8;
    if (address) { proc_user_copy(p, address, &status, sizeof(status), true); }
    return (int64_t)pid;
}

int64_t proc_posix_wait(struct process *p, uint64_t pid, uint64_t status, uint64_t options)
{
    if (options > UOS_WNOHANG || (!pid || (pid > INT64_MAX && pid != UINT64_MAX))) { return UOS_ERROR; }
    if (status && !proc_user_range(p, status, sizeof(int), true)) { return UOS_EFAULT; }
    struct process *chosen = NULL;
    if (pid == UINT64_MAX) {
        for (struct process *child = proc_tasks; child; child = child->next) {
            if (!proc_is_child(p->slot, child) || child->thread_stack || child->pipe_stage) { continue; }
            if (!proc_live(child)) { return collect_waitpid(p, child, status); }
            chosen = child;
        }
    } else {
        chosen = proc_child_of(p, pid);
    }
    if (!chosen || chosen->pipe_stage) { return UOS_ECHILD; }
    if (!proc_live(chosen)) { return collect_waitpid(p, chosen, status); }
    if (options & UOS_WNOHANG) { return 0; }
    p->wait_child = pid == UINT64_MAX ? NO_TASK : chosen->slot;
    p->wait_status_address = status;
    p->wait_posix = true;
    proc_set_status(p, CHILD_WAIT);
    return 0;
}

/* Called only with the kernel root active. Never clear/free active user tables. */
void proc_children_refresh(void)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        struct process *child = proc_task_at(i);
        if (!child) { continue; }
        unsigned owner = child->parent;
        if (child->status == UNUSED || owner >= proc_total || child->pipe_stage) { continue; }
        struct process *p = proc_task_at(owner);
        if (!proc_live(p) || (child->thread_detached && !proc_live(child))) {
            (void)proc_collect_child(child);
        } else if (p->status == CHILD_WAIT && p->wait_posix && !proc_live(child) && !child->thread_stack &&
                   (p->wait_child == i || p->wait_child == NO_TASK)) {
            bool owned_terminal = proc_terminal_owner_on(p->vt) == i;
            ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)collect_waitpid(p, child, p->wait_status_address);
            p->wait_posix = false;
            p->wait_status_address = 0;
            p->wait_child = SERVICE_SLOT_BASE;
            proc_set_status(p, READY);
            if (owned_terminal) { proc_input_clear_on(p->vt); }
        } else if (p->status == (child->thread_stack ? THREAD_JOIN : CHILD_WAIT) && p->wait_child == i &&
                   !proc_live(child)) {
            bool owned_terminal = proc_terminal_owner_on(p->vt) == i;
            ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)proc_collect_child(child);
            p->wait_child = SERVICE_SLOT_BASE;
            proc_set_status(p, READY);
            if (owned_terminal) { proc_input_clear_on(p->vt); }
        }
    }
}

int64_t proc_fork_process(struct process *p, const struct exception_frame *f, unsigned ns_flags, const char *root)
{
    if (proc_current >= SERVICE_SLOT_BASE || !(p->permissions & UOS_ALLOW_SPAWN)) { return UOS_EACCES; }
    if (p->pipe_stage || p->heap.failed || proc_thread_count(p) || (ns_flags && user_vm_external(&p->vm))) {
        return UOS_EBUSY;
    }
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        const struct vm_region *r = &proc_regions[i];
        if (r->creator == p->owner || (r->peer == p->owner && r->peer_mapped)) { return UOS_EBUSY; }
    }
    unsigned children = 0;
    for (unsigned i = 0; i < proc_total; ++i) { children += proc_is_child(proc_current, proc_task_at(i)); }
    unsigned slot = proc_free_foreground_slot();
    if (p->limits[UOS_RLIMIT_NPROC] && children >= p->limits[UOS_RLIMIT_NPROC]) { return UOS_EAGAIN; }
    /* Free task slots (proclimits) and RLIMIT_NPROC bound the children; the
     * shell's job table (UOS_JOB_MAX) does not limit fork. */
    if (slot == NO_TASK || proc_pid_sequence >= (1ULL << 60) - 1) { return UOS_ENOSPC; }
    if (!proc_group_admit(p)) { return UOS_EAGAIN; } /* pids.max (task 583) */
    struct process *child = proc_allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->owner = (1ULL << 63) | ++proc_pid_sequence;
    child->lazy_elf = p->lazy_elf;
    for (struct legacy_elf *s = child->lazy_elf; s; s = s->next) { ++s->refs; }
    proc_inherit_group(child, p);
    child->namespaces = p->namespaces;
    child->syscall_filter = p->syscall_filter;
    proc_unveil_inherit(child, p);
    proc_job_inherit(child, p, false);
    enum fs_result fs = FS_OK;
    if (!ns_flags) {
        fs = kfile_clone_owner(p->owner, child->owner);
        if (fs == FS_OK) { fs = kfile_clone_owner(proc_numbered_owner(p->owner), proc_numbered_owner(child->owner)); }
    }
    int64_t error = fs == FS_OK ? UOS_ENOMEM : proc_numbered_error(fs);
    if (fs != FS_OK) { goto fail; }
    child->blocked_signals = p->blocked_signals;
    if (p->signals) {
        child->signals = kmalloc(sizeof(*child->signals));
        if (!child->signals) { goto fail; }
        *child->signals = *p->signals;
    }
    bool protect_parent = false;
    for (unsigned i = 0; i < p->map_count; ++i) {
        struct user_mapping map = p->maps[i];
        if (!proc_retain_mapping(&map)) { goto fail; }
        if (map.kind == USER_PAGE_RW) {
            protect_parent = true;
            map.kind = USER_PAGE_COW;
        }
        child->maps[child->map_count++] = map;
    }
    proc_allocate_asid(child);
    enum user_mmu_result built = user_mmu_build(
        &child->tables, (const uint64_t *)(uintptr_t)proc_kernel_root, child->maps, child->map_count,
        p->tables.writeback, &proc_table_ops);
    if (built == USER_MMU_RELEASE) { proc_child_cleanup_failed = true; }
    if (built != USER_MMU_OK) { goto fail; }
    /* Transparent blocks would be copied whole: split them first so the
     * child shares their pages copy-on-write (task 567). */
    if (!user_vm_split_transparent(&p->vm, p->asid)) { goto fail; }
    unsigned charge = proc_image_charge(child->map_count, &child->tables, &p->vm);
    if (!proc_resize_charge(child, charge) || !user_vm_clone(&child->vm, child->tables.root.entries, &p->vm)) {
        goto fail;
    }
    for (unsigned i = 0; i < PACKAGE_LINK_PINS && p->package_pins[i]; ++i) {
        if (!package_link_retain(p->package_pins[i])) { goto fail; }
        child->package_pins[i] = p->package_pins[i];
    }
    /* Only the parent owns its pending events, ports and network objects. */
    for (unsigned i = 0; !ns_flags && i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = p->numbered[i];
        if (fd.kind == FD_LOCAL) {
            if (!local_socket_retain(fd.token)) { goto fail; }
            child->numbered[i] = fd;
        } else if (fd.object) {
            if (!proc_fd_reference_get(fd.object)) { goto fail; }
            child->numbered[i] = fd;
        } else if (fd.kind == FD_FILE || fd.kind == FD_INPUT || fd.kind == FD_OUTPUT || fd.kind == FD_CONSOLE) {
            child->numbered[i] = fd;
        }
    }
    /* All child references are retained before write-protecting the parent. */
    if (protect_parent) {
        if (!proc_heap_publish(p, child->maps, child->map_count)) { goto fail; }
        proc_copy(p->maps, child->maps, child->map_count * sizeof(child->maps[0]));
    }
    child->listen_binding = p->listen_binding;
    child->heap = p->heap;
    child->permissions = p->permissions;
    child->quantum_ticks = p->quantum_ticks;
    child->file_mask = p->file_mask;
    proc_inherit_cpu_policy(child, p);
    child->uid = p->uid;
    child->gid = p->gid;
    child->cred = p->cred;
    proc_copy(child->limits, p->limits, sizeof(p->limits));
    child->args = p->args;
    child->environment = p->environment;
    proc_copy(child->cwd, p->cwd, proc_length(p->cwd) + 1);
    proc_copy(child->path, p->path, proc_length(p->path) + 1);
    proc_copy(child->image_sha256, p->image_sha256, sizeof(child->image_sha256));
    if (!ns_flags) {
        child->stdin_handle = p->stdin_handle;
        child->stdout_handle = p->stdout_handle;
    } else {
        child->numbered[0].kind = FD_INPUT;
        child->numbered[1].kind = FD_OUTPUT;
        child->numbered[2].kind = FD_CONSOLE;
        child->namespaces.ipc = child->owner;
        if (ns_flags & UOS_CLONE_NEWNS) {
            child->namespaces.mount = child->owner;
            proc_copy(child->namespaces.root, root, proc_length(root) + 1);
            proc_copy(child->cwd, root, proc_length(root) + 1);
        }
        if (ns_flags & UOS_CLONE_NEWNET) {
            child->namespaces.network = child->owner;
            child->permissions &= ~UOS_ALLOW_NETWORK;
        }
    }
    child->symbol_bias = p->symbol_bias;
    child->parent = proc_current;
    child->wait_child = SERVICE_SLOT_BASE;
    child->vt = p->vt;
    child->tty_flags_xor = p->tty_flags_xor;
    child->deadline = p->deadline ? p->deadline : proc_wait_until(30000);
    child->sp = p->sp;
    child->stack_low = p->stack_low;
    child->stack_top = p->stack_top;
    child->thread_pointer = p->thread_pointer;
    child->context = *f;
    ARCH_SYSCALL_RESULT(&child->context) = 0;
    if (proc_fp_hw == p) {
        fp_save(&p->fp);
        ++proc_fp_saves;
    }
    child->fp_used = p->fp_used;
    if (p->fp_used) { child->fp = p->fp; }
    user_vm_cow_parent(&p->vm, p->asid);
    proc_assign_namespace_pids(child, (ns_flags & UOS_CLONE_NEWPID) != 0);
    proc_set_status(child, READY);
    if (slot >= proc_total) { proc_total = slot + 1; }
    ++proc_children_spawned;
    ++proc_forks;
    proc_record_event(child, UOS_PROCESS_EVENT_START, 0);
    proc_debug_page_owners("fork");
    proc_secmon(p, SECMON_SPAWN, 0, 0, 0, NULL); /* task 597 */
    return (int64_t)proc_visible_pid(p, child);
fail:
    if (!user_vm_destroy(&child->vm, false)) { proc_child_cleanup_failed = true; }
    if (!proc_release(child)) { proc_child_cleanup_failed = true; }
    if (!proc_free_task(slot)) { proc_child_cleanup_failed = true; }
    return error;
}

int64_t proc_clone_namespaces(struct process *p, const struct exception_frame *f)
{
    const unsigned supported = UOS_CLONE_NEWPID | UOS_CLONE_NEWNS | UOS_CLONE_NEWNET;
    uint64_t flags = ARCH_SYSCALL_ARG(f, 4), bytes = ARCH_SYSCALL_ARG(f, 1);
    if (!flags || (flags & ~(uint64_t)supported) || ARCH_SYSCALL_ARG(f, 2) || ARCH_SYSCALL_ARG(f, 3) ||
        ARCH_SYSCALL_ARG(f, 5)) {
        return UOS_ERROR;
    }
    if ((flags & UOS_CLONE_NEWPID) && p->namespaces.depth == PID_NAMESPACE_DEPTH) { return UOS_ENOSPC; }
    char root[RAMFS_PATH_MAX];
    if (flags & UOS_CLONE_NEWNS) {
        if (!bytes || bytes >= RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 0), (size_t)bytes, false)) { return UOS_EFAULT; }
        char requested[RAMFS_PATH_MAX];
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 0), requested, (size_t)bytes, false);
        requested[bytes] = 0;
        if (proc_length(requested) != bytes) { return UOS_ERROR; }
        enum fs_result result = proc_namespace_root(p, requested, root);
        if (result != FS_OK) { return proc_numbered_error(result); }
    } else if (bytes || ARCH_SYSCALL_ARG(f, 0)) {
        return UOS_ERROR;
    }
    return proc_fork_process(p, f, (unsigned)flags, root);
}

static bool thread_pc(const struct process *p, uint64_t address)
{
    struct user_translation translation;
    return !(address & 3) &&
        (proc_image_executable(p, address) ||
         (process_translation(p, address, &translation) && translation.kind == USER_PAGE_RX));
}

int64_t proc_thread_create(struct process *p, const struct exception_frame *f)
{
    if (p->slot >= SERVICE_SLOT_BASE || p->pipe_stage) { return UOS_EACCES; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CLONE &&
        (ARCH_SYSCALL_ARG(f, 4) != (UOS_CLONE_VM | UOS_CLONE_FILES | UOS_CLONE_THREAD) || ARCH_SYSCALL_ARG(f, 5))) {
        return UOS_ERROR;
    }
    uint64_t entry = ARCH_SYSCALL_ARG(f, 0), return_pc = ARCH_SYSCALL_ARG(f, 3);
    if (!thread_pc(p, entry) || !thread_pc(p, return_pc)) { return UOS_EFAULT; }
    unsigned slot = proc_free_foreground_slot();
    if (slot == NO_TASK || proc_thread_count(p) >= UOS_THREADS_MAX || proc_pid_sequence >= (1ULL << 60) - 1) {
        return UOS_ENOSPC;
    }
    if (!proc_group_admit(p)) { return UOS_EAGAIN; } /* pids.max (task 583) */
    struct process *thread = proc_allocate_task(slot);
    if (!thread) { return UOS_ENOMEM; }
    proc_inherit_group(thread, p);
    int64_t result = UOS_ENOMEM;
    if (!proc_resize_charge(thread, PROCESS_CONTEXT_PAGES)) { goto fail; }
    result = user_vm_map(
        &p->vm, p->tables.root.entries, 0, THREAD_STACK_BYTES, 0, UOS_MAP_ANON | UOS_MAP_PRIVATE, p->owner, 0, 0,
        false);
    if (result < 0) { goto fail; }
    uint64_t base = (uint64_t)result;
    result = user_vm_protect(&p->vm, p->asid, base + PAGE_SIZE, THREAD_STACK_BYTES - PAGE_SIZE, UOS_READ | UOS_WRITE);
    if (result) {
        if (user_vm_unmap(&p->vm, p->tables.root.entries, p->asid, base, THREAD_STACK_BYTES)) {
            proc_child_cleanup_failed = true;
        }
        goto fail;
    }
    thread->thread_stack = base;
    thread->parent = p->slot;
    thread->vt = p->vt;
    thread->owner = (1ULL << 63) | ++proc_pid_sequence;
    thread->uid = p->uid;
    thread->gid = p->gid;
    thread->cred = p->cred;
    proc_copy(thread->limits, p->limits, sizeof(p->limits));
    thread->permissions = p->permissions;
    thread->file_mask = p->file_mask;
    thread->syscall_filter = p->syscall_filter;
    proc_unveil_inherit(thread, p);
    proc_job_inherit(thread, p, false);
    thread->namespaces = p->namespaces;
    thread->blocked_signals = p->blocked_signals;
    proc_copy(thread->cwd, p->cwd, sizeof(thread->cwd));
    proc_assign_namespace_pids(thread, false);
    thread->sp = base + THREAD_STACK_BYTES - 16;
    thread->thread_pointer = ARCH_SYSCALL_ARG(f, 2);
    thread->deadline = p->deadline;
    thread->quantum_ticks = p->quantum_ticks;
    proc_inherit_cpu_policy(thread, p);
    arch_frame_init_user(&thread->context, entry);
    ARCH_CALL_ARG(&thread->context, 0) = ARCH_SYSCALL_ARG(f, 1);
    arch_frame_set_return_address(&thread->context, return_pc);
    proc_copy(thread->path, p->path, sizeof(thread->path));
    proc_copy(thread->image_sha256, p->image_sha256, sizeof(thread->image_sha256));
    if (slot >= proc_total) { proc_total = slot + 1; }
    proc_set_status(thread, READY);
    ++proc_children_spawned;
    proc_record_event(thread, UOS_PROCESS_EVENT_START, 0);
    return (int64_t)proc_visible_pid(p, thread);
fail:
    if (!proc_resize_charge(thread, 0)) { proc_child_cleanup_failed = true; }
    if (!proc_free_task(slot)) { proc_child_cleanup_failed = true; }
    return result;
}

int64_t proc_thread_cancel_wait(struct process *p, uint64_t tid)
{
    struct process *space = proc_address_space(p);
    for (struct process *peer = proc_tasks; peer; peer = peer->next) {
        if (peer == p || proc_address_space(peer) != space || proc_visible_pid(p, peer) != tid || !proc_live(peer)) {
            continue;
        }
        switch (peer->status) {
            case EVENT_WAIT:
            case POLL_WAIT:
            case FILE_LOCK_WAIT:
            case PIPE_READ_WAIT:
            case PIPE_WRITE_WAIT:
                if (peer->ring_pending) {
                    peer->io_cancelled = true;
                } else {
                    proc_wait_complete(peer, UOS_EINTR);
                }
                return 0;
            default: return UOS_EAGAIN;
        }
    }
    return UOS_ECHILD;
}

static struct process *thread_child(struct process *p, uint64_t tid)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        struct process *thread = proc_task_at(i);
        if (thread && thread->thread_stack && !thread->thread_detached && thread->parent == p->slot &&
            proc_visible_pid(p, thread) == tid) {
            return thread;
        }
    }
    return NULL;
}

int64_t proc_thread_join(struct process *p, uint64_t tid)
{
    struct process *thread = thread_child(p, tid);
    if (!thread) { return UOS_ECHILD; }
    if (!proc_live(thread)) { return proc_collect_child(thread); }
    p->wait_child = thread->slot;
    proc_set_status(p, THREAD_JOIN);
    return 0;
}

int64_t proc_thread_detach(struct process *p, uint64_t tid)
{
    struct process *thread = thread_child(p, tid);
    if (!thread) { return UOS_ECHILD; }
    thread->thread_detached = true;
    return 0;
}

static struct background_resources background_usage(void)
{
    /* Cached file pages belong to the page cache, not to the app that read them. */
    struct background_resources usage = {
        .pages = network_worker_dma_pages() + vfs_data_owned_pages() + (unsigned)page_cache_stats().pages +
            (unsigned)page_cache_stats().metadata + page_swap_pages()};
    uint64_t shared[(ELF_SHARED_LIMIT + 63) / 64] = {0};
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        const struct process *p = s->task;
        usage.cleanup_failed |= s->cleanup_failed;
        if (!p) { continue; }
        usage.pages += user_vm_mark_owned(&p->vm, true);
        usage.pages += PROCESS_CONTEXT_PAGES + 2 + p->tables.count + arch_kernel_stack_pages(p->kstack_top);
        for (unsigned j = 0; j < p->map_count; ++j) {
            unsigned slot = proc_shared_elf_slot(&p->maps[j]);
            if (slot >= ELF_SHARED_LIMIT) {
                ++usage.pages; /* private page */
                continue;
            }
            uint64_t bit = 1ULL << (slot % 64);
            usage.pages += !(shared[slot / 64] & bit);
            shared[slot / 64] |= bit;
        }
        usage.handles += kfile_owner_count(p->owner) + kfile_owner_count(proc_numbered_owner(p->owner)) +
            local_socket_pending_files(p->owner) + kfile_owner_count(proc_ipc_escrow(p)) +
            kfile_owner_count(proc_vm_file_owner(p->owner)) +
            kfile_owner_count(proc_vm_file_owner(proc_numbered_owner(p->owner)));
    }
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        if (s->task) { (void)user_vm_mark_owned(&s->task->vm, false); }
    }
    return usage;
}

static void save_report(unsigned slot, const struct process *p)
{
    if (slot >= PROCESS_LIMIT && !proc_full_reports) { return; }
    struct process_report *report = proc_full_reports ? &proc_full_reports[slot] : &proc_reports[slot];
    *report = (struct process_report){
        .status = p->status,
        .code = p->code,
        .calls = p->calls,
        .dispatches = p->dispatches,
        .sleeps = p->sleeps,
        .wakes = p->wakes,
        .lines = p->lines,
        .execs = p->execs,
        .heap_live = p->heap.live,
        .heap_peak = p->heap.peak,
        .heap_allocations = p->heap.allocations,
        .heap_frees = p->heap.free_calls,
        .has_exception = p->has_exception,
        .fault = proc_stop_info(p)};
    proc_copy(report->path, p->path, proc_length(p->path) + 1);
    if (proc_full_reports && slot < PROCESS_LIMIT) { proc_reports[slot] = *report; }
}

void process_info(void)
{
    console_write("EL0 processes: limit=");
    console_u64(proc_foreground_limit);
    console_write("; private writable pages; timer preempts users only; runs=");
    console_u64(proc_epoch);
    console_write(" switches=");
    console_u64(proc_switches);
    console_write(" preemptions=");
    console_u64(proc_preemptions);
    console_write(" yields=");
    console_u64(proc_yields);
    console_write(" idle_waits=");
    console_u64(proc_idles);
    console_write(" terminal=");
    console_write(proc_interactive ? "yes" : "no");
    console_write(" budget_seconds=");
    if (proc_interactive && !proc_budget_seconds) {
        console_write("unlimited");
    } else {
        console_u64(proc_budget_seconds);
    }
    console_write(" children_started=");
    console_u64(proc_children_spawned);
    console_write(" children_reaped=");
    console_u64(proc_children_reaped);
    console_write(" last_child_code=");
    console_u64((unsigned)proc_child_last_code);
    console_write(" cleanup=");
    console_write(proc_last_clean ? "restored" : "not-run/failed");
    console_write("\n");
    console_write("Pipelines: started=");
    console_u64(proc_pipe_runs);
    console_write(" completed=");
    console_u64(proc_pipe_completions);
    console_write(" written=");
    console_u64(proc_pipe_written);
    console_write(" read=");
    console_u64(proc_pipe_read);
    console_write(" reader_waits=");
    console_u64(proc_pipe_read_waits);
    console_write(" writer_waits=");
    console_u64(proc_pipe_write_waits);
    console_write(" left_exit=");
    console_u64((unsigned)proc_pipe_left_code);
    console_write(" right_exit=");
    console_u64((unsigned)proc_pipe_right_code);
    console_write("\n");
    console_write("FP/SIMD: boot_cpu_first_use=");
    console_u64(proc_fp_traps);
    console_write(" saves=");
    console_u64(proc_fp_saves);
    console_write(" loads=");
    console_u64(proc_fp_loads);
    console_write(" (worker slices save per slice)\n");
    unsigned rows = proc_full_reports || proc_total < PROCESS_LIMIT ? proc_total : PROCESS_LIMIT;
    for (unsigned i = 0; i < rows; ++i) {
        const struct process_report *p = proc_full_reports ? &proc_full_reports[i] : &proc_reports[i];
        if (p->status == UNUSED) { continue; }
        console_write("process=");
        console_u64(i);
        console_write(" path=");
        console_write(p->path);
        console_write(" state=");
        console_write(
            p->status == EXITED           ? "exited"
                : p->status == FAULTED    ? "faulted"
                : p->status == TIMED_OUT  ? "timeout"
                : p->status == CANCELLED  ? "cancelled"
                : p->status == OOM_KILLED ? "oom"
                                          : "not-run");
        console_write(" code=");
        console_u64((unsigned)p->code);
        console_write(" syscalls=");
        console_u64(p->calls);
        console_write(" dispatches=");
        console_u64(p->dispatches);
        console_write(" sleeps=");
        console_u64(p->sleeps);
        console_write(" wakes=");
        console_u64(p->wakes);
        console_write(" input_lines=");
        console_u64(p->lines);
        console_write(" execs=");
        console_u64(p->execs);
        console_write(" heap_live_pages=");
        console_u64(p->heap_live);
        console_write(" heap_peak_pages=");
        console_u64(p->heap_peak);
        console_write(" heap_allocations=");
        console_u64(p->heap_allocations);
        console_write(" heap_free_calls=");
        console_u64(p->heap_frees);
        if (p->has_exception) {
            struct uos_fault_info fault = p->fault;
            console_write(" ESR=");
            console_hex(fault.esr);
            console_write(" PC=");
            console_hex(fault.pc);
            if (fault.flags & UOS_FAULT_FAR_VALID) {
                console_write(" FAR=");
                console_hex(fault.far);
            }
        }
        console_write("\n");
    }
}

int proc_run(
    const char *const *paths, unsigned count, unsigned repeat, const struct app_args *args, bool terminal,
    unsigned seconds, bool multicore, bool system_init)
{
    uint64_t requested = (uint64_t)count + repeat - 1;
    if (!paths || !count || !repeat || requested >= SERVICE_SLOT_BASE ||
        (proc_foreground_limit && requested > proc_foreground_limit) ||
        (terminal && requested != 1 && requested != VT_COUNT) || proc_running || !mmu_enabled() ||
        !mmu_dma_compatible() || !irq_timer_running() || proc_epoch >= (1ULL << 60) - 2) {
        console_write("App run refused: require mmuinit, irqinit, timerstart and 1..");
        console_u64(proc_foreground_limit);
        console_write(" valid paths.\n");
        return 2;
    }
    unsigned worker_mask, workers = smp_user_workers(&worker_mask);
    if (multicore && workers < PROCESS_MULTI_MIN_WORKERS) {
        console_write("Multicore EL0 requires two routed workers. Use smpstart and smpirq on.\n");
        return 2;
    }
    uint64_t flags = irq_save();
    if (ARCH_IRQ_MASKED(flags)) {
        irq_restore(flags);
        console_write("App run refused: CPU IRQs must be unmasked.\n");
        return 2;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    (void)platform_rng_prepare(proc_entropy_dtb);
#endif
    struct page_stats before = pages_stats();
    struct heap_stats heap = heap_get_stats();
    unsigned handles = kfile_count();
    struct background_resources original_background = background_usage();
    proc_kernel_root = arch_address_space_current();
    proc_zero(proc_reports, sizeof(proc_reports));
    ++proc_epoch;
    proc_total = 0;
    proc_current = 0;
    proc_switches = proc_preemptions = proc_yields = proc_idles = 0;
    proc_last_clean = false;
    bool loaded = true, clean = true;
    proc_children_spawned = proc_children_reaped = 0;
    proc_child_last_code = 0;
    proc_child_cleanup_failed = false;
    proc_zero(&proc_channel, sizeof(proc_channel));
    proc_pipe_runs = proc_pipe_completions = proc_pipe_written = proc_pipe_read = proc_pipe_read_waits =
        proc_pipe_write_waits = 0;
    proc_pipe_left_code = proc_pipe_right_code = 0;
    proc_interactive = terminal;
    proc_budget_seconds = seconds;
    proc_cpu_online = 1 | (worker_mask << 1);
    proc_virtual_focus = 0;
    proc_virtual_count = terminal ? (unsigned)requested : 0;
    proc_vt_prefix = false;
    proc_zero(proc_vt_inputs, sizeof(proc_vt_inputs));
    for (unsigned i = 0; i < requested; ++i) {
        const char *path = paths[i < repeat ? 0 : i - repeat + 1];
        if (!path) {
            loaded = false;
            break;
        }
        struct process *p = proc_allocate_task(i);
        if (!p) {
            console_write("App load failed: process allocation exhausted.\n");
            loaded = false;
            break;
        }
        proc_total = i + 1;
        int64_t result = system_init ? proc_load_init(p, path, filesystem_cwd(), args)
                                     : proc_load(p, path, filesystem_cwd(), args, NULL);
        if (result) {
            loaded = false;
            break;
        }
        p->vt = terminal ? i : 0;
        if (proc_desktop_session) {
            if (desktop_credentials) {
                p->uid = desktop_credentials->uid;
                p->gid = desktop_credentials->gid;
                p->permissions &= desktop_credentials->capabilities;
                p->file_mask = 077;
                if (!user_vm_restrict(&p->vm, p->asid)) {
                    loaded = false;
                    break;
                }
                char home[RAMFS_PATH_MAX];
                if (accounts_home(p->uid, p->gid, home)) {
                    proc_copy(p->cwd, home, proc_length(home) + 1);
                    (void)app_env_set(&p->environment, "HOME", home);
                }
            }
            uint64_t pair[2];
            if (local_socket_pty(p->owner, pair)) {
                loaded = false;
                break;
            }
            proc_desktop_masters[i] = pair[0];
            (void)local_socket_pty_mode(pair[0], 0, true);
            for (unsigned fd = 0; fd < 3; ++fd) {
                if (fd && !local_socket_retain(pair[1])) {
                    loaded = false;
                    break;
                }
                p->numbered[fd] = (struct numbered_fd){.token = pair[1], .kind = FD_LOCAL, .flags = NUMBERED_PTY};
            }
            unsigned columns = 80, rows = 24;
            (void)framebuffer_console_size(&columns, &rows);
            process_desktop_size(i, columns, rows);
            if (!loaded) { break; }
        }
    }
    proc_zero(process_io.elf, sizeof(process_io.elf));
    if (loaded) {
        for (struct process *p = proc_tasks; p; p = p->next) { proc_record_event(p, UOS_PROCESS_EVENT_START, 0); }
        if (proc_interactive && !proc_budget_seconds) {
            console_write("Terminal assigned to EL0; shell stays open until exit.\n");
        } else if (proc_interactive) {
            console_write("Terminal assigned to EL0; Ctrl+C cancels; session_seconds=");
            console_u64(proc_budget_seconds);
            console_write("\n");
        }
        proc_started = timer_ticks();
        uint64_t timer_start = irq_timer_interrupts(), user_start = 0;
        for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) { user_start += proc_cpu_user_time[cpu]; }
        proc_running = true;
        proc_network_checkpoint = false;
        mmu_publish_user_code();
        bool first = true;
        if (workers) {
            proc_fp_release();
            proc_run_remote(worker_mask, workers, flags);
        } else
            for (;;) {
                balloon_service();
                platform_health_service(false);
                network_worker_service();
                page_reclaim_service();
                proc_refresh();
                if (!proc_foreground_live()) { break; }
                proc_service_file_hashes(flags);
                proc_compute_flags = flags;
                proc_service_compute(flags);
                bool checkpoint = proc_network_checkpoint;
                proc_network_checkpoint = false;
                unsigned slots = proc_scheduled_slots();
                const struct process *old = proc_task_at(proc_current);
                bool resume = checkpoint && proc_live(old) && old->status == READY && old->slice_left &&
                    (!old->group || proc_group_remaining(old->group, timer_ticks()));
                unsigned next = resume
                    ? proc_current
                    : proc_next_ready(first ? 0 : proc_scheduled_ordinal(proc_current) + 1, 0, slots);
                if (next == NO_TASK) {
                    proc_idle_wait(flags);
                    continue;
                }
                if (!resume) { proc_dispatch(next, checkpoint); }
                first = false;
                struct process *p = proc_task_at(next);
                if (p->kparked) {
                    /* Continue a system call that waited in the kernel. */
                    p->kparked = false;
                    mmu_switch_context(proc_kernel_root);
                    arch_kernel_resume(&p->kctx);
                    continue;
                }
                if (!proc_deliver_signal(p, &p->context)) {
                    if (proc_live(p)) { proc_stop_process(p, FAULTED, 125, 0); }
                    continue;
                }
                mmu_switch_context(process_ttbr0(p));
                proc_fp_switch_to(p);
                proc_group_enter(p);
                if (p->debug_child) { proc_debug_prepare(p, &p->context); }
                arch_enter_user(&p->context, p->sp, p->thread_pointer, proc_kernel_stack(p));
            }
        proc_fp_release();
        proc_running = false;
        uint64_t elapsed = timer_ticks() - proc_started, interrupts = irq_timer_interrupts() - timer_start;
        uint64_t user = 0;
        for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) { user += proc_cpu_user_time[cpu]; }
        console_write("EL0 timing: elapsed_ms=");
        console_u64(proc_ticks_ms(elapsed, timer_frequency()));
        console_write(" user_ms=");
        console_u64(proc_ticks_ms(user - user_start, timer_frequency()));
        console_write(" boot_timer_interrupts=");
        console_u64(interrupts);
        console_write("\n");
    }
    proc_zero(proc_vt_inputs, sizeof(proc_vt_inputs));
    bool success = loaded;
    if (proc_total > PROCESS_LIMIT) { proc_full_reports = kcalloc(proc_total, sizeof(*proc_full_reports)); }
    while (proc_tasks) {
        struct process *p = proc_tasks;
        unsigned i = p->slot;
        if (p->status != UNUSED && (p->status != EXITED || p->code)) { success = false; }
        if (!(loaded && p->status != UNUSED ? proc_reap_process(p) : proc_release(p))) { clean = false; }
        if (p->status != UNUSED) { save_report(i, p); }
        if (!proc_free_task(i)) { clean = false; }
    }
    for (unsigned i = 0; i < VT_COUNT; ++i) {
        if (proc_desktop_masters[i]) {
            local_socket_close(proc_desktop_masters[i]);
            proc_desktop_masters[i] = 0;
        }
    }
    if (proc_desktop_session) { desktop_clip_clear(); }
    struct page_stats after = pages_stats();
    struct heap_stats final = heap_get_stats();
    /* Charge heap, service, network and storage pages to their own lifetimes. All
     * foreground process pages and private descriptors must be released. */
    struct background_resources final_background = background_usage();
    unsigned before_heap = heap.pages + heap.metadata_pages + heap.virtual_table_pages;
    unsigned after_heap = final.pages + final.metadata_pages + final.virtual_table_pages;
    proc_last_clean = clean && !proc_foreground_waits.count && !proc_foreground_budget.used &&
        !proc_child_cleanup_failed && !final_background.cleanup_failed &&
        before.allocated_pages + after_heap + final_background.pages ==
            after.allocated_pages + before_heap + original_background.pages &&
        before.free_pages + before_heap + original_background.pages ==
            after.free_pages + after_heap + final_background.pages &&
        handles + final_background.handles == kfile_count() + original_background.handles && heap_check() &&
        mmu_dma_compatible();
    irq_restore(flags);
    process_info();
    if (!kfree(proc_full_reports)) { proc_last_clean = false; }
    proc_full_reports = NULL;
    console_write(
        proc_last_clean ? "App resources restored; monitor ready.\n" : "FAIL: application resource restoration.\n");
    if (vfs_data_failed()) {
        vfs_data_info();
        platform_storage_info();
    }
    return !loaded ? 2 : success && proc_last_clean ? 0 : 1;
}

int process_run(const char *const *paths, unsigned count)
{ return proc_run(paths, count, 1, NULL, false, PROCESS_BATCH_SECONDS, false, false); }

int process_run_multi(const char *const *paths, unsigned count, unsigned seconds)
{ return process_run_repeated(paths, count, 1, seconds, true); }

int process_run_repeated(const char *const *paths, unsigned count, unsigned repeat, unsigned seconds, bool multicore)
{
    if (multicore && (!seconds || seconds > PROCESS_MULTI_MAX_SECONDS || ((uint64_t)count + repeat <= 2))) { return 2; }
    return proc_run(paths, count, repeat, NULL, false, seconds, multicore, false);
}

static int exec_args(const struct app_args *args, bool terminal, unsigned seconds)
{
    if (!app_args_valid(args)) { return 2; }
    const char *paths[] = {args->bytes};
    return proc_run(paths, 1, 1, args, terminal, seconds, false, false);
}

int process_exec(const struct app_args *args) { return exec_args(args, false, 2); }

int process_exec_timed(const struct app_args *args, unsigned seconds) { return exec_args(args, false, seconds); }

int process_terminal(const struct app_args *args, unsigned seconds)
{ return seconds && seconds <= 3600 ? exec_args(args, true, seconds) : 2; }

int process_boot_init(const struct app_args *args)
{
    if (!app_args_valid(args)) { return 2; }
    const char *paths[] = {args->bytes};
    return proc_run(paths, 1, 1, args, true, 3600, false, true);
}

int proc_shell(bool multicore)
{
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF", &args)) { return 2; }
    const char *paths[] = {args.bytes};
    return proc_run(paths, 1, 1, &args, true, 0, multicore, false);
}

int process_shell(void) { return proc_shell(false); }

int process_shell_multi(void) { return proc_shell(true); }

int process_shell_vts(void)
{
    const char *paths[VT_COUNT] = {"/boot/SHELL.ELF", "/boot/SHELL.ELF", "/boot/SHELL.ELF", "/boot/SHELL.ELF"};
    if (!framebuffer_console_vts_start()) { return 2; }
    console_write("Virtual consoles: Alt+F1..F4 on USB keyboard, Ctrl+^ then 1..4 over serial.\n");
    int result = proc_run(paths, VT_COUNT, 1, NULL, true, 0, false, false);
    framebuffer_console_vts_stop();
    return result;
}

int process_shell_desktop(void) { return process_shell_desktop_as(NULL); }

int process_shell_desktop_as(const struct uos_credentials *credentials)
{
    const char *paths[VT_COUNT] = {"/boot/SHELL.ELF", "/boot/SHELL.ELF", "/boot/SHELL.ELF", "/boot/SHELL.ELF"};
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF --stream", &args)) { return 2; }
    desktop_clip_clear();
    desktop_credentials = credentials;
    proc_desktop_session = true;
    int result = proc_run(paths, VT_COUNT, 1, &args, true, 0, false, false);
    proc_desktop_session = false;
    desktop_credentials = NULL;
    return result;
}

bool process_test(void)
{
    struct page_stats pages = pages_stats();
    struct heap_stats heap = heap_get_stats();
    unsigned handles = kfile_count();
    char path[RAMFS_PATH_MAX];
    bool dir;
    if (vfs_resolve("/", "/tmp/user-note.txt", path, &dir) != FS_NOT_FOUND) {
        console_write("App test refused: /tmp/user-note.txt already exists.\n");
        return false;
    }
    const char *normal[] = {"/boot/HELLO.ELF", "/boot/COUNTER.ELF", "/boot/FILES.ELF"};
    int r = process_run(normal, 3);
    bool good = r == 0;
    /* FILES deliberately creates a RAM file; remove it before judging the
     * global baseline. process_run reports the app's live file separately. */
    if (vfs_remove("/tmp/user-note.txt", false) != FS_OK) { good = false; }
    const char *guarded[] = {"/boot/BADPTR.ELF", "/boot/LEAK.ELF", "/boot/FAULT.ELF"};
    r = process_run(guarded, 3);
    good = r == 1 && proc_last_clean && proc_reports[0].status == EXITED && !proc_reports[0].code &&
        proc_reports[1].status == EXITED && !proc_reports[1].code && proc_reports[2].status == FAULTED && good;
    const char *permissions[] = {"/boot/KERN.ELF", "/boot/TEXT.ELF", "/boot/XSTACK.ELF"};
    r = process_run(permissions, 3);
    good = r == 1 && proc_last_clean && good;
    for (unsigned i = 0; i < 3; ++i) {
        if (proc_reports[i].status != FAULTED || !arch_syndrome_permission_fault(proc_reports[i].fault.esr, i == 2)) {
            good = false;
        }
    }
    const char *preempt[] = {"/boot/BUSY.ELF", "/boot/SPIN.ELF"};
    r = process_run(preempt, 2);
    good = r == 1 && proc_last_clean && proc_preemptions > 0 && proc_reports[0].status == EXITED &&
        !proc_reports[0].code && proc_reports[1].status == TIMED_OUT && good;
    struct page_stats after = pages_stats();
    struct heap_stats final = heap_get_stats();
    return good && heap_check() && heap.objects == final.objects && heap.pages == final.pages &&
        heap.capacity_bytes == final.capacity_bytes && pages.allocated_pages == after.allocated_pages &&
        pages.free_pages == after.free_pages && handles == kfile_count();
}

bool process_tools_test(void)
{
    struct page_stats before = pages_stats();
    struct heap_stats heap = heap_get_stats();
    unsigned handles = kfile_count();
    char cwd[RAMFS_PATH_MAX];
    proc_copy(cwd, filesystem_cwd(), proc_length(filesystem_cwd()) + 1);
    struct app_args args;
    bool good = app_args_parse("/boot/TOOLCHK.ELF \"hello world\" \"Jack's\" \"\"", &args);
    if (!good) { return false; }
    good = process_exec(&args) == 0;
    const char *sleepers[] = {"/boot/SLEEPER.ELF", "/boot/SLEEPER.ELF", "/boot/SLEEPER.ELF"};
    good = process_run(sleepers, 3) == 0 && proc_idles > 0 && good;
    for (unsigned i = 0; i < 3; ++i) {
        if (proc_reports[i].sleeps != 3 || proc_reports[i].wakes != 3) { good = false; }
    }
    const char *mixed[] = {"/boot/SLEEPER.ELF", "/boot/BUSY.ELF"};
    good = process_run(mixed, 2) == 0 && proc_reports[0].sleeps == 3 && proc_reports[0].wakes == 3 && good;
    const char *timeout[] = {"/boot/DOZER.ELF"};
    good = process_run(timeout, 1) == 1 && proc_last_clean && proc_reports[0].status == TIMED_OUT && proc_idles > 0 &&
        good;
    struct page_stats after = pages_stats();
    struct heap_stats final = heap_get_stats();
    for (unsigned i = 0; cwd[i] || filesystem_cwd()[i]; ++i) {
        if (cwd[i] != filesystem_cwd()[i]) {
            good = false;
            break;
        }
    }
    return good && heap_check() && handles == kfile_count() && heap.pages == final.pages &&
        heap.objects == final.objects && heap.capacity_bytes == final.capacity_bytes &&
        before.allocated_pages == after.allocated_pages && before.free_pages == after.free_pages;
}
