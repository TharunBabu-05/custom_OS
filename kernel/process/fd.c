#include "process_internal.h"

static const struct descriptor_ops fd_ops[FD_KIND_COUNT];

static int64_t ring_submit(struct process *,uint64_t,unsigned,bool *,struct uos_ioring *,int64_t);

void proc_ring_drop(struct process *p)
{
    struct pending_io_ring *pending=p->ring_pending;
    if (!pending) { return; }
    if (pending->vm) {
        struct user_vm_io_pins **link=&pending->vm->io_pins;
        while (*link!=&pending->pins) { link=&(*link)->next; }
        *link=pending->pins.next;
    }
    unsigned charge=p->io_page_charge;
    if (charge) {
        for (struct resource_group *g=p->group;g;g=g->parent) { g->io.pinned_pages-=charge; }
        (void)proc_resize_charge(p,p->page_charge-charge);
    }
    p->io_page_charge=0;
    p->ring_pending=NULL;
    p->io_cancelled=false;
    (void)kfree(pending);
}

unsigned proc_cancel_group_io(struct resource_group *group)
{
    unsigned count=0;
    for (struct process *p=proc_tasks;p;p=p->next) {
        struct resource_group *ancestor=p->group;
        while (ancestor && ancestor!=group) { ancestor=ancestor->parent; }
        if (!ancestor) { continue; }
        if (p->status==POLL_WAIT && p->ring_pending && !p->io_cancelled) {
            p->io_cancelled=true;
            ++count;
        } else if (p->status==PIPE_READ_WAIT || p->status==PIPE_WRITE_WAIT ||
                   (p->status==POLL_WAIT && p->local_stdio_bytes)) {
            proc_wait_complete(p,UOS_EINTR);
            ++count;
        }
    }
    return count;
}

void proc_poll_close(struct process *p)
{
    proc_ring_drop(p);
    if (p->poll_items) {
        (void)kfree(p->poll_items);
        p->poll_items=NULL;
    }
    struct poll_table *table=p->poll_table;
    if (!table) { return; }
    struct poll_table **link=&proc_poll_tables;
    while (*link!=table) { link=&(*link)->next; }
    *link=table->next;
    p->poll_table=NULL;
    (void)kfree(table);
}

void proc_close_sockets(uint64_t owner)
{
    (void)packet_capture_stop(owner);
    udp_close_owner(owner);tcp_close_owner(owner,proc_ticks_ms(timer_ticks(),timer_frequency()));
}

uint64_t proc_numbered_owner(uint64_t owner) { return owner|(1ULL<<60); }

bool proc_numbered_socket(unsigned kind)
{ return kind==FD_UDP || kind==FD_TCP || kind==FD_TCP_LISTENER; }

bool proc_numbered_socket_token(const struct process *p,uint64_t token,bool udp)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (fd.token==token && (udp ? fd.kind==FD_UDP : fd.kind==FD_TCP || fd.kind==FD_TCP_LISTENER)) { return true; }
    }
    return false;
}

static bool numbered_timer_token(const struct process *p,uint64_t token)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        if (p->numbered[i].kind==FD_TIMER && p->numbered[i].token==token) { return true; }
    }
    return false;
}

bool proc_numbered_ipc(unsigned kind)
{ return kind==FD_IPC_LISTENER || kind==FD_IPC_CHANNEL; }

bool proc_numbered_ipc_token(const struct process *p,uint64_t token)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (proc_numbered_ipc(fd.kind) && fd.token==token) { return true; }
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

struct byte_pipe *proc_descriptor_pipe(const struct process *p,unsigned kind)
{
    if (!proc_channel.proc_active || !p->pipe_stage) { return NULL; }
    if (kind==FD_INPUT && p->pipe_stage>1) { return &proc_channel.rings[p->pipe_stage-2]; }
    if (kind==FD_OUTPUT && p->pipe_stage<proc_channel.count) { return &proc_channel.rings[p->pipe_stage-1]; }
    return NULL;
}

uint64_t proc_descriptor_file(const struct process *p,struct numbered_fd fd,uint64_t *owner)
{
    *owner=p->owner;
    if (fd.kind==FD_INPUT) { return p->stdin_handle; }
    if (fd.kind==FD_OUTPUT) { return p->stdout_handle; }
    if (fd.kind!=FD_FILE) { return 0; }
    *owner=proc_numbered_owner(p->owner);
    return fd.token;
}

uint64_t proc_fd_owner(const struct process *p,struct numbered_fd fd)
{ return fd.object ? fd.object->owner : p->owner; }

static void fd_object_close(uint64_t owner,uint64_t token,unsigned kind)
{
    if (kind==FD_TIMER) { (void)user_timer_close(owner,token); }
    else if (kind==FD_UDP) { (void)udp_close(owner,token); }
    else if (kind==FD_WATCH) { vfs_watch_close((void *)(uintptr_t)token); }
    else { (void)tcp_close(owner,token,proc_ticks_ms(timer_ticks(),timer_frequency())); }
}

bool proc_fd_reference_get(struct fd_reference *object)
{
    if (object->refs==UINT32_MAX) { return false; }
    ++object->refs;return true;
}

static void fd_reference_put(struct fd_reference *object)
{
    if (--object->refs) { return; }
    fd_object_close(object->owner,object->token,object->kind);
    (void)kfree(object);
}

static void ipc_fd_close(struct process *p,struct numbered_fd fd)
{ (void)proc_ipc_close(p,fd.token); }

static void stream_fd_close(struct process *p,struct numbered_fd fd)
{
    struct byte_pipe *pipe=proc_descriptor_pipe(p,fd.kind);
    if (pipe) {
        if (fd.kind==FD_INPUT) { byte_pipe_close_reader(pipe); }
        else { byte_pipe_close_writer(pipe); }
    }
    uint64_t owner,token=proc_descriptor_file(p,fd,&owner);
    if (token) { (void)kfile_close(owner,token); }
    if (fd.kind==FD_INPUT) { p->stdin_handle=0; }
    if (fd.kind==FD_OUTPUT) { p->stdout_handle=0; }
}

void proc_numbered_close(struct process *p,unsigned slot)
{
    struct numbered_fd old=p->numbered[slot];
    p->numbered[slot]=(struct numbered_fd){0};
    if (!old.kind) { return; }
    ++p->fd_generation[slot];
    if (old.object) { fd_reference_put(old.object);return; }
    if (old.kind==FD_LOCAL) { local_socket_close(old.token);return; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        if (old.kind==p->numbered[i].kind && old.token==p->numbered[i].token) { return; }
    }
    const struct descriptor_ops *ops=&fd_ops[old.kind];
    if (ops->close) { ops->close(p,old); }
}

static int64_t pipe_transfer(struct process *p,bool reading,bool *blocked)
{
    *blocked=false;size_t n=0;enum byte_pipe_result r;
    struct byte_pipe *ring=&proc_channel.rings[p->pipe_stage-1-(reading ? 1u : 0u)];
    if (reading) {
        if (!proc_user_range(p,p->pipe_address,p->pipe_bytes,true)) { return UOS_EFAULT; }
        r=byte_pipe_read(ring,p->pipe_buffer,p->pipe_bytes,&n);
    } else { r=byte_pipe_write(ring,p->pipe_buffer,p->pipe_bytes);n=p->pipe_bytes; }
    if (r==BYTE_PIPE_AGAIN) { *blocked=true;return 0; }
    if (r!=BYTE_PIPE_OK) {
        if (p->pipe_legacy) { p->io_failed=true; }
        return r==BYTE_PIPE_BROKEN ? UOS_EPIPE : UOS_ERROR;
    }
    if (reading) { proc_user_copy(p,p->pipe_address,p->pipe_buffer,n,true);proc_pipe_read+=n; }else { proc_pipe_written+=n; }
    return (int64_t)n;
}

void proc_pipeline_cancel(void)
{
    for (unsigned i=0;i<proc_channel.count;++i) {
        struct process *p=proc_task_at(proc_channel.slots[i]);
        if (proc_live(p)) { proc_stop_process(p,CANCELLED,130,UOS_SIGINT); }
    }
}

/* All pipe progress/collection runs under the canonical kernel root. */
void proc_pipeline_refresh(void)
{
    if (!proc_channel.proc_active) { return; }
    struct process *parent=proc_task_at(proc_channel.parent);
    if (!proc_live(parent)) { proc_pipeline_cancel(); }
    else if (proc_channel.stopped && !proc_channel.cancelled) { return; }
    for (unsigned i=0;i+1<proc_channel.count;++i) {
        struct byte_pipe *ring=&proc_channel.rings[i];
        if (!proc_live(proc_task_at(proc_channel.slots[i])) && ring->writer) { byte_pipe_close_writer(ring); }
        if (!proc_live(proc_task_at(proc_channel.slots[i+1])) && ring->reader) { byte_pipe_close_reader(ring); }
    }
    for (unsigned round=0;round<2;++round) {
        for (unsigned i=0;i<proc_channel.count;++i) {
            struct process *p=proc_task_at(proc_channel.slots[i]);
            if (p->status!=PIPE_READ_WAIT && p->status!=PIPE_WRITE_WAIT) { continue; }
            if (p->worker_pipe_wait) {
                unsigned slot=p->worker_pipe_slot;
                struct byte_pipe *ring=proc_descriptor_pipe(p,p->numbered[slot].kind);
                if (!ring || p->worker_pipe_generation!=p->fd_generation[slot]) {
                    proc_wait_complete(p,UOS_EBADF);
                    continue;
                }
                bool reading=p->status==PIPE_READ_WAIT;
                if (ring->reader && ring->writer &&
                    (reading ? !ring->count : p->pipe_bytes>BYTE_PIPE_CAPACITY-ring->count)) { continue; }
                /* Resume at the SVC on its scheduled lane. The scheduler
                 * observes readiness only after all workers have quiesced. */
                p->context.elr-=4;
                proc_set_status(p,READY);
                ++p->wakes;
                continue;
            }
            bool blocked;int64_t result=pipe_transfer(p,p->status==PIPE_READ_WAIT,&blocked);
            if (!blocked) { p->context.x[0]=(uint64_t)result;proc_set_status(p,READY);p->pipe_bytes=0;proc_zero(p->pipe_buffer,sizeof(p->pipe_buffer)); }
        }
    }
    for (unsigned i=0;i<proc_channel.count;++i) { if (proc_live(proc_task_at(proc_channel.slots[i]))) { return; } }
    proc_pipe_left_code=proc_task_at(proc_channel.slots[0])->code;proc_pipe_right_code=proc_task_at(proc_channel.slots[proc_channel.count-1])->code;
    int result=0;
    bool clean=true;
    bool retain=proc_channel.managed && !proc_channel.attached && proc_live(parent);
    struct process *leader=proc_task_at(proc_channel.slots[0]);
    for (unsigned i=0;i<proc_channel.count;++i) {
        struct process *stage=proc_task_at(proc_channel.slots[i]);
        if (stage->code) { result=stage->code; }
        if (!i && retain) { continue; }
        if (!proc_reap_process(stage)) { clean=false; }
        if (!proc_free_task(proc_channel.slots[i])) { clean=false; }
    }
    if (proc_channel.cancelled) { result=130; }
    if (!clean) { proc_child_cleanup_failed=true;result=126; }
    proc_children_reaped+=proc_channel.count-(unsigned)retain;proc_child_last_code=result;++proc_pipe_completions;
    if (retain) {
        leader->pipe_stage=0;leader->suspended_at=0;leader->code=result;
    } else if (proc_live(parent)) {
        parent->wait_child=SERVICE_SLOT_BASE;
        parent->context.x[0]=(uint64_t)result;proc_set_status(parent,READY);
        proc_input_clear_on(parent->vt);
    }
    proc_zero(&proc_channel,sizeof(proc_channel));
}

