#include "process_internal.h"

static void post_signal(struct process *p,unsigned signal)
{
    if (p->signals && p->signals->actions[signal].handler==1) { return; }
    if (p->status==SIGNAL_WAIT) { proc_wait_complete(p,signal);return; }
    p->pending_signals|=1u<<signal;
    /* An event wait samples pending signals together with its sources. */
    if (p->status==IPC_SEND_WAIT || p->status==IPC_RECV_WAIT || p->status==IPC_ACCEPT_WAIT || p->status==UDP_WAIT ||
        p->status==SLEEPING || p->status==INPUT_WAIT || p->status==WORD_WAIT || p->status==POLL_WAIT ||
        p->status==HASH_WAIT || p->status==FILE_LOCK_WAIT || p->status==WRITEBACK_WAIT) {
        if (p->status==INPUT_WAIT && proc_foreground_slot(p)==proc_terminal_owner_on(p->vt)) { proc_input_clear_on(p->vt); }
        proc_wait_complete(p,UOS_EINTR);
    }
}

static bool process_signal(unsigned signal)
{ return signal==UOS_SIGINT || signal==UOS_SIGTERM || signal==UOS_SIGUSR1 || signal==UOS_SIGALRM || signal==UOS_SIGWINCH; }

int64_t process_desktop_stop_task(unsigned vt,uint64_t pid)
{
    unsigned uid=process_desktop_uid(vt);
    if (uid) { return UOS_EACCES; }
    struct process *task=proc_task(pid,false);
    if (!proc_live(task) || task->slot>=SERVICE_SLOT_BASE || task->slot==proc_terminal_owner_on(vt) ||
        task->parent==NO_TASK || task->pipe_stage || task->thread_stack) { return UOS_ECHILD; }
    if (!task->signals || !task->signals->actions[UOS_SIGTERM].handler) {
        proc_stop_process(task,CANCELLED,128+UOS_SIGTERM,UOS_SIGTERM);
    } else { post_signal(task,UOS_SIGTERM); }
    return 0;
}

void proc_pty_notify(uint64_t master)
{
    unsigned signals=local_socket_pty_events(master);
    if (!signals) { return; }
    int64_t slave=local_socket_pty_peer(master,false);
    if (slave<0) { return; }
    for (struct process *p=proc_tasks;p;p=p->next) {
        if (!proc_live(p) || p->numbered[0].kind!=FD_LOCAL || p->numbered[0].token!=(uint64_t)slave) { continue; }
        if ((signals&(1u<<UOS_SIGWINCH)) && ((p->signals && p->signals->actions[UOS_SIGWINCH].handler>1) ||
            p->status==SIGNAL_WAIT)) { post_signal(p,UOS_SIGWINCH); }
        if ((signals&(1u<<UOS_SIGINT)) && p->status!=CHILD_WAIT) {
            if (p->signals && p->signals->actions[UOS_SIGINT].handler) { post_signal(p,UOS_SIGINT); }
            else { proc_stop_process(p,CANCELLED,130,UOS_SIGINT); }
        }
        if ((signals&(1u<<UOS_SIGTSTP)) && p->status!=CHILD_WAIT && p->parent<SERVICE_SLOT_BASE) {
            proc_job_signal(p,true);
        }
    }
}

static bool signal_code(struct process *p,uint64_t address)
{
    struct user_translation mapping;
    return !(address&3) && (proc_image_executable(p,address) ||
        (process_translation(p,address,&mapping) && mapping.kind==USER_PAGE_RX));
}

int64_t proc_configure_signal(struct process *p,const struct exception_frame *f)
{
    unsigned signal=(unsigned)f->x[0];
    uint64_t updated=f->x[1],previous=f->x[2];
    if (f->x[0]!=signal || !process_signal(signal)) { return UOS_ERROR; }
    if ((updated && !proc_user_range(p,updated,sizeof(struct uos_sigaction),false)) ||
        (previous && !proc_user_range(p,previous,sizeof(struct uos_sigaction),true))) { return UOS_EFAULT; }
    struct uos_sigaction next={0},old=p->signals ? p->signals->actions[signal] : (struct uos_sigaction){0};
    if (updated) {
        proc_user_copy(p,updated,&next,sizeof(next),false);
        if (next.handler>1 && (!signal_code(p,next.handler) || !signal_code(p,next.restorer))) { return UOS_EFAULT; }
        if (next.handler<=1) { next.restorer=0; }
        if (!p->signals && next.handler && !(p->signals=kcalloc(1,sizeof(*p->signals)))) { return UOS_ENOMEM; }
        if (p->signals) { p->signals->actions[signal]=next; }
        if (next.handler==1) { p->pending_signals&=~(1u<<signal); }
    }
    if (previous) { proc_user_copy(p,previous,&old,sizeof(old),true); }
    return 0;
}

