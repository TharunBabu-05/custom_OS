#include "../process/process_internal.h"

static int64_t udp_read_to_user(struct process *p, uint64_t handle, uint64_t address, size_t capacity)
{
    if (!proc_user_range(p, address, capacity, true)) { return UOS_EFAULT; }
    unsigned char buffer[UDP_IPV6_BYTES];
    int64_t result = udp_recv(p->owner, handle, buffer, capacity);
    if (result > 0) {
        proc_user_copy(p, address, buffer, (size_t)result, true);
        proc_zero(buffer, (size_t)result);
    }
    return result;
}

void proc_udp_complete(struct process *p, int64_t result)
{
    p->udp_handle = p->udp_address = p->udp_capacity = 0;
    ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)result;
    deadline_remove(&p->wake);
    proc_set_status(p, READY);
}

void proc_udp_wait_ready(struct process *p)
{
    int64_t result = udp_read_to_user(p, p->udp_handle, p->udp_address, p->udp_capacity);
    if (result != UOS_EAGAIN) { proc_udp_complete(p, result); }
}

static int64_t udp_call(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2),
             timeout = ARCH_SYSCALL_ARG(f, 3);
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_UDP_OPEN) {
        if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
        struct uos_udp_peer endpoint;
        if (!proc_user_range(p, a, sizeof(endpoint), false)) { return UOS_EFAULT; }
        proc_user_copy(p, a, &endpoint, sizeof(endpoint), false);
        if (b == UOS_UDP_LARGE) { return udp_open_large(p->owner, &endpoint); }
        return b == UOS_UDP_DNS ? udp_open_dns(p->owner, &endpoint) : udp_open(p->owner, &endpoint);
    }
    if (proc_numbered_socket_token(p, a, true)) { return UOS_EBADF; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_UDP_CLOSE) { return udp_close(p->owner, a); }
    if (c > udp_capacity(p->owner, a)) { return UOS_EMSGSIZE; }
    uint64_t hz = timer_frequency(), now = timer_ticks();
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_UDP_SEND) {
        if (!proc_user_range(p, b, (size_t)c, false)) { return UOS_EFAULT; }
        unsigned char buffer[UDP_IPV6_BYTES];
        proc_user_copy(p, b, buffer, (size_t)c, false);
        int64_t result = udp_send(p->owner, a, buffer, (size_t)c, proc_ticks_ms(now, hz));
        proc_zero(buffer, (size_t)c);
        if (result > 0) { network_worker_kick_all(); }
        return result;
    }
    if (timeout > UOS_UDP_MAX_WAIT_MS || (timeout && (!hz || hz > (UINT64_MAX - 999) / UOS_UDP_MAX_WAIT_MS))) {
        return UOS_ERROR;
    }
    int64_t result = udp_read_to_user(p, a, b, (size_t)c);
    if (result == UOS_EAGAIN && timeout) {
        if (!proc_wait_arm(p, UDP_WAIT, now + (hz * timeout + 999) / 1000)) { return UOS_ERROR; }
        p->udp_handle = a;
        p->udp_address = b;
        p->udp_capacity = (size_t)c;
    }
    return result;
}

