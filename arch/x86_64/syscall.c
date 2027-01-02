#include "runtime_internal.h"

/* All socket operations, numbered or not, pass here. */
static int64_t net_syscall(struct process *p, const struct exception_frame *frame)
{
    if (p->policy.denied & UOS_ALLOW_NETWORK) { return UOS_EACCES; }
    uint64_t number = frame->rax, a = frame->rdi, b = frame->rsi, c = frame->rdx, d = frame->r10;
    switch (number) {
        case UOS_SYS_UDP_OPEN: {
            struct uos_udp_peer peer;
            if (!x86_copy_from_user(p->mm, &peer, a, sizeof(peer))) { return UOS_EFAULT; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = udp_open((uintptr_t)p, &peer);
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_UDP_SEND: {
            if (c > UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
            unsigned char buf[UOS_UDP_MAX_BYTES];
            if (c && !x86_copy_from_user(p->mm, buf, b, (size_t)c)) { return UOS_EFAULT; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = udp_send((uintptr_t)p, a, c ? buf : NULL, (size_t)c, x86_now_ms());
            if (r >= 0) { x86_virtio_net_poll(x86_now_ms()); }
            x86_unlock(ng);
            crypto_wipe(buf, (size_t)c);
            return r;
        }
        case UOS_SYS_UDP_RECV: {
            if (c > UOS_UDP_MAX_BYTES || d > UOS_UDP_MAX_WAIT_MS) { return UOS_ERROR; }
            unsigned char buf[UOS_UDP_MAX_BYTES];
            uint64_t end = x86_now_ms() + d;
            for (;;) {
                struct x86_lock_guard ng = x86_lock(&x86_net_lock);
                x86_virtio_net_poll(x86_now_ms());
                int64_t r = udp_recv((uintptr_t)p, a, c ? buf : NULL, (size_t)c);
                x86_unlock(ng);
                if (r >= 0) {
                    if (r > 0 && !x86_copy_to_user(p->mm, b, buf, (size_t)r)) {
                        crypto_wipe(buf, (size_t)r);
                        return UOS_EFAULT;
                    }
                    crypto_wipe(buf, (size_t)r);
                    return r;
                }
                if (r != UOS_EAGAIN || !d) { return r; }
                if (p->cancel_pending || (p->deadline_tick && x86_now_ticks() >= p->deadline_tick)) {
                    return UOS_EINTR;
                }
                if (x86_now_ms() >= end) { return UOS_ETIMEDOUT; }
                __asm__ volatile("sti; pause; cli" ::: "memory");
            }
        }
        case UOS_SYS_UDP_CLOSE: {
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = udp_close((uintptr_t)p, a);
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_OPEN: {
            struct uos_tcp_peer peer;
            if (!x86_copy_from_user(p->mm, &peer, a, sizeof(peer))) { return UOS_EFAULT; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = tcp_open((uintptr_t)p, &peer, x86_now_ms());
            if (r > 0) { x86_virtio_net_poll(x86_now_ms()); }
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_LISTEN: {
            if (!a || a > 65535) { return UOS_ERROR; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = tcp_listen((uintptr_t)p, (uint16_t)a);
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_ACCEPT: {
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            x86_virtio_net_poll(x86_now_ms());
            int64_t r = tcp_accept((uintptr_t)p, a);
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_STATUS: {
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            x86_virtio_net_poll(x86_now_ms());
            int64_t r = tcp_status((uintptr_t)p, a);
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_SHUTDOWN: {
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = tcp_shutdown_write((uintptr_t)p, a);
            if (!r) { x86_virtio_net_poll(x86_now_ms()); }
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_CLOSE: {
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            int64_t r = tcp_close((uintptr_t)p, a, x86_now_ms());
            if (!r) { x86_virtio_net_poll(x86_now_ms()); }
            x86_unlock(ng);
            return r;
        }
        case UOS_SYS_TCP_WRITE: {
            if (c > UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
            unsigned char buf[UOS_TCP_MAX_BYTES];
            if (c && !x86_copy_from_user(p->mm, buf, b, (size_t)c)) { return UOS_EFAULT; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            x86_virtio_net_poll(x86_now_ms());
            int64_t r = tcp_write((uintptr_t)p, a, c ? buf : NULL, (size_t)c);
            x86_virtio_net_poll(x86_now_ms());
            x86_unlock(ng);
            crypto_wipe(buf, (size_t)c);
            return r;
        }
        case UOS_SYS_TCP_READ: {
            if (c > UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
            unsigned char buf[UOS_TCP_MAX_BYTES];
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            x86_virtio_net_poll(x86_now_ms());
            int64_t r = tcp_read((uintptr_t)p, a, c ? buf : NULL, (size_t)c);
            if (r > 0) { x86_virtio_net_poll(x86_now_ms()); }
            x86_unlock(ng);
            if (r > 0 && !x86_copy_to_user(p->mm, b, buf, (size_t)r)) {
                crypto_wipe(buf, (size_t)r);
                return UOS_EFAULT;
            }
            crypto_wipe(buf, r > 0 ? (size_t)r : 0);
            return r;
        }
        case UOS_SYS_NET_STATS: {
            struct uos_net_stats stats = {.version = UOS_NET_STATS_VERSION};
            if (b != sizeof(stats)) { return UOS_ERROR; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            tcp_stats(&stats.tcp);
            udp_stats(&stats.udp);
            x86_unlock(ng);
            return x86_copy_to_user(p->mm, a, &stats, sizeof(stats)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_SOCKET_INFO: {
            struct uos_socket_info info;
            if ((a != UOS_EVENT_TCP && a != UOS_EVENT_UDP) || d != sizeof(info)) { return UOS_ERROR; }
            struct x86_lock_guard ng = x86_lock(&x86_net_lock);
            x86_virtio_net_poll(x86_now_ms());
            int64_t r =
                a == UOS_EVENT_TCP ? tcp_socket_info((uintptr_t)p, b, &info) : udp_socket_info((uintptr_t)p, b, &info);
            x86_unlock(ng);
            if (r) { return r; }
            return x86_copy_to_user(p->mm, c, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        default: return UOS_ERROR;
    }
}

static unsigned numbered_file_slot(const struct process *p, uint64_t fd)
{
    if (fd < 3 || fd >= UOS_NUMBERED_FD_MAX) { return 0; }
    for (unsigned i = 0; i < DATA_HANDLES; ++i) {
        if (p->files[i].used && p->files[i].numbered == fd) { return i + 1; }
    }
    return 0;
}

static int64_t vm_map_file(struct process *p, const struct exception_frame *frame)
{
    const uint64_t bytes = frame->rsi, offset = frame->r9, flags = frame->r10;
    if (!bytes || bytes > 16 * PAGE || offset % PAGE || offset > UINT32_MAX || frame->rdx != UOS_READ ||
        (flags & ~(uint64_t)UOS_MAP_NUMBERED) != UOS_MAP_PRIVATE) {
        return UOS_ERROR;
    }
    uint64_t handle = flags & UOS_MAP_NUMBERED ? numbered_file_slot(p, frame->r8) : frame->r8;
    if (!handle || handle > DATA_HANDLES || !p->files[handle - 1].used) { return UOS_EBADF; }
    const struct data_handle *file = &p->files[handle - 1];
    if (!(file->flags & UOS_READ)) { return UOS_EACCES; }
    if (offset >= file->size || bytes > file->size - offset) { return UOS_ERROR; }
    size_t length = (size_t)((bytes + PAGE - 1) & ~(uint64_t)(PAGE - 1));
    unsigned char *data = x86_kheap_alloc(length);
    if (!data) { return UOS_ENOMEM; }
    memset(data, 0, length);
    size_t done = 0, wanted = (size_t)bytes;
    enum fs_result result = FS_OK;
    struct x86_lock_guard guard = x86_lock(&x86_fs_lock);
    if (file->writable) {
        memcpy(data, file->buf + offset, wanted);
        done = wanted;
    } else if (file->boot) {
        result = fat32_read(&x86_boot_volume, &file->boot_entry, (uint32_t)offset, data, wanted, &done);
    } else if (x86_data_v7.inode_count) {
        result = x86_v7_failed ? FS_IO : ourfs_v7_read(&x86_data_v7, file->path, offset, data, wanted, &done);
    } else {
        result = persist_read(&x86_data_volume, file->path, offset, data, wanted, &done);
    }
    x86_unlock(guard);
    if (result == FS_OK && done != wanted) { result = FS_IO; }
    int64_t address = result == FS_OK
        ? x86_vm_map(p->mm, frame->rdi, length, UOS_READ, UOS_MAP_PRIVATE | UOS_MAP_ANON, data)
        : x86_data_result(result);
    (void)x86_kheap_free(data);
    return address;
}

static unsigned next_numbered_slot(const struct process *p)
{
    for (unsigned fd = 3; fd < UOS_NUMBERED_FD_MAX; ++fd) {
        if (!p->tcp_fds[fd - 3] && !numbered_file_slot(p, fd)) { return fd; }
    }
    return 0;
}

static int64_t record_call(struct process *p, struct exception_frame *frame, unsigned handle, bool *switched)
{
    struct uos_file_lock request;
    if (!x86_copy_from_user(p->mm, &request, frame->rdx, sizeof(request))) { return UOS_EFAULT; }
    struct x86_lock_guard scheduler = x86_lock(&x86_sched_lock);
    int64_t result = UOS_EBADF;
    if (p->record_interrupted) {
        result = UOS_EINTR;
    } else if (p->record_until && x86_now_ms() >= p->record_until) {
        result = UOS_ETIMEDOUT;
    } else if (p->files[handle - 1].record_inode) {
        struct x86_lock_guard files = x86_lock(&x86_fs_lock);
        result = record_apply(&x86_file_records, (uintptr_t)p, p->files[handle - 1].record_inode, &request);
        x86_unlock(files);
    }
    if (result == UOS_EAGAIN && request.timeout_ms) {
        if (!p->record_until) { p->record_until = x86_now_ms() + request.timeout_ms; }
        frame->rip -= 2;
        x86_park_current_locked(p, frame, WAIT_RECORD, scheduler, switched);
        return 0;
    }
    p->record_until = 0;
    p->record_interrupted = false;
    x86_unlock(scheduler);
    return result;
}

static int64_t numbered_tcp_call(struct process *p, const struct exception_frame *frame)
{
    uint64_t op = frame->rdi, fd = frame->rsi;
    struct exception_frame call = {.rdi = fd, .rsi = frame->rdx, .rdx = frame->r10};
    if (op == UOS_NFD_TCP_OPEN || op == UOS_NFD_TCP_LISTEN || op == UOS_NFD_TCP_ACCEPT) {
        unsigned number = next_numbered_slot(p);
        if (!number) { return UOS_ENOSPC; }
        call.rax = op == UOS_NFD_TCP_OPEN ? UOS_SYS_TCP_OPEN : UOS_SYS_TCP_LISTEN;
        if (op == UOS_NFD_TCP_ACCEPT) {
            if (fd < 3 || fd >= UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd - 3]) { return UOS_EBADF; }
            call.rax = UOS_SYS_TCP_ACCEPT;
            call.rdi = p->tcp_fds[fd - 3];
        }
        int64_t result = net_syscall(p, &call);
        if (result < 0) { return result; }
        p->tcp_fds[number - 3] = (uint64_t)result;
        return number;
    }
    if (fd < 3 || fd >= UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd - 3]) { return UOS_EBADF; }
    call.rdi = p->tcp_fds[fd - 3];
    switch (op) {
        case UOS_NFD_READ: call.rax = UOS_SYS_TCP_READ; break;
        case UOS_NFD_WRITE: call.rax = UOS_SYS_TCP_WRITE; break;
        case UOS_NFD_TCP_SHUTDOWN: call.rax = UOS_SYS_TCP_SHUTDOWN; break;
        case UOS_NFD_CLOSE: call.rax = UOS_SYS_TCP_CLOSE; break;
        default: return UOS_ERROR;
    }
    int64_t result = net_syscall(p, &call);
    if (op == UOS_NFD_CLOSE && !result) { p->tcp_fds[fd - 3] = 0; }
    return result;
}

static unsigned numbered_events(struct process *p, uint64_t fd)
{
    unsigned handle = numbered_file_slot(p, fd);
    if (handle) {
        unsigned flags = p->files[handle - 1].flags;
        return (flags & UOS_READ ? UOS_EVENT_READ : 0) | (flags & UOS_WRITE ? UOS_EVENT_WRITE : 0);
    }
    if (fd >= 3) {
        if (fd >= UOS_NUMBERED_FD_MAX || !p->tcp_fds[fd - 3]) { return UOS_EVENT_ERROR | UOS_EVENT_INVALID; }
        struct x86_lock_guard guard = x86_lock(&x86_net_lock);
        unsigned ready = tcp_ready((uintptr_t)p, p->tcp_fds[fd - 3]);
        x86_unlock(guard);
        return ready;
    }
    if (p->closed_streams & (1u << (unsigned)fd)) { return UOS_EVENT_ERROR | UOS_EVENT_INVALID; }
    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    struct byte_pipe *ring = x86_stage_pipe(p, fd == 0);
    unsigned ready = 0;
    if (ring) {
        if (!fd) {
            if (ring->count || !ring->writer) { ready |= UOS_EVENT_READ; }
            if (!ring->writer) { ready |= UOS_EVENT_HANGUP; }
        } else if (!ring->reader) {
            ready = UOS_EVENT_HANGUP | UOS_EVENT_ERROR;
        } else if (ring->count < BYTE_PIPE_CAPACITY) {
            ready = UOS_EVENT_WRITE;
        }
    } else if (fd) {
        ready = UOS_EVENT_WRITE;
    } else if (p->stream_input) {
        ready = UOS_EVENT_READ;
    }
    x86_unlock(guard);
    return ready;
}

static int64_t event_wait_call(struct process *p, struct exception_frame *frame, bool *switched)
{
    uint64_t ptr = frame->rdi, count = frame->rsi, wait_ms = frame->rdx, flags = frame->r10;
    bool poll = flags == UOS_EVENT_POLL;
    if ((!poll && flags) || !count || count > (poll ? UOS_NUMBERED_FD_MAX : UOS_EVENT_MAX) ||
        wait_ms > UOS_WAIT_MAX_MS) {
        return UOS_ERROR;
    }
    union {
        struct uos_event events[UOS_EVENT_MAX];
        struct uos_poll_fd fds[UOS_NUMBERED_FD_MAX];
    } rows;
    size_t bytes = (size_t)count * (poll ? sizeof(rows.fds[0]) : sizeof(rows.events[0]));
    if (!x86_copy_from_user(p->mm, &rows, ptr, bytes)) { return UOS_EFAULT; }
    for (unsigned i = 0; i < count; ++i) {
        unsigned interest = poll ? rows.fds[i].events : rows.events[i].events;
        unsigned supported = UOS_EVENT_READ | UOS_EVENT_WRITE | UOS_EVENT_FIN_ACK | (poll ? UOS_EVENT_INVALID : 0);
        if (interest & ~supported) { return UOS_ERROR; }
        if (poll) {
            if (rows.fds[i].flags || rows.fds[i].reserved || rows.fds[i].cursor) { return UOS_ERROR; }
        } else if (!interest ||
                   (rows.events[i].source != UOS_EVENT_UDP && rows.events[i].source != UOS_EVENT_TCP &&
                    rows.events[i].source != UOS_EVENT_FD)) {
            return UOS_ERROR;
        }
    }
    uint64_t end = p->event_until ? p->event_until : x86_now_ms() + wait_ms;
    unsigned ready_count = 0;
    struct x86_lock_guard ng = x86_lock(&x86_net_lock);
    x86_virtio_net_poll(x86_now_ms());
    x86_unlock(ng);
    for (unsigned i = 0; i < count; ++i) {
        unsigned mask, interest = poll ? rows.fds[i].events : rows.events[i].events;
        if (poll) {
            int fd = rows.fds[i].fd;
            mask = fd < 0 ? 0 : numbered_events(p, (unsigned)fd);
        } else if (rows.events[i].source == UOS_EVENT_FD) {
            mask = numbered_events(p, rows.events[i].object);
        } else {
            ng = x86_lock(&x86_net_lock);
            mask = rows.events[i].source == UOS_EVENT_UDP ? udp_ready((uintptr_t)p, rows.events[i].object)
                                                          : tcp_ready((uintptr_t)p, rows.events[i].object);
            x86_unlock(ng);
        }
        if (poll && (interest & UOS_EVENT_INVALID) && (mask & UOS_EVENT_INVALID)) { mask = UOS_EVENT_INVALID; }
        uint16_t revents = (uint16_t)(mask &
                                      (interest | UOS_EVENT_HANGUP | UOS_EVENT_ERROR |
                                       ((interest & UOS_EVENT_WRITE) ? UOS_EVENT_WRITE_CLOSED : 0)));
        if (poll) {
            rows.fds[i].revents = revents;
        } else {
            rows.events[i].revents = revents;
        }
        ready_count += revents != 0;
    }
    if (ready_count || !wait_ms || x86_now_ms() >= end) {
        p->event_until = 0;
        if (!x86_copy_to_user(p->mm, ptr, &rows, bytes)) { return UOS_EFAULT; }
        return (int64_t)ready_count;
    }
    if (p->cancel_pending || (p->deadline_tick && x86_now_ticks() >= p->deadline_tick)) {
        p->event_until = 0;
        return UOS_EINTR;
    }
    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    p->event_until = end;
    frame->rip -= 2;
    x86_park_current_locked(p, frame, WAIT_EVENT, guard, switched);
    return 0;
}

static bool schedule_descendant(struct process *peer, struct process *root)
{
    for (unsigned i = 0; peer && i < PROCESS_SLOTS; ++i) {
        if (peer == root) { return true; }
        peer = peer->parent_pid ? x86_find_process_locked(peer->parent_pid) : NULL;
    }
    return false;
}

static int64_t sched_control_call(struct process *p, struct exception_frame *frame, bool *need_resched)
{
    uint64_t action = frame->rdi, pid = frame->rsi, arg = frame->rdx;
    /* Reject every bit outside the online CPU mask before narrowing arg. */
    uint64_t online = x86_cpu_online_mask();
    struct uos_deadline_schedule request;
    if (action == UOS_SCHED_DEADLINE && !x86_copy_from_user(p->mm, &request, arg, sizeof(request))) {
        return UOS_EFAULT;
    }
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    struct process *target = !pid || pid == x86_visible_pid(p) ? p : x86_find_child_locked(p, pid);
    if (!target || (target != p && target->parent_pid != p->pid)) {
        x86_unlock(sg);
        return UOS_ECHILD;
    }
    if (action == UOS_SCHED_CPU_GET) {
        struct uos_cpu_schedule info = {
            .affinity = target->affinity,
            .cpuset = target->cpuset,
            .online = online,
            .cpu = target->last_cpu,
            .base_priority = x86_quantum(target),
            .effective_priority = x86_quantum(target),
            .deadline_cpu = target->edf.period ? target->edf.cpu : X86_CPU_STATS_MAX,
            .releases = target->edf.releases,
            .throttles = target->edf.throttles,
            .misses = target->edf.misses,
            .visited = target->visited_mask};
        x86_unlock(sg);
        return x86_copy_to_user(p->mm, arg, &info, sizeof(info)) ? 0 : UOS_EFAULT;
    }
    if (action == UOS_SCHED_WEIGHTED) {
        if (target->state == PROC_ZOMBIE) {
            x86_unlock(sg);
            return UOS_ECHILD;
        }
        if (arg && arg != UOS_SCHED_LOW && arg != UOS_SCHED_NORMAL && arg != UOS_SCHED_HIGH) {
            x86_unlock(sg);
            return UOS_ERROR;
        }
        if (target->edf.period) { target->edf_rejoin = target->edf.release; }
        target->edf = (struct edf_task){0};
        if (arg) {
            target->quantum_ticks = (unsigned)arg;
            target->slice_left = 0;
        }
        if (target->state == PROC_RUNNABLE) { x86_wakeup_idle_cpu_locked(target->affinity); }
        x86_unlock(sg);
        return 0;
    }
    if (action == UOS_SCHED_DEADLINE) {
        uint64_t now = x86_now_ticks() * 10000;
        struct edf_task candidate;
        if (target->state == PROC_ZOMBIE) {
            x86_unlock(sg);
            return UOS_ECHILD;
        }
        if (target->edf.period || now < target->edf_rejoin) {
            x86_unlock(sg);
            return UOS_EBUSY;
        }
        /* LAPIC scheduling runs at 100 Hz. Require tick-aligned reservations. */
        if (request.reserved || request.runtime_us % 10000 || request.deadline_us % 10000 ||
            request.period_us % 10000 ||
            !edf_prepare(&candidate, now, 1000000, request.runtime_us, request.deadline_us, request.period_us)) {
            x86_unlock(sg);
            return UOS_ERROR;
        }
        unsigned used[X86_CPU_STATS_MAX] = {0};
        for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
            struct process *peer = &x86_processes[i];
            if (peer->state != PROC_FREE && peer->state != PROC_ZOMBIE && peer->edf.period) {
                used[peer->edf.cpu] += peer->edf.density;
            }
        }
        unsigned cpu = X86_CPU_STATS_MAX;
        for (unsigned i = 0; i < X86_CPU_STATS_MAX; ++i) {
            if ((online & target->affinity & (1u << i)) && used[i] + candidate.density <= EDF_BANDWIDTH_LIMIT &&
                (cpu == X86_CPU_STATS_MAX || used[i] < used[cpu])) {
                cpu = i;
            }
        }
        if (cpu == X86_CPU_STATS_MAX) {
            x86_unlock(sg);
            return UOS_EBUSY;
        }
        candidate.cpu = cpu;
        target->edf = candidate;
        if (target == p && cpu != x86_this_cpu()->slot) {
            *need_resched = true;
        } else if (target->state == PROC_RUNNING && target->last_cpu != cpu) {
            x86_resched_cpu(target->last_cpu);
        }
        x86_wakeup_idle_cpu_locked(1u << cpu);
        x86_unlock(sg);
        return 0;
    }
    if (action == UOS_SCHED_CPUSET) {
        if (!arg || (arg & ~online)) {
            x86_unlock(sg);
            return UOS_ERROR;
        }
        if (arg & ~target->cpuset) {
            x86_unlock(sg);
            return UOS_EACCES;
        }
        for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
            struct process *peer = &x86_processes[i];
            if (peer->state == PROC_FREE || peer->state == PROC_RESERVED || peer->state == PROC_ZOMBIE ||
                !schedule_descendant(peer, target)) {
                continue;
            }
            if (!(peer->affinity & arg) || (peer->edf.period && !(arg & (1u << peer->edf.cpu)))) {
                x86_unlock(sg);
                return UOS_EBUSY;
            }
        }
        for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
            struct process *peer = &x86_processes[i];
            if (peer->state == PROC_FREE || peer->state == PROC_RESERVED || peer->state == PROC_ZOMBIE ||
                !schedule_descendant(peer, target)) {
                continue;
            }
            peer->affinity &= (uint32_t)arg;
            peer->cpuset &= (uint32_t)arg;
            if (peer == p && !(peer->affinity & (1u << x86_this_cpu()->slot))) {
                *need_resched = true;
            } else if (peer->state == PROC_RUNNING && !(peer->affinity & (1u << peer->last_cpu))) {
                x86_resched_cpu(peer->last_cpu);
            }
            x86_wakeup_idle_cpu_locked(peer->affinity);
        }
        x86_unlock(sg);
        return 0;
    }
    if (action == UOS_SCHED_AFFINITY) {
        if (!arg || (arg & ~online)) {
            x86_unlock(sg);
            return UOS_ERROR;
        }
        if (arg & ~target->cpuset) {
            x86_unlock(sg);
            return UOS_EACCES;
        }
        if (target->edf.period && !(arg & (1u << target->edf.cpu))) {
            x86_unlock(sg);
            return UOS_EBUSY;
        }
        target->affinity = (uint32_t)arg;
        if (target == p && !(target->affinity & (1u << x86_this_cpu()->slot))) {
            *need_resched = true;
            x86_wakeup_idle_cpu_locked(target->affinity);
        } else if (target->state == PROC_RUNNING && !(target->affinity & (1u << target->last_cpu))) {
            x86_resched_cpu(target->last_cpu);
        } else if (target->state == PROC_RUNNABLE) {
            x86_wakeup_idle_cpu_locked(target->affinity);
        }
        x86_unlock(sg);
        return 0;
    }
    x86_unlock(sg);
    return UOS_ERROR;
}

static int64_t scheduler_ticks(struct process *p, uint64_t pid, uint64_t argument, bool set)
{
    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    struct process *target = pid ? x86_find_child_locked(p, pid) : p;
    if (!target || (pid && target->parent_pid != p->pid) || (set && (!pid || target->state == PROC_ZOMBIE))) {
        x86_unlock(guard);
        return UOS_ECHILD;
    }
    if (set) {
        if (argument != UOS_SCHED_LOW && argument != UOS_SCHED_NORMAL && argument != UOS_SCHED_HIGH) {
            x86_unlock(guard);
            return UOS_ERROR;
        }
        target->quantum_ticks = (unsigned)argument;
        target->slice_left = 0;
        x86_unlock(guard);
        return 0;
    }
    struct uos_sched_info info = {
        .pid = pid ? target->parent_view_pid : x86_visible_pid(target),
        .user_ticks = target->user_ticks,
        .ready_ticks = target->ready_ticks,
        .quantum_ticks = x86_quantum(target)};
    x86_unlock(guard);
    return x86_copy_to_user(p->mm, argument, &info, sizeof(info)) ? 0 : UOS_EFAULT;
}

static int64_t pi_futex_call(struct process *p, struct exception_frame *frame, bool wake, bool *switched)
{
    uint64_t address = frame->rdi, value = frame->rsi, timeout = frame->rdx;
    if (value != UOS_FUTEX_PI) { return UOS_ERROR; }
    if (address % sizeof(uint32_t) || !x86_check_user_range(p->mm, address, sizeof(uint32_t), true)) {
        return UOS_EFAULT;
    }
    struct cpu_local *cpu = x86_this_cpu();
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    int found = -1, free_slot = -1;
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        if (x86_pi_locks[i].mm == p->mm && x86_pi_locks[i].address == address) {
            found = (int)i;
            break;
        }
        if (!x86_pi_locks[i].owner && !x86_pi_locks[i].mm && free_slot < 0) { free_slot = (int)i; }
    }
    if (wake) {
        if (found < 0 || x86_pi_locks[found].owner != p) {
            x86_unlock(sg);
            return UOS_EACCES;
        }
        struct process *waiter = NULL;
        for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
            if (x86_processes[i].state == PROC_BLOCKED && x86_processes[i].wait_kind == WAIT_PI &&
                x86_processes[i].wait_pid == (uint64_t)found) {
                waiter = &x86_processes[i];
                break;
            }
        }
        if (waiter) {
            x86_pi_locks[found].owner = waiter;
            x86_pi_locks[found].died = false;
            waiter->wait_kind = WAIT_NONE;
            waiter->wait_pid = 0;
            waiter->frame.rax = 0;
            waiter->state = PROC_RUNNABLE;
            x86_wakeup_idle_cpu_locked(waiter->affinity);
        } else {
            x86_pi_locks[found] = (struct x86_pi_lock){0};
        }
        x86_unlock(sg);
        return 0;
    }
    if (timeout > UOS_WAIT_MAX_MS) {
        x86_unlock(sg);
        return UOS_ERROR;
    }
    if (found < 0) {
        if (free_slot < 0) {
            x86_unlock(sg);
            return UOS_ENOSPC;
        }
        x86_pi_locks[free_slot] = (struct x86_pi_lock){.mm = p->mm, .address = address, .owner = p, .died = false};
        x86_unlock(sg);
        return 0;
    }
    if (!x86_pi_locks[found].owner) {
        int64_t r = x86_pi_locks[found].died ? UOS_EOWNERDEAD : 0;
        x86_pi_locks[found].owner = p;
        x86_pi_locks[found].died = false;
        x86_unlock(sg);
        return r;
    }
    if (x86_pi_locks[found].owner == p) {
        x86_unlock(sg);
        return UOS_EDEADLK;
    }
    if (!timeout) {
        x86_unlock(sg);
        return UOS_ETIMEDOUT;
    }
    p->wait_kind = WAIT_PI;
    p->wait_pid = (uint64_t)found;
    p->state = PROC_BLOCKED;
    p->frame = *frame;
    __asm__ volatile("fxsave64 %0" : "=m"(p->fpu)::"memory");
    cpu->active = NULL;
    x86_load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100, 0);
    x86_unlock(sg);
    if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    *switched = true;
    return 0;
}

static int64_t syscall_dispatch(struct process *p, struct exception_frame *frame, bool *switched)
{
    uint64_t number = frame->rax, a = frame->rdi, b = frame->rsi, c = frame->rdx;
    switch (number) {
        case UOS_SYS_SCHED_GET:
        case UOS_SYS_SCHED_SET: return scheduler_ticks(p, a, b, number == UOS_SYS_SCHED_SET);
        case UOS_SYS_SYSTEM_STATS: {
            if (c != UOS_STATS_ABI_CAPS) { return UOS_ERROR; }
            char text[SDK_CAPS_TEXT_MAX];
            size_t bytes = sdk_abi_report(text, x86_data_v7.inode_count != 0);
            if (b <= bytes) { return UOS_ENOSPC; }
            return x86_copy_to_user(p->mm, a, text, bytes + 1) ? (int64_t)bytes : UOS_EFAULT;
        }
        case UOS_SYS_PIPE_RUN:
        case UOS_SYS_PIPE_APPEND:
        case UOS_SYS_PIPE_CHAIN: return x86_start_pipeline(p, frame, switched);
        case UOS_SYS_FORK:
        case UOS_SYS_SPAWN:
        case UOS_SYS_SPAWN_EX: return x86_start_child(p, frame, number == UOS_SYS_FORK, false);
        case UOS_SYS_CLONE:
            if (a || b || c || frame->r10 || frame->r8 != UOS_CLONE_NEWPID || frame->r9) { return UOS_ERROR; }
            return x86_start_child(p, frame, true, true);
        case UOS_SYS_EXEC: return x86_replace_process(p, frame);
        case UOS_SYS_WAIT:
            if (!a) { return UOS_ECHILD; }
            return x86_block_wait_locked(p, frame, a, false, switched);
        case UOS_SYS_WAITPID: return x86_waitpid(p, frame, switched);
        case UOS_SYS_THREAD_CREATE: return x86_create_thread(p, frame);
        case UOS_SYS_THREAD_JOIN:
            if (!a) { return UOS_ECHILD; }
            return x86_block_wait_locked(p, frame, a, true, switched);
        case UOS_SYS_GETPID:
        case UOS_SYS_GETTID: return (int64_t)x86_visible_pid(p);
        case UOS_SYS_YIELD:
            frame->rax = 0;
            x86_yield_to_scheduler(p, frame, switched);
            return 0;
        case UOS_SYS_TIME_MS: return (int64_t)x86_now_ms();
        case UOS_SYS_TIME_US: return (int64_t)x86_now_us();
        case UOS_SYS_SLEEP_MS: {
            if (a > UOS_WAIT_MAX_MS) { return UOS_ERROR; }
            uint64_t end = x86_now_ms() + a;
            while (x86_now_ms() < end) {
                x86_poll_net();
                if (p->cancel_pending || (p->deadline_tick && x86_now_ticks() >= p->deadline_tick)) {
                    return UOS_EINTR;
                }
                __asm__ volatile("sti; pause; cli" ::: "memory");
            }
            return 0;
        }
        case UOS_SYS_CHILD_POLL: {
            struct uos_child_info info = {0};
            struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
            struct process *child = x86_find_child_locked(p, a);
            if (!child || child->parent_pid != p->pid || child->is_thread) {
                x86_unlock(sg);
                return UOS_ECHILD;
            }
            info.pid = child->parent_view_pid;
            info.state = child->state == PROC_ZOMBIE && !child->namespace_closing      ? UOS_PROCESS_EXITED
                : child->record_until                                                  ? UOS_PROCESS_FILE_LOCK_WAIT
                : child->state == PROC_RUNNING                                         ? UOS_PROCESS_RUNNING
                : child->state == PROC_BLOCKED && child->wait_kind == WAIT_POSIX_CHILD ? UOS_PROCESS_WAIT_CHILD
                                                                                       : UOS_PROCESS_READY;
            info.finished = child->state == PROC_ZOMBIE && !child->namespace_closing ? 1 : 0;
            info.exit_code = (int32_t)child->exit_status;
            x86_unlock(sg);
            return x86_copy_to_user(p->mm, b, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_SIGNAL_SEND: {
            if (b != UOS_SIGUSR1) { return UOS_ERROR; }
            struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
            struct process *child = x86_find_child_locked(p, a);
            int64_t result = UOS_ECHILD;
            if (child && child->parent_pid == p->pid && child->state != PROC_ZOMBIE) {
                result = UOS_ERROR;
                if (child->record_until) {
                    child->record_interrupted = true;
                    result = 0;
                }
            }
            x86_unlock(guard);
            return result;
        }
        case UOS_SYS_CHILD_CANCEL: {
            struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
            struct process *child = x86_find_child_locked(p, a);
            if (!child || child->parent_pid != p->pid) {
                x86_unlock(sg);
                return UOS_ECHILD;
            }
            if (child->state != PROC_ZOMBIE) {
                child->cancel_pending = true;
                if (child->state == PROC_RUNNING) { x86_resched_cpu(child->last_cpu); }
            }
            x86_unlock(sg);
            return 0;
        }
        case UOS_SYS_CHILD_FAULT:
        case UOS_SYS_CHILD_CORE: {
            struct uos_fault_info info = {0};
            struct uos_child_core core;
            struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
            struct process *child = x86_find_child_locked(p, a);
            if (!child || child->parent_pid != p->pid || child->is_thread) {
                x86_unlock(sg);
                return UOS_ECHILD;
            }
            if (child->state != PROC_ZOMBIE || child->namespace_closing) {
                x86_unlock(sg);
                return number == UOS_SYS_CHILD_CORE ? UOS_EAGAIN : UOS_ECHILD;
            }
            if (number == UOS_SYS_CHILD_CORE) {
                if (c != sizeof(core) || frame->r10) {
                    x86_unlock(sg);
                    return UOS_ERROR;
                }
                if (!child->core.version) {
                    x86_unlock(sg);
                    return UOS_ENOENT;
                }
                core = child->core;
                core.fault.pid = child->parent_view_pid;
                x86_unlock(sg);
                return x86_copy_to_user(p->mm, b, &core, sizeof(core)) ? 0 : UOS_EFAULT;
            }
            info.pid = child->parent_view_pid;
            info.reason = child->faulted ? UOS_STOP_FAULT : UOS_STOP_EXIT;
            info.code = (uint32_t)child->exit_status;
            if (child->faulted) {
                info.esr = child->core.fault.esr;
                info.far = child->core.fault.flags & UOS_FAULT_FAR_VALID ? child->core.fault.far : child->core.fault.pc;
                info.flags = UOS_FAULT_FAR_VALID;
            }
            x86_unlock(sg);
            return x86_copy_to_user(p->mm, b, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_ALLOC_PAGES:
            if (!a || a > 16) { return UOS_ERROR; }
            return x86_vm_map(p->mm, 0, a * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, NULL);
        case UOS_SYS_FREE_PAGES: return x86_vm_unmap_region(p->mm, a, 0, true);
        case UOS_SYS_RESIZE_PAGES: return x86_vm_resize_region(p->mm, a, b);
        case UOS_SYS_MMAP:
            return frame->r10 & UOS_MAP_ANON ? x86_vm_map(p->mm, a, b, c, frame->r10, NULL) : vm_map_file(p, frame);
        case UOS_SYS_MSYNC: {
            if (!b || a % PAGE || b % PAGE || b > UINT64_MAX - a) { return UOS_ERROR; }
            struct x86_lock_guard guard = x86_lock(&x86_vm_lock);
            bool covered = false;
            for (unsigned i = 0; i < VM_REGION_MAX; ++i) {
                const struct vm_region *r = &p->mm->regions[i];
                if (r->used && a >= r->base && a + b <= r->base + (uint64_t)r->pages * PAGE) {
                    covered = true;
                    break;
                }
            }
            x86_unlock(guard);
            return covered ? 0 : UOS_ENOENT;
        }
        case UOS_SYS_MUNMAP: return x86_vm_unmap_region(p->mm, a, b, false);
        case UOS_SYS_MPROTECT: return x86_vm_protect_region(p->mm, a, b, c);
        case UOS_SYS_FUTEX_WAIT:
        case UOS_SYS_FUTEX_WAKE: return pi_futex_call(p, frame, number == UOS_SYS_FUTEX_WAKE, switched);
        case UOS_SYS_SCHED_CONTROL: {
            bool resched = false;
            int64_t r = sched_control_call(p, frame, &resched);
            if (!r && resched) {
                frame->rax = 0;
                x86_yield_to_scheduler(p, frame, switched);
                return 0;
            }
            return r;
        }
        case UOS_SYS_TERMINAL:
            if (a == UOS_TERMINAL_CPU_TIME) {
                struct uos_cpu_time sample = {.elapsed = x86_now_ticks(), .online = x86_cpu_online_mask()};
                unsigned count = x86_cpu_count();
                for (unsigned i = 0; i < X86_CPU_STATS_MAX && i < count; ++i) {
                    const struct cpu_local *cpu = x86_cpu_by_slot(i);
                    sample.user[i] = cpu ? __atomic_load_n(&cpu->user_ticks, __ATOMIC_RELAXED) : 0;
                }
                return x86_copy_to_user(p->mm, b, &sample, sizeof(sample)) ? 0 : UOS_EFAULT;
            }
            if (a == UOS_TERMINAL_GET_MODE) { return UOS_TTY_DEFAULT; }
            if (a == UOS_TERMINAL_SET_MODE) { return 0; }
            return UOS_ENOTTY;
        case UOS_SYS_ARGC: return p->args.count;
        case UOS_SYS_ARG: {
            if (a >= p->args.count) { return UOS_ENOENT; }
            const char *text = p->args.bytes + p->args.offset[a];
            size_t count = 0;
            while (text[count]) { ++count; }
            if (c <= count) { return UOS_EFAULT; }
            return x86_copy_to_user(p->mm, b, text, count + 1) ? (int64_t)count : UOS_EFAULT;
        }
        case UOS_SYS_GETCWD:
            if (b < 2) { return UOS_EFAULT; }
            return x86_copy_to_user(p->mm, a, "/", 2) ? 1 : UOS_EFAULT;
        case UOS_SYS_ENV_GET: {
            if (a < USER_BASE || !b || b > 64) { return UOS_ENOENT; }
            char name[65];
            if (!x86_copy_from_user(p->mm, name, a, (size_t)b)) { return UOS_EFAULT; }
            name[b] = 0;
            if (b != 4 || name[0] != 'P' || name[1] != 'A' || name[2] != 'T' || name[3] != 'H') { return UOS_ENOENT; }
            static const char path[] = "/boot";
            if (frame->r10 < sizeof(path)) { return UOS_ENOSPC; }
            return x86_copy_to_user(p->mm, c, path, sizeof(path)) ? (int64_t)(sizeof(path) - 1) : UOS_EFAULT;
        }
        case UOS_SYS_NUMBERED_FD: {
            if (a == UOS_NFD_OPEN) {
                unsigned fd = next_numbered_slot(p);
                if (!fd) { return UOS_ENOSPC; }
                struct exception_frame open = {.rax = UOS_SYS_OPEN, .rdi = b, .rsi = c, .rdx = frame->r10};
                int64_t handle = x86_data_io(p, &open);
                if (handle < 0) { return handle; }
                struct data_handle *file = &p->files[handle - 1];
                file->numbered = fd;
                if (!file->boot && x86_data_v7.inode_count) {
                    struct x86_lock_guard guard = x86_lock(&x86_fs_lock);
                    enum fs_result result = ourfs_v7_file_id(&x86_data_v7, file->path, &file->record_inode);
                    if (result == FS_NOT_FOUND && (file->flags & UOS_CREATE)) {
                        result = x86_v7_mutation(UOS_SYS_REPLACE, 0, file->path, NULL, 0, NULL, 0);
                        if (result == FS_OK) {
                            result = ourfs_v7_file_id(&x86_data_v7, file->path, &file->record_inode);
                        }
                    }
                    if (result == FS_OK) { ++x86_record_open_refs[file->record_inode]; }
                    x86_unlock(guard);
                    if (result != FS_OK) {
                        if (file->buf) { (void)x86_kheap_free(file->buf); }
                        *file = (struct data_handle){0};
                        return x86_data_result(result);
                    }
                }
                return fd;
            }
            unsigned handle = numbered_file_slot(p, b);
            if (handle && a == UOS_NFD_LOCK) { return record_call(p, frame, handle, switched); }
            if (handle) {
                struct exception_frame call = {.rdi = handle, .rsi = c, .rdx = frame->r10};
                switch (a) {
                    case UOS_NFD_READ: call.rax = UOS_SYS_READ; break;
                    case UOS_NFD_WRITE: call.rax = UOS_SYS_WRITE_FILE; break;
                    case UOS_NFD_SEEK: call.rax = UOS_SYS_SEEK; break;
                    case UOS_NFD_CLOSE: call.rax = UOS_SYS_CLOSE; break;
                    case UOS_NFD_FSTAT:
                        if (frame->r10) { return UOS_ERROR; }
                        call.rax = UOS_SYS_FSTAT;
                        break;
                    case UOS_NFD_SYNC: {
                        struct data_handle *file = &p->files[handle - 1];
                        int64_t result = file->writable ? x86_commit_process_file(file, NULL) : 0;
                        if (result) { return result; }
                        call.rax = UOS_SYS_SYNC;
                        break;
                    }
                    default: return UOS_ERROR;
                }
                return x86_data_io(p, &call);
            }
            if (a == UOS_NFD_FSTAT) { return UOS_EBADF; }
            if ((a == UOS_NFD_READ && b == 0) || (a == UOS_NFD_WRITE && (b == 1 || b == 2))) {
                return x86_standard_io(p, frame, (unsigned)b, c, frame->r10, switched);
            }
            if (a == UOS_NFD_CLOSE && b < 3 && p->pipe_stage) {
                unsigned bit = 1u << (unsigned)b;
                if (p->closed_streams & bit) { return UOS_EBADF; }
                p->closed_streams |= bit;
                if (b < 2) {
                    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
                    x86_close_stage_endpoint_locked(p, b == 0);
                    x86_wake_pipe_waiters_locked(x86_now_ticks());
                    x86_unlock(guard);
                }
                return 0;
            }
            return numbered_tcp_call(p, frame);
        }
        case UOS_SYS_READLINE:
        case UOS_SYS_READLINE_EDIT: return x86_readline(p, a, b);
        case UOS_SYS_STDIN: return x86_standard_io(p, frame, 0, a, b, switched);
        case UOS_SYS_WRITE: return x86_standard_io(p, frame, 1, a, b, switched);
        case UOS_SYS_STAT: {
            if (c < USER_BASE || !b || b >= RAMFS_PATH_MAX) { return UOS_EFAULT; }
            char path[RAMFS_PATH_MAX];
            struct uos_entry info = {0};
            if (x86_boot_path_copy(p->mm, a, b, path)) {
                if (path[0] == '/' && !path[1]) {
                    info.type = UOS_DIRECTORY;
                } else {
                    struct fat32_entry entry;
                    struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
                    enum fs_result r = fat32_lookup(&x86_boot_volume, path, &entry);
                    x86_unlock(fg);
                    if (r != FS_OK) { return x86_data_result(r); }
                    info.type = entry.directory ? UOS_DIRECTORY : UOS_FILE;
                    info.bytes = entry.size;
                    memcpy(info.name, entry.alias, sizeof(entry.alias));
                }
                return x86_copy_to_user(p->mm, c, &info, sizeof(info)) ? 0 : UOS_EFAULT;
            }
            if (x86_data_path(p->mm, a, b, path)) {
                struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
                bool dir = false;
                uint64_t bytes = 0;
                enum fs_result r = x86_data_v7.inode_count ? ourfs_v7_stat(&x86_data_v7, path, &dir, &bytes)
                    : x86_data_volume.ready                ? persist_stat(&x86_data_volume, path, &dir)
                                                           : FS_NOT_FOUND;
                x86_unlock(fg);
                if (r != FS_OK) { return x86_data_result(r); }
                info.type = dir ? UOS_DIRECTORY : UOS_FILE;
                info.bytes = bytes;
                return x86_copy_to_user(p->mm, c, &info, sizeof(info)) ? 0 : UOS_EFAULT;
            }
            if (!x86_copy_from_user(p->mm, path, a, (size_t)b)) { return UOS_EFAULT; }
            path[b] = 0;
            struct fs_metadata meta;
            struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
            enum fs_result r = ramfs_metadata(path, &meta);
            x86_unlock(fg);
            if (r != FS_OK) { return x86_data_result(r); }
            info.type = (meta.mode & FS_MODE_TYPE) == FS_MODE_DIR ? UOS_DIRECTORY : UOS_FILE;
            info.bytes = meta.bytes;
            return x86_copy_to_user(p->mm, c, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_OPEN:
        case UOS_SYS_READ:
        case UOS_SYS_PREAD:
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE:
        case UOS_SYS_FSTAT:
        case UOS_SYS_CLOSE:
        case UOS_SYS_SEEK:
        case UOS_SYS_SYNC:
        case UOS_SYS_REPLACE:
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_RENAME:
        case UOS_SYS_VFS_CONTROL: return x86_data_io(p, frame);
        case UOS_SYS_UDP_OPEN:
        case UOS_SYS_UDP_SEND:
        case UOS_SYS_UDP_RECV:
        case UOS_SYS_UDP_CLOSE:
        case UOS_SYS_TCP_OPEN:
        case UOS_SYS_TCP_LISTEN:
        case UOS_SYS_TCP_ACCEPT:
        case UOS_SYS_TCP_STATUS:
        case UOS_SYS_TCP_WRITE:
        case UOS_SYS_TCP_READ:
        case UOS_SYS_TCP_SHUTDOWN:
        case UOS_SYS_TCP_CLOSE:
        case UOS_SYS_NET_STATS:
        case UOS_SYS_SOCKET_INFO: return net_syscall(p, frame);
        case UOS_SYS_EVENT_WAIT: return event_wait_call(p, frame, switched);
        case UOS_SYS_POLICY_GET:
        case UOS_SYS_POLICY_RESTRICT: return x86_policy_call(p, frame);
        default: return UOS_ERROR;
    }
}

void x86_dispatch(struct exception_frame *frame)
{
    if (x86_user_exception(frame)) { return; }
    struct cpu_local *cpu = x86_this_cpu();
    struct process *p = cpu->active;
    if (!p) { x86_fault_detail("dispatch-no-active", frame, 0); }
    if (!arch_user_page_accessible(frame->rip, false) || !x86_check_user_code(p->mm, frame->rip)) {
        x86_terminate_current(frame, EXIT_FAULT, UOS_SIGSEGV);
        return;
    }
    if (frame->rflags & 0x200u) { __asm__ volatile("sti" ::: "memory"); }
    if (p->cancel_pending) {
        x86_terminate_current(frame, EXIT_CANCEL, UOS_SIGTERM);
        return;
    }
    if ((p->pipe_stage || frame->rax == UOS_SYS_WAITPID) && p->deadline_tick && x86_now_ticks() >= p->deadline_tick) {
        x86_terminate_current(frame, EXIT_TIMEOUT, 0);
        return;
    }
    /* Shared sandbox policy: filter rule first, then permissions. */
    const uint64_t *args = arch_syscall_args(frame);
    int64_t ret = 0;
    enum syscall_verdict verdict = syscall_policy_check(&p->policy, frame->rax, args, p->stream_output != 0, &ret);
    if (verdict == SYSCALL_KILL) {
        x86_terminate_current(frame, 128 + UOS_SIGSYS, UOS_SIGSYS);
        return;
    }
    if (verdict == SYSCALL_RUN && frame->rax == UOS_SYS_EXIT) {
        x86_terminate_current(frame, (unsigned)(frame->rdi & 255), 0);
        return;
    }
    bool switched = false;
    if (verdict == SYSCALL_RUN) { ret = syscall_dispatch(p, frame, &switched); }
    if (!switched && p->cancel_pending) {
        x86_terminate_current(frame, EXIT_CANCEL, UOS_SIGTERM);
        return;
    }
    if (!switched) { frame->rax = (uint64_t)ret; }
    (void)x86_irq_save();
    p = cpu->active;
    if (!p) { x86_fault_detail("dispatch-no-active", frame, 0); }
    if (!x86_check_user_code(p->mm, frame->rip)) { x86_terminate_current(frame, EXIT_FAULT, UOS_SIGSEGV); }
}
