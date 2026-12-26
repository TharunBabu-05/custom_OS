#include "process_internal.h"

struct event_set_entry {
    struct uos_event event;
    uint64_t cookie;
    uint32_t flags;
    uint16_t level;
    bool used, disarmed;
};
struct event_set {
    struct event_set_entry entries[UOS_EVENT_SET_ENTRIES];
    unsigned count;
};

void proc_poll_close(struct process *p)
{
    proc_ring_drop(p);
    for (unsigned i = 0; i < UOS_EVENT_SETS; ++i) {
        (void)kfree(p->event_sets[i]);
        p->event_sets[i] = NULL;
    }
    p->event_set_wait = 0;
    if (p->poll_items) {
        (void)kfree(p->poll_items);
        p->poll_items = NULL;
    }
    struct poll_table *table = p->poll_table;
    if (!table) { return; }
    struct poll_table **link = &proc_poll_tables;
    while (*link != table) { link = &(*link)->next; }
    *link = table->next;
    p->poll_table = NULL;
    (void)kfree(table);
}

static unsigned readiness_mask(unsigned events)
{ return events | UOS_EVENT_HANGUP | UOS_EVENT_ERROR | ((events & UOS_EVENT_WRITE) ? UOS_EVENT_WRITE_CLOSED : 0); }

static unsigned event_ready(struct process *p, const struct uos_event *event, uint64_t now)
{
    uint64_t object = event->object;
    switch (event->source) {
        case UOS_EVENT_LISTENER:
        case UOS_EVENT_CHANNEL:
            return proc_numbered_ipc_token(p, object) ? UOS_EVENT_HANGUP
                                                      : proc_ipc_ready(p, object, event->source == UOS_EVENT_LISTENER);
        case UOS_EVENT_MAILBOX:
            if (proc_ipc_entry_index(p, object, 0) < p->inbox_count) { return UOS_EVENT_READ; }
            return object && !proc_ipc_peer(p, object) ? UOS_EVENT_HANGUP : 0;
        case UOS_EVENT_CHILD: {
            const struct process *child = proc_child_of(p, object);
            if (!child) { return UOS_EVENT_HANGUP; }
            return proc_live(child) ? 0 : UOS_EVENT_READ;
        }
        /* Object zero: an unblocked signal is pending. A mask (task 576):
         * one of those signals is pending, blocked or not. */
        case UOS_EVENT_SIGNAL:
            return (object ? p->pending_signals & (unsigned)object : proc_ready_signals(p)) ? UOS_EVENT_READ : 0;
        case UOS_EVENT_TIMER: {
            return proc_numbered_timer_token(p, object)
                ? UOS_EVENT_HANGUP
                : proc_timer_fd_ready(p, (struct numbered_fd){.token = object, .kind = FD_TIMER}, now);
        }
        case UOS_EVENT_UDP:
            return proc_numbered_socket_token(p, object, true) ? UOS_EVENT_HANGUP : udp_ready(p->owner, object);
        case UOS_EVENT_TCP:
            return proc_numbered_socket_token(p, object, false) ? UOS_EVENT_HANGUP : tcp_ready(p->owner, object);
        case UOS_EVENT_FD:
            return object < UOS_NUMBERED_FD_MAX ? proc_numbered_ready(proc_address_space(p), (unsigned)object, now)
                                                : UOS_EVENT_ERROR;
        default: return 0;
    }
}

bool proc_waited_fd_closed(struct process *p, uint64_t slot)
{
    if (slot >= UOS_NUMBERED_FD_MAX) { return false; }
    slot = nospec_index(slot, UOS_NUMBERED_FD_MAX);
    return p->wait_fd_generation[slot] != proc_address_space(p)->fd_generation[slot];
}

void proc_remember_wait_fds(struct process *p)
{ proc_copy(p->wait_fd_generation, proc_address_space(p)->fd_generation, sizeof(p->wait_fd_generation)); }

static int64_t event_probe(struct process *p, struct uos_event *events, unsigned count, uint64_t now, bool waiting)
{
    unsigned ready = 0;
    bool watches_signal = false;
    for (unsigned i = 0; i < count; ++i) {
        struct uos_event *event = &events[i];
        watches_signal |= event->source == UOS_EVENT_SIGNAL;
        unsigned mask = readiness_mask(event->events);
        unsigned bits = waiting && event->source == UOS_EVENT_FD && proc_waited_fd_closed(p, event->object)
            ? UOS_EVENT_HANGUP | UOS_EVENT_ERROR
            : event_ready(p, event, now);
        event->revents = (uint16_t)(bits & mask);
        ready += event->revents != 0;
    }
    return proc_ready_signals(p) && !watches_signal ? UOS_EINTR : (int64_t)ready;
}