static int64_t tcp_call(struct process *p, struct exception_frame *f)
{
    uint64_t handle = ARCH_SYSCALL_ARG(f, 0), address = ARCH_SYSCALL_ARG(f, 1), bytes = ARCH_SYSCALL_ARG(f, 2),
             call = ARCH_SYSCALL_NUMBER(f);
    if (call != UOS_SYS_TCP_LISTEN && call != UOS_SYS_TCP_OPEN && proc_numbered_socket_token(p, handle, false)) {
        return UOS_EBADF;
    }
    if (call == UOS_SYS_TCP_STATUS) { return tcp_status(p->owner, handle); }
    if (call == UOS_SYS_TCP_SHUTDOWN) { return tcp_shutdown_write(p->owner, handle); }
    if (call == UOS_SYS_TCP_LISTEN) {
        return handle && handle <= 65535 ? proc_service_listen(p, p->owner, (unsigned)handle, false, 0, 0) : UOS_ERROR;
    }
    if (call == UOS_SYS_TCP_ACCEPT) {
        proc_address_space(p)->net_server = true; /* task 597 */
        return tcp_accept(p->owner, handle);
    }
    if (call == UOS_SYS_TCP_OPEN) {
        struct uos_tcp_peer peer;
        if (!proc_user_range(p, handle, sizeof(peer), false)) { return UOS_EFAULT; }
        proc_user_copy(p, handle, &peer, sizeof(peer), false);
        proc_secmon(p, SECMON_NET, 0, SECMON_CONNECT, peer.port, NULL); /* task 597 */
        if (!proc_sandbox_tcp(p, &peer)) { return UOS_EACCES; }
        return tcp_open(p->owner, &peer, proc_ticks_ms(timer_ticks(), timer_frequency()));
    }
    if (call == UOS_SYS_TCP_CLOSE) {
        uint64_t now = proc_ticks_ms(timer_ticks(), timer_frequency());
        return address == UOS_TCP_CLOSE_ABORT ? tcp_abort(p->owner, handle, now) : tcp_close(p->owner, handle, now);
    }
    if (bytes > UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
    bool reading = call == UOS_SYS_TCP_READ;
    if (!proc_user_range(p, address, (size_t)bytes, reading)) { return UOS_EFAULT; }
    unsigned char data[UOS_TCP_MAX_BYTES];
    if (!reading) { proc_user_copy(p, address, data, (size_t)bytes, false); }
    int64_t r =
        reading ? tcp_read(p->owner, handle, data, (size_t)bytes) : tcp_write(p->owner, handle, data, (size_t)bytes);
    if (reading && r > 0) { proc_user_copy(p, address, data, (size_t)r, true); }
    if (!reading && r > 0) { network_worker_kick_all(); }
    proc_zero(data, reading ? (r > 0 ? (size_t)r : 0) : (size_t)bytes);
    return r;
}

static int64_t net_stats(struct process *p, uint64_t output, uint64_t bytes)
{
    struct uos_net_stats snapshot = {.version = UOS_NET_STATS_VERSION};
    if (bytes != sizeof(snapshot)) { return UOS_ERROR; }
    if (!proc_user_range(p, output, sizeof(snapshot), true)) { return UOS_EFAULT; }
    tcp_stats(&snapshot.tcp);
    udp_stats(&snapshot.udp);
    proc_user_copy(p, output, &snapshot, sizeof(snapshot), true);
    return 0;
}

static int64_t firewall_call(struct process *p, uint64_t op, uint64_t a, uint64_t b)
{
    if (p->uid || !(p->permissions & UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    struct uos_firewall_rule rule;
    switch (op) {
        case UOS_FW_ADD:
            if (!proc_user_range(p, a, sizeof(rule), false)) { return UOS_EFAULT; }
            proc_user_copy(p, a, &rule, sizeof(rule), false);
            return firewall_add(&rule) ? 0 : UOS_ERROR;
        case UOS_FW_REMOVE: return a <= UOS_FW_MAX && firewall_remove((unsigned)a) ? 0 : UOS_ENOENT;
        case UOS_FW_POLICY: return a <= UOS_FW_OUT && b <= 1 && firewall_policy((unsigned)a, b != 0) ? 0 : UOS_ERROR;
        case UOS_FW_PROFILE:
            if (a > 1 || b) { return UOS_ERROR; }
            firewall_profile(a != 0);
            return 0;
        case UOS_FW_CLEAR: firewall_clear(); return 0;
        case UOS_FW_INFO: {
            struct uos_firewall_info info;
            if (!proc_user_range(p, a, sizeof(info), true)) { return UOS_EFAULT; }
            firewall_info(&info);
            proc_user_copy(p, a, &info, sizeof(info), true);
            return 0;
        }
        case UOS_FW_GET:
            if (a > UOS_FW_MAX || !firewall_get((unsigned)a, &rule)) { return UOS_ENOENT; }
            if (!proc_user_range(p, b, sizeof(rule), true)) { return UOS_EFAULT; }
            proc_user_copy(p, b, &rule, sizeof(rule), true);
            return 0;
        default: return UOS_ERROR;
    }
}

static int64_t socket_info(struct process *p, uint64_t source, uint64_t handle, uint64_t output, uint64_t bytes)
{
    struct uos_socket_info snapshot;
    if ((source != UOS_EVENT_TCP && source != UOS_EVENT_UDP) || bytes != sizeof(snapshot)) { return UOS_ERROR; }
    if (proc_numbered_socket_token(p, handle, source == UOS_EVENT_UDP)) { return UOS_EBADF; }
    if (!proc_user_range(p, output, sizeof(snapshot), true)) { return UOS_EFAULT; }
    int64_t result = source == UOS_EVENT_TCP ? tcp_socket_info(p->owner, handle, &snapshot)
                                             : udp_socket_info(p->owner, handle, &snapshot);
    if (!result) { proc_user_copy(p, output, &snapshot, sizeof(snapshot), true); }
    return result;
}

static int64_t capture_call(struct process *p, uint64_t op, uint64_t address, uint64_t bytes)
{
    if (p->uid || p->thread_stack || !(p->permissions & UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    if (op == UOS_CAPTURE_START) {
        unsigned char code[PROBE_INSNS * 8];
        if (bytes > sizeof(code)) { return UOS_ERROR; }
        if (bytes && !proc_user_range(p, address, (size_t)bytes, false)) { return UOS_EFAULT; }
        if (bytes) { proc_user_copy(p, address, code, (size_t)bytes, false); }
        return packet_capture_start(p->owner, code, (size_t)bytes);
    }
    if (op == UOS_CAPTURE_STOP && !address && !bytes) { return packet_capture_stop(p->owner); }
    if (op != UOS_CAPTURE_READ || bytes != sizeof(struct uos_capture_record)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)bytes, true)) { return UOS_EFAULT; }
    struct uos_capture_record record;
    int64_t result = packet_capture_read(p->owner, &record);
    if (!result) { proc_user_copy(p, address, &record, sizeof(record), true); }
    return result;
}

int64_t syscall_net(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_CAPTURE: return capture_call(p, a, b, c);
        case UOS_SYS_IPV6_SOCKET: {
            if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
            struct uos_ipv6_peer peer;
            if (a > UOS_IPV6_TCP_LISTEN_DUAL) { return UOS_ERROR; }
            if (!proc_user_range(p, b, sizeof(peer), false)) { return UOS_EFAULT; }
            proc_user_copy(p, b, &peer, sizeof(peer), false);
            if (!peer.port) { return UOS_ERROR; }
#if defined(OUROS_PI5) || defined(OUROS_RPI_ZERO2W)
            return UOS_ENETDOWN;
#else
            /* A dual-stack listener is unbound (task 588). */
            if (a == UOS_IPV6_TCP_LISTEN_DUAL && proc_service_binding(p)) { return UOS_EACCES; }
            if (a == UOS_IPV6_TCP_LISTEN) {
                const struct tcp_binding *binding = proc_service_binding(p);
                if (binding) {
                    if (binding->family != 6 || !qemu_ipv6_bindable(binding->address)) { return UOS_EACCES; }
                    return proc_service_listen(p, p->owner, peer.port, true, 0, 0);
                }
            }
            return qemu_ipv6_socket(p->owner, (unsigned)a, &peer);
#endif
        }
        case UOS_SYS_NET_STATS: return net_stats(p, a, b);
        case UOS_SYS_FIREWALL:
            return p->namespaces.network ? UOS_EACCES : firewall_call(p, a, b, ARCH_SYSCALL_ARG(f, 2));
        case UOS_SYS_SOCKET_INFO: return socket_info(p, a, b, c, ARCH_SYSCALL_ARG(f, 3));
        default: return UOS_ERROR;
    }
}

int64_t syscall_net_async(struct process *p, struct exception_frame *f)
{
    if (ARCH_SYSCALL_NUMBER(f) >= UOS_SYS_UDP_OPEN && ARCH_SYSCALL_NUMBER(f) <= UOS_SYS_UDP_CLOSE) {
        return udp_call(p, f);
    }
    return tcp_call(p, f);
}
