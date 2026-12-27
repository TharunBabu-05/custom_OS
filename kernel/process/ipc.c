#include "process_internal.h"

static struct ipc_listener listeners[UOS_PORT_MAX];

struct ipc_link proc_links[UOS_CHANNEL_MAX];

static uint64_t ipc_sequence;

struct process *proc_ipc_peer(const struct process *p, uint64_t pid)
{
    unsigned slot = proc_foreground_slot(p);
    if (slot == SERVICE_SLOT_BASE) { return NULL; }
    for (unsigned i = 0; i < proc_total; ++i) {
        struct process *peer = proc_task_at(i);
        if (proc_live(peer) && !peer->thread_stack && peer->namespaces.ipc == p->namespaces.ipc &&
            proc_visible_pid(p, peer) == pid && (p->parent == i || peer->parent == slot)) {
            return peer;
        }
    }
    return NULL;
}

struct process *proc_ipc_owner(uint64_t owner)
{
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (proc_live(p) && p->owner == owner) { return p; }
    }
    return NULL;
}

static struct ipc_listener *ipc_listener(uint64_t token)
{
    for (unsigned i = 0; i < UOS_PORT_MAX; ++i) {
        if (token && listeners[i].token == token) { return &listeners[i]; }
    }
    return NULL;
}

static struct ipc_link *ipc_link(uint64_t token)
{
    for (unsigned i = 0; i < UOS_CHANNEL_MAX; ++i) {
        if (token && proc_links[i].token == token) { return &proc_links[i]; }
    }
    return NULL;
}

uint64_t proc_ipc_escrow(const struct process *p) { return p->owner | (1ULL << 61); }

void proc_ipc_remove_entry(struct process *p, unsigned index)
{
    --p->inbox_count;
    for (unsigned i = index; i < p->inbox_count; ++i) { p->inbox[i] = p->inbox[i + 1]; }
    p->inbox[p->inbox_count] = (struct ipc_entry){0};
}

void proc_ipc_drop_entry(struct process *p, unsigned index)
{
    uint64_t handle = p->inbox[index].message.handle;
    if (handle) { (void)kfile_close(proc_ipc_escrow(p), handle); }
    proc_ipc_remove_entry(p, index);
}

static void ipc_close_link(struct ipc_link *link)
{
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (!p) { continue; }
        unsigned j = 0;
        while (j < p->inbox_count) {
            struct ipc_entry *entry = &p->inbox[j];
            if (entry->link != link->token) {
                ++j;
                continue;
            }
            proc_ipc_drop_entry(p, j);
        }
    }
    *link = (struct ipc_link){0};
}

static void ipc_close_listener(struct ipc_listener *port)
{
    for (unsigned i = 0; i < UOS_CHANNEL_MAX; ++i) {
        if (proc_links[i].listener == port->token) { ipc_close_link(&proc_links[i]); }
    }
    *port = (struct ipc_listener){0};
}

void proc_ipc_discard(struct process *p)
{
    if (!p->owner) { return; }
    for (unsigned i = 0; i < UOS_PORT_MAX; ++i) {
        if (listeners[i].owner == p->owner) { ipc_close_listener(&listeners[i]); }
    }
    for (unsigned i = 0; i < UOS_CHANNEL_MAX; ++i) {
        if (proc_links[i].client == p->owner) { ipc_close_link(&proc_links[i]); }
    }
    if (p->inbox_count) {
        (void)kfile_close_owner(proc_ipc_escrow(p));
        proc_zero(p->inbox, sizeof(p->inbox));
        p->inbox_count = 0;
    }
    proc_zero(&p->wait_data, sizeof(p->wait_data));
    p->proc_ipc_peer = p->wait_address = p->ipc_image = p->ipc_wait_link = 0;
    p->event_count = 0;
}

/* Only an admitted channel grants access to its counterpart. Direct PID
 * mail remains limited to the existing parent-child relationship. */
