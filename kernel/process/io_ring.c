#include "process_internal.h"

void proc_ring_drop(struct process *p)
{
    struct pending_io_ring *pending = p->ring_pending;
    if (!pending) { return; }
    if (pending->vm) {
        struct user_vm_io_pins **link = &pending->vm->io_pins;
        while (*link != &pending->pins) { link = &(*link)->next; }
        *link = pending->pins.next;
    }
    unsigned charge = p->io_page_charge;
    if (charge) {
        for (struct resource_group *g = p->group; g; g = g->parent) { g->io.pinned_pages -= charge; }
        (void)proc_resize_charge(p, p->page_charge - charge);
    }
    p->io_page_charge = 0;
    p->ring_pending = NULL;
    p->io_cancelled = false;
    (void)kfree(pending);
}

unsigned proc_cancel_group_io(struct resource_group *group)
{
    unsigned count = 0;
    for (struct process *p = proc_tasks; p; p = p->next) {
        struct resource_group *ancestor = p->group;
        while (ancestor && ancestor != group) { ancestor = ancestor->parent; }
        if (!ancestor) { continue; }
        if (p->status == POLL_WAIT && p->ring_pending && !p->io_cancelled) {
            p->io_cancelled = true;
            ++count;
        } else if (p->status == PIPE_READ_WAIT || p->status == PIPE_WRITE_WAIT ||
                   (p->status == POLL_WAIT && p->local_stdio_bytes)) {
            proc_wait_complete(p, UOS_EINTR);
            ++count;
        }
    }
    return count;
}

static int64_t sendfile_read(void *context, void *output, size_t capacity)
{
    const struct sendfile_input *file = context;
    size_t count = 0;
    enum fs_result result = kfile_pread(file->owner, file->handle, output, capacity, file->offset, &count);
    return result == FS_OK ? (int64_t)count : proc_file_error(result, true);
}

