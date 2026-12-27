#ifndef OUR_OS_USER_RUNTIME_H
#define OUR_OS_USER_RUNTIME_H
#include "user_abi.h"
#include "user_security.h"
#include "app_args.h"
#include "sdk_caps.h"
#if (defined(__riscv) && __riscv_xlen == 64) || defined(__x86_64__)
int64_t uos_call(unsigned number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f);
static inline int64_t uos_call4(unsigned n, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{ return uos_call(n, a, b, c, d, 0, 0); }
static inline int64_t uos_call2(unsigned n, uint64_t a, uint64_t b) { return uos_call(n, a, b, 0, 0, 0, 0); }
#else
static inline int64_t uos_call(unsigned number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    register uint64_t x0 __asm__("x0") = a;
    register uint64_t x1 __asm__("x1") = b;
    register uint64_t x2 __asm__("x2") = c;
    register uint64_t x3 __asm__("x3") = d;
    register uint64_t x4 __asm__("x4") = e;
    register uint64_t x5 __asm__("x5") = f;
    register uint64_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory", "cc");
    return (int64_t)x0;
}
/* All named calls below consume at most x0..x3. Leave unused argument
 * registers alone; the kernel preserves them. Keep uos_call for the full
 * six-argument ABI and any future call that needs additional registers. */
static inline int64_t uos_call4(unsigned number, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    register uint64_t x0 __asm__("x0") = a;
    register uint64_t x1 __asm__("x1") = b;
    register uint64_t x2 __asm__("x2") = c;
    register uint64_t x3 __asm__("x3") = d;
    register uint64_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return (int64_t)x0;
}
static inline int64_t uos_call2(unsigned number, uint64_t a, uint64_t b)
{
    register uint64_t x0 __asm__("x0") = a;
    register uint64_t x1 __asm__("x1") = b;
    register uint64_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory", "cc");
    return (int64_t)x0;
}
#endif
static inline int64_t uos_write(const void *p, size_t n) { return uos_call2(UOS_SYS_WRITE, (uintptr_t)p, n); }
static inline size_t uos_length(const char *p)
{
    size_t n = 0;
    while (p[n]) { ++n; }
    return n;
}
static inline int64_t uos_puts(const char *p) { return uos_write(p, uos_length(p)); }
static inline int64_t uos_yield(void) { return uos_call2(UOS_SYS_YIELD, 0, 0); }
static inline int64_t uos_time_ms(void) { return uos_call2(UOS_SYS_TIME_MS, 0, 0); }
static inline int64_t uos_fork(void) { return uos_call2(UOS_SYS_FORK, 0, 0); }
void uos_thread_return(void);
static inline int64_t uos_thread_create(int (*entry)(void *), void *argument, uintptr_t thread_pointer)
{
    return uos_call4(
        UOS_SYS_THREAD_CREATE, (uintptr_t)entry, (uintptr_t)argument, thread_pointer, (uintptr_t)uos_thread_return);
}
static inline int64_t uos_clone(int (*entry)(void *), void *argument, uintptr_t thread_pointer)
{
    return uos_call(
        UOS_SYS_CLONE, (uintptr_t)entry, (uintptr_t)argument, thread_pointer, (uintptr_t)uos_thread_return,
        UOS_CLONE_VM | UOS_CLONE_FILES | UOS_CLONE_THREAD, 0);
}
static inline int64_t uos_clone_namespace(unsigned flags, const char *root)
{ return uos_call(UOS_SYS_CLONE, (uintptr_t)root, root ? uos_length(root) : 0, 0, 0, flags, 0); }
static inline int64_t uos_pivot_root(const char *root)
{ return uos_call(UOS_SYS_VFS_CONTROL, UOS_VFS_PIVOT_ROOT, (uintptr_t)root, uos_length(root), 0, 0, 0); }
static inline int64_t uos_thread_cancel_wait(uint64_t tid)
{ return uos_call2(UOS_SYS_THREAD_JOIN, tid, UOS_THREAD_CANCEL_WAIT); }
static inline int64_t uos_thread_join(uint64_t tid) { return uos_call2(UOS_SYS_THREAD_JOIN, tid, 0); }
static inline int64_t uos_gettid(void) { return uos_call2(UOS_SYS_GETTID, 0, 0); }
static inline int64_t uos_system_stats(struct uos_system_stats *out)
{ return uos_call2(UOS_SYS_SYSTEM_STATS, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_net_stats(struct uos_net_stats *out)
{ return uos_call2(UOS_SYS_NET_STATS, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_socket_info(unsigned source, uint64_t handle, struct uos_socket_info *out)
{ return uos_call4(UOS_SYS_SOCKET_INFO, source, handle, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_process_events(uint64_t after, struct uos_process_events *out)
{ return uos_call4(UOS_SYS_PROCESS_EVENTS, (uintptr_t)out, sizeof(*out), after, 0); }
static inline int64_t uos_utc_time(struct uos_utc_time *out) { return uos_call2(UOS_SYS_UTC_TIME, (uintptr_t)out, 0); }
static inline int64_t uos_trust_check(const unsigned char digest[32], uint64_t not_before, uint64_t not_after)
{ return uos_call4(UOS_SYS_TRUST_CHECK, (uintptr_t)digest, not_before, not_after, 0); }
static inline int64_t uos_random(void *out, size_t bytes) { return uos_call2(UOS_SYS_RANDOM, (uintptr_t)out, bytes); }
static inline int64_t uos_release(unsigned op, const struct uos_release_request *req, void *out, size_t out_bytes)
{ return uos_call4(UOS_SYS_RELEASE, op, (uintptr_t)req, (uintptr_t)out, out_bytes); }
static inline int64_t uos_open(const char *path, unsigned flags)
{ return uos_call4(UOS_SYS_OPEN, (uintptr_t)path, uos_length(path), flags, 0); }
static inline int64_t uos_read(uint64_t h, void *p, size_t n) { return uos_call4(UOS_SYS_READ, h, (uintptr_t)p, n, 0); }
static inline int64_t uos_write_file(uint64_t h, const void *p, size_t n)
{ return uos_call4(UOS_SYS_WRITE_FILE, h, (uintptr_t)p, n, 0); }
static inline int64_t uos_sendfile(unsigned socket, uint64_t file, uint64_t offset, size_t bytes)
{ return uos_call4(UOS_SYS_SENDFILE, socket, file, offset, bytes); }
static inline int64_t uos_ioring_setup(struct uos_ioring *ring)
{ return uos_call2(UOS_SYS_IORING_SETUP, (uintptr_t)ring, 0); }
static inline int64_t uos_ioring_enter(struct uos_ioring *ring)
{ return uos_call2(UOS_SYS_IORING_ENTER, (uintptr_t)ring, 0); }
static inline int64_t uos_ioring_wait(struct uos_ioring *ring, unsigned minimum, unsigned timeout_ms)
{ return uos_call4(UOS_SYS_IORING_ENTER, (uintptr_t)ring, minimum, timeout_ms, 0); }
static inline int64_t uos_fstat(uint64_t h, struct uos_file_info *out)
{ return uos_call2(UOS_SYS_FSTAT, h, (uintptr_t)out); }
static inline int64_t uos_fd_dup(uint64_t h, unsigned access, unsigned flags)
{ return uos_call4(UOS_SYS_FD_DUP, h, access, flags, 0); }
/* Set a per-descriptor CLOEXEC flag or the shared APPEND mode. */
static inline int64_t uos_fd_set(uint64_t h, unsigned flag, unsigned enabled)
{ return uos_call4(UOS_SYS_FD_SET, h, flag, enabled, 0); }
static inline int64_t uos_fd_list(struct uos_fd_table *out) { return uos_call2(UOS_SYS_FD_LIST, (uintptr_t)out, 0); }
static inline int64_t uos_pread(uint64_t h, void *p, size_t n, uint64_t offset)
{ return uos_call4(UOS_SYS_PREAD, h, (uintptr_t)p, n, offset); }
static inline int64_t uos_pwrite(uint64_t h, const void *p, size_t n, uint64_t offset)
{ return uos_call4(UOS_SYS_PWRITE, h, (uintptr_t)p, n, offset); }
static inline int64_t uos_ftruncate(uint64_t h, uint64_t bytes) { return uos_call2(UOS_SYS_FTRUNCATE, h, bytes); }
static inline int64_t uos_seek(uint64_t h, int64_t n, unsigned base)
{ return uos_call4(UOS_SYS_SEEK, h, (uint64_t)n, base, 0); }
static inline int64_t uos_close(uint64_t h) { return uos_call2(UOS_SYS_CLOSE, h, 0); }
static inline int64_t uos_nfd_open(const char *path, unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_OPEN, (uintptr_t)path, uos_length(path), flags); }
static inline int64_t uos_fs_watch(const char *path, unsigned mask)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_WATCH, (uintptr_t)path, uos_length(path), mask); }
static inline int64_t uos_nfd_lock(unsigned fd, const struct uos_file_lock *request)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_LOCK, fd, (uintptr_t)request, 0); }
static inline int64_t uos_nfd_read(unsigned fd, void *bytes, size_t count)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_READ, fd, (uintptr_t)bytes, count); }
static inline int64_t uos_nfd_write(unsigned fd, const void *bytes, size_t count)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_WRITE, fd, (uintptr_t)bytes, count); }
static inline int64_t uos_nfd_close(unsigned fd) { return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_CLOSE, fd); }
/* Shared memory objects (task 578); flags as UOS_NFD_SHM_OPEN documents. */
static inline int64_t uos_shm_open(const char *name, unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SHM_OPEN, (uintptr_t)name, uos_length(name), flags); }
static inline int64_t uos_shm_unlink(const char *name)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SHM_UNLINK, (uintptr_t)name, uos_length(name), 0); }
static inline int64_t uos_memfd(unsigned flags) { return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_MEMFD, 0, 0, flags); }
static inline int64_t uos_shm_truncate(unsigned fd, uint64_t bytes)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SHM_TRUNCATE, fd, bytes, 0); }
static inline int64_t uos_nfd_fstat(unsigned fd, struct uos_file_info *info)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_FSTAT, fd, (uintptr_t)info, 0); }
static inline int64_t uos_nfd_sync(unsigned fd) { return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, fd, 0, 0); }
static inline int64_t uos_nfd_dup2(unsigned from, unsigned to, unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_DUP2, from, to, flags); }
static inline int64_t uos_nfd_seek(unsigned fd, int64_t delta, unsigned base)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SEEK, fd, (uint64_t)delta, base); }
static inline int64_t uos_ioctl(unsigned fd, unsigned request, void *out, size_t bytes)
{ return uos_call(UOS_SYS_NUMBERED_FD, UOS_NFD_IOCTL, fd, request, (uintptr_t)out, bytes, 0); }
static inline int64_t uos_vfs_control(unsigned op, const char *path, uint64_t arg, size_t bytes)
{ return uos_call(UOS_SYS_VFS_CONTROL, op, (uintptr_t)path, uos_length(path), arg, bytes, 0); }
static inline int64_t uos_reflink(const char *source, const char *target)
{ return uos_vfs_control(UOS_VFS_REFLINK, source, (uintptr_t)target, uos_length(target)); }
static inline int64_t uos_snapshot(const char *source, const char *target)
{ return uos_vfs_control(UOS_VFS_SNAPSHOT, source, (uintptr_t)target, uos_length(target)); }
static inline int64_t uos_nfd_udp_open(const struct uos_udp_peer *peer)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_UDP_OPEN, (uintptr_t)peer); }
static inline int64_t uos_nfd_tcp_open(const struct uos_tcp_peer *peer)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TCP_OPEN, (uintptr_t)peer); }
static inline int64_t uos_nfd_tcp_listen(unsigned port)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TCP_LISTEN, port); }
/* Reserve an equal receive window for each admitted connection. */
static inline int64_t uos_nfd_tcp_listen_config(unsigned port, unsigned connections, unsigned receive_bytes)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_TCP_LISTEN_CONFIG, port, connections, receive_bytes); }
static inline int64_t uos_nfd_tcp_accept(unsigned fd) { return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TCP_ACCEPT, fd); }
static inline int64_t uos_nfd_tcp_shutdown_write(unsigned fd)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TCP_SHUTDOWN, fd); }
static inline int64_t uos_nfd_timer_open(void) { return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TIMER_OPEN, 0); }
/* Memory-pressure descriptor: poll for UOS_EVENT_READ, read one notice. */
static inline int64_t uos_nfd_pressure_open(void) { return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_PRESSURE_OPEN, 0); }
static inline int64_t uos_nfd_timer_arm_us(unsigned fd, uint64_t delay, uint64_t interval)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_TIMER_ARM_US, fd, delay, interval); }
static inline int64_t uos_nfd_timer_disarm(unsigned fd)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_TIMER_DISARM, fd); }
static inline int64_t uos_nfd_port_listen(const char *name)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_PORT_LISTEN, (uintptr_t)name, uos_length(name), 0); }
static inline int64_t uos_nfd_port_connect(const char *name, uint64_t pid)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_PORT_CONNECT, (uintptr_t)name, uos_length(name), pid); }
static inline int64_t uos_nfd_port_accept(unsigned fd)
{ return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_PORT_ACCEPT, fd); }
static inline int64_t uos_nfd_channel_send(unsigned fd, const struct uos_message *message, uint64_t ms)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_CHANNEL_SEND, fd, (uintptr_t)message, ms); }
static inline int64_t uos_nfd_channel_recv(unsigned fd, struct uos_message *message, uint64_t ms)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_CHANNEL_RECV, fd, (uintptr_t)message, ms); }
static inline int64_t uos_socket(unsigned family, unsigned type, unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SOCKET, family, type, flags); }
static inline int64_t uos_bind(unsigned fd, const char *name)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_BIND, fd, (uintptr_t)name, uos_length(name)); }
static inline int64_t uos_listen(unsigned fd, unsigned backlog)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_LISTEN, fd, backlog, 0); }
static inline int64_t uos_connect(unsigned fd, const char *name)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_CONNECT, fd, (uintptr_t)name, uos_length(name)); }
static inline int64_t uos_accept(unsigned fd) { return uos_call2(UOS_SYS_NUMBERED_FD, UOS_NFD_ACCEPT, fd); }
static inline int64_t uos_sendmsg(unsigned fd, const struct uos_local_message *msg)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SENDMSG, fd, (uintptr_t)msg, 0); }
static inline int64_t uos_recvmsg(unsigned fd, struct uos_local_message *msg)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_RECVMSG, fd, (uintptr_t)msg, 0); }
static inline int64_t uos_sendmsgv(unsigned fd, const struct uos_local_msgvec *msg)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SENDMSG, fd, (uintptr_t)msg, UOS_LOCAL_MSG_VECTOR); }
static inline int64_t uos_recvmsgv(unsigned fd, struct uos_local_msgvec *msg)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_RECVMSG, fd, (uintptr_t)msg, UOS_LOCAL_MSG_VECTOR); }
static inline int64_t uos_pipe(int descriptors[2], unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_PIPE, (uintptr_t)descriptors, flags, 0); }
static inline int64_t uos_pty(int descriptors[2], unsigned flags)
{ return uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_PTY, (uintptr_t)descriptors, flags, 0); }
static inline int64_t uos_argc(void) { return uos_call2(UOS_SYS_ARGC, 0, 0); }
static inline int64_t uos_arg(unsigned i, char *p, size_t n) { return uos_call4(UOS_SYS_ARG, i, (uintptr_t)p, n, 0); }
static inline int64_t uos_key_find(const char *name)
{ return uos_call4(UOS_SYS_KEYCTL, UOS_KEY_FIND, (uintptr_t)name, uos_length(name), 0); }
static inline int64_t uos_key_public(uint64_t key, unsigned char out[64])
{ return uos_call4(UOS_SYS_KEYCTL, UOS_KEY_PUBLIC, key, (uintptr_t)out, 0); }
static inline int64_t uos_key_sign(uint64_t key, const unsigned char hash[32], unsigned char der[72])
{ return uos_call4(UOS_SYS_KEYCTL, UOS_KEY_SIGN, key, (uintptr_t)hash, (uintptr_t)der); }
static inline int64_t uos_getcwd(char *p, size_t n) { return uos_call2(UOS_SYS_GETCWD, (uintptr_t)p, n); }
static inline int64_t uos_package_path(const char *name, char *out, size_t capacity)
{ return uos_call4(UOS_SYS_PACKAGE_PATH, (uintptr_t)name, uos_length(name), (uintptr_t)out, capacity); }
static inline int64_t uos_chdir(const char *p) { return uos_call2(UOS_SYS_CHDIR, (uintptr_t)p, uos_length(p)); }
static inline int64_t uos_stat(const char *p, struct uos_entry *e)
{ return uos_call4(UOS_SYS_STAT, (uintptr_t)p, uos_length(p), (uintptr_t)e, 0); }
static inline int64_t uos_readdir(const char *p, unsigned index, struct uos_entry *e)
{ return uos_call4(UOS_SYS_READDIR, (uintptr_t)p, uos_length(p), index, (uintptr_t)e); }
static inline int64_t uos_sleep_ms(unsigned ms) { return uos_call2(UOS_SYS_SLEEP_MS, ms, 0); }
static inline int64_t uos_time_us(void) { return uos_call2(UOS_SYS_TIME_US, 0, 0); }
static inline int64_t uos_sleep_us(unsigned us) { return uos_call2(UOS_SYS_SLEEP_US, us, 0); }
static inline int64_t uos_getpid(void) { return uos_call2(UOS_SYS_GETPID, 0, 0); }
static inline int64_t uos_ptrace(unsigned op, uint64_t pid, uint64_t at, uint64_t value)
{ return uos_call4(UOS_SYS_PTRACE, op, pid, at, value); }
/* Query self with PID zero, or query a direct child before reaping it. */
static inline int64_t uos_policy_get(uint64_t pid) { return uos_call2(UOS_SYS_POLICY_GET, pid, 0); }
/* Task 577: allow rights (UOS_UNVEIL_*) below path; uos_unveil_lock() ends changes. */
static inline int64_t uos_unveil(const char *path, unsigned rights)
{ return uos_call4(UOS_SYS_POLICY_RESTRICT, UOS_POLICY_UNVEIL, (uintptr_t)path, uos_length(path), rights); }
static inline int64_t uos_unveil_lock(void) { return uos_call4(UOS_SYS_POLICY_RESTRICT, UOS_POLICY_UNVEIL, 0, 0, 0); }
/* Remove permissions from this process. Exec and new children inherit them. */
static inline int64_t uos_policy_restrict(unsigned permissions)
{ return uos_call2(UOS_SYS_POLICY_RESTRICT, permissions, 0); }
static inline int64_t uos_filter_restrict(const struct uos_syscall_filter *filter)
{ return uos_call4(UOS_SYS_POLICY_RESTRICT, UOS_POLICY_FILTER, (uintptr_t)filter, sizeof(*filter), 0); }
static inline int64_t uos_cgroup_create(const struct uos_cgroup_limits *limits)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_CREATE, (uintptr_t)limits, sizeof(*limits), 0); }
static inline int64_t uos_cgroup_info(struct uos_cgroup_info *info)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_INFO, (uintptr_t)info, sizeof(*info), 0); }
static inline int64_t uos_cgroup_cancel_io(void) { return uos_call2(UOS_SYS_CGROUP, UOS_CGROUP_CANCEL_IO, 0); }
static inline int64_t uos_cgroup_io_info(struct uos_cgroup_io_info *info)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_IO_INFO, (uintptr_t)info, sizeof(*info), 0); }
static inline int64_t uos_cgroup_vm_info(struct uos_cgroup_vm_info *info)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_VM_INFO, (uintptr_t)info, sizeof(*info), 0); }
static inline int64_t uos_cgroup_pressure_info(struct uos_cgroup_pressure_info *info)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_PRESSURE_INFO, (uintptr_t)info, sizeof(*info), 0); }
static inline int64_t uos_cgroup_writeback_info(struct uos_cgroup_writeback_info *info)
{ return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_WRITEBACK_INFO, (uintptr_t)info, sizeof(*info), 0); }
static inline int64_t uos_ipc_send(const struct uos_message *message, unsigned wait_ms)
{ return uos_call2(UOS_SYS_IPC_SEND, (uintptr_t)message, wait_ms); }
static inline int64_t uos_ipc_recv(uint64_t peer, struct uos_message *message, unsigned wait_ms)
{ return uos_call4(UOS_SYS_IPC_RECV, peer, (uintptr_t)message, wait_ms, 0); }
static inline int64_t uos_port_listen(const char *name)
{ return uos_call2(UOS_SYS_PORT_LISTEN, (uintptr_t)name, uos_length(name)); }
/* A nonzero PID binds this connect to a specific listener owner. The
 * returned channel can exchange messages once the server accepts it. */