/* Sample on the boot CPU while user workers are quiesced. Keep rising
 * generations per bit so independent callers can watch the same slot. */
static void poll_observe(struct poll_table *table, unsigned slot, uint64_t now)
{
    struct poll_watch *watch = &table->watches[slot];
    struct numbered_fd fd = table->owner->numbered[slot];
    if (watch->generation != table->owner->fd_generation[slot] || watch->fd.kind != fd.kind ||
        watch->fd.token != fd.token) {
        *watch = (struct poll_watch){.fd = fd, .generation = table->owner->fd_generation[slot], .proc_active = true};
    }
    unsigned ready = proc_numbered_ready(table->owner, slot, now), rising = ready & ~watch->ready;
    if (rising) {
        uint64_t sequence = ++table->sequence;
        for (unsigned bit = 0; bit < POLL_READY_BITS; ++bit) {
            if (rising & (1u << bit)) { watch->rising[bit] = sequence; }
        }
    }
    watch->ready = ready;
}

void proc_poll_observe_all(uint64_t now)
{
    for (struct poll_table *table = proc_poll_tables; table; table = table->next) {
        for (unsigned slot = 0; slot < UOS_NUMBERED_FD_MAX; ++slot) {
            if (table->watches[slot].proc_active) { poll_observe(table, slot, now); }
        }
    }
}

static int64_t poll_probe(struct process *p, struct uos_poll_fd *items, unsigned count, uint64_t now, bool waiting)
{
    struct process *space = proc_address_space(p);
    if (proc_ready_signals(p) || !proc_live(space)) { return UOS_EINTR; }
    unsigned hits = 0;
    for (unsigned i = 0; i < count; ++i) {
        struct uos_poll_fd *item = &items[i];
        unsigned ready = 0;
        if (item->fd >= 0) {
            unsigned slot = (unsigned)item->fd;
            if (waiting && proc_waited_fd_closed(p, slot)) {
                ready = UOS_EVENT_HANGUP | UOS_EVENT_ERROR;
            } else if ((item->flags & UOS_POLL_EDGE) && slot < UOS_NUMBERED_FD_MAX) {
                struct poll_table *table = space->poll_table;
                slot = (unsigned)nospec_index(slot, UOS_NUMBERED_FD_MAX);
                poll_observe(table, slot, now);
                const struct poll_watch *watch = &table->watches[slot];
                if (!item->cursor) {
                    ready = watch->ready;
                } else {
                    for (unsigned bit = 0; bit < POLL_READY_BITS; ++bit) {
                        if (watch->rising[bit] > item->cursor) { ready |= 1u << bit; }
                    }
                }
            } else {
                ready = proc_numbered_ready(space, slot, now);
            }
            if ((item->events & UOS_EVENT_INVALID) &&
                (slot >= UOS_NUMBERED_FD_MAX || !space->numbered[nospec_index(slot, UOS_NUMBERED_FD_MAX)].kind ||
                 (waiting && proc_waited_fd_closed(p, slot)))) {
                ready = UOS_EVENT_INVALID;
            }
        }
        item->revents = (uint16_t)(ready & readiness_mask(item->events));
        hits += item->revents != 0;
    }
    return hits;
}

static void poll_publish(struct process *p, uint64_t address, struct uos_poll_fd *items, unsigned count)
{
    const struct poll_table *table = proc_address_space(p)->poll_table;
    for (unsigned i = 0; i < count; ++i) {
        struct uos_poll_fd *item = &items[i];
        if (table && (item->flags & UOS_POLL_EDGE) && item->fd >= 0 && item->fd < UOS_NUMBERED_FD_MAX) {
            item->cursor = table->sequence;
        }
    }
    if (count) { proc_user_copy(p, address, items, (size_t)count * sizeof(*items), true); }
}

