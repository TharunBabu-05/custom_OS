#include "process_internal.h"

static bool signal_interrupts_suspend(const struct process *p, unsigned signal)
{
    uint64_t handler = p->signals ? p->signals->actions[signal].code.handler : 0;
    return handler > 1 || (!handler && (signal == UOS_SIGINT || signal == UOS_SIGTERM));
}

/* POSIX restarts interrupted waits under SA_RESTART, but never sleeps or
 * poll (task 548). The wait's first argument was kept at system call entry
 * (restart_arg0), before the handler stored its armed result over it. */
static void interrupt_wait(struct process *p)
{
    p->restart_valid = p->status != SLEEPING && p->status != POLL_WAIT;
    proc_wait_complete(p, UOS_EINTR);
}

static void post_signal(struct process *p, unsigned signal)
{
    if (p->signals && p->signals->actions[signal].code.handler == 1) { return; }
    if (p->status == SIGNAL_WAIT && !(p->blocked_signals & (1u << signal))) {
        if (!p->signal_suspended) {
            proc_wait_complete(p, signal);
            return;
        }
        if (signal_interrupts_suspend(p, signal)) {
            p->pending_signals |= 1u << signal;
            proc_wait_complete(p, UOS_EINTR);
            return;
        }
    }
    p->pending_signals |= 1u << signal;
    if (p->blocked_signals & (1u << signal)) { return; }
    /* An event wait samples pending signals together with its sources. */
    if (p->status == IPC_SEND_WAIT || p->status == IPC_RECV_WAIT || p->status == IPC_ACCEPT_WAIT ||
        p->status == UDP_WAIT || p->status == SLEEPING || p->status == INPUT_WAIT || p->status == WORD_WAIT ||
        p->status == POLL_WAIT || p->status == HASH_WAIT || p->status == FILE_LOCK_WAIT ||
        p->status == WRITEBACK_WAIT) {
        if (p->status == INPUT_WAIT && proc_foreground_slot(p) == proc_terminal_owner_on(p->vt)) {
            proc_input_clear_on(p->vt);
        }
        interrupt_wait(p);
    }
}

static bool process_signal(unsigned signal)
{
    return signal == UOS_SIGINT || signal == UOS_SIGTERM || signal == UOS_SIGUSR1 || signal == UOS_SIGALRM ||
        signal == UOS_SIGWINCH;
}

/* Signals a handler may be installed for; SIGSEGV and SIGCHLD come only
 * from the kernel, never from kill. */
static bool handled_signal(unsigned signal)
{ return process_signal(signal) || signal == UOS_SIGSEGV || signal == UOS_SIGCHLD; }

void proc_signal_child(struct process *child)
{
    if (!child || child->thread_stack || child->parent >= SERVICE_SLOT_BASE) { return; }
    struct process *parent = proc_task_at(child->parent);
    if (parent && proc_live(parent) && parent->signals && parent->signals->actions[UOS_SIGCHLD].code.handler > 1) {
        post_signal(parent, UOS_SIGCHLD);
    }
}

int64_t process_desktop_stop_task(unsigned vt, uint64_t pid)
{
    unsigned uid = process_desktop_uid(vt);
    if (uid) { return UOS_EACCES; }
    struct process *task = proc_task(pid, false);
    if (!proc_live(task) || task->slot >= SERVICE_SLOT_BASE || task->slot == proc_terminal_owner_on(vt) ||
        task->parent == NO_TASK || task->pipe_stage || task->thread_stack) {
        return UOS_ECHILD;
    }
    if (!(task->blocked_signals & (1u << UOS_SIGTERM)) &&
        (!task->signals || !task->signals->actions[UOS_SIGTERM].code.handler)) {
        proc_stop_process(task, CANCELLED, 128 + UOS_SIGTERM, UOS_SIGTERM);
    } else {
        post_signal(task, UOS_SIGTERM);
    }
    return 0;
}

void proc_pty_notify(uint64_t master)
{
    unsigned signals = local_socket_pty_events(master);
    if (!signals) { return; }
    int64_t slave = local_socket_pty_peer(master, false);
    if (slave < 0) { return; }
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (!proc_live(p) || p->numbered[0].kind != FD_LOCAL || p->numbered[0].token != (uint64_t)slave) { continue; }
        if ((signals & (1u << UOS_SIGWINCH)) &&
            ((p->signals && p->signals->actions[UOS_SIGWINCH].code.handler > 1) || p->status == SIGNAL_WAIT)) {
            post_signal(p, UOS_SIGWINCH);
        }
        if ((signals & (1u << UOS_SIGINT)) && p->status != CHILD_WAIT) {
            if ((p->blocked_signals & (1u << UOS_SIGINT)) ||
                (p->signals && p->signals->actions[UOS_SIGINT].code.handler)) {
                post_signal(p, UOS_SIGINT);
            } else {
                proc_stop_process(p, CANCELLED, 130, UOS_SIGINT);
            }
        }
        if ((signals & (1u << UOS_SIGTSTP)) && p->status != CHILD_WAIT && p->parent < SERVICE_SLOT_BASE) {
            proc_job_signal(p, true);
        }
    }
}

