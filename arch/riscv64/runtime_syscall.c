#include "runtime_internal.h"

/* Numbered TCP descriptors reach tcp_io and tcp_acquire directly, so both
 * check the network permission themselves. */
static int64_t tcp_io(struct app *p, uint64_t call, uint64_t token, uint64_t address, uint64_t size)
{
    if (p->policy.denied & UOS_ALLOW_NETWORK) { return UOS_EACCES; }
    uintptr_t owner = (uintptr_t)p;
    if (call == UOS_SYS_TCP_STATUS) { return tcp_status(owner, token); }
    ++rv_network_generation;
    if (call == UOS_SYS_TCP_SHUTDOWN) { return tcp_shutdown_write(owner, token); }
    if (call == UOS_SYS_TCP_CLOSE) { return tcp_close(owner, token, rv_time() / (timer_frequency() / 1000)); }
    if (size > UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
    char bytes[UOS_TCP_MAX_BYTES];
    if (call == UOS_SYS_TCP_WRITE) {
        if (size && !rv_copy_from_user(p, bytes, address, (size_t)size)) { return UOS_EFAULT; }
        return tcp_write(owner, token, bytes, (size_t)size);
    }
    int64_t ready = size ? rv_prepare_user_write(p, address, (size_t)size) : 0;
    if (ready < 0) { return ready; }
    int64_t received = tcp_read(owner, token, bytes, (size_t)size);
    return received <= 0 || rv_copy_to_user(p, address, bytes, (size_t)received) ? received : UOS_EFAULT;
}

static uint64_t *tcp_fd(struct app *p, uint64_t fd)
{ return fd >= RV_TCP_FD_FIRST && fd < UOS_NUMBERED_FD_MAX ? &p->tcp_fds[fd - RV_TCP_FD_FIRST] : NULL; }

static unsigned numbered_file(struct app *p, uint64_t fd)
{
    if (fd < RV_TCP_FD_FIRST || fd >= UOS_NUMBERED_FD_MAX) { return 0; }
    for (unsigned i = 0; i < HANDLES; ++i) {
        if (p->files[i].live && p->files[i].numbered == fd) { return i + 1; }
    }
    return 0;
}

static int64_t rv_vm_map_file(
    struct app *p, uint64_t base, uint64_t bytes, uint64_t prot, uint64_t flags, uint64_t handle, uint64_t offset)
{
    if (!bytes || bytes > 16 * RV_PAGE || offset % RV_PAGE || offset > UINT32_MAX || prot != UOS_READ ||
        (flags & ~(uint64_t)UOS_MAP_NUMBERED) != UOS_MAP_PRIVATE) {
        return UOS_ERROR;
    }
    if (flags & UOS_MAP_NUMBERED) { handle = numbered_file(p, handle); }
    if (!handle || handle > HANDLES || !p->files[handle - 1].live) { return UOS_EBADF; }
    struct file file = p->files[handle - 1];
    if (!(file.flags & UOS_READ)) { return UOS_EACCES; }
    if (offset >= file.size || bytes > file.size - offset) { return UOS_ERROR; }
    uint64_t length = (bytes + RV_PAGE - 1) & ~(uint64_t)(RV_PAGE - 1);
    file.offset = (size_t)offset;
    int64_t address = rv_vm_map(p, base, length, UOS_READ, UOS_MAP_ANON | UOS_MAP_PRIVATE);
    if (address < 0) { return address; }
    unsigned first = (unsigned)(((uint64_t)address - RV_USER_CODE) / RV_PAGE);
    for (unsigned i = 0; bytes; ++i) {
        size_t wanted = bytes < RV_PAGE ? (size_t)bytes : RV_PAGE;
        int64_t got = rv_file_read(&file, (void *)(uintptr_t)rv_slot_pa(p, first + i), wanted);
        if (got != (int64_t)wanted) {
            (void)rv_vm_unmap(p, (uint64_t)address, length, false);
            return got < 0 ? got : rv_data_error(FS_IO);
        }
        bytes -= wanted;
    }
    rv_find_region(p, (uint64_t)address, 0)->file = true;
    return address;
}

static unsigned free_numbered_slot(struct app *p)
{
    for (unsigned fd = RV_TCP_FD_FIRST; fd < UOS_NUMBERED_FD_MAX; ++fd) {
        if (!*tcp_fd(p, fd) && !numbered_file(p, fd)) { return fd; }
    }
    return 0;
}

static int64_t record_call(struct app *p, unsigned handle, uint64_t address)
{
    struct uos_file_lock request;
    if (!rv_copy_from_user(p, &request, address, sizeof(request))) { return UOS_EFAULT; }
    int64_t result;
    if (p->record_interrupted) {
        result = UOS_EINTR;
    } else if (p->record_until && rv_time() >= p->record_until) {
        result = UOS_ETIMEDOUT;
    } else {
        result = record_apply(&rv_file_records, (uintptr_t)p, p->files[handle - 1].record_inode, &request);
    }
    if (result == UOS_EAGAIN && request.timeout_ms) {
        if (!p->record_until) { p->record_until = rv_time() + request.timeout_ms * (timer_frequency() / 1000); }
        p->pipe_wait = PIPE_RECORD_WAIT;
        return result;
    }
    p->record_until = 0;
    p->record_interrupted = false;
    return result;
}

static int64_t tcp_acquire(struct app *p, uint64_t call, uint64_t arg, bool numbered)
{
    if (p->policy.denied & UOS_ALLOW_NETWORK) { return UOS_EACCES; }
    unsigned fd = numbered ? free_numbered_slot(p) : 0;
    if (numbered && !fd) { return UOS_ENOSPC; }
    int64_t token;
    uintptr_t owner = (uintptr_t)p;
    if (call == UOS_SYS_TCP_OPEN) {
        struct uos_tcp_peer peer;
        if (!rv_copy_from_user(p, &peer, arg, sizeof(peer))) { return UOS_EFAULT; }
        token = tcp_open(owner, &peer, rv_time() / (timer_frequency() / 1000));
    } else if (call == UOS_SYS_TCP_LISTEN) {
        if (!arg || arg > UINT16_MAX) { return UOS_ERROR; }
        token = tcp_listen(owner, (uint16_t)arg);
    } else {
        if (numbered) {
            uint64_t *listener = tcp_fd(p, arg);
            if (!listener || !*listener) { return UOS_EBADF; }
            arg = *listener;
        }
        token = tcp_accept(owner, arg);
    }
    if (token >= 0) { ++rv_network_generation; }
    if (!numbered || token < 0) { return token; }
    *tcp_fd(p, fd) = (uint64_t)token;
    return fd;
}

static unsigned tcp_events(struct app *p, uint64_t token, unsigned interest)
{
    unsigned mask = interest | UOS_EVENT_HANGUP | UOS_EVENT_ERROR;
    if (interest & UOS_EVENT_WRITE) { mask |= UOS_EVENT_WRITE_CLOSED; }
    return tcp_ready((uintptr_t)p, token) & mask;
}

static unsigned descriptor_events(struct app *p, uint64_t fd, uint64_t token, unsigned interest)
{
    unsigned handle = numbered_file(p, fd);
    if (handle) {
        unsigned flags = p->files[handle - 1].flags;
        return interest & ((flags & UOS_READ ? UOS_EVENT_READ : 0) | (flags & UOS_WRITE ? UOS_EVENT_WRITE : 0));
    }
    unsigned invalid = (interest & UOS_EVENT_INVALID) ? UOS_EVENT_INVALID : UOS_EVENT_ERROR;
    if (fd < 3 && (p->closed_streams & (1u << (unsigned)fd))) { return invalid; }
    if (!fd && p->streaming) {
        if (p->input_file) { return interest & UOS_EVENT_READ; }
        if (p->reader) {
            unsigned ready = p->reader->used || p->reader->writer_closed ? UOS_EVENT_READ : 0;
            return (ready & interest) | (p->reader->writer_closed ? UOS_EVENT_HANGUP : 0);
        }
    }
    if (fd == 1 && p->writer) {
        if (p->writer->reader_closed) { return UOS_EVENT_HANGUP | UOS_EVENT_ERROR; }
        return p->writer->used < PIPE_BYTES ? interest & UOS_EVENT_WRITE : 0;
    }
    if (fd == 1 || fd == 2) { return interest & UOS_EVENT_WRITE; }
    return token ? tcp_events(p, token, interest) : (!fd && (interest & UOS_EVENT_INVALID)) ? 0 : invalid;
}

static int64_t network_wait(struct app *p, uint64_t address, uint64_t count, uint64_t ms, uint64_t flags)
{
    bool poll = flags == UOS_EVENT_POLL;
    if ((!poll && flags) || !count || count > (poll ? UOS_NUMBERED_FD_MAX : UOS_EVENT_MAX) || ms > UOS_WAIT_MAX_MS) {
        return UOS_ERROR;
    }
    union {
        struct uos_event events[UOS_EVENT_MAX];
        struct uos_poll_fd fds[UOS_NUMBERED_FD_MAX];
    } input;
    uint64_t tokens[UOS_NUMBERED_FD_MAX];
    size_t bytes = count * (poll ? sizeof(input.fds[0]) : sizeof(input.events[0]));
    int64_t writable = rv_prepare_user_write(p, address, bytes);
    if (writable < 0) { return writable; }
    if (!rv_copy_from_user(p, &input, address, bytes)) { return UOS_EFAULT; }
    for (unsigned i = 0; i < count; ++i) {
        if (poll) {
            struct uos_poll_fd *row = &input.fds[i];
            if (row->flags || row->reserved || row->cursor ||
                (row->events & ~(UOS_EVENT_READ | UOS_EVENT_WRITE | UOS_EVENT_FIN_ACK | UOS_EVENT_INVALID))) {
                return UOS_ERROR;
            }
            uint64_t *token = row->fd >= 0 ? tcp_fd(p, (unsigned)row->fd) : NULL;
            tokens[i] = token ? *token : 0;
        } else {
            struct uos_event *row = &input.events[i];
            if (!row->events || (row->events & ~(UOS_EVENT_READ | UOS_EVENT_WRITE | UOS_EVENT_FIN_ACK))) {
                return UOS_ERROR;
            }
            if (row->source == UOS_EVENT_TCP) {
                tokens[i] = row->object;
            } else if (row->source == UOS_EVENT_FD) {
                uint64_t *token = tcp_fd(p, row->object);
                tokens[i] = token ? *token : 0;
            } else {
                return UOS_ERROR;
            }
        }
    }
    uint64_t deadline = p->network_until ? p->network_until : rv_time() + ms * (timer_frequency() / 1000);
    for (;;) {
        unsigned irqs = rv_net_interrupts();
        rv_net_poll();
        unsigned ready = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (poll) {
                struct uos_poll_fd *row = &input.fds[i];
                row->revents =
                    row->fd < 0 ? 0 : (uint16_t)descriptor_events(p, (unsigned)row->fd, tokens[i], row->events);
                ready += row->revents != 0;
            } else {
                struct uos_event *row = &input.events[i];
                row->revents =
                    (uint16_t)(row->source == UOS_EVENT_FD ? descriptor_events(p, row->object, tokens[i], row->events)
                                                           : tcp_events(p, tokens[i], row->events));
                ready += row->revents != 0;
            }
        }
        uint64_t now = rv_time();
        if (ready || now >= deadline) {
            p->network_until = 0;
            return rv_copy_to_user(p, address, &input, bytes) ? (int64_t)ready : UOS_EFAULT;
        }
        if (now >= p->deadline) {
            p->network_until = 0;
            return UOS_EINTR;
        }
        uint64_t next = rv_net_deadline();
        if (deadline < next) { next = deadline; }
        if (p->deadline < next) { next = p->deadline; }
        if (p->streaming) {
            p->network_until = deadline;
            p->network_next = next;
            p->network_irqs = irqs;
            p->network_generation = rv_network_generation;
            p->pipe_wait = PIPE_NET_WAIT;
            return UOS_EAGAIN;
        }
        if (next > now) {
            ++rv_network_parks;
            rv_wait_irq(next);
            rv_set_deadline(p->deadline);
        }
    }
}