static int64_t poll_call(struct process *p, const struct exception_frame *f)
{
    uint64_t address = ARCH_SYSCALL_ARG(f, 0), count = ARCH_SYSCALL_ARG(f, 1), ms = ARCH_SYSCALL_ARG(f, 2);
    if (count > UINT32_MAX || count > SIZE_MAX / sizeof(struct uos_poll_fd) || ms > UOS_WAIT_MAX_MS) {
        return UOS_ERROR;
    }
    size_t bytes = (size_t)count * sizeof(struct uos_poll_fd);
    if (bytes && !proc_user_range(p, address, bytes, true)) { return UOS_EFAULT; }
    struct uos_poll_fd *items = bytes ? kmalloc(bytes) : NULL;
    if (bytes && !items) { return UOS_ENOMEM; }
    if (bytes) { proc_user_copy(p, address, items, bytes, false); }
    struct process *space = proc_address_space(p);
    int64_t result = UOS_ERROR;
    bool edge = false;
    for (unsigned i = 0; i < count; ++i) {
        const struct uos_poll_fd *item = &items[i];
        if (item->reserved || (item->flags & ~UOS_POLL_EDGE) ||
            (item->events & ~(UOS_EVENT_READ | UOS_EVENT_WRITE | UOS_EVENT_FIN_ACK | UOS_EVENT_INVALID))) {
            goto done;
        }
        edge |= (item->flags & UOS_POLL_EDGE) && item->fd >= 0 && item->fd < UOS_NUMBERED_FD_MAX;
    }
    if (edge && !space->poll_table) {
        struct poll_table *table = kmalloc(sizeof(*table));
        if (!table) {
            result = UOS_ENOMEM;
            goto done;
        }
        *table = (struct poll_table){.next = proc_poll_tables, .owner = space, .sequence = 1};
        proc_poll_tables = space->poll_table = table;
    }
    if (edge) {
        for (unsigned i = 0; i < count; ++i) {
            const struct uos_poll_fd *item = &items[i];
            if ((item->flags & UOS_POLL_EDGE) && item->fd >= 0 && item->fd < UOS_NUMBERED_FD_MAX) {
                space->poll_table->watches[item->fd].proc_active = true;
            }
        }
    }
    result = poll_probe(p, items, (unsigned)count, timer_ticks(), false);
    if (!result && ms) {
        if (!proc_wait_arm(p, POLL_WAIT, proc_wait_until(ms))) {
            result = UOS_ERROR;
            goto done;
        }
        proc_remember_wait_fds(p);
        p->poll_items = items;
        p->wait_address = address;
        p->event_count = (unsigned)count;
        ++p->sleeps;
        return 0;
    }
    if (result >= 0) { poll_publish(p, address, items, (unsigned)count); }
done:
    if (items) { (void)kfree(items); }
    return result;
}

void proc_poll_refresh(struct process *p, uint64_t now, bool expired)
{
    if (p->ring_minimum) {
        const struct process *space = proc_address_space(p);
        int64_t cancel = (p->io_cancelled || proc_ready_signals(p)) ? UOS_EINTR : expired ? UOS_ETIMEDOUT : 0;
        unsigned uid, gid;
        fs_get_identity(&uid, &gid);
        vfs_identity(space->uid, space->gid);
        bool complete = false;
        int64_t result =
            proc_ring_submit(p, p->wait_address, p->ring_minimum, &complete, &p->ring_pending->ring, cancel);
        vfs_identity(uid, gid);
        if (result < 0) {
            proc_wait_complete(p, result);
            return;
        }
        p->ring_completed += (unsigned)result;
        if (cancel || complete) { proc_wait_complete(p, cancel ? cancel : p->ring_completed); }
        return;
    }
    if (p->local_stdio_bytes) {
        bool reading = p->local_stdio_read;
        unsigned slot = reading ? 0 : 1;
        if (proc_waited_fd_closed(p, slot)) {
            proc_wait_complete(p, UOS_EBADF);
            return;
        }
        if (p->worker_stream_wait) {
            unsigned ready = local_socket_ready(p->numbered[slot].token);
            unsigned wanted = (reading ? UOS_EVENT_READ : UOS_EVENT_WRITE | UOS_EVENT_WRITE_CLOSED) | UOS_EVENT_HANGUP;
            if (ready & wanted) {
                arch_frame_restart_syscall(&p->context);
                /* Preserve syscall arguments for the resumed SVC. */
                proc_wait_complete(p, (int64_t)ARCH_SYSCALL_ARG(&p->context, 0));
            } else if (expired) {
                proc_wait_complete(p, UOS_ETIMEDOUT);
            }
            return;
        }
        int64_t result = proc_descriptor_transfer(p, slot, p->wait_address, p->local_stdio_bytes, reading, true);
        if (result != UOS_EAGAIN || expired) { proc_wait_complete(p, result == UOS_EAGAIN ? UOS_ETIMEDOUT : result); }
        return;
    }
    int64_t result = poll_probe(p, p->poll_items, p->event_count, now, true);
    if (!result && !expired) { return; }
    size_t bytes = (size_t)p->event_count * sizeof(*p->poll_items);
    if (result >= 0 && bytes) {
        if (proc_user_range(p, p->wait_address, bytes, true)) {
            poll_publish(p, p->wait_address, p->poll_items, p->event_count);
        } else {
            result = UOS_EFAULT;
        }
    }
    proc_wait_complete(p, result);
}