static bool signal_code(struct process *p, uint64_t address)
{
    struct user_translation mapping;
    return !(address & 3) &&
        (proc_image_executable(p, address) ||
         (process_translation(p, address, &mapping) && mapping.kind == USER_PAGE_RX));
}

static uint64_t signal_mask_bits(void)
{
    return (1u << UOS_SIGINT) | (1u << UOS_SIGTERM) | (1u << UOS_SIGUSR1) | (1u << UOS_SIGALRM) | (1u << UOS_SIGWINCH) |
        (1u << UOS_SIGSEGV) | (1u << UOS_SIGCHLD);
}

static int64_t signal_options(struct process *p, const struct exception_frame *f)
{
    uint64_t updated = ARCH_SYSCALL_ARG(f, 1), previous = ARCH_SYSCALL_ARG(f, 2);
    bool mask = ARCH_SYSCALL_ARG(f, 3) == UOS_SIG_MASK;
    size_t bytes = mask ? sizeof(uint64_t) : sizeof(struct uos_sigstack);
    if ((updated && !proc_user_range(p, updated, bytes, false)) ||
        (previous && !proc_user_range(p, previous, bytes, true))) {
        return UOS_EFAULT;
    }
    if (mask) {
        uint64_t next, old = p->blocked_signals;
        if (updated) {
            proc_user_copy(p, updated, &next, bytes, false);
            next &= signal_mask_bits();
            switch (ARCH_SYSCALL_ARG(f, 0)) {
                case UOS_SIG_BLOCK: p->blocked_signals |= (unsigned)next; break;
                case UOS_SIG_UNBLOCK: p->blocked_signals &= ~(unsigned)next; break;
                case UOS_SIG_SETMASK: p->blocked_signals = (unsigned)next; break;
                default: return UOS_ERROR;
            }
        }
        if (previous) { proc_user_copy(p, previous, &old, bytes, true); }
        return 0;
    }
    struct signal_delivery *d = p->signals;
    struct uos_sigstack old = d && d->stack.bytes ? d->stack : (struct uos_sigstack){.flags = UOS_SS_DISABLE};
    if (d && d->depth && d->contexts[d->depth - 1].on_stack) { old.flags = UOS_SS_ONSTACK; }
    if (updated) {
        struct uos_sigstack next;
        proc_user_copy(p, updated, &next, bytes, false);
        if (old.flags == UOS_SS_ONSTACK) { return UOS_EBUSY; }
        if (next.flags == UOS_SS_DISABLE) {
            next = (struct uos_sigstack){0};
        } else if (next.flags || (next.base & 15) || (next.bytes & 15) || next.bytes < UOS_SIGSTACK_MIN ||
                   next.bytes > 65536 || next.base > UINT64_MAX - next.bytes) {
            return UOS_ERROR;
        } else if (!proc_user_range(p, next.base, (size_t)next.bytes, true)) {
            return UOS_EFAULT;
        }
        if (!d && next.bytes && !(p->signals = d = kcalloc(1, sizeof(*d)))) { return UOS_ENOMEM; }
        if (d) { d->stack = next; }
    }
    if (previous) { proc_user_copy(p, previous, &old, bytes, true); }
    return 0;
}

int64_t proc_configure_signal(struct process *p, const struct exception_frame *f)
{
    if (ARCH_SYSCALL_ARG(f, 3) == UOS_SIG_MASK || ARCH_SYSCALL_ARG(f, 3) == UOS_SIG_STACK) {
        return signal_options(p, f);
    }
    unsigned signal = (unsigned)ARCH_SYSCALL_ARG(f, 0);
    uint64_t updated = ARCH_SYSCALL_ARG(f, 1), previous = ARCH_SYSCALL_ARG(f, 2);
    if (ARCH_SYSCALL_ARG(f, 3) > UOS_SIG_EXTENDED || ARCH_SYSCALL_ARG(f, 0) != signal || !handled_signal(signal)) {
        return UOS_ERROR;
    }
    signal = (unsigned)nospec_index(signal, UOS_SIGWINCH + 1);
    size_t bytes = ARCH_SYSCALL_ARG(f, 3) ? sizeof(struct uos_sigaction_ex) : sizeof(struct uos_sigaction);
    if ((updated && !proc_user_range(p, updated, bytes, false)) ||
        (previous && !proc_user_range(p, previous, bytes, true))) {
        return UOS_EFAULT;
    }
    struct uos_sigaction_ex next = {0}, old = p->signals ? p->signals->actions[signal] : (struct uos_sigaction_ex){0};
    if (updated) {
        proc_user_copy(p, updated, &next, bytes, false);
        if (next.flags & ~(uint64_t)(UOS_SA_ONSTACK | UOS_SA_NODEFER | UOS_SA_RESTART)) { return UOS_ERROR; }
        next.mask &= signal_mask_bits();
        if (next.code.handler > 1 && (!signal_code(p, next.code.handler) || !signal_code(p, next.code.restorer))) {
            return UOS_EFAULT;
        }
        if (next.code.handler <= 1) { next.code.restorer = 0; }
        if (!p->signals && next.code.handler && !(p->signals = kcalloc(1, sizeof(*p->signals)))) { return UOS_ENOMEM; }
        if (p->signals) { p->signals->actions[signal] = next; }
        if (next.code.handler == 1) { p->pending_signals &= ~(1u << signal); }
    }
    if (previous) { proc_user_copy(p, previous, &old, bytes, true); }
    return 0;
}

