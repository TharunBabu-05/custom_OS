#include "syscall_policy.h"
#include "nospec.h"

/* All three kernels share this table. The network check below uses one
 * number range, so pin its members: UDP open..close, then TCP open..close. */
_Static_assert(
    UOS_SYS_UDP_SEND == UOS_SYS_UDP_OPEN + 1 && UOS_SYS_UDP_RECV == UOS_SYS_UDP_OPEN + 2 &&
        UOS_SYS_UDP_CLOSE == UOS_SYS_UDP_OPEN + 3 && UOS_SYS_TCP_OPEN == UOS_SYS_UDP_OPEN + 4 &&
        UOS_SYS_TCP_STATUS == UOS_SYS_UDP_OPEN + 5 && UOS_SYS_TCP_WRITE == UOS_SYS_UDP_OPEN + 6 &&
        UOS_SYS_TCP_READ == UOS_SYS_UDP_OPEN + 7 && UOS_SYS_TCP_CLOSE == UOS_SYS_UDP_OPEN + 8,
    "UDP_OPEN..TCP_CLOSE must contain only the UDP and TCP socket calls");

unsigned syscall_policy_required(uint64_t call, const uint64_t args[6], bool stdout_file)
{
    if ((call >= UOS_SYS_UDP_OPEN && call <= UOS_SYS_TCP_CLOSE) || call == UOS_SYS_TCP_SHUTDOWN ||
        call == UOS_SYS_TCP_LISTEN || call == UOS_SYS_TCP_ACCEPT) {
        return UOS_ALLOW_NETWORK;
    }
    switch (call) {
        case UOS_SYS_NET_STATS:
        case UOS_SYS_SOCKET_INFO:
        case UOS_SYS_IPV6_SOCKET: return UOS_ALLOW_NETWORK;
        case UOS_SYS_SPAWN:
        case UOS_SYS_SPAWN_IO:
        case UOS_SYS_SPAWN_APPEND:
        case UOS_SYS_SPAWN_EX:
        case UOS_SYS_SPAWN_LIMITED:
        case UOS_SYS_THREAD_CREATE:
        case UOS_SYS_CLONE:
        case UOS_SYS_PIPE_RUN:
        case UOS_SYS_PIPE_APPEND:
        case UOS_SYS_PIPE_CHAIN: return UOS_ALLOW_SPAWN;
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_REPLACE:
        case UOS_SYS_COPY:
        case UOS_SYS_RENAME:
        case UOS_SYS_PUBLISH:
        case UOS_SYS_SYNC:
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE:
        case UOS_SYS_FTRUNCATE:
        case UOS_SYS_RELEASE: return UOS_ALLOW_FILE_WRITE;
        case UOS_SYS_CHILD_CORE: return args[3] == UOS_CHILD_CHECKPOINT ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_WRITE: return stdout_file ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_OPEN: return args[2] & UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_ENV_PROFILE: return args[0] == UOS_PROFILE_SAVE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_FD_DUP: return args[1] & UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_FD_SET: return args[1] == UOS_APPEND ? UOS_ALLOW_FILE_WRITE : 0;
        default: return 0;
    }
}

int64_t syscall_policy_narrow(unsigned allowed, uint64_t requested)
{
    if (requested > UOS_POLICY_ALL) { return UOS_ERROR; }
    if (requested & ~(uint64_t)allowed) { return UOS_EACCES; }
    return 0;
}

bool syscall_filter_size_valid(uint64_t bytes)
{
    /* Preserve the earlier fixed-size filter ABIs. */
    return bytes == UOS_SYS_CGROUP + 1 || bytes == UOS_SYS_PTRACE + 1 || bytes == UOS_SYS_CAPTURE + 1 ||
        bytes == UOS_SYS_RELEASE + 1 || bytes == sizeof(struct uos_syscall_filter);
}

int64_t syscall_filter_merge(struct uos_syscall_filter *current, const struct uos_syscall_filter *update)
{
    for (unsigned i = 0; i < sizeof(update->rule); ++i) {
        unsigned previous = current->rule[i], rule = update->rule[i];
        if (rule && rule != UOS_FILTER_KILL) {
            if (rule > UOS_FILTER_ERRNO_MAX) { return UOS_ERROR; }
            if (previous && previous != rule) { return UOS_EACCES; }
        }
    }
    for (unsigned i = 0; i < sizeof(update->rule); ++i) {
        if (update->rule[i]) { current->rule[i] = update->rule[i]; }
    }
    return 0;
}

unsigned syscall_filter_rule(const struct uos_syscall_filter *filter, uint64_t call)
{
    if (!filter || call > UOS_SYS_LAST) { return 0; }
    return filter->rule[nospec_index(call, (uint64_t)UOS_SYS_LAST + 1)];
}

enum syscall_verdict syscall_policy_check(
    const struct syscall_policy *policy, uint64_t call, const uint64_t args[6], bool stdout_file, int64_t *result)
{
    unsigned rule = syscall_filter_rule(&policy->filter, call);
    if (rule == UOS_FILTER_KILL) { return SYSCALL_KILL; }
    if (rule) {
        *result = -(int64_t)rule;
        return SYSCALL_RETURN;
    }
    if (syscall_policy_required(call, args, stdout_file) & policy->denied) {
        *result = UOS_EACCES;
        return SYSCALL_RETURN;
    }
    return SYSCALL_RUN;
}

int64_t syscall_policy_restrict(struct syscall_policy *policy, uint64_t permissions, unsigned *lost)
{
    unsigned allowed = syscall_policy_allowed(policy);
    int64_t result = syscall_policy_narrow(allowed, permissions);
    *lost = 0;
    if (result) { return result; }
    *lost = allowed & ~(unsigned)permissions;
    policy->denied |= *lost;
    return 0;
}
