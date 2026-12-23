/* Host tests for the shared syscall policy (kernel/syscall/policy.c). The
 * reference table is the AArch64 syscall_permission() as it was before it
 * moved, so the shared table must match it for every call and argument. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "syscall_policy.h"

static unsigned reference(uint64_t call, const uint64_t x[6], bool stdout_file)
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
        case UOS_SYS_WRITE: return stdout_file ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_OPEN: return x[2] & UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_ENV_PROFILE: return x[0] == UOS_PROFILE_SAVE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_FD_DUP: return x[1] & UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
        case UOS_SYS_FD_SET: return x[1] == UOS_APPEND ? UOS_ALLOW_FILE_WRITE : 0;
        default: return 0;
    }
}

int main(void)
{
    /* Every call number (and some beyond the table) with each argument
     * value the table looks at. */
    const uint64_t values[] = {0, UOS_READ, UOS_WRITE, UOS_READ | UOS_WRITE, UOS_APPEND, UOS_PROFILE_SAVE, UINT64_MAX};
    for (uint64_t call = 0; call <= UOS_SYS_LAST + 8; ++call) {
        for (unsigned v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
            for (unsigned slot = 0; slot < 3; ++slot) {
                uint64_t x[6] = {0};
                x[slot] = values[v];
                for (unsigned file = 0; file < 2; ++file) {
                    assert(syscall_policy_required(call, x, file) == reference(call, x, file));
                }
            }
        }
    }

    /* Narrowing only. */
    assert(syscall_policy_narrow(UOS_POLICY_ALL, UOS_POLICY_ALL) == 0);
    assert(syscall_policy_narrow(UOS_POLICY_ALL, 0) == 0);
    assert(syscall_policy_narrow(UOS_ALLOW_NETWORK, UOS_ALLOW_NETWORK | UOS_ALLOW_SPAWN) == UOS_EACCES);
    assert(syscall_policy_narrow(UOS_POLICY_ALL, UOS_POLICY_ALL + 1) == UOS_ERROR);

    struct syscall_policy policy;
    memset(&policy, 0, sizeof(policy));
    unsigned lost = 99;
    assert(syscall_policy_allowed(&policy) == UOS_POLICY_ALL);
    assert(syscall_policy_restrict(&policy, UOS_POLICY_ALL & ~(unsigned)UOS_ALLOW_FILE_WRITE, &lost) == 0);
    assert(
        lost == UOS_ALLOW_FILE_WRITE &&
        syscall_policy_allowed(&policy) == (UOS_POLICY_ALL & ~(unsigned)UOS_ALLOW_FILE_WRITE));
    assert(syscall_policy_restrict(&policy, UOS_POLICY_ALL, &lost) == UOS_EACCES && lost == 0);
    assert(syscall_policy_allowed(&policy) == (UOS_POLICY_ALL & ~(unsigned)UOS_ALLOW_FILE_WRITE));

    /* Filter: add-only rules, full validation before any change. */
    struct uos_syscall_filter update;
    memset(&update, 0, sizeof(update));
    update.rule[UOS_SYS_TIME_US] = 5;
    update.rule[UOS_SYS_GETPID] = UOS_FILTER_KILL;
    assert(syscall_filter_merge(&policy.filter, &update) == 0);
    assert(syscall_filter_rule(&policy.filter, UOS_SYS_TIME_US) == 5);
    assert(syscall_filter_rule(&policy.filter, UOS_SYS_GETPID) == UOS_FILTER_KILL);
    assert(syscall_filter_rule(&policy.filter, UOS_SYS_LAST + 1) == 0 && syscall_filter_rule(NULL, 1) == 0);
    memset(&update, 0, sizeof(update));
    update.rule[UOS_SYS_ARGC] = 7;
    update.rule[UOS_SYS_TIME_US] = 6;
    assert(syscall_filter_merge(&policy.filter, &update) == UOS_EACCES);
    assert(syscall_filter_rule(&policy.filter, UOS_SYS_ARGC) == 0);
    memset(&update, 0, sizeof(update));
    update.rule[UOS_SYS_ARGC] = UOS_FILTER_ERRNO_MAX + 1;
    assert(syscall_filter_merge(&policy.filter, &update) == UOS_ERROR);
    assert(
        syscall_filter_size_valid(sizeof(struct uos_syscall_filter)) && syscall_filter_size_valid(UOS_SYS_CGROUP + 1));
    assert(syscall_filter_size_valid(UOS_SYS_RELEASE + 1));
    assert(
        !syscall_filter_size_valid(3) && !syscall_filter_size_valid(0) &&
        !syscall_filter_size_valid(sizeof(struct uos_syscall_filter) + 1));

    /* Entry verdicts: filter first, then permissions. */
    int64_t result = 0;
    uint64_t none[6] = {0}, write_open[6] = {0, 0, UOS_WRITE};
    assert(syscall_policy_check(&policy, UOS_SYS_GETPID, none, false, &result) == SYSCALL_KILL);
    assert(syscall_policy_check(&policy, UOS_SYS_TIME_US, none, false, &result) == SYSCALL_RETURN && result == -5);
    assert(
        syscall_policy_check(&policy, UOS_SYS_REPLACE, none, false, &result) == SYSCALL_RETURN && result == UOS_EACCES);
    assert(
        syscall_policy_check(&policy, UOS_SYS_OPEN, write_open, false, &result) == SYSCALL_RETURN &&
        result == UOS_EACCES);
    assert(syscall_policy_check(&policy, UOS_SYS_OPEN, none, false, &result) == SYSCALL_RUN);
    assert(syscall_policy_check(&policy, UOS_SYS_WRITE, none, true, &result) == SYSCALL_RETURN);
    assert(syscall_policy_check(&policy, UOS_SYS_WRITE, none, false, &result) == SYSCALL_RUN);
    assert(syscall_policy_check(&policy, UOS_SYS_TCP_OPEN, none, false, &result) == SYSCALL_RUN);

    puts("PASS: shared syscall policy matches the AArch64 table for every call; narrowing, filters and verdicts.");
    return 0;
}