static inline int64_t uos_port_connect(const char *name, uint64_t pid)
{ return uos_call4(UOS_SYS_PORT_CONNECT, (uintptr_t)name, uos_length(name), pid, 0); }
static inline int64_t uos_port_accept(uint64_t listener, unsigned wait_ms)
{ return uos_call2(UOS_SYS_PORT_ACCEPT, listener, wait_ms); }
/* Close a listener and all its channels, or close just one channel. */
static inline int64_t uos_port_close(uint64_t token) { return uos_call2(UOS_SYS_PORT_CLOSE, token, 0); }
static inline int64_t uos_port_list(struct uos_port_table *table)
{ return uos_call2(UOS_SYS_PORT_LIST, (uintptr_t)table, 0); }
static inline int64_t uos_channel_send(uint64_t token, const struct uos_message *message, unsigned wait_ms)
{ return uos_call4(UOS_SYS_CHANNEL_SEND, token, (uintptr_t)message, wait_ms, 0); }
static inline int64_t uos_channel_recv(uint64_t token, struct uos_message *message, unsigned wait_ms)
{ return uos_call4(UOS_SYS_CHANNEL_RECV, token, (uintptr_t)message, wait_ms, 0); }
/* Returns the number of ready entries, zero on timeout, or a UOS error.
 * Returned readiness is a snapshot. Read, write or accept separately. */
