/* pledge-style promise groups for the task 577 sandbox. */
#include "pledge.h"
#include "user.h"

static const struct {
    const char *name;
    const uint16_t *calls;
} groups[] = {
    {"stdio",
     (const uint16_t[]){
         UOS_SYS_EXIT,
         UOS_SYS_WRITE,
         UOS_SYS_YIELD,
         UOS_SYS_TIME_MS,
         UOS_SYS_READ,
         UOS_SYS_WRITE_FILE,
         UOS_SYS_SEEK,
         UOS_SYS_CLOSE,
         UOS_SYS_ARGC,
         UOS_SYS_ARG,
         UOS_SYS_GETCWD,
         UOS_SYS_SLEEP_MS,
         UOS_SYS_GETPID,
         UOS_SYS_READLINE,
         UOS_SYS_STDIN,
         UOS_SYS_ENV_GET,
         UOS_SYS_ENV_ENTRY,
         UOS_SYS_ALLOC_PAGES,
         UOS_SYS_FREE_PAGES,
         UOS_SYS_MEMORY_INFO,
         UOS_SYS_RESIZE_PAGES,
         UOS_SYS_MEMORY_PRESSURE,
         UOS_SYS_UTC_TIME,
         UOS_SYS_RANDOM,
         UOS_SYS_FSTAT,
         UOS_SYS_PREAD,
         UOS_SYS_PWRITE,
         UOS_SYS_FTRUNCATE,
         UOS_SYS_FD_DUP,
         UOS_SYS_FD_SET,
         UOS_SYS_FD_LIST,
         UOS_SYS_SIGNAL_WAIT,
         UOS_SYS_SCHED_GET,
         UOS_SYS_TIME_US,
         UOS_SYS_SLEEP_US,
         UOS_SYS_READLINE_EDIT,
         UOS_SYS_READKEY,
         UOS_SYS_NUMBERED_FD,
         UOS_SYS_MMAP,
         UOS_SYS_MUNMAP,
         UOS_SYS_MPROTECT,
         UOS_SYS_MSYNC,
         UOS_SYS_FUTEX_WAIT,
         UOS_SYS_FUTEX_WAKE,
         UOS_SYS_GETTID,
         UOS_SYS_SIGACTION,
         UOS_SYS_SIGRETURN,
         UOS_SYS_EVENT_WAIT,
         UOS_SYS_TIMER,
         UOS_SYS_SYSTEM_STATS,
         UOS_SYS_POLICY_GET,
         UOS_SYS_POLICY_RESTRICT,
         UOS_SYS_CRYPTO_FEATURES,
         UOS_SYS_IORING_SETUP,
         UOS_SYS_IORING_ENTER,
         UINT16_MAX}},
    {"rpath",
     (const uint16_t[]){
         UOS_SYS_OPEN, UOS_SYS_STAT, UOS_SYS_READDIR, UOS_SYS_CHDIR, UOS_SYS_STATFS, UOS_SYS_FILEHASH,
         UOS_SYS_PACKAGE_PATH, UOS_SYS_VM_FILE, UOS_SYS_VM_BOOT_FILE, UOS_SYS_TRUST_CHECK, UINT16_MAX}},
    {"wpath", (const uint16_t[]){UOS_SYS_OPEN, UOS_SYS_SYNC, UINT16_MAX}},
    {"cpath",
     (const uint16_t[]){
         UOS_SYS_MKDIR, UOS_SYS_REMOVE, UOS_SYS_REPLACE, UOS_SYS_COPY, UOS_SYS_RENAME, UOS_SYS_PUBLISH, UINT16_MAX}},
    {"inet",
     (const uint16_t[]){
         UOS_SYS_UDP_OPEN, UOS_SYS_UDP_SEND, UOS_SYS_UDP_RECV, UOS_SYS_UDP_CLOSE, UOS_SYS_TCP_OPEN, UOS_SYS_TCP_STATUS,
         UOS_SYS_TCP_WRITE, UOS_SYS_TCP_READ, UOS_SYS_TCP_CLOSE, UOS_SYS_TCP_SHUTDOWN, UOS_SYS_TCP_LISTEN,
         UOS_SYS_TCP_ACCEPT, UOS_SYS_NET_STATS, UOS_SYS_SOCKET_INFO, UOS_SYS_IPV6_SOCKET, UOS_SYS_SENDFILE,
         UINT16_MAX}},
    {"proc",
     (const uint16_t[]){
         UOS_SYS_SPAWN,
         UOS_SYS_WAIT,
         UOS_SYS_SPAWN_IO,
         UOS_SYS_PIPE_RUN,
         UOS_SYS_PROCESSES,
         UOS_SYS_CHILD_POLL,
         UOS_SYS_CHILD_CANCEL,
         UOS_SYS_SPAWN_APPEND,
         UOS_SYS_PIPE_APPEND,
         UOS_SYS_PIPE_CHAIN,
         UOS_SYS_SIGNAL_SEND,
         UOS_SYS_CHILD_FAULT,
         UOS_SYS_SPAWN_EX,
         UOS_SYS_SPAWN_LIMITED,
         UOS_SYS_FORK,
         UOS_SYS_THREAD_CREATE,
         UOS_SYS_THREAD_JOIN,
         UOS_SYS_CLONE,
         UOS_SYS_WAITPID,
         UOS_SYS_CHILD_CORE,
         UOS_SYS_PROCESS_EVENTS,
         UOS_SYS_SCHED_SET,
         UOS_SYS_CGROUP, /* its own resource group (task 611) */
         UINT16_MAX}},
    {"exec", (const uint16_t[]){UOS_SYS_EXEC, UOS_SYS_EXECVE, UINT16_MAX}},
    {"ipc",
     (const uint16_t[]){
         UOS_SYS_IPC_SEND, UOS_SYS_IPC_RECV, UOS_SYS_PORT_LISTEN, UOS_SYS_PORT_CONNECT, UOS_SYS_PORT_ACCEPT,
         UOS_SYS_PORT_CLOSE, UOS_SYS_PORT_LIST, UOS_SYS_CHANNEL_SEND, UOS_SYS_CHANNEL_RECV, UINT16_MAX}},
    {"vm",
     (const uint16_t[]){
         UOS_SYS_VM_CREATE, UOS_SYS_VM_MAP, UOS_SYS_VM_UNMAP, UOS_SYS_VM_PROTECT, UOS_SYS_VM_REVOKE, UOS_SYS_VM_INFO,
         UOS_SYS_VM_RESERVE, UINT16_MAX}},
    {"tty", (const uint16_t[]){UOS_SYS_TERMINAL, UINT16_MAX}},
    {"id", (const uint16_t[]){UOS_SYS_CREDENTIALS, UINT16_MAX}},
    {"env", (const uint16_t[]){UOS_SYS_ENV_SET, UOS_SYS_ENV_UNSET, UOS_SYS_ENV_PROFILE, UINT16_MAX}},
};