static int64_t event_valid(struct process *p, const struct uos_event *event)
{
    const struct process *space = proc_address_space(p);
    if (p->thread_stack && event->source != UOS_EVENT_FD) { return UOS_EACCES; }
    bool network = event->source == UOS_EVENT_UDP || event->source == UOS_EVENT_TCP;
    unsigned allowed = UOS_EVENT_READ |
        ((network || event->source == UOS_EVENT_CHANNEL || event->source == UOS_EVENT_FD) ? UOS_EVENT_WRITE : 0);
    if (event->source == UOS_EVENT_TCP ||
        (event->source == UOS_EVENT_FD && event->object < UOS_NUMBERED_FD_MAX &&
         space->numbered[event->object].kind == FD_TCP)) {
        allowed |= UOS_EVENT_FIN_ACK;
    }
    if (event->source < UOS_EVENT_LISTENER || event->source > UOS_EVENT_FD || !event->events ||
        (event->events & ~allowed) || (event->source == UOS_EVENT_SIGNAL && (event->object >> 32))) {
        return UOS_ERROR;
    }
    return network && !(p->permissions & UOS_ALLOW_NETWORK) ? UOS_EACCES : 0;
}

/* Probe every armed entry of a set and write up to capacity reports. Edge
 * entries keep the level they last saw, so each rise reports once. */
static int64_t set_probe(struct process *p, struct event_set *set, uint64_t out, unsigned capacity, uint64_t now)
{
    unsigned ready = 0;
    for (unsigned i = 0; i < UOS_EVENT_SET_ENTRIES && ready < capacity; ++i) {
        struct event_set_entry *e = &set->entries[i];
        if (!e->used || e->disarmed) { continue; }
        unsigned bits = event_ready(p, &e->event, now) & readiness_mask(e->event.events);
        unsigned report = e->flags & UOS_ESET_EDGE ? bits & ~(unsigned)e->level : bits;
        e->level = (uint16_t)bits;
        if (!report) { continue; }
        struct uos_event_ready row = {e->cookie, e->event.source, e->event.events, (uint16_t)report};
        proc_user_copy(p, out + (uint64_t)ready * sizeof(row), &row, sizeof(row), true);
        if (e->flags & UOS_ESET_ONESHOT) { e->disarmed = true; }
        ++ready;
    }
    return ready;
}

static struct event_set *set_at(struct process *p, uint64_t id)
{
    struct process *space = proc_address_space(p);
    return id && id <= UOS_EVENT_SETS ? space->event_sets[id - 1] : NULL;
}