static unsigned socket_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)now;
    if (!(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EVENT_ERROR; }
    uint64_t owner=proc_fd_owner(p,fd);
    return fd.kind==FD_UDP ? udp_ready(owner,fd.token) : tcp_ready(owner,fd.token);
}

static unsigned timer_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    struct uos_timer_info_us info;
    if (user_timer_info(proc_fd_owner(p,fd),fd.token,proc_ticks_us(now,timer_frequency()),&info)) { return UOS_EVENT_HANGUP; }
    return info.pending ? UOS_EVENT_READ : 0;
}

static unsigned stream_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)now;
    struct byte_pipe *pipe=proc_descriptor_pipe(p,fd.kind);
    if (pipe) {
        if (fd.kind==FD_INPUT) {
            return (pipe->count || !pipe->writer ? UOS_EVENT_READ : 0) |
                (!pipe->writer ? UOS_EVENT_HANGUP : 0);
        }
        return !pipe->reader ? UOS_EVENT_HANGUP : pipe->count<BYTE_PIPE_CAPACITY ? UOS_EVENT_WRITE : 0;
    }
    uint64_t owner,token=proc_descriptor_file(p,fd,&owner);
    if (token) {
        unsigned ready=kfile_ready(owner,token);
        return p->permissions&UOS_ALLOW_FILE_WRITE ? ready : ready&~UOS_EVENT_WRITE;
    }
    if (fd.kind!=FD_INPUT) { return proc_foreground_slot(p)<SERVICE_SLOT_BASE ? UOS_EVENT_WRITE : UOS_EVENT_HANGUP; }
    return proc_terminal_access(p) ? (proc_tty_available(p) ? UOS_EVENT_READ : 0) :
        UOS_EVENT_HANGUP;
}

static unsigned numbered_ready(struct process *space,unsigned slot,uint64_t now)
{
    if (slot>=UOS_NUMBERED_FD_MAX) { return UOS_EVENT_ERROR; }
    struct numbered_fd fd=space->numbered[slot];
    const struct descriptor_ops *ops=&fd_ops[fd.kind];
    return ops->ready ? ops->ready(space,fd,now) : UOS_EVENT_ERROR;
}

static unsigned readiness_mask(unsigned events)
{
    return events|UOS_EVENT_HANGUP|UOS_EVENT_ERROR|
        ((events&UOS_EVENT_WRITE) ? UOS_EVENT_WRITE_CLOSED : 0);
}

static unsigned event_ready(struct process *p,const struct uos_event *event,uint64_t now)
{
    uint64_t object=event->object;
    switch (event->source) {
    case UOS_EVENT_LISTENER:case UOS_EVENT_CHANNEL:
        return proc_numbered_ipc_token(p,object) ? UOS_EVENT_HANGUP :
            proc_ipc_ready(p,object,event->source==UOS_EVENT_LISTENER);
    case UOS_EVENT_MAILBOX:
        if (proc_ipc_entry_index(p,object,0)<p->inbox_count) { return UOS_EVENT_READ; }
        return object && !proc_ipc_peer(p,object) ? UOS_EVENT_HANGUP : 0;
    case UOS_EVENT_CHILD: {
        const struct process *child=proc_child_of(p,object);
        if (!child) { return UOS_EVENT_HANGUP; }
        return proc_live(child) ? 0 : UOS_EVENT_READ;
    }
    case UOS_EVENT_SIGNAL:return proc_ready_signals(p) ? UOS_EVENT_READ : 0;
    case UOS_EVENT_TIMER: {
        return numbered_timer_token(p,object) ? UOS_EVENT_HANGUP :
            timer_fd_ready(p,(struct numbered_fd){.token=object,.kind=FD_TIMER},now);
    }
    case UOS_EVENT_UDP:return proc_numbered_socket_token(p,object,true) ? UOS_EVENT_HANGUP : udp_ready(p->owner,object);
    case UOS_EVENT_TCP:return proc_numbered_socket_token(p,object,false) ? UOS_EVENT_HANGUP : tcp_ready(p->owner,object);
    case UOS_EVENT_FD:return object<UOS_NUMBERED_FD_MAX ?
        numbered_ready(proc_address_space(p),(unsigned)object,now) : UOS_EVENT_ERROR;
    default:return 0;
    }
}

static bool waited_fd_closed(struct process *p,uint64_t slot)
{
    return slot<UOS_NUMBERED_FD_MAX &&
        p->wait_fd_generation[slot]!=proc_address_space(p)->fd_generation[slot];
}

void proc_remember_wait_fds(struct process *p)
{
    proc_copy(p->wait_fd_generation,proc_address_space(p)->fd_generation,sizeof(p->wait_fd_generation));
}

static int64_t event_probe(struct process *p,struct uos_event *events,unsigned count,uint64_t now,bool waiting)
{
    unsigned ready=0;
    bool watches_signal=false;
    for (unsigned i=0;i<count;++i) {
        struct uos_event *event=&events[i];
        watches_signal|=event->source==UOS_EVENT_SIGNAL;
        unsigned mask=readiness_mask(event->events);
        unsigned bits=waiting && event->source==UOS_EVENT_FD && waited_fd_closed(p,event->object) ?
            UOS_EVENT_HANGUP|UOS_EVENT_ERROR : event_ready(p,event,now);
        event->revents=(uint16_t)(bits&mask);
        ready+=event->revents!=0;
    }
    return proc_ready_signals(p) && !watches_signal ? UOS_EINTR : (int64_t)ready;
}

/* Sample on the boot CPU while user workers are quiesced. Keep rising
 * generations per bit so independent callers can watch the same slot. */
static void poll_observe(struct poll_table *table,unsigned slot,uint64_t now)
{
    struct poll_watch *watch=&table->watches[slot];
    struct numbered_fd fd=table->owner->numbered[slot];
    if (watch->generation!=table->owner->fd_generation[slot] || watch->fd.kind!=fd.kind || watch->fd.token!=fd.token) {
        *watch=(struct poll_watch){.fd=fd,.generation=table->owner->fd_generation[slot],.proc_active=true};
    }
    unsigned ready=numbered_ready(table->owner,slot,now),rising=ready&~watch->ready;
    if (rising) {
        uint64_t sequence=++table->sequence;
        for (unsigned bit=0;bit<POLL_READY_BITS;++bit) {
            if (rising&(1u<<bit)) { watch->rising[bit]=sequence; }
        }
    }
    watch->ready=ready;
}

void proc_poll_observe_all(uint64_t now)
{
    for (struct poll_table *table=proc_poll_tables;table;table=table->next) {
        for (unsigned slot=0;slot<UOS_NUMBERED_FD_MAX;++slot) {
            if (table->watches[slot].proc_active) { poll_observe(table,slot,now); }
        }
    }
}

static int64_t poll_probe(struct process *p,struct uos_poll_fd *items,unsigned count,uint64_t now,bool waiting)
{
    struct process *space=proc_address_space(p);
    if (proc_ready_signals(p) || !proc_live(space)) { return UOS_EINTR; }
    unsigned hits=0;
    for (unsigned i=0;i<count;++i) {
        struct uos_poll_fd *item=&items[i];
        unsigned ready=0;
        if (item->fd>=0) {
            unsigned slot=(unsigned)item->fd;
            if (waiting && waited_fd_closed(p,slot)) { ready=UOS_EVENT_HANGUP|UOS_EVENT_ERROR; }
            else if ((item->flags&UOS_POLL_EDGE) && slot<UOS_NUMBERED_FD_MAX) {
                struct poll_table *table=space->poll_table;
                poll_observe(table,slot,now);
                const struct poll_watch *watch=&table->watches[slot];
                if (!item->cursor) { ready=watch->ready; }
                else {
                    for (unsigned bit=0;bit<POLL_READY_BITS;++bit) {
                        if (watch->rising[bit]>item->cursor) { ready|=1u<<bit; }
                    }
                }
            } else { ready=numbered_ready(space,slot,now); }
        }
        item->revents=(uint16_t)(ready&readiness_mask(item->events));
        hits+=item->revents!=0;
    }
    return hits;
}

