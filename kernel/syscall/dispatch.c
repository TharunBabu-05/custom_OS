#include "../process/process_internal.h"

/* syscall_dispatch() routes these groups by number range. IDs are frozen and
 * append-only (scripts/syscall-abi.py), and these checks name every member,
 * so an edit to user_abi.h that moves a call into or out of a range fails to
 * compile instead of silently changing where the call goes. */
_Static_assert(
    UOS_SYS_VM_MAP == UOS_SYS_VM_CREATE + 1 && UOS_SYS_VM_UNMAP == UOS_SYS_VM_CREATE + 2,
    "VM_CREATE..VM_UNMAP must be exactly create, map, unmap");
_Static_assert(
    UOS_SYS_VM_PROTECT == UOS_SYS_VM_FILE + 1 && UOS_SYS_VM_REVOKE == UOS_SYS_VM_FILE + 2 &&
        UOS_SYS_VM_INFO == UOS_SYS_VM_FILE + 3,
    "VM_FILE..VM_INFO must be exactly file, protect, revoke, info");
_Static_assert(
    UOS_SYS_MUNMAP == UOS_SYS_MMAP + 1 && UOS_SYS_MPROTECT == UOS_SYS_MMAP + 2 && UOS_SYS_MSYNC == UOS_SYS_MMAP + 3,
    "MMAP..MSYNC must be exactly mmap, munmap, mprotect, msync");
_Static_assert(
    UOS_SYS_UDP_SEND == UOS_SYS_UDP_OPEN + 1 && UOS_SYS_UDP_RECV == UOS_SYS_UDP_OPEN + 2 &&
        UOS_SYS_UDP_CLOSE == UOS_SYS_UDP_OPEN + 3,
    "UDP_OPEN..UDP_CLOSE must be exactly open, send, recv, close");
_Static_assert(
    UOS_SYS_TCP_STATUS == UOS_SYS_TCP_OPEN + 1 && UOS_SYS_TCP_WRITE == UOS_SYS_TCP_OPEN + 2 &&
        UOS_SYS_TCP_READ == UOS_SYS_TCP_OPEN + 3 && UOS_SYS_TCP_CLOSE == UOS_SYS_TCP_OPEN + 4,
    "TCP_OPEN..TCP_CLOSE must be exactly open, status, write, read, close");
_Static_assert(
    UOS_SYS_PORT_CONNECT == UOS_SYS_PORT_LISTEN + 1 && UOS_SYS_PORT_ACCEPT == UOS_SYS_PORT_LISTEN + 2 &&
        UOS_SYS_PORT_CLOSE == UOS_SYS_PORT_LISTEN + 3 && UOS_SYS_PORT_LIST == UOS_SYS_PORT_LISTEN + 4,
    "PORT_LISTEN..PORT_LIST must be exactly listen, connect, accept, close, list");

/* Retry only operations that have not committed a result when the provider
 * queues a request. A sleep lets the provider run on the same core. */
static bool fuse_file_call(uint64_t syscall)
{
    return syscall == UOS_SYS_OPEN || syscall == UOS_SYS_READ || syscall == UOS_SYS_WRITE_FILE ||
        syscall == UOS_SYS_PREAD || syscall == UOS_SYS_PWRITE || syscall == UOS_SYS_STAT ||
        syscall == UOS_SYS_READDIR || syscall == UOS_SYS_CHDIR;
}

static void fuse_syscall_result(struct process *p, struct exception_frame *f, uint64_t original)
{
    if (!fuse_end()) { return; }
    if (!proc_wait_arm(p, SLEEPING, proc_wait_until(2))) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
        return;
    }
    ARCH_SYSCALL_ARG(f, 0) = original;
    arch_frame_restart_syscall(f);
}

static bool thread_syscall(uint64_t call)
{
    /* Scalar reads are handled separately. Process-wide configuration
     * remains with the leader. Numbered descriptors are group-owned. */
    return call == UOS_SYS_EXIT || call == UOS_SYS_YIELD || call == UOS_SYS_SLEEP_MS || call == UOS_SYS_SLEEP_US ||
        call == UOS_SYS_WORD_WAIT || call == UOS_SYS_WORD_WAKE || call == UOS_SYS_NUMBERED_FD ||
        call == UOS_SYS_EVENT_WAIT || call == UOS_SYS_SCHED_CONTROL || call == UOS_SYS_IORING_SETUP ||
        call == UOS_SYS_IORING_ENTER || call == UOS_SYS_ALLOC_PAGES || call == UOS_SYS_FREE_PAGES ||
        call == UOS_SYS_RESIZE_PAGES || call == UOS_SYS_WRITE;
}

