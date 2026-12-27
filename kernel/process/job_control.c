/* Sessions, process groups and each VT's foreground group (task 574).
 * A process's pgid and sid of 0 mean its VT's session: the VT's root
 * shell leads that session and its group. A terminal has an explicit
 * foreground group only after tcsetpgrp; from then on a process of the
 * session outside that group that reads the terminal stops with SIGTTIN,
 * and the read runs again once the group continues; a SIGTTIN handler
 * makes the read return EINTR, and with SIGTTIN blocked or ignored it fails
 * with EIO. Values are global PIDs. */
#include "process_internal.h"

uint64_t proc_vt_foreground[VT_COUNT];

static struct process *main_of(const struct process *p) { return proc_address_space((struct process *)p); }

static uint64_t vt_leader(const struct process *p)
{
    if (p->slot < SERVICE_SLOT_BASE && p->vt < proc_virtual_count && proc_live(proc_task_at(p->vt))) {
        return process_pid(proc_task_at(p->vt));
    }
    return process_pid(p);
}

uint64_t proc_pgid(const struct process *p)
{
    p = main_of(p);
    return p->pgid ? p->pgid : vt_leader(p);
}

uint64_t proc_sid(const struct process *p)
{
    p = main_of(p);
    return p->sid ? p->sid : vt_leader(p);
}

/* The VT's session is the only one with a controlling terminal. */
static bool controlling(const struct process *p)
{
    return p->slot < SERVICE_SLOT_BASE && p->vt < proc_virtual_count && proc_live(proc_task_at(p->vt)) &&
        proc_sid(p) == process_pid(proc_task_at(p->vt));
}

void proc_job_inherit(struct process *child, const struct process *parent, bool new_group)
{
    const struct process *from = main_of(parent);
    child->pgid = from->pgid;
    child->sid = from->sid;
    if (new_group) { child->pgid = process_pid(child); }
}

static bool group_exists(uint64_t pgid, uint64_t sid)
{
    for (struct process *q = proc_tasks; q; q = q->next) {
        if (proc_live(q) && !q->thread_stack && proc_pgid(q) == pgid && proc_sid(q) == sid) { return true; }
    }
    return false;
}

static uint64_t foreground(const struct process *p)
{
    uint64_t fg = proc_vt_foreground[p->vt];
    return fg && group_exists(fg, proc_sid(p)) ? fg : vt_leader(p);
}

int64_t proc_terminal_background(struct process *p)
{
    struct process *space = main_of(p);
    if (space->sid && !controlling(space)) { return UOS_ENOTTY; } /* after setsid: no terminal */
    if (!controlling(space) || !proc_vt_foreground[space->vt]) { return 0; }
    uint64_t pgid = proc_pgid(space), sid = proc_sid(space);
    if (pgid == foreground(space)) { return 0; }
    int64_t refused = proc_signal_ttin(space);
    if (refused) { return refused; }
    /* The default action stops the whole group. */
    for (struct process *q = proc_tasks; q; q = q->next) {
        if (proc_live(q) && !q->thread_stack && proc_pgid(q) == pgid && proc_sid(q) == sid) {
            proc_job_signal(q, true);
            proc_signal_child(q);
        }
    }
    return 1; /* stopped: the read runs again when the group continues */
}

void proc_job_foreground(const struct process *caller, const struct process *child)
{
    const struct process *self = main_of(caller);
    if (controlling(self) && proc_pgid(self) == foreground(self) && child->vt == self->vt) {
        proc_vt_foreground[self->vt] = proc_pgid(child);
    }
}

bool proc_terminal_read_call(const struct process *p, const struct exception_frame *f)
{
    uint64_t call = ARCH_SYSCALL_NUMBER(f);
    const struct process *space = main_of(p);
    if (space->numbered[0].kind != FD_INPUT || space->stdin_handle || process_pty(space) ||
        proc_descriptor_pipe(space, FD_INPUT)) {
        return false;
    }
    return call == UOS_SYS_READLINE || call == UOS_SYS_READLINE_EDIT || call == UOS_SYS_READKEY ||
        call == UOS_SYS_STDIN ||
        (call == UOS_SYS_NUMBERED_FD && ARCH_SYSCALL_ARG(f, 0) == UOS_NFD_READ && ARCH_SYSCALL_ARG(f, 1) == 0);
}

