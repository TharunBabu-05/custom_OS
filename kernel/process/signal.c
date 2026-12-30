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

static bool realtime(unsigned signal) { return signal >= UOS_SIGRTMIN && signal <= UOS_SIGRTMAX; }

/* Make a signal pending with its siginfo (task 576). A real-time signal
 * joins the queue; a standard one keeps the first sender while pending.
 * False when the real-time queue is full. */
static bool pend(struct process *p, const struct uos_siginfo *info)
{
    unsigned signal = (unsigned)info->signo;
    struct signal_delivery *d = p->signals;
    if (realtime(signal) && d) {
        if (d->queued == UOS_SIGQUEUE_MAX) { return false; }
        d->queue[d->queued++] = *info;
    } else if (d && !(p->pending_signals & (1u << signal))) {
        d->info[signal] = *info;
    }
    p->pending_signals |= 1u << signal;
    return true;
}

/* Remove one pending instance of signal; out gets its siginfo. */
static void take_signal(struct process *p, unsigned signal, struct uos_siginfo *out)
{
    struct signal_delivery *d = p->signals;
    struct uos_siginfo info = {.signo = (int32_t)signal, .code = UOS_SI_KERNEL};
    bool more = false;
    if (d && realtime(signal)) {
        unsigned kept = 0;
        bool found = false;
        for (unsigned i = 0; i < d->queued; ++i) {
            if (!found && d->queue[i].signo == (int32_t)signal) {
                info = d->queue[i];
                found = true;
                continue;
            }
            more |= d->queue[i].signo == (int32_t)signal;
            d->queue[kept++] = d->queue[i];
        }
        d->queued = kept;
    } else if (d && d->info[signal].signo == (int32_t)signal) {
        info = d->info[signal];
        d->info[signal] = (struct uos_siginfo){0};
    }
    if (!more) { p->pending_signals &= ~(1u << signal); }
    if (out) { *out = info; }
}

/* Drop every pending instance, as when the signal becomes ignored. */
static void discard_signal(struct process *p, unsigned signal)
{
    while (p->pending_signals & (1u << signal)) { take_signal(p, signal, NULL); }
}

static bool post_info(struct process *p, const struct uos_siginfo *info)
{
    unsigned signal = (unsigned)info->signo;
    if (p->signals && p->signals->actions[signal].code.handler == 1) { return true; }
    if (p->status == SIGNAL_WAIT && !(p->blocked_signals & (1u << signal))) {
        if (!p->signal_suspended) {
            proc_wait_complete(p, signal);
            return true;
        }
        if (signal_interrupts_suspend(p, signal)) {
            if (!pend(p, info)) { return false; }
            proc_wait_complete(p, UOS_EINTR);
            return true;
        }
    }
    if (!pend(p, info)) { return false; }
    if (p->blocked_signals & (1u << signal)) { return true; }
    /* An event wait samples pending signals together with its sources. */
    if (p->status == IPC_SEND_WAIT || p->status == IPC_RECV_WAIT || p->status == IPC_ACCEPT_WAIT ||
        p->status == UDP_WAIT || p->status == SLEEPING || p->status == INPUT_WAIT || p->status == WORD_WAIT ||
        p->status == POLL_WAIT || p->status == HASH_WAIT || p->status == FILE_LOCK_WAIT ||
        p->status == WRITEBACK_WAIT || p->status == STORAGE_WRITE_WAIT) {
        if (p->status == INPUT_WAIT && proc_foreground_slot(p) == proc_terminal_owner_on(p->vt)) {
            proc_input_clear_on(p->vt);
        }
        interrupt_wait(p);
    }
    return true;
}

static void post_signal(struct process *p, unsigned signal)
{ (void)post_info(p, &(struct uos_siginfo){.signo = (int32_t)signal, .code = UOS_SI_KERNEL}); }

static bool process_signal(unsigned signal)
{
    return signal == UOS_SIGINT || signal == UOS_SIGTERM || signal == UOS_SIGUSR1 || signal == UOS_SIGALRM ||
        signal == UOS_SIGWINCH || realtime(signal);
}