/* The table itself is shared with the x86-64 and RV64 kernels. */
static unsigned syscall_permission(const struct process *p, const struct exception_frame *f)
{
    uint64_t owner;
    bool stdout_file = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WRITE && proc_descriptor_file(p, p->numbered[1], &owner);
    return syscall_policy_required(ARCH_SYSCALL_NUMBER(f), arch_syscall_args(f), stdout_file);
}

int64_t syscall_result(struct process *p, struct exception_frame *f)
{
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_STATFS:
        case UOS_SYS_SENDFILE:
        case UOS_SYS_IORING_SETUP:
        case UOS_SYS_IORING_ENTER:
        case UOS_SYS_RENAME:
        case UOS_SYS_PUBLISH:
        case UOS_SYS_COPY:
        case UOS_SYS_FILEHASH:
        case UOS_SYS_SYNC:
        case UOS_SYS_PACKAGE_PATH:
        case UOS_SYS_VFS_CONTROL:
        case UOS_SYS_STAT:
        case UOS_SYS_READDIR:
        case UOS_SYS_CHDIR:
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_REPLACE:
        case UOS_SYS_FD_DUP:
        case UOS_SYS_FD_SET:
        case UOS_SYS_FD_LIST:
        case UOS_SYS_OPEN:
        case UOS_SYS_FSTAT:
        case UOS_SYS_READ:
        case UOS_SYS_PREAD:
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE:
        case UOS_SYS_FTRUNCATE:
        case UOS_SYS_SEEK:
        case UOS_SYS_CLOSE: return syscall_file(p, f);
        case UOS_SYS_PROCESSES:
        case UOS_SYS_CHILD_POLL:
        case UOS_SYS_CHILD_CANCEL:
        case UOS_SYS_CHILD_FAULT:
        case UOS_SYS_CHILD_CORE:
        case UOS_SYS_SCHED_GET:
        case UOS_SYS_SCHED_SET:
        case UOS_SYS_SCHED_CONTROL:
        case UOS_SYS_CGROUP:
        case UOS_SYS_ENV_PROFILE:
        case UOS_SYS_ENV_GET:
        case UOS_SYS_ENV_SET:
        case UOS_SYS_ENV_UNSET:
        case UOS_SYS_ENV_ENTRY:
        case UOS_SYS_ARG:
        case UOS_SYS_GETCWD:
        case UOS_SYS_SYSTEM_STATS:
        case UOS_SYS_PROCESS_EVENTS: return syscall_process(p, f);
        case UOS_SYS_POLICY_GET:
        case UOS_SYS_POLICY_RESTRICT:
        case UOS_SYS_CREDENTIALS:
        case UOS_SYS_ATTEST:
        case UOS_SYS_KEYCTL:
        case UOS_SYS_AUDIT:
        case UOS_SYS_UTC_TIME:
        case UOS_SYS_TRUST_CHECK:
        case UOS_SYS_RANDOM: return syscall_security(p, f);
        case UOS_SYS_CAPTURE:
        case UOS_SYS_IPV6_SOCKET:
        case UOS_SYS_NET_STATS:
        case UOS_SYS_FIREWALL:
        case UOS_SYS_SOCKET_INFO: return syscall_net(p, f);
        case UOS_SYS_TIMER: return syscall_ipc(p, f);
        case UOS_SYS_RELEASE: return syscall_release(p, f);
        default: return UOS_ERROR;
    }
}