/* UOS_SYS_POLICY_RESTRICT with the shared rules (syscall_policy.h). */
static int64_t policy_restrict(struct app *p, uint64_t a, uint64_t b, uint64_t c)
{
    struct syscall_policy next = p->policy;
    unsigned lost = 0;
    int64_t result;
    if (a == UOS_POLICY_FILTER) {
        if (!syscall_filter_size_valid(c)) { return UOS_ERROR; }
        struct uos_syscall_filter update;
        memset(&update, 0, sizeof(update));
        if (!rv_copy_from_user(p, &update, b, (size_t)c)) { return UOS_EFAULT; }
        result = syscall_filter_merge(&next.filter, &update);
    } else {
        result = syscall_policy_restrict(&next, a, &lost);
    }
    if (result) { return result; }
    /* Revoke handles that would keep a dropped permission. */
    if (lost & UOS_ALLOW_NETWORK) {
        udp_close_owner((uintptr_t)p);
        tcp_close_owner((uintptr_t)p, rv_time() / (timer_frequency() / 1000));
        memset(p->tcp_fds, 0, sizeof(p->tcp_fds));
        ++rv_network_generation;
    }
    if (lost & UOS_ALLOW_FILE_WRITE) {
        for (unsigned i = 0; i < HANDLES; ++i) {
            if (p->files[i].live && p->files[i].writable) { (void)rv_close_file(p, &p->files[i]); }
        }
    }
    p->policy = next;
    return 0;
}