static inline int64_t uos_event_wait(struct uos_event *entries, unsigned count, unsigned wait_ms)
{ return uos_call4(UOS_SYS_EVENT_WAIT, (uintptr_t)entries, count, wait_ms, 0); }
static inline int64_t uos_poll(struct uos_poll_fd *entries, size_t count, unsigned wait_ms)
{ return uos_call4(UOS_SYS_EVENT_WAIT, (uintptr_t)entries, count, wait_ms, UOS_EVENT_POLL); }
/* Wait for one socket and return its event flags, zero on timeout, or an error.
 * The socket operation still supplies the detailed transport result. */
static inline int64_t uos_socket_wait(unsigned source, uint64_t handle, unsigned events, unsigned wait_ms)
{
    struct uos_event event = {.object = handle, .source = source, .events = (uint16_t)events};
    int64_t result = uos_event_wait(&event, 1, wait_ms);
    return result > 0 ? event.revents : result;
}
static inline int64_t uos_timer_open(void) { return uos_call2(UOS_SYS_TIMER, UOS_TIMER_OPEN, 0); }
static inline int64_t uos_timer_arm(uint64_t timer, uint64_t delay_ms, uint64_t interval_ms)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_ARM_REL, timer, delay_ms, interval_ms); }
static inline int64_t uos_timer_arm_at(uint64_t timer, uint64_t deadline_ms, uint64_t interval_ms)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_ARM_ABS, timer, deadline_ms, interval_ms); }
static inline int64_t uos_timer_arm_us(uint64_t timer, uint64_t delay_us, uint64_t interval_us)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_ARM_REL_US, timer, delay_us, interval_us); }
static inline int64_t uos_timer_arm_at_us(uint64_t timer, uint64_t deadline_us, uint64_t interval_us)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_ARM_ABS_US, timer, deadline_us, interval_us); }
static inline int64_t uos_timer_disarm(uint64_t timer) { return uos_call2(UOS_SYS_TIMER, UOS_TIMER_DISARM, timer); }
static inline int64_t uos_timer_info(uint64_t timer, struct uos_timer_info *out)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_INFO, timer, (uintptr_t)out, 0); }
static inline int64_t uos_timer_info_us(uint64_t timer, struct uos_timer_info_us *out)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_INFO_US, timer, (uintptr_t)out, 0); }
static inline int64_t uos_timer_read(uint64_t timer, uint64_t *pending)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_READ, timer, (uintptr_t)pending, 0); }
static inline int64_t uos_timer_close(uint64_t timer) { return uos_call2(UOS_SYS_TIMER, UOS_TIMER_CLOSE, timer); }
/* Expiry posts a coalesced UOS_SIGALRM without consuming the timer count. */
static inline int64_t uos_timer_notify(uint64_t timer, bool enabled)
{ return uos_call4(UOS_SYS_TIMER, UOS_TIMER_NOTIFY, timer, enabled, 0); }
static inline int64_t uos_signal_send(uint64_t child, unsigned signal)
{ return uos_call2(UOS_SYS_SIGNAL_SEND, child, signal); }
static inline int64_t uos_signal_wait(unsigned wait_ms) { return uos_call2(UOS_SYS_SIGNAL_WAIT, wait_ms, 0); }
/* Task 576: queue a signal with a value; take a pending signal of a mask. */
static inline int64_t uos_sigqueue(uint64_t pid, unsigned signal, uint64_t value)
{ return uos_call4(UOS_SYS_SIGNAL_SEND, pid, signal, value, UOS_SIGNAL_QUEUE); }
static inline int64_t uos_signal_take(uint64_t mask, struct uos_siginfo *info)
{ return uos_call4(UOS_SYS_SIGNAL_WAIT, mask, UOS_SIGNAL_TAKE, (uintptr_t)info, 0); }
/* Wait on an aligned 32-bit shared word, or wake up to count of its waiters. */
static inline int64_t uos_futex_wait(const volatile uint32_t *word, uint32_t expected, unsigned timeout_ms)
{ return uos_call4(UOS_SYS_FUTEX_WAIT, (uintptr_t)word, expected, timeout_ms, 0); }
static inline int64_t uos_futex_wake(volatile uint32_t *word, unsigned count)
{ return uos_call2(UOS_SYS_FUTEX_WAKE, (uintptr_t)word, count); }
static inline int64_t uos_word_wait(const volatile uint32_t *word, uint32_t expected, unsigned timeout_ms)
{ return uos_futex_wait(word, expected, timeout_ms); }
static inline int64_t uos_word_wake(volatile uint32_t *word, unsigned count) { return uos_futex_wake(word, count); }
static inline int64_t uos_child_fault(uint64_t child, struct uos_fault_info *out)
{ return uos_call2(UOS_SYS_CHILD_FAULT, child, (uintptr_t)out); }
/* Task 579: write a stopped child to a checkpoint file (see UOS_CHILD_CHECKPOINT). */
static inline int64_t uos_checkpoint(uint64_t child, const char *path, struct uos_checkpoint_report *report)
{
    return uos_call(
        UOS_SYS_CHILD_CORE, child, (uintptr_t)path, uos_length(path), UOS_CHILD_CHECKPOINT, (uintptr_t)report, 0);
}
static inline int64_t uos_child_core(uint64_t child, struct uos_child_core *out)
{ return uos_call4(UOS_SYS_CHILD_CORE, child, (uintptr_t)out, sizeof(*out), 0); }
/* Query self with PID zero, or query a direct child until it is collected. */
static inline int64_t uos_sched_get(uint64_t pid, struct uos_sched_info *out)
{ return uos_call2(UOS_SYS_SCHED_GET, pid, (uintptr_t)out); }
static inline int64_t uos_sched_set(uint64_t child, unsigned quantum_ticks)
{ return uos_call2(UOS_SYS_SCHED_SET, child, quantum_ticks); }
static inline int64_t uos_sched_control(unsigned action, uint64_t pid, uintptr_t argument)
{ return uos_call4(UOS_SYS_SCHED_CONTROL, action, pid, argument, 0); }
static inline int64_t uos_vm_create(uint64_t peer, unsigned pages, unsigned rights, uint64_t *token)
{ return uos_call4(UOS_SYS_VM_CREATE, peer, pages, rights, (uintptr_t)token); }
static inline int64_t uos_vm_map(uint64_t token) { return uos_call2(UOS_SYS_VM_MAP, token, 0); }
/* Zero selects an address. A nonzero address requests an exact vacant
 * range. Use READ, READ|WRITE or 0 (no access). File offsets are page-aligned.
 * Anonymous private JIT mappings start RW and can be sealed once as RX. */