bool syscall_dispatch(struct process *p, struct process *space, struct exception_frame *f)
{
    unsigned rule = proc_syscall_rule(space->syscall_filter.rule, f);
    if (rule) {
        audit_record(UOS_AUDIT_FILTER, process_pid(space), space->uid, ARCH_SYSCALL_NUMBER(f) | (uint64_t)rule << 32);
        proc_secmon(space, SECMON_DENIAL, 0, 0, ARCH_SYSCALL_NUMBER(f), NULL); /* task 597 */
    }
    if (rule == UOS_FILTER_KILL) {
        proc_stop_process(space, CANCELLED, 128 + UOS_SIGSYS, UOS_SIGSYS);
        for (struct process *thread = proc_tasks; thread; thread = thread->next) {
            if (proc_live(thread) && thread->thread_stack && thread->parent == space->slot) {
                proc_stop_process(thread, CANCELLED, 128 + UOS_SIGSYS, UOS_SIGSYS);
            }
        }
        return proc_schedule(f, false);
    }
    if (rule) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)-(int64_t)rule;
        return true;
    }
    if (proc_scalar_syscall(
            f, proc_visible_pid(space, space), proc_visible_pid(space, p), space->args.count, space->permissions, 0)) {
        return true;
    }
    proc_save_user_registers(p);
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_GETTID && ARCH_SYSCALL_ARG(f, 0) == UOS_TID_ERRNO_SLOT) {
        uint64_t top = p->thread_stack ? p->thread_stack + THREAD_STACK_BYTES : p->stack_top;
        ARCH_SYSCALL_RESULT(f) = top - 16;
        return true;
    }
    if (p->debug_child &&
        (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXEC || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXECVE ||
         ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CREDENTIALS)) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EACCES;
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PTRACE) {
        ARCH_SYSCALL_RESULT(f) = proc_ptrace_call(p, f);
        return true;
    }
    if (p->thread_stack && !thread_syscall(ARCH_SYSCALL_NUMBER(f))) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EACCES;
        return true;
    }
    unsigned denied = syscall_permission(space, f) & ~space->permissions;
    if (denied) {
        audit_record(
            UOS_AUDIT_CAPABILITY, process_pid(space), space->uid, ARCH_SYSCALL_NUMBER(f) | (uint64_t)denied << 32);
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EACCES;
        return true;
    }
    /* Task 574: a background job reading its terminal stops with SIGTTIN. */
    if (proc_terminal_read_call(p, f)) {
        int64_t refused = proc_terminal_background(p);
        if (refused == 1) { /* stopped; x0 still holds the first argument */
            arch_frame_restart_syscall(f);
            return proc_schedule(f, false);
        }
        if (refused) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)refused;
            return true;
        }
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_ALLOC_PAGES || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_FREE_PAGES ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MEMORY_INFO || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_RESIZE_PAGES ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MEMORY_PRESSURE) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_vm(space, f);
        if (!proc_live(space)) { return proc_schedule(f, false); }
        return true;
    }
    if ((ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_VM_CREATE && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_VM_UNMAP) ||
        (ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_VM_FILE && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_VM_INFO) ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_RESERVE || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_BOOT_FILE) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_vm(p, f);
        return proc_live(p) || proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_MMAP && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_MSYNC) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_vm(p, f);
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WORD_WAIT || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WORD_WAKE) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_vm(p, f);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_THREAD_CREATE || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_THREAD_JOIN ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CLONE) {
        if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CLONE &&
            ARCH_SYSCALL_ARG(f, 4) != (UOS_CLONE_VM | UOS_CLONE_FILES | UOS_CLONE_THREAD)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_clone_namespaces(p, f);
        } else if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_THREAD_JOIN && ARCH_SYSCALL_ARG(f, 1) == UOS_THREAD_CANCEL_WAIT) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_thread_cancel_wait(p, ARCH_SYSCALL_ARG(f, 0));
        } else if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_THREAD_JOIN && ARCH_SYSCALL_ARG(f, 1) == UOS_THREAD_DETACH) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_thread_detach(p, ARCH_SYSCALL_ARG(f, 0));
        } else {
            ARCH_SYSCALL_RESULT(f) =
                (uint64_t)(ARCH_SYSCALL_NUMBER(f) == UOS_SYS_THREAD_JOIN ? proc_thread_join(p, ARCH_SYSCALL_ARG(f, 0))
                                                                         : proc_thread_create(p, f));
        }
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SCHED_CONTROL && p->thread_stack) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_cpu_sched_control(p, f);
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXEC || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXECVE) {
        bool posix = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXECVE;
        if (posix && !ARCH_SYSCALL_ARG(f, 1)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EFAULT;
            return true;
        }
        int64_t result = proc_replace_image(
            p, ARCH_SYSCALL_ARG(f, 0), posix ? ARCH_SYSCALL_ARG(f, 1) : 0, posix ? ARCH_SYSCALL_ARG(f, 2) : 0, f);
        if (!proc_live(p)) { return proc_schedule(f, false); }
        if (result) { ARCH_SYSCALL_RESULT(f) = (uint64_t)result; }
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_FORK) {
        int64_t result = proc_fork_process(p, f, 0, NULL);
        if (result < 0) {
            ++proc_fork_failures;
            proc_secmon(p, SECMON_SPAWN, SECMON_REFUSED, 0, 0, NULL); /* task 597 */
        }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_UDP_OPEN && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_UDP_CLOSE) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_net_async(p, f);
        return p->status != UDP_WAIT || proc_wait_or_schedule(p, f);
    }
    if ((ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_TCP_OPEN && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_TCP_CLOSE) ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_TCP_SHUTDOWN || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_TCP_LISTEN ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_TCP_ACCEPT) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_net_async(p, f);
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_IPC_SEND || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_IPC_RECV ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHANNEL_SEND || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHANNEL_RECV) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_ipc(p, f);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_PORT_LISTEN && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_PORT_LIST) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_ipc(p, f);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EVENT_WAIT) {
        user_timers_expire(proc_ticks_us(timer_ticks(), timer_frequency()), proc_timer_signal);
        ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_ipc(p, f);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SIGNAL_SEND || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SIGNAL_WAIT) {
        user_timers_expire(proc_ticks_us(timer_ticks(), timer_frequency()), proc_timer_signal);
        ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_signal_call(p, f);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SIGACTION) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_configure_signal(p, f);
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SIGRETURN) {
        if (!proc_restore_signal(p, f)) { ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EFAULT; }
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PIPE_RUN || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PIPE_APPEND ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PIPE_CHAIN) {
        int64_t result = proc_pipeline_start(p, f);
        ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
        return result ? true : proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WRITE || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STDIN) {
        bool reading = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STDIN;
        if (!reading) { proc_file_defaults(space->file_mask); }
        unsigned slot = reading ? 0 : 1;
        int64_t result =
            proc_descriptor_transfer(space, slot, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 1), reading, true);
        if (!reading) { proc_file_defaults(0); }
        if (result == UOS_EAGAIN && !p->thread_stack && p->numbered[slot].kind == FD_LOCAL &&
            proc_wait_arm(p, POLL_WAIT, proc_wait_until(UOS_WAIT_MAX_MS))) {
            proc_remember_wait_fds(p);
            p->local_stdio_bytes = (size_t)ARCH_SYSCALL_ARG(f, 1);
            p->local_stdio_read = reading;
            p->wait_address = ARCH_SYSCALL_ARG(f, 0);
            ++p->sleeps;
            result = 0;
        }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_NUMBERED_FD) {
        uint64_t operation = ARCH_SYSCALL_ARG(f, 0);
        if (p->thread_stack && operation == UOS_NFD_LOCK) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EACCES;
            return true;
        }
        if (p->thread_stack && (operation == UOS_NFD_CHANNEL_SEND || operation == UOS_NFD_CHANNEL_RECV) &&
            ARCH_SYSCALL_ARG(f, 3)) {
            /* A worker blocks with its own FD wait, independent of the
             * leader's legacy channel wait and inbox. */
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EACCES;
            return true;
        }
        unsigned mask = space->file_mask;
        if (operation == UOS_NFD_OPEN_MODE) {
            if (ARCH_SYSCALL_ARG(f, 4) > 0777 || !(ARCH_SYSCALL_ARG(f, 3) & UOS_CREATE)) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
                return true;
            }
            mask |= 0777 & ~(unsigned)ARCH_SYSCALL_ARG(f, 4);
        }
        proc_file_defaults(mask);
        bool use_fuse = !p->thread_stack && vfs_mounted_aux(VFS_FUSE) &&
            (operation == UOS_NFD_OPEN || operation == UOS_NFD_READ || operation == UOS_NFD_WRITE);
        if (use_fuse) { fuse_begin(proc_numbered_owner(p->owner), arch_frame_pc(f)); }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)(operation == UOS_NFD_READ || operation == UOS_NFD_WRITE
                                                ? proc_descriptor_transfer(
                                                      space, ARCH_SYSCALL_ARG(f, 1), ARCH_SYSCALL_ARG(f, 2),
                                                      ARCH_SYSCALL_ARG(f, 3), operation == UOS_NFD_READ, false)
                                                : proc_numbered_control(space, f));
        if ((int64_t)ARCH_SYSCALL_ARG(f, 0) == UOS_EACCES && space->slot >= SERVICE_SLOT_BASE && space->uid) {
            audit_record(UOS_AUDIT_SERVICE, process_pid(space), space->uid, (UINT64_C(3) << 32) | operation);
        }
        if (use_fuse) { fuse_syscall_result(p, f, operation); }
        proc_file_defaults(0);
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SPAWN || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SPAWN_IO ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SPAWN_APPEND || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SPAWN_EX ||
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SPAWN_LIMITED) {
        int64_t result = proc_spawn(p, f);
        if (result == UOS_ERROR || result == UOS_EAGAIN || result == UOS_ENOMEM) {
            proc_secmon(p, SECMON_SPAWN, SECMON_REFUSED, 0, 0, NULL); /* task 597: out of capacity */
        }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WAIT) {
        struct process *child = proc_owned_child(ARCH_SYSCALL_ARG(f, 0));
        if (!child) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        if (proc_pipeline_job(child)) {
            if (proc_channel.stopped && !proc_channel.cancelled) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ESTOPPED;
                return true;
            }
            proc_channel.attached = true;
            p->wait_child = child->slot;
            proc_set_status(p, CHILD_WAIT);
            ARCH_SYSCALL_RESULT(f) = 0;
            return proc_schedule(f, false);
        }
        if (!proc_live(child)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)proc_collect_child(child);
            return true;
        }
        if (child->suspended_at) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ESTOPPED;
            return true;
        }
        bool handoff =
            proc_current == proc_terminal_owner_on(p->vt) && p->numbered[0].kind == FD_INPUT && !p->stdin_handle;
        p->wait_child = proc_foreground_slot(child);
        proc_set_status(p, CHILD_WAIT);
        ARCH_SYSCALL_RESULT(f) = 0;
        if (handoff) {
            proc_input_clear_on(p->vt);
            unsigned owner = proc_terminal_owner_on(p->vt);
            if (owner < proc_total && proc_task_at(owner) && proc_task_at(owner)->status == INPUT_WAIT) {
                (void)terminal_begin(&proc_vt_inputs[p->vt].line, proc_task_at(owner)->input_capacity);
            }
        }
        return proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WAITPID) {
        ARCH_SYSCALL_RESULT(f) =
            (uint64_t)proc_posix_wait(p, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 1), ARCH_SYSCALL_ARG(f, 2));
        return p->status == READY || proc_wait_or_schedule(p, f);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_EXIT) {
        int code = (int)(ARCH_SYSCALL_ARG(f, 0) & 255);
        if (!code && p->io_failed) { code = 74; }
        proc_stop_process(p, EXITED, code, 0);
        proc_close_process_files(p->owner);
        return proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_YIELD) {
        ++proc_yields;
        ARCH_SYSCALL_RESULT(f) = 0;
        return proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_TERMINAL) {
        uint64_t action = ARCH_SYSCALL_ARG(f, 0);
        ARCH_SYSCALL_RESULT(f) =
            (uint64_t)(action >= UOS_TERMINAL_SETSID
                           ? proc_job_control(
                                 p, action, ARCH_SYSCALL_ARG(f, 1), ARCH_SYSCALL_ARG(f, 2), ARCH_SYSCALL_ARG(f, 3))
                           : proc_terminal_control(p, action, ARCH_SYSCALL_ARG(f, 1)));
        return true;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_READKEY) {
        uint64_t timeout = ARCH_SYSCALL_ARG(f, 0);
        bool pty = p->numbered[0].kind == FD_LOCAL && local_socket_pty_slave(p->numbered[0].token);
        if (!pty && !proc_terminal_can_read(p)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ENOTTY;
            return true;
        }
        if (timeout > UOS_KEY_TIMEOUT_MAX_MS) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        if (pty) {
            int64_t key = proc_pty_read_key(p);
            if (key != UOS_EAGAIN || !timeout) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)key;
                return true;
            }
        }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)(timeout ? UOS_ETIMEDOUT : UOS_EAGAIN);
        if (!timeout && proc_current != proc_terminal_owner()) { return true; }
        if (!proc_wait_arm(p, INPUT_WAIT, proc_wait_until(timeout))) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        p->tty_stream = false;
        p->input_address = 0;
        p->input_capacity = 0;
        return proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_READLINE || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_READLINE_EDIT) {
        uint64_t address = ARCH_SYSCALL_ARG(f, 0), capacity = ARCH_SYSCALL_ARG(f, 1);
        bool edit = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_READLINE_EDIT;
        if (process_pty(p)) {
            if (capacity < 2 || capacity > TERMINAL_BYTES) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
                return true;
            }
            int64_t result = proc_pty_read_line(p, address, (unsigned)capacity);
            if (result != UOS_EAGAIN) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
                return true;
            }
            p->input_address = address;
            p->input_capacity = (unsigned)capacity;
            proc_set_status(p, INPUT_WAIT);
            ARCH_SYSCALL_RESULT(f) = 0;
            return proc_schedule(f, false);
        }
        /* A child may run between spawn and wait. Validate and block its
         * read now, but do not consume input until its parent hands over
         * the terminal. Each waiter retains its own buffer/capacity. */
        if (!proc_terminal_can_read(p) || !(proc_tty_mode(p) & UOS_TTY_ICANON)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ENOTTY;
            return true;
        }
        if (capacity < 2 || capacity > TERMINAL_BYTES) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        if (!proc_user_range(p, address, (size_t)capacity, true)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EFAULT;
            return true;
        }
        struct vt_input *input = &proc_vt_inputs[p->vt];
        if (edit) {
            if (proc_current != proc_terminal_owner_on(p->vt)) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ENOTTY;
                return true;
            }
            struct uos_line_options options;
            if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 2), sizeof(options), false)) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EFAULT;
                return true;
            }
            proc_user_copy(p, ARCH_SYSCALL_ARG(f, 2), &options, sizeof(options), false);
            if (options.reserved || options.count > UOS_LINE_HISTORY_MAX || options.next >= UOS_LINE_HISTORY_MAX ||
                options.command_bytes > UOS_LINE_COMMAND_MAX) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
                return true;
            }
            if ((options.count && !proc_user_range(p, options.history, UOS_LINE_HISTORY_MAX * TERMINAL_BYTES, false)) ||
                (options.command_bytes && !proc_user_range(p, options.commands, options.command_bytes, false))) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_EFAULT;
                return true;
            }
            input->editor.options = options;
            input->editor.enabled = true;
        }
        if (proc_current == proc_terminal_owner_on(p->vt)) {
            (void)terminal_begin(&input->line, (unsigned)capacity);
            input->keys = (struct terminal_keys){0};
        }
        p->input_address = address;
        p->input_capacity = (unsigned)capacity;
        p->tty_stream = false;
        proc_set_status(p, INPUT_WAIT);
        ARCH_SYSCALL_RESULT(f) = 0;
        return proc_schedule(f, false);
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SLEEP_MS || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SLEEP_US) {
        uint64_t duration = ARCH_SYSCALL_ARG(f, 0), hz = timer_frequency(),
                 units = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SLEEP_US ? 1000000 : 1000;
        if (duration > units || !hz || hz > UINT32_MAX) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        ARCH_SYSCALL_RESULT(f) = 0;
        if (!duration) {
            ++proc_yields;
            return proc_schedule(f, false);
        }
        uint64_t now = timer_ticks(), base = proc_call_ticks && proc_call_ticks <= now ? proc_call_ticks : now;
        if (!proc_wait_arm(p, SLEEPING, base + (hz * duration + units - 1) / units)) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
        ++p->sleeps;
        return proc_wait_or_schedule(p, f);
    }
    bool use_fuse = !p->thread_stack && vfs_mounted_aux(VFS_FUSE) && fuse_file_call(ARCH_SYSCALL_NUMBER(f));
    uint64_t original = ARCH_SYSCALL_ARG(f, 0);
    if (use_fuse) { fuse_begin(proc_numbered_owner(p->owner), arch_frame_pc(f)); }
    proc_file_defaults(proc_address_space(p)->file_mask);
    uint64_t call = ARCH_SYSCALL_NUMBER(f);
    ARCH_SYSCALL_RESULT(f) = (uint64_t)syscall_result(p, f);
    if ((int64_t)ARCH_SYSCALL_ARG(f, 0) == UOS_EACCES && space->uid && call != UOS_SYS_CREDENTIALS &&
        call != UOS_SYS_RELEASE) {
        audit_record(UOS_AUDIT_CAPABILITY, process_pid(space), space->uid, call);
    }
    if (use_fuse) { fuse_syscall_result(p, f, original); }
    proc_file_defaults(0);
    return (p->status != HASH_WAIT && p->status != SLEEPING && p->status != POLL_WAIT &&
            p->status != STORAGE_WRITE_WAIT) ||
        proc_wait_or_schedule(p, f);
}