static bool word_is(const char *start, unsigned n, const char *name)
{
    unsigned i = 0;
    for (; i < n && name[i] && start[i] == name[i]; ++i) {}
    return i == n && !name[i];
}

int64_t uos_pledge(const char *promises, bool at_exec)
{
    bool granted[sizeof(groups) / sizeof(groups[0])] = {false};
    for (const char *p = promises; *p;) {
        while (*p == ' ' || *p == ',') { ++p; }
        const char *start = p;
        while (*p && *p != ' ' && *p != ',') { ++p; }
        unsigned n = (unsigned)(p - start);
        if (!n) { break; }
        unsigned g = 0;
        while (g < sizeof(groups) / sizeof(groups[0]) && !word_is(start, n, groups[g].name)) { ++g; }
        if (g == sizeof(groups) / sizeof(groups[0])) { return UOS_ERROR; }
        granted[g] = true;
    }
    static struct uos_syscall_filter filter;
    for (unsigned i = 0; i <= UOS_SYS_LAST; ++i) { filter.rule[i] = (uint8_t)-UOS_EACCES; }
    for (unsigned g = 0; g < sizeof(groups) / sizeof(groups[0]); ++g) {
        if (!granted[g]) { continue; }
        for (const uint16_t *c = groups[g].calls; *c != UINT16_MAX; ++c) { filter.rule[*c] = UOS_FILTER_ALLOW; }
    }
    int64_t r = uos_call4(
        UOS_SYS_POLICY_RESTRICT, at_exec ? UOS_POLICY_FILTER_EXEC : UOS_POLICY_FILTER, (uintptr_t)&filter,
        sizeof(filter), 0);
    if (r) { return r; }
    /* Drop the permissions the missing groups stand for. */
    unsigned keep = UOS_POLICY_ALL;
    if (!granted[4]) { keep &= ~(unsigned)UOS_ALLOW_NETWORK; }
    if (!granted[5] && !granted[6]) { keep &= ~(unsigned)UOS_ALLOW_SPAWN; }
    if (!granted[2] && !granted[3]) { keep &= ~(unsigned)UOS_ALLOW_FILE_WRITE; }
    if (!granted[7]) { keep &= ~(unsigned)UOS_ALLOW_FD_PASS; }
    /* Narrowing must name a subset of the current permissions, which a
     * process cannot read back: the numerically largest submask of keep
     * that is accepted is keep minus whatever was already gone. */
    for (unsigned mask = keep;; mask = (mask - 1) & keep) {
        r = uos_call2(UOS_SYS_POLICY_RESTRICT, mask, 0);
        if (r != UOS_EACCES || !mask) { return r; }
    }
}