static struct process *target(struct process *p, uint64_t pid)
{
    if (!pid || pid == proc_visible_pid(p, p)) { return main_of(p); }
    struct process *q = proc_task(pid, false);
    return q && proc_live(q) && !q->thread_stack && proc_visible_pid(p, q) ? q : NULL;
}

int64_t proc_job_control(struct process *p, uint64_t action, uint64_t a, uint64_t b, uint64_t c)
{
    struct process *self = main_of(p);
    uint64_t pid = process_pid(self);
    switch (action) {
        case UOS_TERMINAL_SETSID:
            if (a || b || c) { return UOS_ERROR; }
            /* A group leader, or a PID some group still uses, cannot lead a session. */
            if (proc_pgid(self) == pid || group_exists(pid, proc_sid(self))) { return UOS_EACCES; }
            self->sid = self->pgid = pid;
            return (int64_t)pid;
        case UOS_TERMINAL_SETPGID: {
            if (c) { return UOS_ERROR; }
            struct process *t = target(p, a);
            if (!t || (t != self && proc_task_at(t->parent) != self)) { return UOS_ECHILD; }
            uint64_t tid = process_pid(t), group = b ? b : tid;
            if (proc_sid(t) != proc_sid(self) || proc_sid(t) == tid) { return UOS_EACCES; }
            if (group != tid && !group_exists(group, proc_sid(self))) { return UOS_EACCES; }
            t->pgid = group;
            return 0;
        }
        case UOS_TERMINAL_GETPGID:
        case UOS_TERMINAL_GETSID: {
            if (b || c) { return UOS_ERROR; }
            struct process *t = target(p, a);
            if (!t) { return UOS_ECHILD; }
            return (int64_t)(action == UOS_TERMINAL_GETPGID ? proc_pgid(t) : proc_sid(t));
        }
        case UOS_TERMINAL_TCSETPGRP:
            if (b || c) { return UOS_ERROR; }
            if (!controlling(self)) { return UOS_ENOTTY; }
            if (!a || !group_exists(a, proc_sid(self))) { return UOS_EACCES; }
            proc_vt_foreground[self->vt] = a;
            return 0;
        case UOS_TERMINAL_TCGETPGRP:
            if (a || b || c) { return UOS_ERROR; }
            return controlling(self) ? (int64_t)foreground(self) : UOS_ENOTTY;
        case UOS_TERMINAL_JOB_INFO: {
            struct process *t = target(p, a);
            if (!t) { return UOS_ECHILD; }
            if (c != sizeof(struct uos_job_info)) { return UOS_ERROR; }
            if (!proc_user_range(p, b, sizeof(struct uos_job_info), true)) { return UOS_EFAULT; }
            uint64_t hz = timer_frequency(), total = t->user_ticks * 10000;
            uint64_t system = hz ? proc_ticks_us(t->system_ticks, hz) : 0;
            if (system > total) { total = system; }
            struct uos_job_info info = {
                .pid = proc_visible_pid(p, t),
                .pgid = proc_pgid(t),
                .sid = proc_sid(t),
                .user_us = total - system,
                .system_us = system,
                .vt = t->vt};
            if (controlling(t)) {
                info.foreground = foreground(t);
                info.flags |= UOS_JOB_TERMINAL | (info.foreground == info.pgid ? UOS_JOB_FOREGROUND : 0);
            }
            if (info.sid == process_pid(t)) { info.flags |= UOS_JOB_SESSION_LEADER; }
            if (info.pgid == process_pid(t)) { info.flags |= UOS_JOB_GROUP_LEADER; }
            proc_copy(info.limits, t->limits, sizeof(info.limits));
            proc_user_copy(p, b, &info, sizeof(info), true);
            return 0;
        }
        default: return UOS_ERROR;
    }
}