int64_t proc_sendfile_call(struct process *p, uint64_t socket, uint64_t file, uint64_t offset, uint64_t bytes)
{
    struct process *space = proc_address_space(p);
    const uint8_t *rules = space->syscall_filter.rule;
    if (!(space->permissions & UOS_ALLOW_NETWORK) || rules[UOS_SYS_PREAD] || rules[UOS_SYS_READ] ||
        rules[UOS_SYS_NUMBERED_FD]) {
        return UOS_EACCES;
    }
    if (socket >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd = space->numbered[socket];
    if (fd.kind != FD_TCP || (fd.flags & NUMBERED_NO_WRITE) || !kfile_regular(space->owner, file)) { return UOS_EBADF; }
    struct sendfile_input input = {space->owner, file, offset};
    int64_t sent = tcp_write_from(proc_fd_owner(space, fd), fd.token, (size_t)bytes, sendfile_read, &input);
    if (sent > 0) { network_worker_kick_all(); }
    return sent;
}

static int64_t splice_tcp_read(void *context, void *buffer, size_t bytes)
{
    const struct sendfile_input *source = context;
    return tcp_read(source->owner, source->handle, buffer, bytes);
}

static int64_t splice_tcp_fill(void *context, void *buffer, size_t bytes)
{
    memcpy(buffer, context, bytes);
    return (int64_t)bytes;
}

static int64_t ring_splice(struct process *p, const struct uos_io_submission *op)
{
    if (op->handle >= UOS_NUMBERED_FD_MAX || op->file >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct process *space = proc_address_space(p);
    struct numbered_fd in = space->numbered[nospec_index(op->handle, UOS_NUMBERED_FD_MAX)],
                       out = space->numbered[nospec_index(op->file, UOS_NUMBERED_FD_MAX)];
    bool from_pipe = (in.flags & NUMBERED_PIPE) != 0, to_pipe = (out.flags & NUMBERED_PIPE) != 0;
    if (from_pipe == to_pipe || (in.flags & NUMBERED_NO_READ) || (out.flags & NUMBERED_NO_WRITE)) { return UOS_EBADF; }
    struct numbered_fd other = from_pipe ? out : in;
    bool tcp = other.kind == FD_TCP;
    uint64_t owner = 0, handle = 0;
    if (tcp) {
        if (!(space->permissions & UOS_ALLOW_NETWORK) || op->offset) { return UOS_EACCES; }
        owner = proc_fd_owner(space, other);
        handle = other.token;
    } else {
        if (other.kind != FD_FILE || !(handle = proc_descriptor_file(space, other, &owner)) ||
            !kfile_regular(owner, handle)) {
            return UOS_EBADF;
        }
        if (from_pipe && (!(space->permissions & UOS_ALLOW_FILE_WRITE) || space->syscall_filter.rule[UOS_SYS_PWRITE])) {
            return UOS_EACCES;
        }
        if (!from_pipe && space->syscall_filter.rule[UOS_SYS_PREAD]) { return UOS_EACCES; }
    }
    size_t bytes = op->bytes < UOS_TCP_MAX_BYTES ? op->bytes : UOS_TCP_MAX_BYTES;
    if (!bytes) { return 0; }
    if (to_pipe) {
        struct sendfile_input source = {owner, handle, op->offset};
        return local_pipe_write_from(out.token, bytes, tcp ? splice_tcp_read : sendfile_read, &source);
    }
    struct local_packet packet;
    int64_t ready = local_socket_peek(in.token, &packet);
    if (ready <= 0) { return ready; }
    if (packet.control) { return UOS_EACCES; }
    if (bytes > packet.bytes) { bytes = packet.bytes; }
    int64_t result;
    if (tcp) {
        result = tcp_write_from(owner, handle, bytes, splice_tcp_fill, (void *)packet.data);
        if (result > 0) { network_worker_kick_all(); }
    } else {
        size_t count;
        enum fs_result status = kfile_pwrite(owner, handle, packet.data, bytes, op->offset, &count);
        result = status == FS_OK ? (int64_t)count : proc_file_error(status, true);
    }
    if (result > 0) { local_socket_consume(in.token, (unsigned)result); }
    return result;
}

static int64_t ring_operation(struct process *p, const struct uos_io_submission *op, uint64_t ring)
{
    unsigned call;
    switch (op->operation) {
        case UOS_IO_PREAD: call = UOS_SYS_PREAD; break;
        case UOS_IO_PWRITE: call = UOS_SYS_PWRITE; break;
        case UOS_IO_RECV:
        case UOS_IO_SEND:
        case UOS_IO_SPLICE: call = UOS_SYS_NUMBERED_FD; break;
        case UOS_IO_SENDFILE: call = UOS_SYS_SENDFILE; break;
        default: return UOS_ERROR;
    }
    struct process *space = proc_address_space(p);
    unsigned rule = space->syscall_filter.rule[call];
    if (rule) { return rule == UOS_FILTER_KILL ? UOS_EACCES : -(int64_t)rule; }
    if (op->operation == UOS_IO_SPLICE) { return ring_splice(p, op); }
    if (call == UOS_SYS_SENDFILE) { return proc_sendfile_call(p, op->handle, op->file, op->offset, op->bytes); }
    if (op->bytes > 512) { return UOS_EMSGSIZE; }
    bool reading = call == UOS_SYS_PREAD || op->operation == UOS_IO_RECV;
    if (op->bytes &&
        (op->address > UINT64_MAX - op->bytes ||
         (op->address < ring + sizeof(struct uos_ioring) && ring < op->address + op->bytes))) {
        return UOS_EFAULT;
    }
    if (!proc_user_range(p, op->address, op->bytes, reading)) { return UOS_EFAULT; }
    if (call == UOS_SYS_NUMBERED_FD) {
        if (op->handle >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
        struct numbered_fd fd = space->numbered[nospec_index(op->handle, UOS_NUMBERED_FD_MAX)];
        if ((fd.kind != FD_TCP && fd.kind != FD_UDP && fd.kind != FD_LOCAL) ||
            (fd.flags & (reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) {
            return UOS_EBADF;
        }
        if (fd.kind == FD_LOCAL) { return proc_local_fd_transfer(p, fd, op->address, op->bytes, reading, false); }
        return proc_socket_fd_transfer(p, fd, op->address, op->bytes, reading, false);
    }
    if (!reading && !(space->permissions & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    if (!kfile_regular(space->owner, op->handle)) { return UOS_EBADF; }
    unsigned char buffer[512];
    size_t count;
    if (!reading) { proc_user_copy(p, op->address, buffer, op->bytes, false); }
    enum fs_result result = reading ? kfile_pread(space->owner, op->handle, buffer, op->bytes, op->offset, &count)
                                    : kfile_pwrite(space->owner, op->handle, buffer, op->bytes, op->offset, &count);
    if (result != FS_OK) { return proc_file_error(result, true); }
    if (reading) { proc_user_copy(p, op->address, buffer, count, true); }
    return (int64_t)count;
}

static bool ring_ready(struct process *p, const struct uos_io_submission *op)
{
    struct process *space = proc_address_space(p);
    unsigned mask = UOS_EVENT_HANGUP | UOS_EVENT_ERROR | UOS_EVENT_WRITE_CLOSED;
    if (op->operation == UOS_IO_SPLICE) {
        if (op->handle >= UOS_NUMBERED_FD_MAX || op->file >= UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
        struct numbered_fd in = space->numbered[nospec_index(op->handle, UOS_NUMBERED_FD_MAX)],
                           out = space->numbered[nospec_index(op->file, UOS_NUMBERED_FD_MAX)];
        if ((in.flags & NUMBERED_NO_READ) || (out.flags & NUMBERED_NO_WRITE) ||
            (!!(in.flags & NUMBERED_PIPE) == !!(out.flags & NUMBERED_PIPE))) {
            return true;
        }
        unsigned read = proc_numbered_ready(space, (unsigned)op->handle, 0),
                 write = proc_numbered_ready(space, (unsigned)op->file, 0);
        return ((read | write) & mask) || ((read & UOS_EVENT_READ) && (write & UOS_EVENT_WRITE));
    }
    if (op->operation != UOS_IO_RECV && op->operation != UOS_IO_SEND && op->operation != UOS_IO_SENDFILE) {
        return true;
    }
    if (op->handle >= UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
    struct numbered_fd fd = space->numbered[nospec_index(op->handle, UOS_NUMBERED_FD_MAX)];
    bool receive = op->operation == UOS_IO_RECV;
    if ((fd.kind != FD_TCP && fd.kind != FD_UDP && fd.kind != FD_LOCAL) ||
        (fd.flags & (receive ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) {
        return true;
    }
    return (proc_numbered_ready(space, (unsigned)op->handle, 0) &
            (mask | (receive ? UOS_EVENT_READ : UOS_EVENT_WRITE))) != 0;
}

static bool ring_fd_replaced(struct process *p, const struct uos_io_submission *op)
{
    switch (op->operation) {
        case UOS_IO_SPLICE:
            if (proc_waited_fd_closed(p, op->file)) { return true; }
            /* fall through */
        case UOS_IO_RECV:
        case UOS_IO_SEND:
        case UOS_IO_SENDFILE: return proc_waited_fd_closed(p, op->handle);
        default: return false;
    }
}

int64_t proc_ring_submit(
    struct process *p, uint64_t address, unsigned minimum, bool *complete, struct uos_ioring *ring, int64_t cancel)
{
    if (!proc_user_range(p, address, sizeof(*ring), true)) { return UOS_EFAULT; }
    bool waiting = p->ring_pending && &p->ring_pending->ring == ring;
    if (waiting) {
        uint32_t indices[4];
        proc_user_copy(p, address, indices, sizeof(indices), false);
        /* Producers may append and consumers may reap. They cannot move the
         * kernel-owned indices while this batch owns the submission queue. */
        if (indices[0] != ring->sq_head || indices[3] != ring->cq_tail ||
            indices[1] - ring->sq_tail > UOS_IORING_ENTRIES || indices[1] - ring->sq_head > UOS_IORING_ENTRIES ||
            indices[2] - ring->cq_head > ring->cq_tail - ring->cq_head) {
            return UOS_ERROR;
        }
        ring->cq_head = indices[2];
    } else {
        proc_user_copy(p, address, ring, sizeof(*ring), false);
    }
    uint32_t pending = ring->sq_tail - ring->sq_head, ready = ring->cq_tail - ring->cq_head;
    if (pending > UOS_IORING_ENTRIES || ready > UOS_IORING_ENTRIES || (!waiting && pending + ready < minimum)) {
        return UOS_ERROR;
    }
    unsigned count = pending < UOS_IORING_ENTRIES - ready ? pending : UOS_IORING_ENTRIES - ready;
    if (!waiting) { ring->sq_tail = ring->sq_head + count; }
    unsigned submitted = 0;
    for (; submitted < count; ++submitted) {
        const struct uos_io_submission *op = &ring->submission[ring->sq_head % UOS_IORING_ENTRIES];
        int64_t result = cancel;
        if (!result && waiting && ring_fd_replaced(p, op)) { result = UOS_EBADF; }
        if (!result) {
            if (minimum && !ring_ready(p, op)) { break; }
            result = ring_operation(p, op, address);
            if (minimum && result == UOS_EAGAIN) { break; }
        }
        struct uos_io_completion done = {op->tag, result};
        ++ring->sq_head;
        unsigned index = ring->cq_tail++ % UOS_IORING_ENTRIES;
        proc_user_copy(
            p, address + offsetof(struct uos_ioring, completion) + index * sizeof(done), &done, sizeof(done), true);
    }
    proc_user_copy(p, address + offsetof(struct uos_ioring, sq_head), &ring->sq_head, sizeof(ring->sq_head), true);
    proc_user_copy(p, address + offsetof(struct uos_ioring, cq_tail), &ring->cq_tail, sizeof(ring->cq_tail), true);
    *complete = ready + submitted >= minimum || (waiting && ring->sq_head == ring->sq_tail);
    return submitted;
}

static bool
ring_pin_range(struct process *p, struct user_vm_io_pins *pins, uint64_t address, unsigned bytes, bool write)
{
    if (!bytes || !user_mmap_address(address)) { return true; }
    while (bytes) {
        uint64_t page = address & ~(PAGE_SIZE - 1);
        unsigned part = PAGE_SIZE - (unsigned)(address - page);
        if (part > bytes) { part = bytes; }
        if (!proc_user_range(p, address, part, write)) { return false; }
        unsigned i = 0;
        while (i < pins->count && pins->pages[i] != page) { ++i; }
        if (i == pins->count) {
            if (pins->count == sizeof(pins->pages) / sizeof(pins->pages[0])) { return false; }
            pins->pages[pins->count++] = page;
        }
        address += part;
        bytes -= part;
    }
    return true;
}

static int64_t ring_pin_batch(struct process *p, uint64_t address)
{
    struct pending_io_ring *pending = p->ring_pending;
    struct user_vm_io_pins *pins = &pending->pins;
    pending->vm = &proc_address_space(p)->vm;
    pins->ring_address = address;
    pins->next = pending->vm->io_pins;
    pending->vm->io_pins = pins;
    if (!ring_pin_range(p, pins, address, sizeof(pending->ring), true)) { return UOS_EFAULT; }
    const struct uos_ioring *ring = &pending->ring;
    for (uint32_t i = ring->sq_head; i != ring->sq_tail; ++i) {
        const struct uos_io_submission *op = &ring->submission[i % UOS_IORING_ENTRIES];
        if (op->operation != UOS_IO_PREAD && op->operation != UOS_IO_PWRITE && op->operation != UOS_IO_SEND &&
            op->operation != UOS_IO_RECV) {
            continue;
        }
        if (op->bytes > 512) { continue; }
        bool write = op->operation == UOS_IO_PREAD || op->operation == UOS_IO_RECV;
        if (!ring_pin_range(p, pins, op->address, op->bytes, write)) { return UOS_EFAULT; }
    }
    if (!pins->count) { return 0; }
    if (!proc_resize_charge(p, p->page_charge + pins->count)) {
        for (struct resource_group *g = p->group; g; g = g->parent) { ++g->io.pin_refusals; }
        return UOS_ENOMEM;
    }
    p->io_page_charge = pins->count;
    for (struct resource_group *g = p->group; g; g = g->parent) {
        g->io.pinned_pages += pins->count;
        if (g->io.peak_pinned_pages < g->io.pinned_pages) { g->io.peak_pinned_pages = g->io.pinned_pages; }
    }
    return 0;
}

int64_t proc_ioring_call(struct process *p, uint64_t address, bool setup, uint64_t minimum, uint64_t timeout)
{
    const struct process *space = proc_address_space(p);
    for (const struct user_vm_io_pins *pins = space->vm.io_pins; pins; pins = pins->next) {
        if (pins->ring_address == address) { return UOS_EBUSY; }
    }
    if (setup) {
        struct uos_ioring ring = {0};
        if (!proc_user_range(p, address, sizeof(ring), true)) { return UOS_EFAULT; }
        proc_user_copy(p, address, &ring, sizeof(ring), true);
        return UOS_IORING_ENTRIES;
    }
    if (minimum > UOS_IORING_ENTRIES || (minimum && timeout > UOS_WAIT_MAX_MS)) { return UOS_ERROR; }
    struct uos_ioring local;
    struct pending_io_ring *pending = minimum && timeout ? kcalloc(1, sizeof(*pending)) : NULL;
    if (minimum && timeout && !pending) { return UOS_ENOMEM; }
    struct uos_ioring *ring = pending ? &pending->ring : &local;
    bool complete = false;
    int64_t result = proc_ring_submit(p, address, (unsigned)minimum, &complete, ring, 0);
    if (result >= 0 && !complete) {
        if (!timeout && !proc_ready_signals(p)) { return UOS_EAGAIN; }
        if (pending) {
            p->ring_pending = pending;
            int64_t error = proc_ready_signals(p) ? UOS_EINTR : ring_pin_batch(p, address);
            if (!error && proc_wait_arm(p, POLL_WAIT, proc_wait_until(timeout))) {
                proc_remember_wait_fds(p);
                p->wait_address = address;
                p->ring_minimum = (unsigned)minimum;
                p->ring_completed = (unsigned)result;
                ++p->sleeps;
                return 0;
            }
            if (!error) { error = UOS_ERROR; }
            (void)proc_ring_submit(p, address, (unsigned)minimum, &complete, ring, error);
            proc_ring_drop(p);
            return error;
        }
        return UOS_EINTR;
    }
    (void)kfree(pending);
    return result;
}