bool proc_deliver_signal(struct process *p,struct exception_frame *f)
{
    struct signal_delivery *delivery=p->signals;
    if (!delivery || delivery->frame || !p->pending_signals) { return true; }
    unsigned pending=p->pending_signals;
    while (pending) {
        unsigned signal=(unsigned)__builtin_ctz(pending);pending&=pending-1;
        struct uos_sigaction action=delivery->actions[signal];
        if (action.handler<=1) { continue; }
        uint64_t sp=p->sp,address=(sp-sizeof(struct uos_signal_frame))&~15ULL;
        if (address>=sp || !signal_code(p,action.handler) || !signal_code(p,action.restorer)) { return false; }
        p->sp=address;
        if (!proc_user_range(p,address,sizeof(struct uos_signal_frame),true)) { p->sp=sp;return false; }
        struct uos_signal_frame frame={++delivery->cookie,signal};
        proc_user_copy(p,address,&frame,sizeof(frame),true);
        p->pending_signals&=~(1u<<signal);
        if (proc_fp_hw==p && p->fp_used) { fp_save(&p->fp);++proc_fp_saves; }
        delivery->fp_used=p->fp_used;
        if (p->fp_used) { delivery->fp=p->fp; }
        delivery->interrupted=*f;delivery->frame=address;
        delivery->sp=sp;delivery->thread_pointer=p->thread_pointer;
        f->elr=action.handler;f->x[0]=signal;f->x[30]=action.restorer;
        return true;
    }
    return true;
}

bool proc_restore_signal(struct process *p,struct exception_frame *f)
{
    struct signal_delivery *delivery=p->signals;
    if (!delivery || !delivery->frame || f->x[0]!=delivery->frame) { return false; }
    uint64_t address=delivery->frame;
    struct uos_signal_frame frame;
    if (!proc_user_range(p,address,sizeof(frame),false)) { return false; }
    proc_user_copy(p,address,&frame,sizeof(frame),false);
    if (frame.cookie!=delivery->cookie) { return false; }
    proc_fp_forget(p);
    p->fp_used=delivery->fp_used;
    if (p->fp_used) { p->fp=delivery->fp; }
    p->sp=delivery->sp;p->thread_pointer=delivery->thread_pointer;
    proc_restore_user_registers(p->sp,p->thread_pointer);
    delivery->frame=0;*f=delivery->interrupted;
    return true;
}

void proc_timer_signal(uint64_t owner)
{
    struct process *p=proc_ipc_owner(owner);
    if (p) { post_signal(p,UOS_SIGALRM); }
}

int64_t proc_signal_call(struct process *p,struct exception_frame *f)
{
    if (f->x[8]==UOS_SYS_SIGNAL_WAIT) {
        if (f->x[0]>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        if (p->pending_signals) {
            unsigned signal=(unsigned)__builtin_ctz(p->pending_signals);
            p->pending_signals&=p->pending_signals-1;
            return signal;
        }
        if (!f->x[0]) { return UOS_EAGAIN; }
        if (!proc_wait_arm(p,SIGNAL_WAIT,proc_wait_until(f->x[0]))) { return UOS_ERROR; }
        ++p->sleeps;return 0;
    }
    unsigned signal=(unsigned)f->x[1];
    if ((uint64_t)signal!=f->x[1] || (!process_signal(signal) && signal!=UOS_SIGTSTP && signal!=UOS_SIGCONT)) { return UOS_ERROR; }
    struct process *child=proc_visible_pid(p,p)==f->x[0] ? p : proc_owned_child(f->x[0]);
    if (proc_pipeline_job(child)) {
        if (signal==UOS_SIGTSTP || signal==UOS_SIGCONT) { proc_pipeline_stop(signal==UOS_SIGTSTP);return 0; }
        if (signal==UOS_SIGINT || signal==UOS_SIGTERM) { proc_channel.cancelled=true;proc_pipeline_cancel();return 0; }
        return UOS_EACCES;
    }
    if (!child || !proc_live(child)) { return UOS_ECHILD; }
    if (signal==UOS_SIGTSTP || signal==UOS_SIGCONT) {
        if (child==p || child->thread_stack || child->pipe_stage) { return UOS_EACCES; }
        proc_job_signal(child,signal==UOS_SIGTSTP);return 0;
    }
    if ((signal==UOS_SIGINT || signal==UOS_SIGTERM) && (!child->signals || !child->signals->actions[signal].handler)) {
        proc_stop_process(child,CANCELLED,128+(int)signal,signal);
    } else { post_signal(child,signal); }
    return 0;
}