static void poll_publish(struct process *p,uint64_t address,struct uos_poll_fd *items,unsigned count)
{
    const struct poll_table *table=proc_address_space(p)->poll_table;
    for (unsigned i=0;i<count;++i) {
        struct uos_poll_fd *item=&items[i];
        if (table && (item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX) {
            item->cursor=table->sequence;
        }
    }
    if (count) { proc_user_copy(p,address,items,(size_t)count*sizeof(*items),true); }
}

static int64_t poll_call(struct process *p,const struct exception_frame *f)
{
    uint64_t address=f->x[0],count=f->x[1],ms=f->x[2];
    if (count>UINT32_MAX || count>SIZE_MAX/sizeof(struct uos_poll_fd) || ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    size_t bytes=(size_t)count*sizeof(struct uos_poll_fd);
    if (bytes && !proc_user_range(p,address,bytes,true)) { return UOS_EFAULT; }
    struct uos_poll_fd *items=bytes ? kmalloc(bytes) : NULL;
    if (bytes && !items) { return UOS_ENOMEM; }
    if (bytes) { proc_user_copy(p,address,items,bytes,false); }
    struct process *space=proc_address_space(p);
    int64_t result=UOS_ERROR;
    bool edge=false;
    for (unsigned i=0;i<count;++i) {
        const struct uos_poll_fd *item=&items[i];
        if (item->reserved || (item->flags&~UOS_POLL_EDGE) ||
            (item->events&~(UOS_EVENT_READ|UOS_EVENT_WRITE|UOS_EVENT_FIN_ACK))) { goto done; }
        edge|=(item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX;
    }
    if (edge && !space->poll_table) {
        struct poll_table *table=kmalloc(sizeof(*table));
        if (!table) { result=UOS_ENOMEM;goto done; }
        *table=(struct poll_table){.next=proc_poll_tables,.owner=space,.sequence=1};
        proc_poll_tables=space->poll_table=table;
    }
    if (edge) {
        for (unsigned i=0;i<count;++i) {
            const struct uos_poll_fd *item=&items[i];
            if ((item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX) {
                space->poll_table->watches[item->fd].proc_active=true;
            }
        }
    }
    result=poll_probe(p,items,(unsigned)count,timer_ticks(),false);
    if (!result && ms) {
        if (!proc_wait_arm(p,POLL_WAIT,proc_wait_until(ms))) { result=UOS_ERROR;goto done; }
        proc_remember_wait_fds(p);
        p->poll_items=items;p->wait_address=address;p->event_count=(unsigned)count;
        ++p->sleeps;return 0;
    }
    if (result>=0) { poll_publish(p,address,items,(unsigned)count); }
done:
    if (items) { (void)kfree(items); }
    return result;
}

void proc_poll_refresh(struct process *p,uint64_t now,bool expired)
{
    if (p->ring_minimum) {
        const struct process *space=proc_address_space(p);
        int64_t cancel=(p->io_cancelled || proc_ready_signals(p)) ? UOS_EINTR : expired ? UOS_ETIMEDOUT : 0;
        unsigned uid,gid;
        fs_get_identity(&uid,&gid);
        vfs_identity(space->uid,space->gid);
        bool complete=false;
        int64_t result=ring_submit(p,p->wait_address,p->ring_minimum,&complete,&p->ring_pending->ring,cancel);
        vfs_identity(uid,gid);
        if (result<0) { proc_wait_complete(p,result);return; }
        p->ring_completed+=(unsigned)result;
        if (cancel || complete) { proc_wait_complete(p,cancel ? cancel : p->ring_completed); }
        return;
    }
    if (p->local_stdio_bytes) {
        bool reading=p->local_stdio_read;
        unsigned slot=reading ? 0 : 1;
        if (waited_fd_closed(p,slot)) { proc_wait_complete(p,UOS_EBADF);return; }
        if (p->worker_stream_wait) {
            unsigned ready=local_socket_ready(p->numbered[slot].token);
            unsigned wanted=(reading ? UOS_EVENT_READ : UOS_EVENT_WRITE|UOS_EVENT_WRITE_CLOSED)|UOS_EVENT_HANGUP;
            if (ready&wanted) {
                p->context.elr-=4;
                /* Preserve syscall arguments for the resumed SVC. */
                proc_wait_complete(p,(int64_t)p->context.x[0]);
            } else if (expired) { proc_wait_complete(p,UOS_ETIMEDOUT); }
            return;
        }
        int64_t result=proc_descriptor_transfer(p,slot,p->wait_address,p->local_stdio_bytes,reading,true);
        if (result!=UOS_EAGAIN || expired) { proc_wait_complete(p,result==UOS_EAGAIN ? UOS_ETIMEDOUT : result); }
        return;
    }
    int64_t result=poll_probe(p,p->poll_items,p->event_count,now,true);
    if (!result && !expired) { return; }
    size_t bytes=(size_t)p->event_count*sizeof(*p->poll_items);
    if (result>=0 && bytes) {
        if (proc_user_range(p,p->wait_address,bytes,true)) {
            poll_publish(p,p->wait_address,p->poll_items,p->event_count);
        } else { result=UOS_EFAULT; }
    }
    proc_wait_complete(p,result);
}

int64_t proc_event_call(struct process *p,const struct exception_frame *f)
{
    if (f->x[3]==UOS_EVENT_POLL) { return poll_call(p,f); }
    uint64_t address=f->x[0],count=f->x[1],ms=f->x[2];
    if (!count || count>UOS_EVENT_MAX || ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    struct uos_event events[UOS_EVENT_MAX];
    size_t bytes=(size_t)count*sizeof(events[0]);
    if (!proc_user_range(p,address,bytes,true)) { return UOS_EFAULT; }
    proc_user_copy(p,address,events,bytes,false);
    const struct process *space=proc_address_space(p);
    for (unsigned i=0;i<count;++i) {
        const struct uos_event *event=&events[i];
        if (p->thread_stack && event->source!=UOS_EVENT_FD) { return UOS_EACCES; }
        bool network=event->source==UOS_EVENT_UDP || event->source==UOS_EVENT_TCP;
        unsigned allowed=UOS_EVENT_READ|((network || event->source==UOS_EVENT_CHANNEL ||
                                         event->source==UOS_EVENT_FD) ? UOS_EVENT_WRITE : 0);
        if (event->source==UOS_EVENT_TCP || (event->source==UOS_EVENT_FD &&
            event->object<UOS_NUMBERED_FD_MAX && space->numbered[event->object].kind==FD_TCP)) { allowed|=UOS_EVENT_FIN_ACK; }
        if (event->source<UOS_EVENT_LISTENER || event->source>UOS_EVENT_FD ||
            !event->events || (event->events&~allowed) ||
            (event->source==UOS_EVENT_SIGNAL && event->object)) { return UOS_ERROR; }
        if (network && !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    }
    int64_t ready=event_probe(p,events,(unsigned)count,timer_ticks(),false);
    if (ready || !ms) {
        if (ready>=0) { proc_user_copy(p,address,events,bytes,true); }
        return ready;
    }
    if (!proc_wait_arm(p,EVENT_WAIT,proc_wait_until(ms))) { return UOS_ERROR; }
    proc_remember_wait_fds(p);
    proc_copy(p->wait_data.events,events,bytes);
    p->wait_address=address;
    p->event_count=(unsigned)count;
    ++p->sleeps;
    return 0;
}

void proc_event_refresh(struct process *p,uint64_t now,bool expired)
{
    size_t bytes=p->event_count*sizeof(struct uos_event);
    if (!proc_user_range(p,p->wait_address,bytes,true)) { proc_wait_complete(p,UOS_EFAULT);return; }
    int64_t ready=event_probe(p,p->wait_data.events,p->event_count,now,true);
    if (!ready && !expired) { return; }
    if (ready>=0) { proc_user_copy(p,p->wait_address,p->wait_data.events,bytes,true); }
    proc_wait_complete(p,ready);
}

int64_t proc_file_error(enum fs_result result,bool extended)
{
    if (result==FS_NO_SPACE) { return UOS_ENOSPC; }
    if (extended && result==FS_BAD_HANDLE) { return UOS_EBADF; }
    if (extended && result==FS_BUSY) { return UOS_EBUSY; }
    return UOS_ERROR;
}

_Static_assert((int)UOS_EXCL==(int)KFILE_EXCL && (int)UOS_APPEND==(int)KFILE_APPEND &&
               (int)UOS_CLOEXEC==(int)KFILE_CLOEXEC && (int)UOS_FD_MAX==(int)KFILE_LIMIT,"file handle ABI");

int64_t proc_descriptor_call(struct process *p,struct exception_frame *f)
{
    uint64_t handle=f->x[0],arg=f->x[1],value=f->x[2];
    if (f->x[8]==UOS_SYS_FD_LIST) {
        if (!proc_user_range(p,handle,sizeof(struct uos_fd_table),true)) { return UOS_EFAULT; }
        struct kfile_entry entries[KFILE_LIMIT];
        struct uos_fd_table out={0};
        out.count=(uint32_t)kfile_list_owner(p->owner,p->stdin_handle,p->stdout_handle,entries);
        for (unsigned i=0;i<out.count;++i) {
            const struct kfile_entry *e=&entries[i];
            out.entries[i]=(struct uos_fd_entry){e->token,e->status.bytes,e->status.offset,e->status.flags,e->descriptor_flags};
        }
        proc_user_copy(p,handle,&out,sizeof(out),true);
        return 0;
    }
    if (handle==p->stdin_handle || handle==p->stdout_handle) { return UOS_EBADF; }
    if (f->x[8]==UOS_SYS_FD_DUP) {
        if (arg>(UOS_READ|UOS_WRITE) || (value && value!=UOS_CLOEXEC)) { return UOS_ERROR; }
        if (!proc_descriptor_room(p)) { return UOS_ENOSPC; }
        uint64_t duplicate;
        enum fs_result r=kfile_dup(p->owner,handle,(unsigned)arg,(unsigned)value,&duplicate);
        if (r==FS_NO_HANDLES) { return UOS_ENOSPC; }
        return r==FS_OK ? (int64_t)duplicate : proc_file_error(r,true);
    }
    if (value>1 || (arg!=UOS_CLOEXEC && arg!=UOS_APPEND)) { return UOS_ERROR; }
    enum fs_result r=arg==UOS_CLOEXEC ? kfile_set_cloexec(p->owner,handle,value!=0) :
                                         kfile_set_append(p->owner,handle,value!=0);
    return r==FS_OK ? 0 : proc_file_error(r,true);
}

int64_t proc_numbered_error(enum fs_result r)
{
    switch (r) {
    case FS_BAD_HANDLE:return UOS_EBADF;
    case FS_NOT_FOUND:return UOS_ENOENT;
    case FS_EXISTS:return UOS_EEXIST;
    case FS_ACCESS:return UOS_EBADF;
    case FS_IS_DIR:return UOS_EISDIR;
    case FS_READ_ONLY:return UOS_EROFS;
    case FS_NO_HANDLES:case FS_NO_SPACE:return UOS_ENOSPC;
    case FS_BUSY:return UOS_EBUSY;
    case FS_NO_MEMORY:return UOS_ENOMEM;
    case FS_AGAIN:return UOS_EAGAIN;
    case FS_NOT_TTY:return UOS_ENOTTY;
    case FS_LOOP:return UOS_ELOOP;
    default:return UOS_ERROR;
    }
}

unsigned proc_descriptor_count(const struct process *p)
{
    unsigned used=kfile_count_owner(p->owner);
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        unsigned kind=p->numbered[i].kind;
        used+=kind && kind!=FD_INPUT && kind!=FD_OUTPUT && kind!=FD_CONSOLE;
    }
    return used;
}

unsigned proc_descriptor_room(const struct process *p)
{
    if (!p->descriptor_limit) { return UOS_NUMBERED_FD_MAX; }
    unsigned used=proc_descriptor_count(p);
    return used<p->descriptor_limit ? p->descriptor_limit-used : 0;
}

static unsigned numbered_free(const struct process *p)
{
    if (!proc_descriptor_room(p)) { return UOS_NUMBERED_FD_MAX; }
    unsigned slot=0;
    while (slot<UOS_NUMBERED_FD_MAX && p->numbered[slot].kind) { ++slot; }
    return slot;
}

static int64_t numbered_install(struct process *p,unsigned slot,unsigned kind,int64_t token,unsigned flags)
{
    if (token<0) { return token; }
    p->numbered[slot]=(struct numbered_fd){.token=(uint64_t)token,.kind=(uint8_t)kind,.flags=(uint8_t)(flags&UOS_CLOEXEC)};
    return slot;
}

static int64_t numbered_install_object(struct process *p,unsigned slot,unsigned kind,int64_t token,uint64_t owner)
{
    if (token<0) { return token; }
    struct fd_reference *object=kmalloc(sizeof(*object));
    if (!object) { fd_object_close(owner,(uint64_t)token,kind);return UOS_ENOMEM; }
    *object=(struct fd_reference){owner,(uint64_t)token,kind,1};
    (void)numbered_install(p,slot,kind,token,0);
    p->numbered[slot].object=object;
    return slot;
}

static int64_t numbered_pair(struct process *p,uint64_t output,uint64_t flags,bool terminal)
{
    if (flags && flags!=UOS_CLOEXEC) { return UOS_ERROR; }
    if (!proc_user_range(p,output,2*sizeof(int),true)) { return UOS_EFAULT; }
    if (proc_descriptor_room(p)<2) { return UOS_ENOSPC; }
    int slots[2];unsigned count=0;
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX && count<2;++i) {
        if (!p->numbered[i].kind) { slots[count++]=(int)i; }
    }
    if (count<2) { return UOS_ENOSPC; }
    uint64_t tokens[2];
    int64_t result=terminal ? local_socket_pty(p->owner,tokens) : local_socket_pair(p->owner,tokens);
    if (result) { return result; }
    for (unsigned i=0;i<2;++i) {
        (void)numbered_install(p,(unsigned)slots[i],FD_LOCAL,(int64_t)tokens[i],(unsigned)flags);
        p->numbered[slots[i]].flags|=terminal ? NUMBERED_PTY : NUMBERED_PIPE|(i ? NUMBERED_NO_READ : NUMBERED_NO_WRITE);
    }
    proc_user_copy(p,output,slots,sizeof(slots),true);return 0;
}

static int64_t numbered_open(struct process *p,uint64_t address,uint64_t bytes,uint64_t flags)
{
    if (!bytes || bytes>=RAMFS_PATH_MAX || flags>(UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC|UOS_EXCL|UOS_APPEND|UOS_CLOEXEC)) {
        return UOS_ERROR;
    }
    if (!proc_user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    char path[RAMFS_PATH_MAX];
    proc_user_copy(p,address,path,(size_t)bytes,false);
    for (size_t i=0;i<bytes;++i) { if (!path[i]) { return UOS_ERROR; } }
    path[bytes]=0;
    unsigned slot=numbered_free(p);
    if (slot==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner=proc_numbered_owner(p->owner);
    char resolved[RAMFS_PATH_MAX];
    bool directory;
    if (vfs_resolve_in(process_root(p),p->cwd,path,resolved,&directory,true)==FS_OK && !directory &&
        net_equal((const uint8_t *)resolved,(const uint8_t *)"/dev/ptmx",sizeof("/dev/ptmx"))) {
        if ((flags&~UOS_CLOEXEC)!=(UOS_READ|UOS_WRITE)) { return UOS_EACCES; }
        int64_t result=numbered_install(p,slot,FD_LOCAL,local_socket_ptmx(owner),(unsigned)flags);
        if (result>=0) { p->numbered[slot].flags|=NUMBERED_PTY; }
        return result;
    }
    if ((flags&UOS_WRITE) && !(p->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    uint64_t token;
    enum fs_result r=kfile_open_in(owner,process_root(p),p->cwd,path,(unsigned)flags&~UOS_CLOEXEC,&token);
    if (r!=FS_OK) { return r==FS_ACCESS ? UOS_EACCES : proc_numbered_error(r); }
    return numbered_install(p,slot,FD_FILE,(int64_t)token,(unsigned)flags);
}

static int64_t numbered_object_open(struct process *p,uint64_t operation,uint64_t arg,uint64_t bytes,uint64_t pid)
{
    if (((operation>=UOS_NFD_UDP_OPEN && operation<=UOS_NFD_TCP_ACCEPT) ||
         operation==UOS_NFD_TCP_LISTEN_CONFIG) &&
        !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    unsigned slot=numbered_free(p);
    if (slot==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner=proc_numbered_owner(p->owner);
    switch (operation) {
    case UOS_NFD_SOCKET:
        if (arg!=UOS_AF_UNIX || bytes>UINT32_MAX || (pid && pid!=UOS_CLOEXEC)) { return UOS_ERROR; }
        return numbered_install(p,slot,FD_LOCAL,local_socket_open_in(p->owner,(unsigned)bytes,p->namespaces.ipc),(unsigned)pid);
    case UOS_NFD_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_LOCAL) { return UOS_EBADF; }
        return numbered_install(p,slot,FD_LOCAL,local_socket_accept(p->numbered[arg].token),0);
    case UOS_NFD_UDP_OPEN: {
        if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
        struct uos_udp_peer peer;
        if (!proc_user_range(p,arg,sizeof(peer),false)) { return UOS_EFAULT; }
        proc_user_copy(p,arg,&peer,sizeof(peer),false);
        return numbered_install_object(p,slot,FD_UDP,udp_open(owner,&peer),owner);
    }
    case UOS_NFD_TCP_OPEN: {
        struct uos_tcp_peer peer;
        if (!proc_user_range(p,arg,sizeof(peer),false)) { return UOS_EFAULT; }
        proc_user_copy(p,arg,&peer,sizeof(peer),false);
        if (!proc_sandbox_tcp(p,&peer)) { return UOS_EACCES; }
        return numbered_install_object(p,slot,FD_TCP,tcp_open(owner,&peer,proc_ticks_ms(timer_ticks(),timer_frequency())),owner);
    }
    case UOS_NFD_TCP_LISTEN:
        bytes=pid=0;
        /* fall through */
    case UOS_NFD_TCP_LISTEN_CONFIG:
        if (!arg || arg>65535 || bytes>UINT32_MAX || pid>UINT32_MAX) { return UOS_ERROR; }
        return numbered_install_object(p,slot,FD_TCP_LISTENER,
            proc_service_listen(p,owner,(unsigned)arg,false,(unsigned)bytes,(unsigned)pid),owner);
    case UOS_NFD_TCP_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_TCP_LISTENER) { return UOS_EBADF; }
        owner=proc_fd_owner(p,p->numbered[arg]);
        return numbered_install_object(p,slot,FD_TCP,tcp_accept(owner,p->numbered[arg].token),owner);
    case UOS_NFD_TIMER_OPEN:
        return numbered_install_object(p,slot,FD_TIMER,user_timer_open(owner),owner);
    case UOS_NFD_PORT_LISTEN:case UOS_NFD_PORT_CONNECT: {
        bool listen=operation==UOS_NFD_PORT_LISTEN;
        return numbered_install(p,slot,listen ? FD_IPC_LISTENER : FD_IPC_CHANNEL,proc_ipc_open(p,arg,bytes,pid,listen),0);
    }
    case UOS_NFD_PORT_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_IPC_LISTENER) { return UOS_EBADF; }
        return numbered_install(p,slot,FD_IPC_CHANNEL,proc_ipc_accept(p,p->numbered[arg].token),0);
    default:return UOS_ERROR;
    }
}

static int64_t local_name_call(struct process *p,uint64_t token,uint64_t address,uint64_t bytes,bool bind)
{
    char name[UOS_LOCAL_NAME_MAX+1];
    if (!bytes || bytes>UOS_LOCAL_NAME_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    proc_user_copy(p,address,name,(size_t)bytes,false);
    for (unsigned i=0;i<bytes;++i) { if (!name[i]) { return UOS_ERROR; } }
    name[bytes]=0;
    return bind ? local_socket_bind(token,name) : local_socket_connect(token,name);
}

static void discard_control(struct local_control *local)
{
    struct descriptor_control *control=(struct descriptor_control *)local;
    for (unsigned i=0;i<control->count;++i) {
        struct numbered_fd fd=control->entries[i].fd;
        if (fd.kind==FD_FILE) { (void)kfile_close(LOCAL_FILE_ESCROW,fd.token); }
        if (fd.object) { fd_reference_put(fd.object); }
    }
    (void)kfree(control);
}

int64_t process_send_file(uint64_t socket,struct local_packet *reply,uint64_t owner,uint64_t file)
{
    struct descriptor_control *control=kcalloc(1,sizeof(*control));
    if (!control) { return UOS_ENOMEM; }
    control->local.dispose=discard_control;
    uint64_t token;
    enum fs_result result=kfile_dup_to(owner,file,LOCAL_FILE_ESCROW,KFILE_READ,0,&token);
    if (result!=FS_OK) { discard_control(&control->local);return proc_numbered_error(result); }
    control->count=1;
    control->local.files=1;
    control->entries[0].fd=(struct numbered_fd){.kind=FD_FILE,.flags=UOS_CLOEXEC,.token=token};
    control->entries[0].rights=UOS_READ;
    struct local_packet packet=*reply;
    packet.control=&control->local;
    int64_t sent=local_socket_send(socket,&packet);
    if (sent<0) { discard_control(&control->local); }
    return sent;
}

static int64_t export_descriptor(struct process *p,struct descriptor_control *control,struct uos_local_right input)
{
    if (input.fd<0 || input.fd>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[input.fd];
    uint64_t owner,file=proc_descriptor_file(p,fd,&owner);
    unsigned rights=input.rights;
    if (file) {
        struct kfile_status status;
        if (kfile_stat(owner,file,&status)!=FS_OK) { return UOS_EBADF; }
        unsigned permitted=status.flags&(KFILE_READ|KFILE_WRITE);
        if (!rights) { rights=permitted; }
        if (!rights || (rights&~permitted) || !proc_can_pass_file(p,rights)) { return UOS_EACCES; }
        fd=(struct numbered_fd){.kind=FD_FILE};
        enum fs_result result=kfile_dup_to(owner,file,LOCAL_FILE_ESCROW,rights,0,&fd.token);
        if (result!=FS_OK) { return proc_numbered_error(result); }
        ++control->local.files;
    } else {
        if (!fd.object && fd.kind!=FD_LOCAL) { return UOS_EBADF; }
        if (rights) { return UOS_ERROR; }
        if (!(p->permissions&UOS_ALLOW_FD_PASS)) { return UOS_EACCES; }
        if (fd.object && !proc_fd_reference_get(fd.object)) { return UOS_ENOSPC; }
        if (fd.kind==FD_LOCAL) { control->local.sockets[control->local.targets++]=fd.token; }
    }
    fd.flags|=UOS_CLOEXEC;
    control->entries[control->count].fd=fd;
    control->entries[control->count++].rights=rights;
    return 0;
}

static int64_t local_sendmsg(struct process *p,uint64_t token,const struct uos_local_msgvec *vec)
{
    const struct uos_local_message *msg=&vec->message;
    if (msg->flags || msg->name[UOS_LOCAL_NAME_MAX]) { return UOS_ERROR; }
    if (msg->bytes>UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    if (!proc_user_range(p,msg->data,msg->bytes,false)) { return UOS_EFAULT; }
    unsigned char bytes[UOS_LOCAL_MSG_MAX];
    proc_user_copy(p,msg->data,bytes,msg->bytes,false);
    struct local_packet packet={.data=bytes,.name=msg->name,.bytes=msg->bytes,
        .desktop_clipboard=proc_desktop_session && process_desktop_client(p->owner)};
    if (vec->count) {
        struct descriptor_control *control=kcalloc(1,sizeof(*control));
        if (!control) { return UOS_ENOMEM; }
        control->local.dispose=discard_control;
        for (unsigned i=0;i<vec->count;++i) {
            int64_t result=export_descriptor(p,control,vec->entries[i]);
            if (result) { discard_control(&control->local);return result; }
        }
        packet.control=&control->local;
    }
    int64_t result=local_socket_send(token,&packet);
    if (result<0 && packet.control) { discard_control(packet.control); }
    return result;
}

static int64_t import_control(struct process *p,struct descriptor_control *control,struct uos_local_msgvec *vec)
{
    unsigned count=control ? control->count : 0;
    unsigned wanted=count;
    unsigned slots[UOS_LOCAL_RIGHTS_MAX],available=0;
    bool discard=(vec->message.flags&UOS_MSG_DISCARD_RIGHTS)!=0;
    bool inherit=(vec->message.flags&UOS_MSG_INHERIT_RIGHTS)!=0;
    if (!discard && count>vec->count) { return UOS_ENOSPC; }
    if (count>vec->count) { count=vec->count; }
    unsigned room=proc_descriptor_room(p);
    if (!discard && count>room) { return UOS_ENOSPC; }
    if (count>room) { count=room; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX && available<count;++i) {
        if (!p->numbered[i].kind) { slots[available++]=i; }
    }
    if (!discard && available<count) { return UOS_ENOSPC; }
    count=available;
    for (unsigned i=0;i<count;++i) {
        unsigned kind=control->entries[i].fd.kind;
        if ((proc_numbered_socket(kind) && !(p->permissions&UOS_ALLOW_NETWORK)) ||
            (kind==FD_FILE && (control->entries[i].rights&UOS_WRITE) && !(p->permissions&UOS_ALLOW_FILE_WRITE))) {
            return UOS_EACCES;
        }
    }
    uint64_t owner=proc_numbered_owner(p->owner);
    unsigned prepared=0;
    for (;prepared<count;++prepared) {
        struct numbered_fd fd=control->entries[prepared].fd;
        if ((fd.kind==FD_FILE && kfile_receive(LOCAL_FILE_ESCROW,fd.token,owner)!=FS_OK) ||
            (fd.kind==FD_LOCAL && !local_socket_retain(fd.token))) { break; }
    }
    if (prepared!=count) {
        while (prepared) {
            struct numbered_fd fd=control->entries[--prepared].fd;
            if (fd.kind==FD_FILE) { (void)kfile_receive(owner,fd.token,LOCAL_FILE_ESCROW); }
            if (fd.kind==FD_LOCAL) { local_socket_close(fd.token); }
        }
        return UOS_EBADF;
    }
    vec->count=count;
    vec->message.flags=count<wanted ? UOS_MSG_CTRUNC : 0;
    for (unsigned i=0;i<count;++i) {
        p->numbered[slots[i]]=control->entries[i].fd;
        if (inherit) { p->numbered[slots[i]].flags=(p->numbered[slots[i]].flags&~UOS_CLOEXEC)|NUMBERED_INHERIT; }
        vec->entries[i]=(struct uos_local_right){(int32_t)slots[i],control->entries[i].rights};
        control->entries[i].fd=(struct numbered_fd){0};
    }
    return 0;
}

static int64_t local_recvmsg(struct process *p,uint64_t token,uint64_t address,struct uos_local_msgvec *vec,bool vector)
{
    struct uos_local_message *msg=&vec->message;
    if ((msg->flags&~(vector ? UOS_MSG_DISCARD_RIGHTS|UOS_MSG_INHERIT_RIGHTS : 0u)) ||
        msg->bytes>UOS_LOCAL_MSG_MAX) { return UOS_ERROR; }
    struct local_packet packet;
    int64_t result=local_socket_peek(token,&packet);
    if (result<=0) { return result; }
    unsigned bytes=msg->bytes<packet.bytes ? msg->bytes : packet.bytes;
    if (!bytes && packet.bytes && !packet.datagram) { return UOS_EMSGSIZE; }
    if (!proc_user_range(p,msg->data,bytes,true)) { return UOS_EFAULT; }
    result=import_control(p,(struct descriptor_control *)packet.control,vec);
    if (result) { return result; }
    msg->fd=!vector && vec->count ? vec->entries[0].fd : -1;
    msg->rights=!vector && vec->count ? vec->entries[0].rights : 0;
    msg->bytes=bytes;
    if (packet.datagram && bytes<packet.bytes) { msg->flags|=UOS_MSG_TRUNC; }
    proc_copy(msg->name,packet.name,sizeof(msg->name));
    proc_user_copy(p,msg->data,(void *)packet.data,bytes,true);
    proc_user_copy(p,address,vec,vector ? sizeof(*vec) : sizeof(*msg),true);
    local_socket_consume(token,bytes);
    return bytes;
}

int64_t proc_numbered_control(struct process *p,const struct exception_frame *f)
{
    uint64_t operation=f->x[0],slot=f->x[1],arg=f->x[2],flags=f->x[3];
    if (operation==UOS_NFD_WATCH) {
        if (!arg || arg>=RAMFS_PATH_MAX || flags>UINT32_MAX) { return UOS_ERROR; }
        if (!proc_user_range(p,slot,(size_t)arg,false)) { return UOS_EFAULT; }
        unsigned fd=numbered_free(p);
        if (fd==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
        char path[RAMFS_PATH_MAX];
        proc_user_copy(p,slot,path,(size_t)arg,false);path[arg]=0;
        if (proc_length(path)!=arg) { return UOS_ERROR; }
        struct fs_watch *watch;
        enum fs_result r=vfs_watch_open_in(process_root(p),p->cwd,path,(unsigned)flags,&watch);
        if (r!=FS_OK) { return proc_numbered_error(r); }
        int64_t result=numbered_install_object(p,fd,FD_WATCH,(intptr_t)watch,p->owner);
        if (result>=0) { p->numbered[fd].flags=UOS_CLOEXEC; }
        return result;
    }
    if (operation==UOS_NFD_OPEN || operation==UOS_NFD_OPEN_MODE) { return numbered_open(p,slot,arg,flags); }
    if (operation==UOS_NFD_PIPE || operation==UOS_NFD_PTY) { return numbered_pair(p,slot,arg,operation==UOS_NFD_PTY); }
    if ((operation>=UOS_NFD_UDP_OPEN && operation<=UOS_NFD_TCP_ACCEPT) || operation==UOS_NFD_TIMER_OPEN ||
        (operation>=UOS_NFD_PORT_LISTEN && operation<=UOS_NFD_PORT_ACCEPT) ||
        operation==UOS_NFD_SOCKET || operation==UOS_NFD_ACCEPT || operation==UOS_NFD_TCP_LISTEN_CONFIG) {
        return numbered_object_open(p,operation,slot,arg,flags);
    }
    if (slot>=UOS_NUMBERED_FD_MAX || !p->numbered[slot].kind) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[slot];
    if (operation==UOS_NFD_FSTAT) {
        uint64_t owner,handle=proc_descriptor_file(p,fd,&owner);
        if (fd.kind!=FD_FILE || !handle) { return UOS_EBADF; }
        if (flags) { return UOS_ERROR; }
        struct kfile_status stat;
        struct uos_file_info info;
        if (!proc_user_range(p,arg,sizeof(info),true)) { return UOS_EFAULT; }
        enum fs_result r=kfile_stat(owner,handle,&stat);
        if (r!=FS_OK) { return proc_numbered_error(r); }
        info=(struct uos_file_info){.bytes=stat.bytes,.offset=stat.offset,.flags=stat.flags};
        if (fd.flags&NUMBERED_NO_WRITE) { info.flags&=~UOS_WRITE; }
        proc_user_copy(p,arg,&info,sizeof(info),true);
        return 0;
    }
    if (operation==UOS_NFD_SYNC) {
        if (arg || flags) { return UOS_ERROR; }
        uint64_t owner,handle=proc_descriptor_file(p,fd,&owner);
        if (!handle) { return UOS_EBADF; }
        if (proc_current!=p->slot) {
            enum fs_result result=kfile_sync(owner,handle);
            return result==FS_OK ? 0 : proc_numbered_error(result);
        }
        return proc_queue_writeback(p,owner,handle);
    }
    if (operation==UOS_NFD_LOCK) {
        if (fd.kind!=FD_FILE) { return UOS_EBADF; }
        struct uos_file_lock lock;
        if (!proc_user_range(p,arg,sizeof(lock),false)) { return UOS_EFAULT; }
        proc_user_copy(p,arg,&lock,sizeof(lock),false);
        uint64_t owner=proc_numbered_owner(p->owner);
        int64_t result=kfile_lock_begin(owner,fd.token,&lock);
        if (result!=UOS_EAGAIN || !lock.timeout_ms) { return result; }
        if (!proc_wait_arm(p,FILE_LOCK_WAIT,proc_wait_until(lock.timeout_ms))) {
            kfile_lock_cancel(owner);return UOS_ERROR;
        }
        return 0;
    }
    if (operation==UOS_NFD_IOCTL) {
        if (fd.kind==FD_LOCAL) {
            struct uos_tty_size size;
            if (arg==UOS_IOCTL_PTY_PEER && !f->x[4]) {
                unsigned peer=numbered_free(p);
                if (peer==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
                int64_t result=numbered_install(p,peer,FD_LOCAL,local_socket_pty_peer(fd.token,true),UOS_CLOEXEC);
                if (result>=0) { p->numbered[peer].flags|=NUMBERED_PTY; }
                return result;
            }
            if (arg==UOS_IOCTL_TTY_MODE && !flags && !f->x[4]) { return local_socket_pty_mode(fd.token,0,false); }
            if (arg==UOS_IOCTL_TTY_SET_MODE && flags<=UOS_TTY_DEFAULT && !f->x[4]) {
                return local_socket_pty_mode(fd.token,(unsigned)flags,true);
            }
            if (arg==UOS_IOCTL_PTY_EOF && !f->x[4]) { return local_socket_pty_ioctl(fd.token,(unsigned)arg,NULL); }
            if ((arg!=UOS_IOCTL_TTY_SIZE && arg!=UOS_IOCTL_PTY_RESIZE) || f->x[4]!=sizeof(size)) { return UOS_ENOTTY; }
            bool read=arg==UOS_IOCTL_TTY_SIZE;
            if (!proc_user_range(p,flags,sizeof(size),read)) { return UOS_EFAULT; }
            if (!read) { proc_user_copy(p,flags,&size,sizeof(size),false); }
            int64_t result=local_socket_pty_ioctl(fd.token,(unsigned)arg,&size);
            if (read && !result) { proc_user_copy(p,flags,&size,sizeof(size),true); }
            if (!read && !result) { proc_pty_notify(fd.token); }
            return result;
        }
        if (fd.kind!=FD_FILE || arg>UINT32_MAX) { return UOS_ENOTTY; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (arg>=UOS_IOCTL_TUN_ATTACH && arg<=UOS_IOCTL_TUN_WRITE) {
            union { struct uos_tun_io packet;struct uos_tun_config config; } data;
            size_t bytes=arg==UOS_IOCTL_TUN_ATTACH ? sizeof(data.config) :
                arg==UOS_IOCTL_TUN_DETACH ? 0 : sizeof(data.packet);
            if (f->x[4]!=bytes || (bytes && !proc_user_range(p,flags,bytes,arg==UOS_IOCTL_TUN_READ))) { return UOS_EFAULT; }
            proc_zero(&data,sizeof(data));
            if (bytes && arg!=UOS_IOCTL_TUN_READ) { proc_user_copy(p,flags,&data,bytes,false); }
            enum fs_result r=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,&data,bytes);
            if (r!=FS_OK) { return proc_numbered_error(r); }
            if (arg==UOS_IOCTL_TUN_READ) { proc_user_copy(p,flags,&data,bytes,true); }
            return 0;
        }
        if (arg==UOS_IOCTL_HV) {
            struct uos_hv_call io;
            if (f->x[4]!=sizeof(io) || !proc_user_range(p,flags,sizeof(io),true)) { return UOS_EFAULT; }
            proc_user_copy(p,flags,&io,sizeof(io),false);
            uint64_t source_slot=io.a;
            if (io.op==HV_LOAD_SEGMENT) {
                if (source_slot>=UOS_NUMBERED_FD_MAX || p->numbered[source_slot].kind!=FD_FILE) { return UOS_EBADF; }
                io.a=p->numbered[source_slot].token;
            }
            enum fs_result r=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,&io,sizeof(io));
            if (r!=FS_OK) { return proc_numbered_error(r); }
            if (io.op==HV_LOAD_SEGMENT) { io.a=source_slot; }
            proc_user_copy(p,flags,&io,sizeof(io),true);return 0;
        }
#endif
        if (arg>=UOS_IOCTL_FUSE_MOUNT && arg<=UOS_IOCTL_FUSE_UNMOUNT) {
            struct uos_fuse_message message;
            bool fetch=arg==UOS_IOCTL_FUSE_NEXT,reply=arg==UOS_IOCTL_FUSE_REPLY;
            size_t bytes=fetch || reply ? sizeof(message) : 0;
            if (f->x[4]!=bytes || (bytes && !proc_user_range(p,flags,bytes,fetch))) { return UOS_EFAULT; }
            if (reply) { proc_user_copy(p,flags,&message,bytes,false); }
            enum fs_result r=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,&message,bytes);
            if (r!=FS_OK) { return proc_numbered_error(r); }
            if (fetch) { proc_user_copy(p,flags,&message,bytes,true); }
            return 0;
        }
        if (arg==UOS_IOCTL_CANVAS_REGION) {
            struct canvas_region region;
            if (f->x[4]!=sizeof(region) || !proc_user_range(p,flags,sizeof(region),false)) { return UOS_EFAULT; }
            proc_user_copy(p,flags,&region,sizeof(region),false);
            enum fs_result result=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,&region,sizeof(region));
            return result==FS_OK ? 0 : proc_numbered_error(result);
        }
        if (arg==UOS_IOCTL_AUDIO_CAPTURE) {
            uint32_t enable=0;
            if (f->x[4]!=sizeof(enable) || !proc_user_range(p,flags,sizeof(enable),false)) { return UOS_EFAULT; }
            proc_user_copy(p,flags,&enable,sizeof(enable),false);
            enum fs_result r=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,&enable,sizeof(enable));
            return r==FS_OK ? 0 : proc_numbered_error(r);
        }
        if (f->x[4]>sizeof(struct uos_audio_info)) { return UOS_ENOTTY; }
        size_t bytes=(size_t)f->x[4];
        if (!proc_user_range(p,flags,bytes,true)) { return UOS_EFAULT; }
        uint64_t data[(sizeof(struct uos_audio_info)+sizeof(uint64_t)-1)/sizeof(uint64_t)]={0};
        enum fs_result r=kfile_ioctl(proc_numbered_owner(p->owner),fd.token,(unsigned)arg,data,bytes);
        if (r!=FS_OK) { return proc_numbered_error(r); }
        proc_user_copy(p,flags,data,bytes,true);return 0;
    }
    switch (operation) {
    case UOS_NFD_BIND:case UOS_NFD_CONNECT:
        return fd.kind==FD_LOCAL ? local_name_call(p,fd.token,arg,flags,operation==UOS_NFD_BIND) : UOS_EBADF;
    case UOS_NFD_LISTEN:
        return fd.kind==FD_LOCAL && arg<=UINT32_MAX ? local_socket_listen(fd.token,(unsigned)arg) : UOS_EBADF;
    case UOS_NFD_SENDMSG:case UOS_NFD_RECVMSG: {
        if (fd.kind!=FD_LOCAL || (fd.flags&NUMBERED_PIPE)) { return UOS_EBADF; }
        bool receive=operation==UOS_NFD_RECVMSG;
        if (flags>UOS_LOCAL_MSG_VECTOR) { return UOS_ERROR; }
        bool vector=flags==UOS_LOCAL_MSG_VECTOR;
        struct uos_local_msgvec message={0};
        size_t size=vector ? sizeof(message) : sizeof(message.message);
        if (!proc_user_range(p,arg,size,receive)) { return UOS_EFAULT; }
        proc_user_copy(p,arg,&message,size,false);
        if (vector) {
            if (message.count>UOS_LOCAL_RIGHTS_MAX || message.reserved ||
                message.message.fd!=-1 || message.message.rights) { return UOS_ERROR; }
        } else if (!receive) {
            if (message.message.fd < -1 || (message.message.fd==-1 && message.message.rights)) { return UOS_ERROR; }
            if (message.message.fd>=0) {
                message.count=1;
                message.entries[0]=(struct uos_local_right){message.message.fd,message.message.rights};
            }
        } else { message.count=1; }
        return receive ? local_recvmsg(p,fd.token,arg,&message,vector) : local_sendmsg(p,fd.token,&message);
    }
    case UOS_NFD_CHANNEL_SEND:case UOS_NFD_CHANNEL_RECV:
        if (fd.kind!=FD_IPC_CHANNEL) { return UOS_EBADF; }
        return proc_ipc_message_call(p,operation==UOS_NFD_CHANNEL_SEND,fd.token,0,arg,flags);
    case UOS_NFD_TCP_SHUTDOWN:
        if (fd.kind!=FD_TCP) { return UOS_EBADF; }
        return p->permissions&UOS_ALLOW_NETWORK ? tcp_shutdown_write(proc_fd_owner(p,fd),fd.token) : UOS_EACCES;
    case UOS_NFD_TIMER_ARM_US:case UOS_NFD_TIMER_DISARM: {
        if (fd.kind!=FD_TIMER) { return UOS_EBADF; }
        uint64_t now=proc_ticks_us(timer_ticks(),timer_frequency());
        user_timers_expire(now,proc_timer_signal);
        uint64_t owner=proc_fd_owner(p,fd);
        return operation==UOS_NFD_TIMER_ARM_US ? user_timer_arm(owner,fd.token,now,arg,flags,false) :
            user_timer_disarm(owner,fd.token);
    }
    case UOS_NFD_CLOSE:proc_numbered_close(p,(unsigned)slot);return 0;
    case UOS_NFD_DUP2:
        if (arg>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
        if (flags && flags!=UOS_CLOEXEC) { return UOS_ERROR; }
        if (slot!=arg) {
            unsigned kind=p->numbered[arg].kind;
            if ((!kind || kind==FD_INPUT || kind==FD_OUTPUT || kind==FD_CONSOLE) &&
                fd.kind!=FD_INPUT && fd.kind!=FD_OUTPUT && fd.kind!=FD_CONSOLE &&
                !proc_descriptor_room(p)) { return UOS_ENOSPC; }
            if ((fd.object && !proc_fd_reference_get(fd.object)) ||
                (fd.kind==FD_LOCAL && !local_socket_retain(fd.token))) { return UOS_ENOSPC; }
            proc_numbered_close(p,(unsigned)arg);
            fd.flags=(fd.flags&~UOS_CLOEXEC)|(uint8_t)flags;p->numbered[arg]=fd;
        }
        return (int64_t)arg;
    case UOS_NFD_SEEK: {
        if (flags>UOS_SEEK_END) { return UOS_ERROR; }
        uint64_t owner,token=proc_descriptor_file(p,fd,&owner);
        if (!token) { return UOS_ERROR; }
        uint32_t offset;
        enum fs_result r=kfile_seek(owner,token,(int64_t)arg,(enum kfile_whence)flags,&offset);
        return r==FS_OK ? (int64_t)offset : proc_numbered_error(r);
    }
    default:return UOS_ERROR;
    }
}

static int64_t ipc_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                               bool reading,bool legacy)
{
    if (legacy && proc_foreground_slot(p)>=SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    uint64_t token=fd.token;
    struct process *peer;
    int64_t result=proc_ipc_target(p,0,token,&peer);
    if (result) { return result; }
    if (!reading) {
        if (bytes>UOS_IPC_BYTES) { return UOS_EMSGSIZE; }
        struct uos_message message={.bytes=(uint32_t)bytes};
        proc_user_copy(p,address,message.data,bytes,false);
        result=proc_ipc_enqueue(p,peer,&message,token);
        return result ? result : (int64_t)bytes;
    }
    unsigned i=proc_ipc_entry_index(p,0,token);
    if (i==p->inbox_count) { return UOS_EAGAIN; }
    struct uos_message *message=&p->inbox[i].message;
    size_t count=message->bytes;
    if (message->handle || !count || bytes<count) { return UOS_EMSGSIZE; }
    proc_user_copy(p,address,message->data,count,true);
    proc_ipc_remove_entry(p,i);
    return (int64_t)count;
}

static int64_t socket_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                  bool reading,bool legacy)
{
    if (!(proc_address_space(p)->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    if (legacy && proc_foreground_slot(p)>=SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (fd.kind==FD_TCP_LISTENER) { return UOS_EBADF; }
    if (fd.kind==FD_UDP && bytes>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
    unsigned char buffer[512];
    uint64_t owner=proc_fd_owner(p,fd);
    if (reading) {
        int64_t result=fd.kind==FD_UDP ? udp_recv(owner,fd.token,buffer,bytes) :
            tcp_read(owner,fd.token,buffer,bytes);
        if (result>0) { proc_user_copy(p,address,buffer,(size_t)result,true); }
        return result;
    }
    proc_user_copy(p,address,buffer,bytes,false);
    return fd.kind==FD_UDP ? udp_send(owner,fd.token,buffer,bytes,proc_ticks_ms(timer_ticks(),timer_frequency())) :
        tcp_write(owner,fd.token,buffer,bytes);
}

static int64_t timer_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                 bool reading,bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes<sizeof(uint64_t)) { return UOS_EMSGSIZE; }
    uint64_t count,now=proc_ticks_us(timer_ticks(),timer_frequency());
    user_timers_expire(now,proc_timer_signal);
    int64_t result=user_timer_read(proc_fd_owner(p,fd),fd.token,now,&count);
    if (result) { return result; }
    proc_user_copy(p,address,&count,sizeof(count),true);
    return sizeof(count);
}

static int64_t stream_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                  bool reading,bool legacy)
{
    if ((reading && (fd.kind==FD_OUTPUT || fd.kind==FD_CONSOLE)) || (!reading && fd.kind==FD_INPUT)) {
        return UOS_EBADF;
    }
    if (proc_descriptor_pipe(p,fd.kind)) {
        if (!bytes) { return 0; }
        p->pipe_address=address;p->pipe_bytes=bytes;p->pipe_legacy=legacy;
        if (!reading) { proc_user_copy(p,address,p->pipe_buffer,bytes,false); }
        bool blocked;
        int64_t result=pipe_transfer(p,reading,&blocked);
        if (blocked) {
            proc_set_status(p,reading ? PIPE_READ_WAIT : PIPE_WRITE_WAIT);
            if (reading) { ++proc_pipe_read_waits; }else { ++proc_pipe_write_waits; }
        } else { p->pipe_bytes=0;proc_zero(p->pipe_buffer,sizeof(p->pipe_buffer)); }
        return result;
    }
    unsigned char buffer[512];
    struct process *space=proc_address_space(p);
    uint64_t owner,token=proc_descriptor_file(space,fd,&owner);
    if (token) {
        if (!reading && !(space->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
        if (!reading) { proc_user_copy(p,address,buffer,(size_t)bytes,false); }
        size_t count;
        enum fs_result r=reading ? kfile_read(owner,token,buffer,(size_t)bytes,&count) :
            kfile_write(owner,token,buffer,(size_t)bytes,&count);
        if (r!=FS_OK || (!reading && count!=bytes)) {
            if (legacy) { p->io_failed=true;return UOS_ERROR; }
            return proc_numbered_error(r);
        }
        if (reading) { proc_user_copy(p,address,buffer,count,true); }
        return (int64_t)count;
    }
    if (!reading) {
        if (proc_foreground_slot(p)>=SERVICE_SLOT_BASE) { return UOS_ENOTTY; }
        proc_user_copy(p,address,buffer,(size_t)bytes,false);
        proc_tty_output(p,buffer,(size_t)bytes);
        return (int64_t)bytes;
    }
    if (legacy || !proc_terminal_access(p)) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    p->tty_stream=true;
    size_t count=proc_tty_dequeue(p,buffer,(size_t)bytes);
    if (!count) { return UOS_EAGAIN; }
    proc_user_copy(p,address,buffer,count,true);return (int64_t)count;
}

static unsigned local_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)p;(void)now;
    unsigned ready=local_socket_ready(fd.token);
    if (fd.flags&NUMBERED_NO_READ) { ready&=~UOS_EVENT_READ; }
    if (fd.flags&NUMBERED_NO_WRITE) { ready&=~UOS_EVENT_WRITE; }
    return ready;
}

static int64_t local_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                 bool reading,bool legacy)
{
    (void)legacy;
    if (fd.flags&(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE)) { return UOS_EBADF; }
    if (!bytes) { return 0; }
    if (reading) {
        struct local_packet packet;
        int64_t result=local_socket_peek(fd.token,&packet);
        if (result<=0) { return result; }
        unsigned copied=bytes<packet.bytes ? (unsigned)bytes : packet.bytes;
        proc_user_copy(p,address,(void *)packet.data,copied,true);
        local_socket_consume(fd.token,copied);
        return copied;
    }
    unsigned char buffer[UOS_LOCAL_MSG_MAX];
    proc_user_copy(p,address,buffer,bytes,false);
    int64_t result=local_socket_send(fd.token,&(struct local_packet){.data=buffer,.bytes=(unsigned)bytes});
    if (result>0 && (fd.flags&NUMBERED_PTY)) { proc_pty_notify(fd.token); }
    return result;
}

static unsigned watch_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)p;(void)now;
    return vfs_watch_ready((const void *)(uintptr_t)fd.token) ? UOS_EVENT_READ : 0;
}

static int64_t watch_fd_read(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                             bool reading,bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes<sizeof(struct uos_fs_event)) { return UOS_EMSGSIZE; }
    struct uos_fs_event event;
    if (!vfs_watch_read((void *)(uintptr_t)fd.token,&event)) { return UOS_EAGAIN; }
    if (process_root(p)) {
        char *paths[]={event.path,event.target};
        for (unsigned i=0;i<sizeof(paths)/sizeof(paths[0]);++i) {
            const char *view=proc_visible_path(p,paths[i]);
            size_t n=proc_length(view);
            proc_copy(paths[i],view,n);
            proc_zero(paths[i]+n,sizeof(event.path)-n);
        }
    }
    proc_user_copy(p,address,&event,sizeof(event),true);
    return sizeof(event);
}

static const struct descriptor_ops fd_ops[FD_KIND_COUNT]={
    [FD_FILE]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_INPUT]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_OUTPUT]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_CONSOLE]={stream_fd_transfer,stream_fd_ready,NULL},
    [FD_UDP]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TCP]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TCP_LISTENER]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TIMER]={timer_fd_transfer,timer_fd_ready,NULL},
    [FD_IPC_LISTENER]={NULL,proc_ipc_fd_ready,ipc_fd_close},
    [FD_IPC_CHANNEL]={ipc_fd_transfer,proc_ipc_fd_ready,ipc_fd_close},
    [FD_LOCAL]={local_fd_transfer,local_fd_ready,NULL},
    [FD_WATCH]={watch_fd_read,watch_fd_ready,NULL}
};