static inline int64_t
uos_mmap(void *base, size_t bytes, unsigned protection, unsigned flags, uint64_t file, uint64_t offset)
{ return uos_call(UOS_SYS_MMAP, (uintptr_t)base, bytes, protection, flags, file, offset); }
static inline int64_t
uos_mmap_fd(void *base, size_t bytes, unsigned protection, unsigned flags, unsigned fd, uint64_t offset)
{ return uos_mmap(base, bytes, protection, flags | UOS_MAP_NUMBERED, fd, offset); }
static inline int64_t uos_munmap(void *base, size_t bytes) { return uos_call2(UOS_SYS_MUNMAP, (uintptr_t)base, bytes); }
static inline int64_t uos_mprotect(void *base, size_t bytes, unsigned protection)
{ return uos_call4(UOS_SYS_MPROTECT, (uintptr_t)base, bytes, protection, 0); }
static inline int64_t uos_msync(void *base, size_t bytes) { return uos_call2(UOS_SYS_MSYNC, (uintptr_t)base, bytes); }
static inline int64_t uos_vm_unmap(uint64_t token) { return uos_call2(UOS_SYS_VM_UNMAP, token, 0); }
/* Read a private snapshot of a descriptor's file starting at a byte offset.
 * Writable mappings can be changed in memory and have no writeback. */