bool proc_deliver_signal(struct process *p, struct exception_frame *f)
{
    struct signal_delivery *d = p->signals;
    if (d && d->depth == SIGNAL_NEST_LIMIT) { return true; }
    unsigned pending = proc_ready_signals(p);
    while (pending) {
        unsigned signal = (unsigned)__builtin_ctz(pending);
        pending &= pending - 1;
        struct uos_sigaction_ex action = d ? d->actions[signal] : (struct uos_sigaction_ex){0};
        if (action.code.handler <= 1) {
            if (signal != UOS_SIGTERM && signal != UOS_SIGINT) { continue; }
            proc_stop_process(p, CANCELLED, 128 + (int)signal, signal);
            return false;
        }
        uint64_t sp = p->sp, top = sp;
        bool on_stack = d->depth && d->contexts[d->depth - 1].on_stack;
        if (!on_stack && d->stack.bytes && (action.flags & UOS_SA_ONSTACK)) {
            top = d->stack.base + d->stack.bytes;
            on_stack = true;
        }
        uint64_t address = (top - sizeof(struct uos_signal_frame)) & ~15ULL;
        if (address >= top || (on_stack && (address < d->stack.base || top > d->stack.base + d->stack.bytes)) ||
            !signal_code(p, action.code.handler) || !signal_code(p, action.code.restorer)) {
            return false;
        }
        p->sp = address;
        if (!proc_user_range(p, address, sizeof(struct uos_signal_frame), true)) {
            p->sp = sp;
            return false;
        }
        struct uos_signal_frame frame = {++d->cookie, signal};
        proc_user_copy(p, address, &frame, sizeof(frame), true);
        p->pending_signals &= ~(1u << signal);
        if (proc_fp_hw == p && p->fp_used) {
            fp_save(&p->fp);
            ++proc_fp_saves;
        }
        struct signal_context *saved = &d->contexts[d->depth++];
        saved->fp_used = p->fp_used;
        if (p->fp_used) { saved->fp = p->fp; }
        saved->interrupted = *f;
        /* SA_RESTART: sigreturn re-executes the interrupted wait. */
        if (p->restart_valid && (action.flags & UOS_SA_RESTART) && (int64_t)ARCH_SYSCALL_RESULT(f) == UOS_EINTR) {
            ARCH_SYSCALL_ARG(&saved->interrupted, 0) = p->restart_arg0;
            arch_frame_restart_syscall(&saved->interrupted);
        }
        p->restart_valid = false;
        saved->frame = address;
        saved->cookie = frame.cookie;
        saved->signal = signal;
        saved->sp = sp;
        saved->thread_pointer = p->thread_pointer;
        saved->on_stack = on_stack;
        saved->mask = p->signal_suspended ? p->suspend_mask : p->blocked_signals;
        p->signal_suspended = false;
        p->blocked_signals |= (unsigned)action.mask;
        if (!(action.flags & UOS_SA_NODEFER)) { p->blocked_signals |= 1u << signal; }
        p->sp = address;
        arch_frame_set_pc(f, action.code.handler);
        ARCH_CALL_ARG(f, 0) = signal;
        arch_frame_set_return_address(f, action.code.restorer);
        return true;
    }
    return true;
}

bool proc_fault_signal(struct process *p, struct exception_frame *f, uint64_t address)
{
    struct signal_delivery *d = p->signals;
    if (!d || d->actions[UOS_SIGSEGV].code.handler <= 1 || (p->blocked_signals & (1u << UOS_SIGSEGV)) ||
        d->depth == SIGNAL_NEST_LIMIT) {
        return false;
    }
    /* Deliver SIGSEGV alone; other pending signals wait for the next return. */
    unsigned others = p->pending_signals;
    p->pending_signals = 1u << UOS_SIGSEGV;
    unsigned depth = d->depth;
    bool delivered = proc_deliver_signal(p, f) && d->depth == depth + 1;
    p->pending_signals = others | (delivered ? 0 : p->pending_signals);
    if (!delivered) { return false; }
    ARCH_CALL_ARG(f, 1) = address;
    proc_restore_user_registers(p->sp, p->thread_pointer);
    return true;
}