int64_t proc_ipc_target(struct process *p, uint64_t pid, uint64_t token, struct process **peer)
{
    if (!token) {
        *peer = proc_ipc_peer(p, pid);
        return *peer ? 0 : UOS_EPIPE;
    }
    const struct ipc_link *link = ipc_link(token);
    const struct ipc_listener *port = link ? ipc_listener(link->listener) : NULL;
    if (!port) { return UOS_EPIPE; }
    uint64_t owner;
    if (p->owner == link->client) {
        owner = port->owner;
    } else if (p->owner == port->owner && link->accepted) {
        owner = link->client;
    } else {
        return UOS_EPIPE;
    }
    *peer = proc_ipc_owner(owner);
    if (!*peer) { return UOS_EPIPE; }
    return link->accepted ? 0 : UOS_EAGAIN;
}

int64_t proc_ipc_open(struct process *p, uint64_t address, uint64_t bytes, uint64_t pid, bool listen)
{
    char name[UOS_PORT_NAME_MAX + 1] = {0};
    if (!bytes || bytes > UOS_PORT_NAME_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)bytes, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, name, (size_t)bytes, false);
    for (unsigned i = 0; i < bytes; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) {
            return UOS_ERROR;
        }
    }
    struct ipc_listener *port = NULL, *free_port = NULL;
    for (unsigned i = 0; i < UOS_PORT_MAX; ++i) {
        struct ipc_listener *row = &listeners[i];
        if (!row->token) {
            if (!free_port) { free_port = row; }
            continue;
        }
        const struct process *owner = proc_ipc_owner(row->owner);
        if (!owner || owner->namespaces.ipc != p->namespaces.ipc) { continue; }
        unsigned n = 0;
        while (n < bytes && row->name[n] == name[n]) { ++n; }
        if (n == bytes && !row->name[n]) {
            port = row;
            break;
        }
    }
    if (ipc_sequence == INT64_MAX) { return UOS_ENOSPC; }
    if (listen) {
        if (port) { return UOS_EEXIST; }
        if (!free_port) { return UOS_ENOSPC; }
        free_port->token = ++ipc_sequence;
        free_port->owner = p->owner;
        proc_copy(free_port->name, name, sizeof(name));
        return (int64_t)free_port->token;
    }
    const struct process *server = port ? proc_ipc_owner(port->owner) : NULL;
    if (!server || (pid && pid != proc_visible_pid(p, server))) { return UOS_ENOENT; }
    if (server == p) { return UOS_EACCES; }
    for (unsigned i = 0; i < UOS_CHANNEL_MAX; ++i) {
        if (proc_links[i].token) { continue; }
        proc_links[i] = (struct ipc_link){.token = ++ipc_sequence, .listener = port->token, .client = p->owner};
        return (int64_t)proc_links[i].token;
    }
    return UOS_ENOSPC;
}

static struct ipc_link *ipc_pending(uint64_t listener)
{
    struct ipc_link *first = NULL;
    for (unsigned i = 0; i < UOS_CHANNEL_MAX; ++i) {
        struct ipc_link *link = &proc_links[i];
        if (link->listener == listener && !link->accepted && (!first || link->token < first->token) &&
            proc_ipc_owner(link->client)) {
            first = link;
        }
    }
    return first;
}

int64_t proc_ipc_accept(struct process *p, uint64_t token)
{
    const struct ipc_listener *port = ipc_listener(token);
    if (!port || port->owner != p->owner) { return UOS_EPIPE; }
    struct ipc_link *first = ipc_pending(token);
    if (!first) { return UOS_EAGAIN; }
    first->accepted = true;
    return (int64_t)first->token;
}

int64_t proc_ipc_close(struct process *p, uint64_t token)
{
    struct ipc_listener *port = ipc_listener(token);
    if (port && port->owner == p->owner) {
        ipc_close_listener(port);
        return 0;
    }
    struct ipc_link *link = ipc_link(token);
    port = link ? ipc_listener(link->listener) : NULL;
    if (!port || (link->client != p->owner && (port->owner != p->owner || !link->accepted))) { return UOS_EPIPE; }
    ipc_close_link(link);
    return 0;
}