static inline int64_t uos_vm_file(uint64_t handle, uint64_t offset, size_t bytes, unsigned rights, uint64_t *token)
{ return uos_call(UOS_SYS_VM_FILE, handle, offset, bytes, rights, (uintptr_t)token, 0); }
/* Demand-backed read-only /boot view. The caller may close its handle. */
static inline int64_t uos_vm_boot_file(uint64_t handle, uint64_t offset, size_t bytes, uint64_t *token)
{ return uos_call4(UOS_SYS_VM_BOOT_FILE, handle, offset, bytes, (uintptr_t)token); }
static inline int64_t uos_vm_protect(uint64_t token, unsigned rights)
{ return uos_call2(UOS_SYS_VM_PROTECT, token, rights); }
static inline int64_t uos_vm_revoke(uint64_t token) { return uos_call2(UOS_SYS_VM_REVOKE, token, 0); }
static inline int64_t uos_vm_info(uint64_t pid, struct uos_vm_info *out)
{ return uos_call2(UOS_SYS_VM_INFO, pid, (uintptr_t)out); }
static inline int64_t uos_vm_reserve(unsigned pages, unsigned rights, uint64_t *token)
{ return uos_call4(UOS_SYS_VM_RESERVE, pages, rights, (uintptr_t)token, 0); }
static inline int64_t uos_readline(char *p, size_t n) { return uos_call2(UOS_SYS_READLINE, (uintptr_t)p, n); }
/* Zero milliseconds tries the input queue once. Ctrl+C still cancels the app. */
static inline int64_t uos_readkey(uint64_t milliseconds) { return uos_call2(UOS_SYS_READKEY, milliseconds, 0); }
static inline int64_t uos_terminal_info(struct uos_terminal_info *info)
{ return uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_INFO, (uintptr_t)info); }
static inline int64_t uos_terminal_clear(void) { return uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_CLEAR, 0); }
/* Sessions and process groups (task 574); a PID of 0 names the caller. */
static inline int64_t uos_setsid(void) { return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_SETSID, 0, 0, 0); }
static inline int64_t uos_setpgid(uint64_t pid, uint64_t pgid)
{ return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_SETPGID, pid, pgid, 0); }
static inline int64_t uos_getpgid(uint64_t pid) { return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_GETPGID, pid, 0, 0); }
static inline int64_t uos_getsid(uint64_t pid) { return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_GETSID, pid, 0, 0); }
static inline int64_t uos_tcsetpgrp(uint64_t pgid)
{ return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_TCSETPGRP, pgid, 0, 0); }
static inline int64_t uos_tcgetpgrp(void) { return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_TCGETPGRP, 0, 0, 0); }
static inline int64_t uos_job_info(uint64_t pid, struct uos_job_info *out)
{ return uos_call4(UOS_SYS_TERMINAL, UOS_TERMINAL_JOB_INFO, pid, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_terminal_mode(void) { return uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_GET_MODE, 0); }
static inline int64_t uos_terminal_set_mode(unsigned mode)
{ return uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_SET_MODE, mode); }
static inline int64_t uos_cpu_time(struct uos_cpu_time *out)
{ return uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_CPU_TIME, (uintptr_t)out); }
static inline int64_t uos_readline_edit(char *p, size_t n, const struct uos_line_options *options)
{ return uos_call4(UOS_SYS_READLINE_EDIT, (uintptr_t)p, n, (uintptr_t)options, 0); }
static inline int64_t uos_mkdir(const char *p) { return uos_call2(UOS_SYS_MKDIR, (uintptr_t)p, uos_length(p)); }
static inline int64_t uos_remove(const char *p, int directory)
{ return uos_call4(UOS_SYS_REMOVE, (uintptr_t)p, uos_length(p), (uint64_t)directory, 0); }
static inline int64_t uos_replace(const char *p, const void *data, size_t n)
{ return uos_call4(UOS_SYS_REPLACE, (uintptr_t)p, uos_length(p), (uintptr_t)data, n); }
int app_main(void);
static inline int64_t uos_copy(const char *a, const char *b)
{ return uos_call4(UOS_SYS_COPY, (uintptr_t)a, uos_length(a), (uintptr_t)b, uos_length(b)); }
static inline int64_t uos_filehash(const char *p, unsigned char digest[32])
{ return uos_call4(UOS_SYS_FILEHASH, (uintptr_t)p, uos_length(p), (uintptr_t)digest, 0); }
static inline int64_t uos_sync(void) { return uos_call2(UOS_SYS_SYNC, 0, 0); }
static inline int64_t uos_rename(const char *source, const char *target)
{ return uos_call4(UOS_SYS_RENAME, (uintptr_t)source, uos_length(source), (uintptr_t)target, uos_length(target)); }
/* Consume a prepared regular file, atomically replacing a regular target. */
static inline int64_t uos_publish(const char *source, const char *target)
{ return uos_call4(UOS_SYS_PUBLISH, (uintptr_t)source, uos_length(source), (uintptr_t)target, uos_length(target)); }
/* Copy a validated packed argv into a free slot; direct children, 1..30 seconds. */
static inline int64_t uos_spawn(const struct app_args *args, unsigned seconds)
{ return uos_call2(UOS_SYS_SPAWN, (uintptr_t)args, seconds); }
static inline int64_t uos_wait(uint64_t pid) { return uos_call2(UOS_SYS_WAIT, pid, 0); }
/* Replace this process with a checked packed argv. Success never returns;
 * PID, cwd, owned handles/cursors, streams and original deadlines survive. */