/* Signals a handler may be installed for; SIGSEGV and SIGCHLD come only
 * from the kernel, never from kill. */
static bool handled_signal(unsigned signal)
{
    return process_signal(signal) || signal == UOS_SIGSEGV || signal == UOS_SIGCHLD || signal == UOS_SIGTTIN ||
        signal == UOS_SIGTTOU;
}

/* Task 574: a background terminal read. EIO when SIGTTIN is blocked or
 * ignored, EINTR after posting it to a handler, 0 for the default stop. */
int64_t proc_signal_ttin(struct process *p)
{
    uint64_t handler = p->signals ? p->signals->actions[UOS_SIGTTIN].code.handler : 0;
    if ((p->blocked_signals & (1u << UOS_SIGTTIN)) || handler == 1) { return UOS_EIO; }
    if (handler > 1) {
        post_signal(p, UOS_SIGTTIN);
        return UOS_EINTR;
    }
    return 0;
}

void proc_signal_child(struct process *child)
{
    if (!child || child->thread_stack || child->parent >= SERVICE_SLOT_BASE) { return; }
    struct process *parent = proc_task_at(child->parent);
    if (parent && proc_live(parent) && parent->signals && parent->signals->actions[UOS_SIGCHLD].code.handler > 1) {
        (void)post_info(
            parent,
            &(struct uos_siginfo){
                .signo = UOS_SIGCHLD, .code = UOS_CLD_STOPPED, .pid = proc_visible_pid(parent, child)});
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
        (1u << UOS_SIGSEGV) | (1u << UOS_SIGCHLD) | (1u << UOS_SIGTTIN) | (1u << UOS_SIGTTOU) |
        (((1u << (UOS_SIGRTMAX + 1)) - 1) & ~((1u << UOS_SIGRTMIN) - 1));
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
    signal = (unsigned)nospec_index(signal, UOS_SIGSYS + 1);
    size_t bytes = ARCH_SYSCALL_ARG(f, 3) ? sizeof(struct uos_sigaction_ex) : sizeof(struct uos_sigaction);
    if ((updated && !proc_user_range(p, updated, bytes, false)) ||
        (previous && !proc_user_range(p, previous, bytes, true))) {
        return UOS_EFAULT;
    }
    struct uos_sigaction_ex next = {0}, old = p->signals ? p->signals->actions[signal] : (struct uos_sigaction_ex){0};
    if (updated) {
        proc_user_copy(p, updated, &next, bytes, false);
        if (next.flags & ~(uint64_t)(UOS_SA_ONSTACK | UOS_SA_NODEFER | UOS_SA_RESTART | UOS_SA_SIGINFO)) {
            return UOS_ERROR;
        }
        next.mask &= signal_mask_bits();
        if (next.code.handler > 1 && (!signal_code(p, next.code.handler) || !signal_code(p, next.code.restorer))) {
            return UOS_EFAULT;
        }
        if (next.code.handler <= 1) { next.code.restorer = 0; }
        if (!p->signals && next.code.handler && !(p->signals = kcalloc(1, sizeof(*p->signals)))) { return UOS_ENOMEM; }
        if (p->signals) { p->signals->actions[signal] = next; }
        if (next.code.handler == 1) { discard_signal(p, signal); }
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
            /* Real-time signals, like SIGTERM and SIGINT, end the process by default. */
            if (signal != UOS_SIGTERM && signal != UOS_SIGINT && !realtime(signal)) { continue; }
            proc_stop_process(p, CANCELLED, 128 + (int)signal, signal);
            return false;
        }
        bool with_info = (action.flags & UOS_SA_SIGINFO) != 0;
        size_t frame_bytes = sizeof(struct uos_signal_frame) + (with_info ? sizeof(struct uos_siginfo) : 0);
        uint64_t sp = p->sp, top = sp;
        bool on_stack = d->depth && d->contexts[d->depth - 1].on_stack;
        if (!on_stack && d->stack.bytes && (action.flags & UOS_SA_ONSTACK)) {
            top = d->stack.base + d->stack.bytes;
            on_stack = true;
        }
        uint64_t address = (top - frame_bytes) & ~15ULL;
        if (address >= top || (on_stack && (address < d->stack.base || top > d->stack.base + d->stack.bytes)) ||
            !signal_code(p, action.code.handler) || !signal_code(p, action.code.restorer)) {
            return false;
        }
        p->sp = address;
        if (!proc_user_range(p, address, frame_bytes, true)) {
            p->sp = sp;
            return false;
        }
        struct uos_signal_frame frame = {++d->cookie, signal};
        proc_user_copy(p, address, &frame, sizeof(frame), true);
        struct uos_siginfo info;
        take_signal(p, signal, &info);
        if (with_info) { proc_user_copy(p, address + sizeof(frame), &info, sizeof(info), true); }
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
        if (with_info) {
            ARCH_CALL_ARG(f, 1) = address + sizeof(frame);
            ARCH_CALL_ARG(f, 2) = 0;
        }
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
    d->info[UOS_SIGSEGV] = (struct uos_siginfo){.signo = UOS_SIGSEGV, .code = UOS_SEGV_MAPERR, .addr = address};
    unsigned depth = d->depth;
    bool delivered = proc_deliver_signal(p, f) && d->depth == depth + 1;
    p->pending_signals = others | (delivered ? 0 : p->pending_signals);
    if (!delivered) { return false; }
    /* Without SA_SIGINFO the address stays the second argument (task 548). */
    if (!(d->actions[UOS_SIGSEGV].flags & UOS_SA_SIGINFO)) { ARCH_CALL_ARG(f, 1) = address; }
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
    if (p) { (void)post_info(p, &(struct uos_siginfo){.signo = UOS_SIGALRM, .code = UOS_SI_TIMER}); }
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
        if (ARCH_SYSCALL_ARG(f, 1) == UOS_SIGNAL_TAKE) {
            /* Like reading a signalfd: blocked signals in the mask count. */
            unsigned wanted = p->pending_signals & (unsigned)(ARCH_SYSCALL_ARG(f, 0) & signal_mask_bits());
            uint64_t out = ARCH_SYSCALL_ARG(f, 2);
            if (out && !proc_user_range(p, out, sizeof(struct uos_siginfo), true)) { return UOS_EFAULT; }
            if (!wanted) { return UOS_EAGAIN; }
            unsigned signal = (unsigned)__builtin_ctz(wanted);
            struct uos_siginfo info;
            take_signal(p, signal, &info);
            if (out) { proc_user_copy(p, out, &info, sizeof(info), true); }
            return signal;
        }
        if (ARCH_SYSCALL_ARG(f, 1)) { return UOS_ERROR; }
        if (ARCH_SYSCALL_ARG(f, 0) > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        unsigned ready = proc_ready_signals(p);
        if (ready) {
            unsigned signal = (unsigned)__builtin_ctz(ready);
            take_signal(p, signal, NULL);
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
    bool queued = ARCH_SYSCALL_ARG(f, 3) == UOS_SIGNAL_QUEUE;
    struct uos_siginfo info = {
        .signo = (int32_t)signal,
        .code = queued ? UOS_SI_QUEUE : UOS_SI_USER,
        .pid = proc_visible_pid(child, p),
        .uid = p->uid,
        .value = queued ? ARCH_SYSCALL_ARG(f, 2) : 0};
    if (signal == UOS_SIGTSTP || signal == UOS_SIGCONT) {
        if (child == p || child->thread_stack || child->pipe_stage) { return UOS_EACCES; }
        proc_job_signal(child, signal == UOS_SIGTSTP);
        return 0;
    }
    if ((signal == UOS_SIGINT || signal == UOS_SIGTERM) && !(child->blocked_signals & (1u << signal)) &&
        (!child->signals || !child->signals->actions[signal].code.handler)) {
        proc_stop_process(child, CANCELLED, 128 + (int)signal, signal);
        return 0;
    }
    /* A real-time signal needs its queue even before a handler exists. */
    if (realtime(signal) && !child->signals && !(child->signals = kcalloc(1, sizeof(*child->signals)))) {
        return UOS_ENOMEM;
    }
    return post_info(child, &info) ? 0 : UOS_EAGAIN;
}