static int64_t ipc_list(struct process *p, uint64_t address)
{
    struct uos_port_table table = {0};
    if (!proc_user_range(p, address, sizeof(table), true)) { return UOS_EFAULT; }
    for (unsigned i = 0; i < UOS_PORT_MAX; ++i) {
        const struct ipc_listener *port = &listeners[i];
        const struct process *owner = port->token ? proc_ipc_owner(port->owner) : NULL;
        if (!owner || owner->namespaces.ipc != p->namespaces.ipc) { continue; }
        struct uos_port_entry *entry = &table.entries[table.count++];
        entry->pid = proc_visible_pid(p, owner);
        proc_copy(entry->name, port->name, sizeof(entry->name));
        for (unsigned j = 0; j < UOS_CHANNEL_MAX; ++j) {
            if (proc_links[j].listener != port->token || !proc_ipc_owner(proc_links[j].client)) { continue; }
            if (proc_links[j].accepted) {
                ++entry->active;
            } else {
                ++entry->pending;
            }
        }
    }
    proc_user_copy(p, address, &table, sizeof(table), true);
    return 0;
}

bool proc_can_pass_file(const struct process *p, unsigned rights)
{
    unsigned needed = UOS_ALLOW_FD_PASS | (rights & UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0);
    return (p->permissions & needed) == needed;
}

int64_t proc_ipc_enqueue(struct process *p, struct process *peer, const struct uos_message *message, uint64_t link)
{
    if (message->handle && (!proc_can_pass_file(p, message->rights) || !proc_can_pass_file(peer, message->rights))) {
        return UOS_EACCES;
    }
    if (peer->inbox_count == UOS_IPC_DEPTH) { return UOS_EAGAIN; }
    struct uos_message entry = {.peer = proc_visible_pid(peer, p), .bytes = message->bytes, .rights = message->rights};
    if (message->handle) {
        enum fs_result r = kfile_dup_to(
            p->owner, message->handle, proc_ipc_escrow(peer), message->rights, KFILE_CLOEXEC, &entry.handle);
        if (r != FS_OK) { return r == FS_NO_HANDLES ? UOS_ENOSPC : UOS_EBADF; }
    }
    proc_copy(entry.data, message->data, entry.bytes);
    peer->inbox[peer->inbox_count++] = (struct ipc_entry){entry, link};
    return 0;
}

unsigned proc_ipc_entry_index(const struct process *p, uint64_t peer, uint64_t link)
{
    unsigned i = 0;
    for (; i < p->inbox_count; ++i) {
        const struct ipc_entry *entry = &p->inbox[i];
        if (entry->link == link && (!peer || entry->message.peer == peer)) { break; }
    }
    return i;
}

static int64_t ipc_dequeue(struct process *p, uint64_t peer, uint64_t address, uint64_t link)
{
    if (!proc_user_range(p, address, sizeof(struct uos_message), true)) { return UOS_EFAULT; }
    if (link) {
        struct process *other;
        int64_t result = proc_ipc_target(p, 0, link, &other);
        if (result) { return result; }
    }
    unsigned i = proc_ipc_entry_index(p, peer, link);
    if (i < p->inbox_count) {
        struct uos_message *entry = &p->inbox[i].message;
        if (entry->handle && kfile_receive(proc_ipc_escrow(p), entry->handle, p->owner) != FS_OK) { return UOS_EBADF; }
        proc_user_copy(p, address, entry, sizeof(*entry), true);
        proc_ipc_remove_entry(p, i);
        return 0;
    }
    return peer && !proc_ipc_peer(p, peer) ? UOS_EPIPE : UOS_EAGAIN;
}