int64_t proc_descriptor_transfer(struct process *p,uint64_t slot,uint64_t address,uint64_t bytes,
                                   bool reading,bool legacy)
{
    if (slot>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    const struct process *space=proc_address_space(p);
    struct numbered_fd fd=space->numbered[slot];
    size_t limit=fd.kind==FD_WATCH ? sizeof(struct uos_fs_event) : sizeof(p->pipe_buffer);
    if (bytes>limit) { return UOS_ERROR; }
    if (!proc_user_range(p,address,(size_t)bytes,reading)) { return UOS_EFAULT; }
    const struct descriptor_ops *ops=&fd_ops[fd.kind];
    return ops->transfer ? ops->transfer(p,fd,address,(size_t)bytes,reading,legacy) : UOS_EBADF;
}

int64_t proc_timer_call(struct process *p,const struct exception_frame *f)
{
    uint64_t operation=f->x[0],token=f->x[1],argument=f->x[2];
    uint64_t now=proc_ticks_us(timer_ticks(),timer_frequency());
    user_timers_expire(now,proc_timer_signal);
    if (operation!=UOS_TIMER_OPEN && numbered_timer_token(p,token)) { return UOS_EBADF; }
    switch (operation) {
    case UOS_TIMER_OPEN:return user_timer_open(p->owner);
    case UOS_TIMER_CLOSE:return user_timer_close(p->owner,token);
    case UOS_TIMER_DISARM:return user_timer_disarm(p->owner,token);
    case UOS_TIMER_NOTIFY:return argument<=1 ? user_timer_notify(p->owner,token,argument!=0) : UOS_ERROR;
    case UOS_TIMER_ARM_REL:case UOS_TIMER_ARM_ABS:
        if (argument>UINT64_MAX/1000 || f->x[3]>UOS_TIMER_MAX_MS) { return UOS_ERROR; }
        return user_timer_arm(p->owner,token,now-now%1000,argument*1000,f->x[3]*1000,
                              operation==UOS_TIMER_ARM_ABS);
    case UOS_TIMER_ARM_REL_US:case UOS_TIMER_ARM_ABS_US:
        return user_timer_arm(p->owner,token,now,argument,f->x[3],operation==UOS_TIMER_ARM_ABS_US);
    case UOS_TIMER_INFO:case UOS_TIMER_INFO_US: {
        struct uos_timer_info_us info;
        if (!proc_user_range(p,argument,sizeof(info),true)) { return UOS_EFAULT; }
        int64_t status=user_timer_info(p->owner,token,now,&info);
        if (status) { return status; }
        if (operation==UOS_TIMER_INFO_US) { proc_user_copy(p,argument,&info,sizeof(info),true); }
        else {
            struct uos_timer_info ms={info.deadline_us/1000+(info.deadline_us%1000!=0),
                                      info.interval_us/1000+(info.interval_us%1000!=0),info.pending};
            proc_user_copy(p,argument,&ms,sizeof(ms),true);
        }
        return 0;
    }
    case UOS_TIMER_READ: {
        uint64_t count;
        if (!proc_user_range(p,argument,sizeof(count),true)) { return UOS_EFAULT; }
        int64_t status=user_timer_read(p->owner,token,now,&count);
        if (!status) { proc_user_copy(p,argument,&count,sizeof(count),true); }
        return status;
    }
    default:return UOS_ERROR;
    }
}

static int64_t sendfile_read(void *context,void *output,size_t capacity)
{
    const struct sendfile_input *file=context;
    size_t count=0;
    enum fs_result result=kfile_pread(file->owner,file->handle,output,capacity,file->offset,&count);
    return result==FS_OK ? (int64_t)count : proc_file_error(result,true);
}

int64_t proc_sendfile_call(struct process *p,uint64_t socket,uint64_t file,uint64_t offset,uint64_t bytes)
{
    struct process *space=proc_address_space(p);
    const uint8_t *rules=space->syscall_filter.rule;
    if (!(space->permissions&UOS_ALLOW_NETWORK) || rules[UOS_SYS_PREAD] ||
        rules[UOS_SYS_READ] || rules[UOS_SYS_NUMBERED_FD]) { return UOS_EACCES; }
    if (socket>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd=space->numbered[socket];
    if (fd.kind!=FD_TCP || (fd.flags&NUMBERED_NO_WRITE) || !kfile_regular(space->owner,file)) { return UOS_EBADF; }
    struct sendfile_input input={space->owner,file,offset};
    return tcp_write_from(proc_fd_owner(space,fd),fd.token,(size_t)bytes,sendfile_read,&input);
}

static int64_t splice_tcp_read(void *context,void *buffer,size_t bytes)
{
    const struct sendfile_input *source=context;
    return tcp_read(source->owner,source->handle,buffer,bytes);
}

static int64_t splice_tcp_fill(void *context,void *buffer,size_t bytes)
{
    memcpy(buffer,context,bytes);
    return (int64_t)bytes;
}

static int64_t ring_splice(struct process *p,const struct uos_io_submission *op)
{
    if (op->handle>=UOS_NUMBERED_FD_MAX || op->file>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct process *space=proc_address_space(p);
    struct numbered_fd in=space->numbered[op->handle],out=space->numbered[op->file];
    bool from_pipe=(in.flags&NUMBERED_PIPE)!=0,to_pipe=(out.flags&NUMBERED_PIPE)!=0;
    if (from_pipe==to_pipe || (in.flags&NUMBERED_NO_READ) || (out.flags&NUMBERED_NO_WRITE)) {
        return UOS_EBADF;
    }
    struct numbered_fd other=from_pipe ? out : in;
    bool tcp=other.kind==FD_TCP;
    uint64_t owner=0,handle=0;
    if (tcp) {
        if (!(space->permissions&UOS_ALLOW_NETWORK) || op->offset) { return UOS_EACCES; }
        owner=proc_fd_owner(space,other);handle=other.token;
    } else {
        if (other.kind!=FD_FILE || !(handle=proc_descriptor_file(space,other,&owner)) || !kfile_regular(owner,handle)) {
            return UOS_EBADF;
        }
        if (from_pipe && (!(space->permissions&UOS_ALLOW_FILE_WRITE) || space->syscall_filter.rule[UOS_SYS_PWRITE])) {
            return UOS_EACCES;
        }
        if (!from_pipe && space->syscall_filter.rule[UOS_SYS_PREAD]) { return UOS_EACCES; }
    }
    size_t bytes=op->bytes<UOS_TCP_MAX_BYTES ? op->bytes : UOS_TCP_MAX_BYTES;
    if (!bytes) { return 0; }
    if (to_pipe) {
        struct sendfile_input source={owner,handle,op->offset};
        return local_pipe_write_from(out.token,bytes,tcp ? splice_tcp_read : sendfile_read,&source);
    }
    struct local_packet packet;
    int64_t ready=local_socket_peek(in.token,&packet);
    if (ready<=0) { return ready; }
    if (packet.control) { return UOS_EACCES; }
    if (bytes>packet.bytes) { bytes=packet.bytes; }
    int64_t result;
    if (tcp) { result=tcp_write_from(owner,handle,bytes,splice_tcp_fill,(void *)packet.data); }
    else {
        size_t count;
        enum fs_result status=kfile_pwrite(owner,handle,packet.data,bytes,op->offset,&count);
        result=status==FS_OK ? (int64_t)count : proc_file_error(status,true);
    }
    if (result>0) { local_socket_consume(in.token,(unsigned)result); }
    return result;
}

static int64_t ring_operation(struct process *p,const struct uos_io_submission *op,uint64_t ring)
{
    unsigned call;
    switch (op->operation) {
    case UOS_IO_PREAD:call=UOS_SYS_PREAD;break;
    case UOS_IO_PWRITE:call=UOS_SYS_PWRITE;break;
    case UOS_IO_RECV:case UOS_IO_SEND:case UOS_IO_SPLICE:call=UOS_SYS_NUMBERED_FD;break;
    case UOS_IO_SENDFILE:call=UOS_SYS_SENDFILE;break;
    default:return UOS_ERROR;
    }
    struct process *space=proc_address_space(p);
    unsigned rule=space->syscall_filter.rule[call];
    if (rule) { return rule==UOS_FILTER_KILL ? UOS_EACCES : -(int64_t)rule; }
    if (op->operation==UOS_IO_SPLICE) { return ring_splice(p,op); }
    if (call==UOS_SYS_SENDFILE) { return proc_sendfile_call(p,op->handle,op->file,op->offset,op->bytes); }
    if (op->bytes>512) { return UOS_EMSGSIZE; }
    bool reading=call==UOS_SYS_PREAD || op->operation==UOS_IO_RECV;
    if (op->bytes && (op->address>UINT64_MAX-op->bytes ||
        (op->address<ring+sizeof(struct uos_ioring) && ring<op->address+op->bytes))) { return UOS_EFAULT; }
    if (!proc_user_range(p,op->address,op->bytes,reading)) { return UOS_EFAULT; }
    if (call==UOS_SYS_NUMBERED_FD) {
        if (op->handle>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
        struct numbered_fd fd=space->numbered[op->handle];
        if ((fd.kind!=FD_TCP && fd.kind!=FD_UDP && fd.kind!=FD_LOCAL) ||
            (fd.flags&(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) { return UOS_EBADF; }
        if (fd.kind==FD_LOCAL) { return local_fd_transfer(p,fd,op->address,op->bytes,reading,false); }
        return socket_fd_transfer(p,fd,op->address,op->bytes,reading,false);
    }
    if (!reading && !(space->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    if (!kfile_regular(space->owner,op->handle)) { return UOS_EBADF; }
    unsigned char buffer[512];
    size_t count;
    if (!reading) { proc_user_copy(p,op->address,buffer,op->bytes,false); }
    enum fs_result result=reading ? kfile_pread(space->owner,op->handle,buffer,op->bytes,op->offset,&count) :
        kfile_pwrite(space->owner,op->handle,buffer,op->bytes,op->offset,&count);
    if (result!=FS_OK) { return proc_file_error(result,true); }
    if (reading) { proc_user_copy(p,op->address,buffer,count,true); }
    return (int64_t)count;
}

static bool ring_ready(struct process *p,const struct uos_io_submission *op)
{
    struct process *space=proc_address_space(p);
    unsigned mask=UOS_EVENT_HANGUP|UOS_EVENT_ERROR|UOS_EVENT_WRITE_CLOSED;
    if (op->operation==UOS_IO_SPLICE) {
        if (op->handle>=UOS_NUMBERED_FD_MAX || op->file>=UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
        struct numbered_fd in=space->numbered[op->handle],out=space->numbered[op->file];
        if ((in.flags&NUMBERED_NO_READ) || (out.flags&NUMBERED_NO_WRITE) ||
            (!!(in.flags&NUMBERED_PIPE)==!!(out.flags&NUMBERED_PIPE))) { return true; }
        unsigned read=numbered_ready(space,(unsigned)op->handle,0),write=numbered_ready(space,(unsigned)op->file,0);
        return ((read|write)&mask) || ((read&UOS_EVENT_READ) && (write&UOS_EVENT_WRITE));
    }
    if (op->operation!=UOS_IO_RECV && op->operation!=UOS_IO_SEND && op->operation!=UOS_IO_SENDFILE) { return true; }
    if (op->handle>=UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
    struct numbered_fd fd=space->numbered[op->handle];
    bool receive=op->operation==UOS_IO_RECV;
    if ((fd.kind!=FD_TCP && fd.kind!=FD_UDP && fd.kind!=FD_LOCAL) ||
        (fd.flags&(receive ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) { return true; }
    return (numbered_ready(space,(unsigned)op->handle,0)&(mask|(receive ? UOS_EVENT_READ : UOS_EVENT_WRITE)))!=0;
}

static bool ring_fd_replaced(struct process *p,const struct uos_io_submission *op)
{
    switch (op->operation) {
    case UOS_IO_SPLICE:
        if (waited_fd_closed(p,op->file)) { return true; }
        /* fall through */
    case UOS_IO_RECV:case UOS_IO_SEND:case UOS_IO_SENDFILE:
        return waited_fd_closed(p,op->handle);
    default:
        return false;
    }
}

static int64_t ring_submit(struct process *p,uint64_t address,unsigned minimum,bool *complete,
                           struct uos_ioring *ring,int64_t cancel)
{
    if (!proc_user_range(p,address,sizeof(*ring),true)) { return UOS_EFAULT; }
    bool waiting=p->ring_pending && &p->ring_pending->ring==ring;
    if (waiting) {
        uint32_t indices[4];
        proc_user_copy(p,address,indices,sizeof(indices),false);
        /* Producers may append and consumers may reap. They cannot move the
         * kernel-owned indices while this batch owns the submission queue. */
        if (indices[0]!=ring->sq_head || indices[3]!=ring->cq_tail ||
            indices[1]-ring->sq_tail>UOS_IORING_ENTRIES ||
            indices[1]-ring->sq_head>UOS_IORING_ENTRIES ||
            indices[2]-ring->cq_head>ring->cq_tail-ring->cq_head) { return UOS_ERROR; }
        ring->cq_head=indices[2];
    } else {
        proc_user_copy(p,address,ring,sizeof(*ring),false);
    }
    uint32_t pending=ring->sq_tail-ring->sq_head,ready=ring->cq_tail-ring->cq_head;
    if (pending>UOS_IORING_ENTRIES || ready>UOS_IORING_ENTRIES ||
        (!waiting && pending+ready<minimum)) { return UOS_ERROR; }
    unsigned count=pending<UOS_IORING_ENTRIES-ready ? pending : UOS_IORING_ENTRIES-ready;
    if (!waiting) { ring->sq_tail=ring->sq_head+count; }
    unsigned submitted=0;
    for (;submitted<count;++submitted) {
        const struct uos_io_submission *op=&ring->submission[ring->sq_head%UOS_IORING_ENTRIES];
        int64_t result=cancel;
        if (!result && waiting && ring_fd_replaced(p,op)) { result=UOS_EBADF; }
        if (!result) {
            if (minimum && !ring_ready(p,op)) { break; }
            result=ring_operation(p,op,address);
            if (minimum && result==UOS_EAGAIN) { break; }
        }
        struct uos_io_completion done={op->tag,result};
        ++ring->sq_head;
        unsigned index=ring->cq_tail++%UOS_IORING_ENTRIES;
        proc_user_copy(p,address+offsetof(struct uos_ioring,completion)+index*sizeof(done),&done,sizeof(done),true);
    }
    proc_user_copy(p,address+offsetof(struct uos_ioring,sq_head),&ring->sq_head,sizeof(ring->sq_head),true);
    proc_user_copy(p,address+offsetof(struct uos_ioring,cq_tail),&ring->cq_tail,sizeof(ring->cq_tail),true);
    *complete=ready+submitted>=minimum || (waiting && ring->sq_head==ring->sq_tail);
    return submitted;
}

static bool ring_pin_range(struct process *p,struct user_vm_io_pins *pins,uint64_t address,
                           unsigned bytes,bool write)
{
    if (!bytes || !user_mmap_address(address)) { return true; }
    while (bytes) {
        uint64_t page=address&~(PAGE_SIZE-1);
        unsigned part=PAGE_SIZE-(unsigned)(address-page);
        if (part>bytes) { part=bytes; }
        if (!proc_user_range(p,address,part,write)) { return false; }
        unsigned i=0;
        while (i<pins->count && pins->pages[i]!=page) { ++i; }
        if (i==pins->count) {
            if (pins->count==sizeof(pins->pages)/sizeof(pins->pages[0])) { return false; }
            pins->pages[pins->count++]=page;
        }
        address+=part;
        bytes-=part;
    }
    return true;
}

static int64_t ring_pin_batch(struct process *p,uint64_t address)
{
    struct pending_io_ring *pending=p->ring_pending;
    struct user_vm_io_pins *pins=&pending->pins;
    pending->vm=&proc_address_space(p)->vm;
    pins->ring_address=address;
    pins->next=pending->vm->io_pins;
    pending->vm->io_pins=pins;
    if (!ring_pin_range(p,pins,address,sizeof(pending->ring),true)) { return UOS_EFAULT; }
    const struct uos_ioring *ring=&pending->ring;
    for (uint32_t i=ring->sq_head;i!=ring->sq_tail;++i) {
        const struct uos_io_submission *op=&ring->submission[i%UOS_IORING_ENTRIES];
        if (op->operation!=UOS_IO_PREAD && op->operation!=UOS_IO_PWRITE &&
            op->operation!=UOS_IO_SEND && op->operation!=UOS_IO_RECV) { continue; }
        if (op->bytes>512) { continue; }
        bool write=op->operation==UOS_IO_PREAD || op->operation==UOS_IO_RECV;
        if (!ring_pin_range(p,pins,op->address,op->bytes,write)) { return UOS_EFAULT; }
    }
    if (!pins->count) { return 0; }
    if (!proc_resize_charge(p,p->page_charge+pins->count)) {
        for (struct resource_group *g=p->group;g;g=g->parent) { ++g->io.pin_refusals; }
        return UOS_ENOMEM;
    }
    p->io_page_charge=pins->count;
    for (struct resource_group *g=p->group;g;g=g->parent) {
        g->io.pinned_pages+=pins->count;
        if (g->io.peak_pinned_pages<g->io.pinned_pages) { g->io.peak_pinned_pages=g->io.pinned_pages; }
    }
    return 0;
}

int64_t proc_ioring_call(struct process *p,uint64_t address,bool setup,uint64_t minimum,uint64_t timeout)
{
    const struct process *space=proc_address_space(p);
    for (const struct user_vm_io_pins *pins=space->vm.io_pins;pins;pins=pins->next) {
        if (pins->ring_address==address) { return UOS_EBUSY; }
    }
    if (setup) {
        struct uos_ioring ring={0};
        if (!proc_user_range(p,address,sizeof(ring),true)) { return UOS_EFAULT; }
        proc_user_copy(p,address,&ring,sizeof(ring),true);
        return UOS_IORING_ENTRIES;
    }
    if (minimum>UOS_IORING_ENTRIES || (minimum && timeout>UOS_WAIT_MAX_MS)) { return UOS_ERROR; }
    struct uos_ioring local;
    struct pending_io_ring *pending=minimum && timeout ? kcalloc(1,sizeof(*pending)) : NULL;
    if (minimum && timeout && !pending) { return UOS_ENOMEM; }
    struct uos_ioring *ring=pending ? &pending->ring : &local;
    bool complete=false;
    int64_t result=ring_submit(p,address,(unsigned)minimum,&complete,ring,0);
    if (result>=0 && !complete) {
        if (!timeout && !proc_ready_signals(p)) { return UOS_EAGAIN; }
        if (pending) {
            p->ring_pending=pending;
            int64_t error=proc_ready_signals(p) ? UOS_EINTR : ring_pin_batch(p,address);
            if (!error && proc_wait_arm(p,POLL_WAIT,proc_wait_until(timeout))) {
                proc_remember_wait_fds(p);
                p->wait_address=address;p->ring_minimum=(unsigned)minimum;p->ring_completed=(unsigned)result;
                ++p->sleeps;
                return 0;
            }
            if (!error) { error=UOS_ERROR; }
            (void)ring_submit(p,address,(unsigned)minimum,&complete,ring,error);
            proc_ring_drop(p);
            return error;
        }
        return UOS_EINTR;
    }
    (void)kfree(pending);
    return result;
}