static int64_t set_ctl(struct process *p, struct event_set *set, uint64_t address)
{
    struct uos_event_set_ctl ctl;
    if (!proc_user_range(p, address, sizeof(ctl), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &ctl, sizeof(ctl), false);
    if (ctl.flags & ~(uint32_t)(UOS_ESET_EDGE | UOS_ESET_ONESHOT)) { return UOS_ERROR; }
    struct event_set_entry *match = NULL, *free_entry = NULL;
    for (unsigned i = 0; i < UOS_EVENT_SET_ENTRIES; ++i) {
        struct event_set_entry *e = &set->entries[i];
        if (e->used && e->event.source == ctl.event.source && e->event.object == ctl.event.object) { match = e; }
        if (!e->used && !free_entry) { free_entry = e; }
    }
    if (ctl.op == UOS_ESET_DEL) {
        if (!match) { return UOS_ENOENT; }
        *match = (struct event_set_entry){0};
        --set->count;
        return 0;
    }
    if (ctl.op != UOS_ESET_ADD && ctl.op != UOS_ESET_MOD) { return UOS_ERROR; }
    int64_t valid = event_valid(p, &ctl.event);
    if (valid) { return valid; }
    if (ctl.op == UOS_ESET_ADD && match) { return UOS_EEXIST; }
    if (ctl.op == UOS_ESET_MOD && !match) { return UOS_ENOENT; }
    struct event_set_entry *e = match ? match : free_entry;
    if (!e) { return UOS_ENOSPC; }
    if (!match) { ++set->count; }
    *e = (struct event_set_entry){.event = ctl.event, .cookie = ctl.cookie, .flags = ctl.flags, .used = true};
    e->event.revents = 0;
    return 0;
}

static int64_t event_set_call(struct process *p, const struct exception_frame *f)
{
    uint64_t op = ARCH_SYSCALL_ARG(f, 0), id = ARCH_SYSCALL_ARG(f, 1), address = ARCH_SYSCALL_ARG(f, 2);
    struct process *space = proc_address_space(p);
    if (op == UOS_ESET_CREATE) {
        for (unsigned i = 0; i < UOS_EVENT_SETS; ++i) {
            if (space->event_sets[i]) { continue; }
            space->event_sets[i] = kcalloc(1, sizeof(struct event_set));
            return space->event_sets[i] ? (int64_t)i + 1 : UOS_ENOMEM;
        }
        return UOS_ENOSPC;
    }
    struct event_set *set = set_at(p, id);
    if (!set) { return UOS_EBADF; }
    if (op == UOS_ESET_CLOSE) {
        space->event_sets[id - 1] = NULL;
        return kfree(set) ? 0 : UOS_ERROR;
    }
    if (op == UOS_ESET_CTL) { return set_ctl(p, set, address); }
    if (op != UOS_ESET_WAIT) { return UOS_ERROR; }
    uint64_t capacity = ARCH_SYSCALL_ARG(f, 4), ms = ARCH_SYSCALL_ARG(f, 5);
    if (!capacity || capacity > UOS_EVENT_SET_ENTRIES || ms > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    if (!proc_user_range(p, address, capacity * sizeof(struct uos_event_ready), true)) { return UOS_EFAULT; }
    int64_t ready = set_probe(p, set, address, (unsigned)capacity, timer_ticks());
    if (ready || !ms) { return ready; }
    if (!proc_wait_arm(p, EVENT_WAIT, proc_wait_until(ms))) { return UOS_ERROR; }
    proc_remember_wait_fds(p);
    p->wait_address = address;
    p->event_count = (unsigned)capacity;
    p->event_set_wait = (unsigned)id;
    ++p->sleeps;
    return 0;
}

int64_t proc_event_call(struct process *p, const struct exception_frame *f)
{
    if (ARCH_SYSCALL_ARG(f, 3) == UOS_EVENT_POLL) { return poll_call(p, f); }
    if (ARCH_SYSCALL_ARG(f, 3) == UOS_EVENT_SET) { return event_set_call(p, f); }
    uint64_t address = ARCH_SYSCALL_ARG(f, 0), count = ARCH_SYSCALL_ARG(f, 1), ms = ARCH_SYSCALL_ARG(f, 2);
    if (!count || count > UOS_EVENT_MAX || ms > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    struct uos_event events[UOS_EVENT_MAX];
    size_t bytes = (size_t)count * sizeof(events[0]);
    if (!proc_user_range(p, address, bytes, true)) { return UOS_EFAULT; }
    proc_user_copy(p, address, events, bytes, false);
    for (unsigned i = 0; i < count; ++i) {
        int64_t valid = event_valid(p, &events[i]);
        if (valid) { return valid; }
    }
    int64_t ready = event_probe(p, events, (unsigned)count, timer_ticks(), false);
    if (ready || !ms) {
        if (ready >= 0) { proc_user_copy(p, address, events, bytes, true); }
        return ready;
    }
    if (!proc_wait_arm(p, EVENT_WAIT, proc_wait_until(ms))) { return UOS_ERROR; }
    proc_remember_wait_fds(p);
    proc_copy(p->wait_data.events, events, bytes);
    p->wait_address = address;
    p->event_count = (unsigned)count;
    ++p->sleeps;
    return 0;
}

void proc_event_refresh(struct process *p, uint64_t now, bool expired)
{
    if (p->event_set_wait) {
        struct event_set *set = set_at(p, p->event_set_wait);
        size_t span = p->event_count * sizeof(struct uos_event_ready);
        if (!set || !proc_user_range(p, p->wait_address, span, true)) {
            p->event_set_wait = 0;
            proc_wait_complete(p, set ? UOS_EFAULT : UOS_EBADF);
            return;
        }
        int64_t ready = set_probe(p, set, p->wait_address, p->event_count, now);
        if (!ready && !expired) { return; }
        p->event_set_wait = 0;
        proc_wait_complete(p, ready);
        return;
    }
    size_t bytes = p->event_count * sizeof(struct uos_event);
    if (!proc_user_range(p, p->wait_address, bytes, true)) {
        proc_wait_complete(p, UOS_EFAULT);
        return;
    }
    int64_t ready = event_probe(p, p->wait_data.events, p->event_count, now, true);
    if (!ready && !expired) { return; }
    if (ready >= 0) { proc_user_copy(p, p->wait_address, p->wait_data.events, bytes, true); }
    proc_wait_complete(p, ready);
}