int64_t
proc_ipc_message_call(struct process *p, bool sending, uint64_t link, uint64_t peer_pid, uint64_t address, uint64_t ms)
{
    if (ms > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    int64_t result;
    if (sending) {
        if (!proc_user_range(p, address, sizeof(struct uos_message), false)) { return UOS_EFAULT; }
        struct uos_message message;
        proc_user_copy(p, address, &message, sizeof(message), false);
        if ((link && message.peer) || message.bytes > UOS_IPC_BYTES ||
            (message.handle && (!message.rights || (message.rights & ~(UOS_READ | UOS_WRITE)))) ||
            (!message.handle && message.rights)) {
            return UOS_ERROR;
        }
        if (message.handle) {
            if (!proc_can_pass_file(p, message.rights)) { return UOS_EACCES; }
            if (message.handle == p->stdin_handle || message.handle == p->stdout_handle) { return UOS_EBADF; }
        }
        struct process *peer;
        result = proc_ipc_target(p, message.peer, link, &peer);
        if (!result) { result = proc_ipc_enqueue(p, peer, &message, link); }
        if (result != UOS_EAGAIN || !ms) { return result; }
        p->wait_data.outgoing = message;
        p->ipc_image = link ? 0 : peer->execs;
    } else {
        result = ipc_dequeue(p, peer_pid, address, link);
        if (result != UOS_EAGAIN || !ms) { return result; }
        p->proc_ipc_peer = peer_pid;
        p->wait_address = address;
    }
    p->ipc_wait_link = link;
    if (!proc_wait_arm(p, sending ? IPC_SEND_WAIT : IPC_RECV_WAIT, proc_wait_until(ms))) { return UOS_ERROR; }
    ++p->sleeps;
    return 0;
}

int64_t proc_ipc_call(struct process *p, const struct exception_frame *f)
{
    uint64_t call = ARCH_SYSCALL_NUMBER(f), a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1),
             c = ARCH_SYSCALL_ARG(f, 2);
    if (call == UOS_SYS_IPC_SEND) { return proc_ipc_message_call(p, true, 0, 0, a, b); }
    if (call == UOS_SYS_IPC_RECV) { return proc_ipc_message_call(p, false, 0, a, b, c); }
    if (c > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    if (!a) { return UOS_EPIPE; }
    if (proc_numbered_ipc_token(p, a)) { return UOS_EBADF; }
    return proc_ipc_message_call(p, call == UOS_SYS_CHANNEL_SEND, a, 0, b, c);
}

int64_t proc_port_call(struct process *p, const struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_PORT_LISTEN: return proc_ipc_open(p, a, b, 0, true);
        case UOS_SYS_PORT_CONNECT: return proc_ipc_open(p, a, b, ARCH_SYSCALL_ARG(f, 2), false);
        case UOS_SYS_PORT_CLOSE: return proc_numbered_ipc_token(p, a) ? UOS_EBADF : proc_ipc_close(p, a);
        case UOS_SYS_PORT_LIST: return ipc_list(p, a);
        case UOS_SYS_PORT_ACCEPT: {
            if (b > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
            if (proc_numbered_ipc_token(p, a)) { return UOS_EBADF; }
            int64_t result = proc_ipc_accept(p, a);
            if (result != UOS_EAGAIN || !b) { return result; }
            if (!proc_wait_arm(p, IPC_ACCEPT_WAIT, proc_wait_until(b))) { return UOS_ERROR; }
            p->ipc_wait_link = a;
            ++p->sleeps;
            return 0;
        }
        default: return UOS_ERROR;
    }
}

unsigned proc_ipc_ready(struct process *p, uint64_t token, bool listener)
{
    if (listener) {
        const struct ipc_listener *port = ipc_listener(token);
        if (!port || port->owner != p->owner) { return UOS_EVENT_HANGUP; }
        return ipc_pending(token) ? UOS_EVENT_READ : 0;
    }
    if (!token) { return UOS_EVENT_HANGUP; }
    struct process *peer;
    int64_t status = proc_ipc_target(p, 0, token, &peer);
    if (status == UOS_EPIPE) { return UOS_EVENT_HANGUP; }
    if (status) { return 0; }
    unsigned ready = proc_ipc_entry_index(p, 0, token) < p->inbox_count ? UOS_EVENT_READ : 0;
    if (peer->inbox_count < UOS_IPC_DEPTH) { ready |= UOS_EVENT_WRITE; }
    return ready;
}

unsigned proc_ipc_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now)
{
    (void)now;
    return proc_ipc_ready(p, fd.token, fd.kind == FD_IPC_LISTENER);
}