static void refresh_wait_child(struct app *p)
{
    if (p->child_pending && rv_time() >= (p + 1)->record_until) { rv_resume_record_child(p, false); }
}

static int64_t rv_waitpid(struct app *p, uint64_t pid, uint64_t address, uint64_t options)
{
    if (options > UOS_WNOHANG || (!pid || (pid > INT64_MAX && pid != UINT64_MAX))) { return UOS_ERROR; }
    if (address && !rv_check_user_range(p, address, sizeof(int), USER_R | USER_W)) { return UOS_EFAULT; }
    if (!p->child || (pid != p->child && pid != UINT64_MAX)) { return UOS_ECHILD; }
    if (options & UOS_WNOHANG) {
        refresh_wait_child(p);
        if (p->child_pending) { return 0; }
    } else {
        rv_resume_record_child(p, true);
    }
    int status = p->child_fault.fault.reason == UOS_STOP_FAULT ? UOS_SIGSEGV : (p->child_status & 255) << 8;
    if (address && !rv_copy_to_user(p, address, &status, sizeof(status))) { return UOS_EFAULT; }
    int64_t collected = (int64_t)p->child;
    p->child = 0;
    return collected;
}

int64_t rv_syscall(struct app *p, struct exception_frame *frame)
{
    uint64_t *regs = frame->regs;
    uint64_t a = regs[RV_A0], b = regs[RV_A1], c = regs[RV_A2], d = regs[RV_A3], call = regs[RV_A7];
    char path[RAMFS_PATH_MAX];
    /* Recursive numbered-descriptor calls (for example NFD_WRITE as
     * WRITE_FILE) come back through here, so check permissions here too. */
    const uint64_t args[6] = {a, b, c, d, regs[RV_A4], regs[RV_A5]};
    if (syscall_policy_required(call, args, p->output != NULL || p->staged_output != NULL) & p->policy.denied) {
        return UOS_EACCES;
    }
    switch (call) {
        case UOS_SYS_POLICY_GET:
            if (!a) { return syscall_policy_allowed(&p->policy); }
            return a == p->child && p->child_pending ? (int64_t)syscall_policy_allowed(&(p + 1)->policy) : UOS_ECHILD;
        case UOS_SYS_POLICY_RESTRICT: return policy_restrict(p, a, b, c);
        case UOS_SYS_SYSTEM_STATS: {
            if (c != UOS_STATS_ABI_CAPS) { return UOS_ERROR; }
            char text[SDK_CAPS_TEXT_MAX];
            size_t bytes = sdk_abi_report(text, rv_v7_volume.inode_count != 0);
            if (b <= bytes) { return UOS_ENOSPC; }
            return rv_copy_to_user(p, a, text, bytes + 1) ? (int64_t)bytes : UOS_EFAULT;
        }
        case UOS_SYS_WRITE: {
            if (p->closed_streams & (1u << 1)) { return UOS_EBADF; }
            char text[4096];
            if (b > sizeof(text)) { return UOS_EFAULT; }
            if (!b) { return 0; }
            if (!rv_copy_from_user(p, text, a, (size_t)b)) { return UOS_EFAULT; }
            if (p->writer) { return rv_pipe_write(p, text, (size_t)b); }
            if (p->staged_output) { return rv_stream_pipe_output(p->staged_output, text, (size_t)b); }
            if (p->output) {
                if (b > DATA_V5_FILE_BYTES - p->output_size) {
                    p->output_full = true;
                    return UOS_ENOSPC;
                }
                memcpy(p->output + p->output_size, text, (size_t)b);
                p->output_size += (size_t)b;
                return (int64_t)b;
            }
            rv_write(text, (size_t)b);
            return (int64_t)b;
        }
        case UOS_SYS_STDIN: {
            if (p->closed_streams & 1u) { return UOS_EBADF; }
            if (b > 512) { return UOS_ERROR; }
            if ((!p->reader && !p->input_file) || !b) { return 0; }
            char out[512];
            int64_t got = p->reader ? rv_pipe_read(p, out, (size_t)b)
                                    : rv_file_read(&p->files[p->input_file - 1], out, (size_t)b);
            if (got > 0 && !rv_copy_to_user(p, a, out, (size_t)got)) { return UOS_EFAULT; }
            if (got == 0 && !rv_check_user_range(p, a, (size_t)b, USER_W)) { return UOS_EFAULT; }
            return got;
        }
        case UOS_SYS_PIPE_RUN:
        case UOS_SYS_PIPE_APPEND: return rv_pipeline_syscall(p, regs, false);
        case UOS_SYS_PIPE_CHAIN: return rv_pipeline_syscall(p, regs, true);
        case UOS_SYS_UDP_OPEN: {
            struct uos_udp_peer peer;
            if (!rv_copy_from_user(p, &peer, a, sizeof(peer))) { return UOS_EFAULT; }
            return udp_open((uintptr_t)p, &peer);
        }
        case UOS_SYS_UDP_SEND: {
            if (c > UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
            uint8_t buf[UOS_UDP_MAX_BYTES];
            if (c && !rv_copy_from_user(p, buf, b, (size_t)c)) { return UOS_EFAULT; }
            int64_t bytes =
                udp_send((uintptr_t)p, a, c ? buf : NULL, (size_t)c, rv_time() / (timer_frequency() / 1000));
            if (bytes >= 0) { rv_net_poll(); }
            return bytes;
        }
        case UOS_SYS_UDP_RECV: {
            if (c > UOS_UDP_MAX_BYTES || d > UOS_UDP_MAX_WAIT_MS) { return UOS_ERROR; }
            uint8_t buf[UOS_UDP_MAX_BYTES];
            uint64_t end = rv_time() + d * (timer_frequency() / 1000);
            if (end > p->deadline) { end = p->deadline; }
            for (;;) {
                rv_net_poll();
                int64_t bytes = udp_recv((uintptr_t)p, a, c ? buf : NULL, (size_t)c);
                if (bytes >= 0) {
                    if (bytes > 0 && !rv_copy_to_user(p, b, buf, (size_t)bytes)) { return UOS_EFAULT; }
                    return bytes;
                }
                if (bytes != UOS_EAGAIN || !d) { return bytes; }
                if (rv_time() >= end) { return UOS_ETIMEDOUT; }
            }
        }
        case UOS_SYS_UDP_CLOSE: return udp_close((uintptr_t)p, a);
        case UOS_SYS_TCP_OPEN:
        case UOS_SYS_TCP_LISTEN:
        case UOS_SYS_TCP_ACCEPT: rv_net_poll(); return tcp_acquire(p, call, a, false);
        case UOS_SYS_TCP_STATUS:
        case UOS_SYS_TCP_READ:
        case UOS_SYS_TCP_WRITE:
        case UOS_SYS_TCP_CLOSE:
        case UOS_SYS_TCP_SHUTDOWN: rv_net_poll(); return tcp_io(p, call, a, b, c);
        case UOS_SYS_EVENT_WAIT: return network_wait(p, a, b, c, d);
        case UOS_SYS_RANDOM: {
            uint8_t sample[UOS_RANDOM_MAX];
            if (!b || b > sizeof(sample)) { return UOS_ERROR; }
            int64_t result = rv_prepare_user_write(p, a, (size_t)b);
            if (result < 0) { return result; }
            if (virtio_rng_read(sample, (size_t)b) != BLOCK_OK) { return UOS_ERROR; }
            result = rv_copy_to_user(p, a, sample, (size_t)b) ? 0 : UOS_EFAULT;
            crypto_wipe(sample, sizeof(sample));
            return result;
        }
        case UOS_SYS_UTC_TIME: {
            struct uos_utc_time time = {.unix_seconds = rv_utc_seconds()};
            if (!time.unix_seconds) { return UOS_ENOTIME; }
            return rv_copy_to_user(p, a, &time, sizeof(time)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_TIME_MS: return (int64_t)(rv_time() / (timer_frequency() / 1000));
        case UOS_SYS_TIME_US: return (int64_t)(rv_time() / (timer_frequency() / 1000000));
        case UOS_SYS_ARGC: return p->args.count;
        case UOS_SYS_ARG: {
            if (a >= p->args.count) { return UOS_ERROR; }
            const char *arg = p->args.bytes + p->args.offset[a];
            size_t len = 0;
            while (arg[len]) { ++len; }
            if (c <= len) { return UOS_EFAULT; }
            return rv_copy_to_user(p, b, arg, len + 1) ? (int64_t)len : UOS_EFAULT;
        }
        case UOS_SYS_GETCWD: {
            if (p->cwd == BOOT_CWD) {
                memcpy(path, "/boot", 6);
            } else if (p->cwd == DATA_CWD) {
                memcpy(path, "/data", 6);
                if (!rv_equals(p->data_cwd, "/")) { memcpy(path + 5, p->data_cwd, rv_text_length(p->data_cwd) + 1); }
            } else if (ramfs_pwd(p->cwd, path, sizeof(path)) != FS_OK) {
                return UOS_ERROR;
            }
            size_t length = 0;
            while (path[length]) { ++length; }
            if (b <= length) { return UOS_EFAULT; }
            return rv_copy_to_user(p, a, path, length + 1) ? (int64_t)length : UOS_EFAULT;
        }
        case UOS_SYS_READLINE:
        case UOS_SYS_READLINE_EDIT: {
            char line[512];
            if (p->reader || p->input_file) { return UOS_EOF; }
            if (!b || b > sizeof(line)) { return UOS_EFAULT; }
            int64_t ready = rv_prepare_user_write(p, a, (size_t)b);
            if (ready < 0) { return ready; }
            int64_t r = rv_read_line(p, line, (size_t)b);
            if (r >= 0 && !rv_copy_to_user(p, a, line, (size_t)r + 1)) { return UOS_EFAULT; }
            return r;
        }
        case UOS_SYS_READKEY: {
            if (a > UOS_KEY_TIMEOUT_MAX_MS) { return UOS_ERROR; }
            if (p->reader || p->input_file) { return UOS_EAGAIN; }
            uint64_t end = rv_time() + a * (timer_frequency() / 1000);
            if (end > p->deadline) { end = p->deadline; }
            for (;;) {
                rv_net_poll();
                unsigned char key = 0;
                if (rv_console_poll(&key)) { return key; }
                if (rv_time() >= p->deadline) { return UOS_EINTR; }
                if (!a) { return UOS_EAGAIN; }
                if (rv_time() >= end) { return UOS_ETIMEDOUT; }
            }
        }
        case UOS_SYS_TERMINAL:
            if (a == UOS_TERMINAL_GET_MODE) { return UOS_TTY_DEFAULT; }
            if (a == UOS_TERMINAL_SET_MODE) { return 0; }
            return UOS_ENOTTY;
        case UOS_SYS_NUMBERED_FD: {
            enum { RV_HV_FD = 3 };
            if (a == UOS_NFD_TCP_OPEN || a == UOS_NFD_TCP_LISTEN || a == UOS_NFD_TCP_ACCEPT) {
                rv_net_poll();
                uint64_t operation = a == UOS_NFD_TCP_OPEN ? UOS_SYS_TCP_OPEN
                    : a == UOS_NFD_TCP_LISTEN              ? UOS_SYS_TCP_LISTEN
                                                           : UOS_SYS_TCP_ACCEPT;
                return tcp_acquire(p, operation, b, true);
            }
            uint64_t *socket = tcp_fd(p, b);
            if (socket && *socket) {
                rv_net_poll();
                if (a == UOS_NFD_READ || a == UOS_NFD_WRITE || a == UOS_NFD_TCP_SHUTDOWN) {
                    uint64_t operation = a == UOS_NFD_READ ? UOS_SYS_TCP_READ
                        : a == UOS_NFD_WRITE               ? UOS_SYS_TCP_WRITE
                                                           : UOS_SYS_TCP_SHUTDOWN;
                    return tcp_io(p, operation, *socket, c, d);
                }
                if (a == UOS_NFD_CLOSE) {
                    int64_t result = tcp_io(p, UOS_SYS_TCP_CLOSE, *socket, 0, 0);
                    if (!result) { *socket = 0; }
                    return result;
                }
            }
            if (b < 3 && (a == UOS_NFD_READ || a == UOS_NFD_WRITE || a == UOS_NFD_CLOSE) &&
                (p->closed_streams & (1u << (unsigned)b))) {
                return UOS_EBADF;
            }
            if (a == UOS_NFD_CLOSE && b < 3 && p->streaming) {
                p->closed_streams |= 1u << (unsigned)b;
                if (!b && p->reader) { p->reader->reader_closed = true; }
                if (b == 1 && p->writer) { p->writer->writer_closed = true; }
                ++rv_network_generation;
                return 0;
            }
            if (a == UOS_NFD_WRITE && (b == 1 || b == 2)) {
                char text[4096];
                if (d > sizeof(text)) { return UOS_EFAULT; }
                if (!d) { return 0; }
                if (!rv_copy_from_user(p, text, c, (size_t)d)) { return UOS_EFAULT; }
                if (b == 1 && p->writer) { return rv_pipe_write(p, text, (size_t)d); }
                if (b == 1 && p->staged_output) { return rv_stream_pipe_output(p->staged_output, text, (size_t)d); }
                if (b == 1 && p->output) {
                    if (d > DATA_V5_FILE_BYTES - p->output_size) {
                        p->output_full = true;
                        return UOS_ENOSPC;
                    }
                    memcpy(p->output + p->output_size, text, (size_t)d);
                    p->output_size += (size_t)d;
                    return (int64_t)d;
                }
                rv_write(text, (size_t)d);
                return (int64_t)d;
            }
            if (a == UOS_NFD_READ && !b && p->streaming) {
                char text[512];
                if (d > sizeof(text)) { return UOS_ERROR; }
                if (!d) { return 0; }
                int64_t writable = rv_prepare_user_write(p, c, (size_t)d);
                if (writable < 0) { return writable; }
                int64_t result = p->reader ? rv_pipe_read(p, text, (size_t)d)
                    : p->input_file        ? rv_file_read(&p->files[p->input_file - 1], text, (size_t)d)
                                           : 0;
                return result > 0 && !rv_copy_to_user(p, c, text, (size_t)result) ? UOS_EFAULT : result;
            }
            if (a == UOS_NFD_OPEN) {
                if (d > UINT32_MAX || !rv_path_copy(p, b, c, path)) { return UOS_ERROR; }
                if (rv_equals(path, "/dev/ourhv")) {
                    if ((d & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_CLOEXEC)) || !rv_hv_available()) {
                        return UOS_ERROR;
                    }
                    if (p->hv_fd) { return UOS_EBUSY; }
                    p->hv_fd = true;
                    return RV_HV_FD;
                }
                if ((d & UOS_WRITE) && (p->policy.denied & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
                unsigned fd = free_numbered_slot(p);
                if (!fd) { return UOS_ENOSPC; }
                int64_t handle = rv_open_file(p, path, (unsigned)d);
                if (handle < 0) { return handle; }
                struct file *file = &p->files[handle - 1];
                file->numbered = fd;
                if (file->v7 && ourfs_v7_file_id(&rv_v7_volume, file->path, &file->record_inode) != FS_OK) {
                    (void)rv_close_file(p, file);
                    return UOS_ERROR;
                }
                return fd;
            }
            unsigned handle = numbered_file(p, b);
            if (handle && a == UOS_NFD_LOCK) {
                int64_t result = record_call(p, handle, c);
                if (!result) { rv_resume_record_child(p, false); }
                return result;
            }
            if (handle) {
                struct exception_frame native_frame = {0};
                uint64_t *native = native_frame.regs;
                native[RV_A0] = handle;
                native[RV_A1] = c;
                native[RV_A2] = d;
                switch (a) {
                    case UOS_NFD_READ: native[RV_A7] = UOS_SYS_READ; break;
                    case UOS_NFD_WRITE: native[RV_A7] = UOS_SYS_WRITE_FILE; break;
                    case UOS_NFD_CLOSE: native[RV_A7] = UOS_SYS_CLOSE; break;
                    case UOS_NFD_SEEK: native[RV_A7] = UOS_SYS_SEEK; break;
                    case UOS_NFD_SYNC: native[RV_A7] = UOS_SYS_SYNC; break;
                    case UOS_NFD_FSTAT:
                        if (d) { return UOS_ERROR; }
                        native[RV_A7] = UOS_SYS_FSTAT;
                        break;
                    default: return UOS_ERROR;
                }
                return rv_syscall(p, &native_frame);
            }
            if (a == UOS_NFD_CLOSE) {
                if (b != RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
                p->hv_fd = false;
                rv_hv_owner_close((uintptr_t)p);
                return 0;
            }
            if (a == UOS_NFD_IOCTL) {
                uint64_t size = regs[RV_A3 + 1];
                if (b != RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
                uint8_t copy[424];
                if (size > sizeof(copy)) { return UOS_ERROR; }
                if (size && !rv_copy_from_user(p, copy, d, (size_t)size)) { return UOS_EFAULT; }
                rv_set_deadline(UINT64_MAX);
                int64_t r = rv_hv_ioctl((uintptr_t)p, (unsigned)c, copy, (size_t)size);
                rv_set_deadline(p->deadline);
                if (!r && size && !rv_copy_to_user(p, d, copy, (size_t)size)) { return UOS_EFAULT; }
                return r;
            }
            if (a == UOS_NFD_READ || a == UOS_NFD_WRITE || a == UOS_NFD_TCP_SHUTDOWN || a == UOS_NFD_FSTAT) {
                return UOS_EBADF;
            }
            return UOS_ERROR;
        }
        case UOS_SYS_ALLOC_PAGES:
            if (!a || a > 16) { return UOS_ERROR; }
            return rv_vm_map(p, 0, a * RV_PAGE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE);
        case UOS_SYS_FREE_PAGES: return rv_vm_unmap(p, a, 0, true);
        case UOS_SYS_RESIZE_PAGES: return rv_vm_resize(p, a, b);
        case UOS_SYS_MMAP:
            return d & UOS_MAP_ANON ? rv_vm_map(p, a, b, c, d) : rv_vm_map_file(p, a, b, c, d, regs[14], regs[15]);
        case UOS_SYS_MSYNC:
            if (!b || a % RV_PAGE || b % RV_PAGE || b > UINT64_MAX - a) { return UOS_ERROR; }
            for (unsigned i = 0; i < RV_REGION_MAX; ++i) {
                const struct rv_region *r = &p->regions[i];
                if (r->used && a >= r->base && a + b <= r->base + (uint64_t)r->pages * RV_PAGE) { return 0; }
            }
            return UOS_ENOENT;
        case UOS_SYS_MUNMAP: return rv_vm_unmap(p, a, b, false);
        case UOS_SYS_MPROTECT: return rv_vm_protect(p, a, b, c);
        case UOS_SYS_FUTEX_WAIT:
        case UOS_SYS_FUTEX_WAKE: return rv_pi_call(p, a, b, call == UOS_SYS_FUTEX_WAKE);
        case UOS_SYS_SPAWN:
        case UOS_SYS_SPAWN_EX:
        case UOS_SYS_SPAWN_IO:
        case UOS_SYS_SPAWN_APPEND:
            if (a % _Alignof(struct app_args)) { return UOS_EFAULT; }
            return rv_spawn(
                p, a, b, call == UOS_SYS_SPAWN ? 0 : c,
                call == UOS_SYS_SPAWN_EX           ? d
                    : call == UOS_SYS_SPAWN_APPEND ? UOS_SPAWN_STDOUT_APPEND
                                                   : 0);
        case UOS_SYS_GETPID:
        case UOS_SYS_GETTID: return (int64_t)p->pid;
        case UOS_SYS_FORK: return rv_fork_app(p, frame, false);
        case UOS_SYS_CLONE:
            if (a || b || c || d || regs[RV_A4] != UOS_CLONE_NEWPID || regs[RV_A5]) { return UOS_ERROR; }
            return rv_fork_app(p, frame, true);
        case UOS_SYS_WAIT:
            if (!a || a != p->child) { return UOS_ECHILD; }
            rv_resume_record_child(p, true);
            p->child = 0;
            return p->child_status;
        case UOS_SYS_WAITPID: return rv_waitpid(p, a, b, c);
        case UOS_SYS_CHILD_FAULT:
        case UOS_SYS_CHILD_CORE: {
            if (!a || a != p->child) { return UOS_ECHILD; }
            if (p->child_pending) { return UOS_EAGAIN; }
            struct uos_child_core core = p->child_fault;
            core.fault.pid = a;
            if (call == UOS_SYS_CHILD_CORE) {
                if (c != sizeof(core) || d) { return UOS_ERROR; }
                if (!core.version) { return UOS_ENOENT; }
                return rv_copy_to_user(p, b, &core, sizeof(core)) ? 0 : UOS_EFAULT;
            }
            if (!core.version) {
                core.fault.code = (uint32_t)p->child_status;
                core.fault.reason = p->child_status == 124 ? UOS_STOP_TIMEOUT : UOS_STOP_EXIT;
            }
            return rv_copy_to_user(p, b, &core.fault, sizeof(core.fault)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_CHILD_POLL: {
            if (!a || a != p->child) { return UOS_ECHILD; }
            refresh_wait_child(p);
            struct uos_child_info info = {
                .pid = a,
                .state = p->child_pending ? UOS_PROCESS_FILE_LOCK_WAIT : UOS_PROCESS_EXITED,
                .finished = !p->child_pending,
                .exit_code = p->child_status};
            return rv_copy_to_user(p, b, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_SIGNAL_SEND:
            if (!a || a != p->child || !p->child_pending) { return UOS_ECHILD; }
            if (b != UOS_SIGUSR1) { return UOS_ERROR; }
            (p + 1)->record_interrupted = true;
            rv_resume_record_child(p, false);
            return 0;
        case UOS_SYS_ENV_GET: {
            char name[5];
            if (b != 4 || !rv_copy_from_user(p, name, a, 4)) { return b != 4 ? UOS_ENOENT : UOS_EFAULT; }
            if (name[0] != 'P' || name[1] != 'A' || name[2] != 'T' || name[3] != 'H') { return UOS_ENOENT; }
            static const char search[] = "/boot";
            if (d < sizeof(search)) { return UOS_ENOSPC; }
            return rv_copy_to_user(p, c, search, sizeof(search)) ? (int64_t)(sizeof(search) - 1) : UOS_EFAULT;
        }
        case UOS_SYS_STAT:
        case UOS_SYS_READDIR: {
            bool stat = call == UOS_SYS_STAT;
            uint64_t address = stat ? c : d;
            struct uos_entry entry = {0};
            if (address % _Alignof(struct uos_entry) || !rv_path_copy(p, a, b, path)) { return UOS_EFAULT; }
            if (stat) {
                int64_t r = rv_stat_file(p, path, &entry);
                return r < 0 ? r : rv_copy_to_user(p, address, &entry, sizeof(entry)) ? r : UOS_EFAULT;
            }
            if (c >= UOS_DIRECTORY_ENTRIES) { return UOS_ERROR; }
            struct listing list = {.remaining = (unsigned)c};
            const char *fat = rv_boot_path(p, path);
            char relative[RAMFS_PATH_MAX];
            bool data = rv_data_route(p, path);
            if (data && !rv_data_path(p, path, relative)) { return UOS_ERROR; }
            enum fs_result r = data ? rv_data_list(relative, rv_list_ram, &list)
                : fat               ? fat32_list(&rv_boot_volume, fat, rv_list_boot, &list)
                                    : ramfs_list(p->cwd < 0 ? 0 : p->cwd, path, rv_list_ram, &list);
            if (r != FS_OK) { return UOS_ENOENT; }
            if (list.found && !rv_copy_to_user(p, address, &list.entry, sizeof(list.entry))) { return UOS_EFAULT; }
            return list.found;
        }
        case UOS_SYS_CHDIR:
            if (!rv_path_copy(p, a, b, path)) { return UOS_EFAULT; }
            if (rv_equals(path, "/boot") || rv_equals(path, "/boot/")) {
                p->cwd = BOOT_CWD;
                return 0;
            }
            if ((p->cwd == BOOT_CWD || (p->cwd == DATA_CWD && rv_equals(p->data_cwd, "/"))) && rv_equals(path, "..")) {
                p->cwd = 0;
                return 0;
            }
            if (rv_data_route(p, path)) {
                bool directory;
                uint64_t bytes;
                char relative[RAMFS_PATH_MAX];
                if (!rv_data_path(p, path, relative) || rv_text_length(relative) >= sizeof(path) - 5 ||
                    rv_data_stat(relative, &directory, &bytes) != FS_OK || !directory) {
                    return UOS_ENOENT;
                }
                memcpy(p->data_cwd, relative, rv_text_length(relative) + 1);
                p->cwd = DATA_CWD;
                return 0;
            }
            return ramfs_chdir(p->cwd < 0 ? 0 : p->cwd, path, &p->cwd) == FS_OK ? 0 : UOS_ENOENT;
        case UOS_SYS_OPEN: return rv_path_copy(p, a, b, path) ? rv_open_file(p, path, (unsigned)c) : UOS_EFAULT;
        case UOS_SYS_FSTAT: {
            if (!a || a > HANDLES || !p->files[a - 1].live) { return UOS_EBADF; }
            const struct file *f = &p->files[a - 1];
            struct uos_file_info info = {
                .bytes = f->size, .offset = f->offset, .flags = f->flags & (UOS_READ | UOS_WRITE)};
            return rv_copy_to_user(p, b, &info, sizeof(info)) ? 0 : UOS_EFAULT;
        }
        case UOS_SYS_CLOSE: {
            if (!a || a > HANDLES || !p->files[a - 1].live) { return UOS_EBADF; }
            int64_t result = rv_close_file(p, &p->files[a - 1]);
            rv_resume_record_child(p, false);
            return result;
        }
        case UOS_SYS_SEEK: {
            if (!a || a > HANDLES || !p->files[a - 1].live) { return UOS_EBADF; }
            struct file *file = &p->files[a - 1];
            if (c > UOS_SEEK_END) { return UOS_ERROR; }
            uint64_t base = c == UOS_SEEK_SET ? 0 : c == UOS_SEEK_CUR ? file->offset : file->size;
            uint64_t cap = file->writable && file->v7 ? ourfs_v7_write_limit(&rv_v7_volume) : file->size;
            uint64_t offset = base + b;
            if (offset > cap || ((int64_t)b >= 0 ? offset < base : offset > base)) { return UOS_ERROR; }
            file->offset = offset;
            return (int64_t)offset;
        }
        case UOS_SYS_READ:
        case UOS_SYS_PREAD: {
            if (!a || a > HANDLES || !p->files[a - 1].live) { return UOS_EBADF; }
            if (c > 4096) { return UOS_ERROR; }
            int64_t ready = rv_prepare_user_write(p, b, (size_t)c);
            if (ready < 0) { return ready; }
            uint8_t buf[4096];
            struct file *file = &p->files[a - 1];
            struct file positioned = *file;
            positioned.offset = d;
            int64_t r = rv_file_read(call == UOS_SYS_PREAD ? &positioned : file, buf, (size_t)c);
            if (r > 0 && !rv_copy_to_user(p, b, buf, (size_t)r)) { return UOS_EFAULT; }
            return r;
        }
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE: {
            if (!a || a > HANDLES || !p->files[a - 1].live) { return UOS_EBADF; }
            struct file *file = &p->files[a - 1];
            bool positioned = call == UOS_SYS_PWRITE;
            if (!file->writable || !(file->flags & UOS_WRITE)) { return UOS_EACCES; }
            if (c > 4096 || !rv_check_user_range(p, b, (size_t)c, USER_R)) { return UOS_EFAULT; }
            if (!c) { return 0; }
            if (file->v7) {
                bool directory;
                uint64_t size;
                enum fs_result stat = rv_data_stat(file->path, &directory, &size);
                if (stat != FS_OK || directory) { return stat == FS_OK ? UOS_ERROR : rv_data_error(stat); }
                size_t at = positioned ? d : (file->flags & UOS_APPEND) ? size : file->offset;
                size_t limit = ourfs_v7_write_limit(&rv_v7_volume);
                if (at > limit || c > limit - at) { return UOS_ENOSPC; }
                uint8_t buf[4096];
                if (!rv_copy_from_user(p, buf, b, (size_t)c)) { return UOS_EFAULT; }
                size_t end = at + (size_t)c;
                size_t new_size = size > end ? size : end;
                enum fs_result result = rv_v7_replace(file->path, new_size, at, buf, (size_t)c, true);
                if (result != FS_OK) { return rv_data_error(result); }
                if (!positioned) { file->offset = end; }
                file->size = new_size;
                return (int64_t)c;
            }
            size_t at = positioned ? d : (file->flags & UOS_APPEND) ? file->size : file->offset;
            if (at > file->capacity || c > file->capacity - at) { return UOS_ENOSPC; }
            if (!rv_copy_from_user(p, file->buf + at, b, (size_t)c)) { return UOS_EFAULT; }
            if (at > file->size) { memset(file->buf + file->size, 0, at - file->size); }
            size_t end = at + (size_t)c;
            if (!positioned) { file->offset = end; }
            if (end > file->size) { file->size = end; }
            return (int64_t)c;
        }
        case UOS_SYS_SYNC: return rv_data_error(rv_data_sync());
        case UOS_SYS_REPLACE:
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_RENAME: {
            if (!rv_path_copy(p, a, b, path)) { return UOS_EFAULT; }
            if (!rv_data_route(p, path) || !rv_data_writable()) { return UOS_EACCES; }
            char relative[RAMFS_PATH_MAX];
            if (!rv_data_path(p, path, relative)) { return UOS_ERROR; }
            if (call != UOS_SYS_MKDIR && rv_v7_path_busy(relative, true, call != UOS_SYS_REPLACE)) { return UOS_EBUSY; }
            if (call == UOS_SYS_MKDIR || call == UOS_SYS_REMOVE) {
                return rv_data_error(rv_data_namespace(call, relative, NULL, c != 0));
            }
            if (call == UOS_SYS_RENAME) {
                char other[RAMFS_PATH_MAX], target[RAMFS_PATH_MAX];
                if (!rv_path_copy(p, c, d, other)) { return UOS_EFAULT; }
                if (!rv_data_route(p, other)) { return UOS_EXDEV; }
                if (!rv_data_path(p, other, target)) { return UOS_ERROR; }
                if (rv_v7_path_busy(target, true, true)) { return UOS_EBUSY; }
                return rv_data_error(rv_data_namespace(call, relative, target, false));
            }
            uint8_t *payload = NULL;
            if (d > (rv_v7_volume.inode_count ? ourfs_v7_write_limit(&rv_v7_volume) : DATA_V5_FILE_BYTES)) {
                return UOS_EFAULT;
            }
            if (d && !rv_check_user_range(p, c, (size_t)d, USER_R)) { return UOS_EFAULT; }
            if (d) {
                payload = kmalloc((size_t)d);
                if (!payload) { return UOS_ENOMEM; }
                if (!rv_copy_from_user(p, payload, c, (size_t)d)) {
                    (void)kfree(payload);
                    return UOS_EFAULT;
                }
            }
            enum fs_result r = rv_data_replace(relative, payload ? (const char *)payload : "", (size_t)d);
            if (payload && !kfree(payload)) { rv_fail("RV64 replace buffer release"); }
            return r == FS_OK ? (int64_t)d : rv_data_error(r);
        }
        default: return UOS_ERROR;
    }
}