bool proc_restore_signal(struct process *p, struct exception_frame *f)
{
    struct signal_delivery *d = p->signals;
    if (!d || !d->depth) { return false; }
    const struct signal_context *saved = &d->contexts[d->depth - 1];
    uint64_t address = saved->frame;
    struct uos_signal_frame frame;
    if (ARCH_SYSCALL_ARG(f, 0) != address || !proc_user_range(p, address, sizeof(frame), false)) { return false; }
    proc_user_copy(p, address, &frame, sizeof(frame), false);
    if (frame.cookie != saved->cookie || frame.signal != saved->signal) { return false; }
    proc_fp_forget(p);
    p->fp_used = saved->fp_used;
    if (p->fp_used) { p->fp = saved->fp; }
    p->sp = saved->sp;
    p->thread_pointer = saved->thread_pointer;
    p->blocked_signals = saved->mask;
    proc_restore_user_registers(p->sp, p->thread_pointer);
    --d->depth;
    *f = saved->interrupted;
    return true;
}

void proc_timer_signal(uint64_t owner)
{
    struct process *p = proc_ipc_owner(owner);
    if (p) { post_signal(p, UOS_SIGALRM); }
}

int64_t proc_signal_call(struct process *p, struct exception_frame *f)
{
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SIGNAL_WAIT) {
        if (ARCH_SYSCALL_ARG(f, 1) == UOS_SIGNAL_SUSPEND) {
            if (p->signal_suspended || !smp_lock_may_block(smp_current_slot())) { return UOS_EBUSY; }
            p->suspend_mask = p->blocked_signals;
            p->blocked_signals = (unsigned)(ARCH_SYSCALL_ARG(f, 0) & signal_mask_bits());
            p->signal_suspended = true;
            unsigned ready = proc_ready_signals(p);
            while (ready) {
                unsigned signal = (unsigned)__builtin_ctz(ready);
                if (signal_interrupts_suspend(p, signal)) { return UOS_EINTR; }
                ready &= ready - 1;
            }
            proc_set_status(p, SIGNAL_WAIT);
            ++p->sleeps;
            return 0;
        }
        if (ARCH_SYSCALL_ARG(f, 1)) { return UOS_ERROR; }
        if (ARCH_SYSCALL_ARG(f, 0) > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        unsigned ready = proc_ready_signals(p);
        if (ready) {
            unsigned signal = (unsigned)__builtin_ctz(ready);
            p->pending_signals &= ~(1u << signal);
            return signal;
        }
        if (!ARCH_SYSCALL_ARG(f, 0)) { return UOS_EAGAIN; }
        if (!proc_wait_arm(p, SIGNAL_WAIT, proc_wait_until(ARCH_SYSCALL_ARG(f, 0)))) { return UOS_ERROR; }
        ++p->sleeps;
        return 0;
    }
    unsigned signal = (unsigned)ARCH_SYSCALL_ARG(f, 1);
    if ((uint64_t)signal != ARCH_SYSCALL_ARG(f, 1) ||
        (!process_signal(signal) && signal != UOS_SIGTSTP && signal != UOS_SIGCONT)) {
        return UOS_ERROR;
    }
    struct process *child =
        proc_visible_pid(p, p) == ARCH_SYSCALL_ARG(f, 0) ? p : proc_owned_child(ARCH_SYSCALL_ARG(f, 0));
    if (proc_pipeline_job(child)) {
        if (signal == UOS_SIGTSTP || signal == UOS_SIGCONT) {
            proc_pipeline_stop(signal == UOS_SIGTSTP);
            return 0;
        }
        if (signal == UOS_SIGINT || signal == UOS_SIGTERM) {
            proc_channel.cancelled = true;
            proc_pipeline_cancel();
            return 0;
        }
        return UOS_EACCES;
    }
    if (!child || !proc_live(child)) { return UOS_ECHILD; }
    if (signal == UOS_SIGTSTP || signal == UOS_SIGCONT) {
        if (child == p || child->thread_stack || child->pipe_stage) { return UOS_EACCES; }
        proc_job_signal(child, signal == UOS_SIGTSTP);
        return 0;
    }
    if ((signal == UOS_SIGINT || signal == UOS_SIGTERM) && !(child->blocked_signals & (1u << signal)) &&
        (!child->signals || !child->signals->actions[signal].code.handler)) {
        proc_stop_process(child, CANCELLED, 128 + (int)signal, signal);
    } else {
        post_signal(child, signal);
    }
    return 0;
}