void proc_ipc_refresh(struct process *p, uint64_t now)
{
    int64_t result = UOS_EAGAIN;
    if (p->status == IPC_RECV_WAIT) {
        result = ipc_dequeue(p, p->proc_ipc_peer, p->wait_address, p->ipc_wait_link);
    } else if (p->status == IPC_SEND_WAIT) {
        const struct uos_message *message = &p->wait_data.outgoing;
        struct process *peer;
        result = proc_ipc_target(p, message->peer, p->ipc_wait_link, &peer);
        if (!result) {
            result = p->ipc_wait_link || peer->execs == p->ipc_image
                ? proc_ipc_enqueue(p, peer, message, p->ipc_wait_link)
                : UOS_EPIPE;
        }
    } else if (p->status == IPC_ACCEPT_WAIT) {
        result = proc_ipc_accept(p, p->ipc_wait_link);
    } else if (p->status == EVENT_WAIT) {
        proc_event_refresh(p, now, false);
        return;
    } else if (p->status == POLL_WAIT) {
        proc_poll_refresh(p, now, false);
        return;
    } else if (p->status == FILE_LOCK_WAIT) {
        result = kfile_lock_retry(proc_numbered_owner(p->owner));
    } else {
        return;
    }
    if (result != UOS_EAGAIN) { proc_wait_complete(p, result); }
}

uint64_t proc_region_address(const struct vm_region *region)
{ return USER_VM_BASE + (uint64_t)(region - proc_regions) * USER_VM_REGION_PAGES * 4096; }

unsigned proc_thread_count(const struct process *owner)
{
    unsigned count = 0;
    for (unsigned i = 0; i < proc_total; ++i) {
        const struct process *thread = proc_task_at(i);
        count += thread && thread->thread_stack && thread->parent == owner->slot;
    }
    return count;
}

static bool shared_word_at(struct process *p, uint64_t address, bool write, struct shared_word *word)
{
    if (address % sizeof(uint32_t)) { return false; }
    struct process *space = proc_address_space(p);
    if (user_mmap_address(address)) {
        if (user_vm_shared_word(&space->vm, address, write, word)) { return true; }
        if (!(p->thread_stack || proc_thread_count(space)) || !user_vm_private_word(&space->vm, address, write)) {
            return false;
        }
        *word = (struct shared_word){space, address};
        return true;
    }
    if (!user_vm_address(address)) {
        struct user_translation mapping;
        if (!(p->thread_stack || proc_thread_count(space)) || !process_translation(p, address, &mapping) ||
            mapping.kind == USER_PAGE_RX) {
            return false;
        }
        mapping.physical &= ~(PAGE_SIZE - 1);
        if (write && mapping.kind != USER_PAGE_RW && !proc_cow_present(space, address & ~(PAGE_SIZE - 1), &mapping)) {
            return false;
        }
        *word = (struct shared_word){space, address};
        return true;
    }
    const struct vm_region *region = &proc_regions[(address - USER_VM_BASE) / (USER_VM_REGION_PAGES * PAGE_SIZE)];
    uint64_t offset = address - proc_region_address(region);
    if (!region->token || region->file_backed || region->demand || offset >= region->bytes ||
        sizeof(uint32_t) > region->bytes - offset ||
        (region->creator != space->owner && !(region->peer == space->owner && region->peer_mapped))) {
        return false;
    }
    struct user_translation mapping;
    if (!user_mmu_lookup(&space->tables, address, &mapping) || (write && mapping.kind != USER_PAGE_RW)) {
        return false;
    }
    *word = (struct shared_word){region, offset};
    return true;
}

static int64_t word_wake(const struct shared_word *word, unsigned count)
{
    unsigned woken = 0;
    uint64_t now = timer_ticks();
    /* Publish stores preceding this syscall before making the waiters ready. */
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    struct futex_link *link = futex_first(&proc_futex_waits, *word);
    while (link && woken < count) {
        struct process *peer = (struct process *)((char *)link - offsetof(struct process, futex_link));
        link = futex_next(link, *word);
        if (!proc_live(peer)) { continue; }
        if (peer->wake.at <= now) {
            proc_wait_complete(peer, UOS_ETIMEDOUT);
            continue;
        }
        proc_wait_complete(peer, 0);
        ++woken;
    }
    return woken;
}

static struct process *futex_waiter(struct futex_link *link)
{ return (struct process *)((char *)link - offsetof(struct process, futex_link)); }