static inline int64_t uos_exec(const struct app_args *args) { return uos_call2(UOS_SYS_EXEC, (uintptr_t)args, 0); }
/* Environment values are copied; no kernel pointer is exposed. */
static inline int64_t uos_getenv(const char *name, char *value, size_t capacity)
{ return uos_call4(UOS_SYS_ENV_GET, (uintptr_t)name, uos_length(name), (uintptr_t)value, capacity); }
static inline int64_t uos_setenv(const char *name, const char *value)
{ return uos_call4(UOS_SYS_ENV_SET, (uintptr_t)name, uos_length(name), (uintptr_t)value, uos_length(value)); }
static inline int64_t uos_unsetenv(const char *name)
{ return uos_call2(UOS_SYS_ENV_UNSET, (uintptr_t)name, uos_length(name)); }
static inline int64_t uos_env_entry(unsigned index, struct app_env_entry *entry)
{ return uos_call2(UOS_SYS_ENV_ENTRY, index, (uintptr_t)entry); }
static inline int64_t uos_profile(unsigned action, const char *path)
{ return uos_call4(UOS_SYS_ENV_PROFILE, action, (uintptr_t)path, uos_length(path), 0); }
/* 1..16 zeroed 4096-byte pages; result is an address or a negative error. */
static inline int64_t uos_alloc_pages(unsigned pages) { return uos_call2(UOS_SYS_ALLOC_PAGES, pages, 0); }
static inline int64_t uos_free_pages(void *base) { return uos_call2(UOS_SYS_FREE_PAGES, (uintptr_t)base, 0); }
static inline int64_t uos_memory_info(struct uos_memory_info *out)
{ return uos_call2(UOS_SYS_MEMORY_INFO, (uintptr_t)out, 0); }
static inline int64_t uos_resize_pages(void *base, unsigned pages)
{ return uos_call2(UOS_SYS_RESIZE_PAGES, (uintptr_t)base, pages); }
static inline int64_t uos_memory_pressure(struct uos_memory_pressure *out)
{ return uos_call2(UOS_SYS_MEMORY_PRESSURE, (uintptr_t)out, 0); }
static inline int64_t uos_processes(struct uos_process_table *out)
{ return uos_call2(UOS_SYS_PROCESSES, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_processes_v2(struct uos_process_table_v2 *out)
{ return uos_call2(UOS_SYS_PROCESSES, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_processes_v3(struct uos_process_table_v3 *out)
{ return uos_call2(UOS_SYS_PROCESSES, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_processes_v4(struct uos_process_table_v4 *out)
{ return uos_call2(UOS_SYS_PROCESSES, (uintptr_t)out, sizeof(*out)); }
static inline int64_t uos_processes_page(struct uos_process_page *out, uint64_t cursor)
{ return uos_call4(UOS_SYS_PROCESSES, (uintptr_t)out, sizeof(*out), cursor, 0); }
/* Poll/cancel never reap. Only a live direct-child relation grants authority;
 * finished children remain queryable until ordinary wait collects them. */
static inline int64_t uos_child_poll(uint64_t pid, struct uos_child_info *out)
{ return uos_call2(UOS_SYS_CHILD_POLL, pid, (uintptr_t)out); }
static inline int64_t uos_child_cancel(uint64_t pid) { return uos_call2(UOS_SYS_CHILD_CANCEL, pid, 0); }
static inline int64_t uos_statfs(const char *path, struct uos_fs_info *out)
{ return uos_call4(UOS_SYS_STATFS, (uintptr_t)path, uos_length(path), (uintptr_t)out, 0); }
static inline int64_t uos_udp_open(const struct uos_udp_peer *peer)
{ return uos_call2(UOS_SYS_UDP_OPEN, (uintptr_t)peer, 0); }
static inline int64_t uos_ipv6_socket(unsigned operation, const struct uos_ipv6_peer *peer)
{ return uos_call2(UOS_SYS_IPV6_SOCKET, operation, (uintptr_t)peer); }
static inline int64_t uos_udp_send(uint64_t handle, const void *data, size_t bytes)
{ return uos_call4(UOS_SYS_UDP_SEND, handle, (uintptr_t)data, bytes, 0); }
static inline int64_t uos_udp_recv(uint64_t handle, void *data, size_t capacity, unsigned wait_ms)
{ return uos_call4(UOS_SYS_UDP_RECV, handle, (uintptr_t)data, capacity, wait_ms); }
static inline int64_t uos_udp_close(uint64_t handle) { return uos_call2(UOS_SYS_UDP_CLOSE, handle, 0); }
static inline int64_t uos_tcp_open(const struct uos_tcp_peer *peer)
{ return uos_call2(UOS_SYS_TCP_OPEN, (uintptr_t)peer, 0); }
static inline int64_t uos_tcp_status(uint64_t handle) { return uos_call2(UOS_SYS_TCP_STATUS, handle, 0); }
static inline int64_t uos_tcp_write(uint64_t handle, const void *data, size_t bytes)
{ return uos_call4(UOS_SYS_TCP_WRITE, handle, (uintptr_t)data, bytes, 0); }
static inline int64_t uos_tcp_read(uint64_t handle, void *data, size_t bytes)
{ return uos_call4(UOS_SYS_TCP_READ, handle, (uintptr_t)data, bytes, 0); }
static inline int64_t uos_tcp_close(uint64_t handle) { return uos_call2(UOS_SYS_TCP_CLOSE, handle, 0); }
static inline int64_t uos_tcp_shutdown_write(uint64_t handle) { return uos_call2(UOS_SYS_TCP_SHUTDOWN, handle, 0); }
/* Listen on a local TCP port. The listener reports UOS_EVENT_READ through
 * uos_event_wait (source UOS_EVENT_TCP) when a connection can be accepted;
 * uos_tcp_accept returns a connected handle or UOS_EAGAIN. Closing the
 * listener resets connections that were not accepted. */
static inline int64_t uos_tcp_listen(uint16_t port) { return uos_call2(UOS_SYS_TCP_LISTEN, port, 0); }
static inline int64_t uos_tcp_accept(uint64_t listener) { return uos_call2(UOS_SYS_TCP_ACCEPT, listener, 0); }
static inline int64_t uos_spawn_io(const struct app_args *args, unsigned seconds, const struct uos_stdio *io)
{ return uos_call4(UOS_SYS_SPAWN_IO, (uintptr_t)args, seconds, (uintptr_t)io, 0); }
static inline int64_t uos_spawn_append(const struct app_args *args, unsigned seconds, const struct uos_stdio *io)
{ return uos_call4(UOS_SYS_SPAWN_APPEND, (uintptr_t)args, seconds, (uintptr_t)io, 0); }
/* Allows four outstanding ordinary children. io may be null. */
static inline int64_t
uos_spawn_ex(const struct app_args *args, unsigned seconds, const struct uos_stdio *io, unsigned flags)
{ return uos_call4(UOS_SYS_SPAWN_EX, (uintptr_t)args, seconds, (uintptr_t)io, flags); }
static inline int64_t uos_spawn_limited(
    const struct app_args *args, unsigned seconds, const struct uos_stdio *io, unsigned flags, unsigned permissions)
{ return uos_call(UOS_SYS_SPAWN_LIMITED, (uintptr_t)args, seconds, (uintptr_t)io, flags, permissions, 0); }
/* Binary file stdin only; terminal input uses readline. Up to 512 bytes/call. */
static inline int64_t uos_stdin(void *buffer, size_t capacity)
{ return uos_call2(UOS_SYS_STDIN, (uintptr_t)buffer, capacity); }
/* Start two children concurrently, connect stdout -> stdin, wait for both.
 * io may be NULL for terminal output/no input file. Returns pipeline status. */
static inline int64_t uos_pipeline(
    const struct app_args *producer, const struct app_args *consumer, unsigned seconds, const struct uos_stdio *io)
{ return uos_call4(UOS_SYS_PIPE_RUN, (uintptr_t)producer, (uintptr_t)consumer, seconds, (uintptr_t)io); }
static inline int64_t uos_pipeline_append(
    const struct app_args *producer, const struct app_args *consumer, unsigned seconds, const struct uos_stdio *io)
{ return uos_call4(UOS_SYS_PIPE_APPEND, (uintptr_t)producer, (uintptr_t)consumer, seconds, (uintptr_t)io); }
/* The argv array has count elements. The optional I/O applies at the ends. */
static inline int64_t uos_pipe_chain(
    const struct app_args *stages, unsigned count, unsigned seconds, const struct uos_stdio *io, unsigned flags)
{ return uos_call(UOS_SYS_PIPE_CHAIN, (uintptr_t)stages, count, seconds, (uintptr_t)io, flags, 0); }
static inline bool uos_abi_query(struct sdk_abi_info *out)
{
    if (!out) { return false; }
    char report[SDK_CAPS_TEXT_MAX];
    int64_t bytes = uos_call4(UOS_SYS_SYSTEM_STATS, (uintptr_t)report, sizeof(report), UOS_STATS_ABI_CAPS, 0);
    if (bytes > 0 && (uint64_t)bytes < sizeof(report) && sdk_abi_parse(report, (size_t)bytes, out)) { return true; }
    int64_t fd = uos_open("/proc/abi", UOS_READ);
    if (fd >= 0) {
        char buf[SDK_CAPS_TEXT_MAX];
        size_t used = 0;
        while (used < sizeof(buf)) {
            int64_t n = uos_read((uint64_t)fd, buf + used, sizeof(buf) - used);
            if (n <= 0) { break; }
            used += (size_t)n;
        }
        (void)uos_close((uint64_t)fd);
        if (sdk_abi_parse(buf, used, out)) { return true; }
    }
    sdk_abi_default(out);
    return false;
}
#endif