void proc_pi_priorities(void)
{
    for (struct process *p = proc_tasks; p; p = p->next) { p->inherited = p->rt_inherited = 0; }
    /* Cycle checks at lock acquisition bound the dependency graph. */
    for (unsigned pass = 0; pass < PI_MUTEX_LIMIT; ++pass) {
        bool changed = false;
        for (struct process *p = proc_tasks; p; p = p->next) {
            if (!p->pi_wait) { continue; }
            struct process *owner = p->pi_wait->owner;
            unsigned priority = p->inherited > p->quantum_ticks ? p->inherited : p->quantum_ticks;
            if (owner && owner->inherited < priority) {
                owner->inherited = priority;
                changed = true;
            }
            /* A real-time waiter lends its real-time priority (task 546). */
            unsigned rt = p->rt_inherited > p->rt_priority ? p->rt_inherited : p->rt_priority;
            if (owner && owner->rt_inherited < rt) {
                owner->rt_inherited = rt;
                changed = true;
            }
        }
        if (!changed) { break; }
    }
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (p->boost == p->inherited && p->rt_boost == p->rt_inherited) { continue; }
        p->boost = p->inherited;
        p->rt_boost = p->rt_inherited;
        p->slice_left = 0;
        proc_refresh_ready(p);
    }
}

static void pi_handoff(struct process_pi_mutex *lock, bool died)
{
    uint64_t now = timer_ticks();
    struct process *best = NULL;
    for (struct futex_link *link = futex_first(&proc_pi_waits, lock->word); link;) {
        struct process *p = futex_waiter(link);
        link = futex_next(link, lock->word);
        if (p->wake.at <= now) {
            proc_wait_complete(p, UOS_ETIMEDOUT);
        } else if (!best || proc_effective_rt(p) > proc_effective_rt(best) ||
                   (proc_effective_rt(p) == proc_effective_rt(best) &&
                    proc_effective_quantum(p) > proc_effective_quantum(best))) {
            best = p;
        }
    }
    lock->owner = best;
    if (best) {
        proc_wait_complete(best, died ? UOS_EOWNERDEAD : 0);
    } else if (died && lock->shared) {
        lock->died = true;
        proc_pi_priorities();
    } else {
        lock->word = (struct shared_word){0};
        proc_pi_priorities();
    }
}

void proc_pi_forget(const void *identity)
{
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        struct process_pi_mutex *lock = &proc_pi_mutexes[i];
        if (lock->word.object != identity) { continue; }
        struct futex_link *link;
        while ((link = futex_first(&proc_pi_waits, lock->word))) { proc_wait_complete(futex_waiter(link), UOS_EFAULT); }
        *lock = (struct process_pi_mutex){0};
    }
    proc_pi_priorities();
}

void proc_pi_revoke(const struct process *space, uint64_t start, uint64_t bytes)
{
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        struct process_pi_mutex *lock = &proc_pi_mutexes[i];
        if (lock->word.object != space || lock->word.offset < start || lock->word.offset - start >= bytes) { continue; }
        lock->owner = NULL;
        struct futex_link *link;
        while ((link = futex_first(&proc_pi_waits, lock->word))) { proc_wait_complete(futex_waiter(link), UOS_EFAULT); }
        lock->word = (struct shared_word){0};
    }
}

void proc_pi_cleanup(struct process *p)
{
    if (p->pi_wait) {
        futex_remove(&proc_pi_waits, &p->futex_link);
        p->pi_wait = NULL;
        proc_pi_priorities();
    }
    /* A departing process drops its private mutexes; those in shared memory
     * pass to a waiter, or stay died for the next locker (task 578). */
    if (!p->thread_stack) { proc_pi_revoke(p, 0, UINT64_MAX); }
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        if (proc_pi_mutexes[i].owner == p) { pi_handoff(&proc_pi_mutexes[i], true); }
    }
}

static int64_t pi_call(struct process *p, uint64_t address, uint64_t timeout, bool unlock)
{
    if (address % sizeof(uint32_t) || !proc_user_range(p, address, sizeof(uint32_t), true)) { return UOS_EFAULT; }
    const struct process *space = proc_address_space(p);
    struct shared_word word = {space, address};
    bool shared = false;
    if (user_mmap_address(address)) {
        shared = user_vm_shm_word(&space->vm, address, true, &word);
        if (!shared && !user_vm_private_word(&space->vm, address, true)) { return UOS_EFAULT; }
    }
    struct process_pi_mutex *lock = NULL, *free = NULL;
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        struct process_pi_mutex *entry = &proc_pi_mutexes[i];
        if ((entry->owner || entry->died) && entry->word.object == word.object && entry->word.offset == word.offset) {
            lock = entry;
            break;
        }
        if (!entry->owner && !entry->died && !free) { free = entry; }
    }
    if (unlock) {
        if (!lock || lock->owner != p) { return UOS_EACCES; }
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        pi_handoff(lock, false);
        return 0;
    }
    if (timeout > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    if (!lock) {
        if (!free) { return UOS_ENOSPC; }
        *free = (struct process_pi_mutex){word, p, shared, false};
        return 0;
    }
    if (!lock->owner) { /* died with nobody waiting */
        lock->owner = p;
        lock->died = false;
        return UOS_EOWNERDEAD;
    }
    if (p->slot >= SERVICE_SLOT_BASE) { return UOS_EBUSY; }
    for (const struct process *owner = lock->owner; owner; owner = owner->pi_wait ? owner->pi_wait->owner : NULL) {
        if (owner == p) { return UOS_EDEADLK; }
    }
    if (proc_ready_signals(p)) { return UOS_EINTR; }
    if (!timeout) { return UOS_ETIMEDOUT; }
    if (!proc_wait_arm(p, WORD_WAIT, proc_wait_until(timeout))) { return UOS_ERROR; }
    p->pi_wait = lock;
    p->wait_address = address;
    futex_enqueue(&proc_pi_waits, &p->futex_link, word);
    ++p->sleeps;
    proc_pi_priorities();
    return 0;
}

int64_t proc_word_call(struct process *p, const struct exception_frame *f)
{
    uint64_t address = ARCH_SYSCALL_ARG(f, 0), value = ARCH_SYSCALL_ARG(f, 1), timeout = ARCH_SYSCALL_ARG(f, 2);
    bool wake = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WORD_WAKE;
    if (value == UOS_FUTEX_PI) { return pi_call(p, address, timeout, wake); }
    if (value > UINT32_MAX || (!wake && timeout > UOS_WAIT_MAX_MS)) { return UOS_ERROR; }
    struct shared_word word;
    if (!shared_word_at(p, address, wake, &word)) { return UOS_EFAULT; }
    if (wake) { return word_wake(&word, (unsigned)value); }

    struct user_translation mapping;
    if (!proc_user_range(p, address, sizeof(uint32_t), false) || !process_translation(p, address, &mapping)) {
        return UOS_EFAULT;
    }
    /* The boot CPU serializes compare/enqueue with every wake and revoke,
     * including the syscalls brokered by secondary CPUs. */
    const uint32_t *backing = (const uint32_t *)(uintptr_t)mapping.physical;
    uint32_t observed = arch_load_acquire32(backing);
    if (observed != (uint32_t)value) { return UOS_EAGAIN; }
    if (proc_ready_signals(p)) { return UOS_EINTR; }
    if (!timeout) { return UOS_ETIMEDOUT; }
    if (!proc_wait_arm(p, WORD_WAIT, proc_wait_until(timeout))) { return UOS_ERROR; }
    futex_enqueue(&proc_futex_waits, &p->futex_link, word);
    p->wait_address = address;
    ++p->sleeps;
    return 0;
}

void proc_word_unmapped(const struct process *space, uint64_t start, uint64_t bytes)
{
    proc_pi_revoke(space, start, bytes);
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (proc_live(p) && p->status == WORD_WAIT && proc_address_space(p) == space && p->wait_address >= start &&
            p->wait_address - start < bytes) {
            proc_wait_complete(p, UOS_EFAULT);
        }
    }
}

void proc_word_heap_trimmed(struct process *space)
{
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        struct process_pi_mutex *lock = &proc_pi_mutexes[i];
        struct user_translation translation;
        if (lock->word.object == space && !process_translation(space, lock->word.offset, &translation)) {
            proc_pi_revoke(space, lock->word.offset, sizeof(uint32_t));
        }
    }
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (p->status != WORD_WAIT || p->futex_link.word.object != space) { continue; }
        struct user_translation translation;
        if (!process_translation(p, p->wait_address, &translation)) { proc_wait_complete(p, UOS_EFAULT); }
    }
}
