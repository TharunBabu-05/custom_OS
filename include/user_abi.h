#ifndef OUR_OS_USER_ABI_H
#define OUR_OS_USER_ABI_H
/* Version 1.1 of the OurOS AArch64 syscall ABI (backward compatible with v1;
 * UOS_ESTOPPED is assigned unique error number -30). x8 selects the call;
 * x0..x5 hold arguments. The return value is a signed x0. No libc or Linux
 * syscall compatibility is implied. All pointers are checked by the kernel. */
#include <stddef.h>
#include <stdint.h>
#include "app_env.h"
/* abi-v1:syscalls:begin */
enum uos_syscall {
    UOS_SYS_EXIT = 0,
    UOS_SYS_WRITE = 1,
    UOS_SYS_YIELD = 2,
    UOS_SYS_TIME_MS = 3,
    UOS_SYS_OPEN = 4,
    UOS_SYS_READ = 5,
    UOS_SYS_WRITE_FILE = 6,
    UOS_SYS_SEEK = 7,
    UOS_SYS_CLOSE = 8,
    UOS_SYS_ARGC = 9,
    UOS_SYS_ARG = 10,
    UOS_SYS_GETCWD = 11,
    UOS_SYS_CHDIR = 12,
    UOS_SYS_STAT = 13,
    UOS_SYS_READDIR = 14,
    UOS_SYS_SLEEP_MS = 15,
    UOS_SYS_GETPID = 16,
    UOS_SYS_READLINE = 17,
    UOS_SYS_MKDIR = 18,
    UOS_SYS_REMOVE = 19,
    UOS_SYS_REPLACE = 20,
    UOS_SYS_COPY = 21,
    UOS_SYS_FILEHASH = 22,
    UOS_SYS_SYNC = 23,
    UOS_SYS_SPAWN = 24,
    UOS_SYS_WAIT = 25,
    UOS_SYS_SPAWN_IO = 26,
    UOS_SYS_STDIN = 27,
    UOS_SYS_PIPE_RUN = 28,
    UOS_SYS_RENAME = 29,
    UOS_SYS_PUBLISH = 30,
    UOS_SYS_EXEC = 31,
    UOS_SYS_ENV_GET = 32,
    UOS_SYS_ENV_SET = 33,
    UOS_SYS_ENV_UNSET = 34,
    UOS_SYS_ENV_ENTRY = 35,
    UOS_SYS_ENV_PROFILE = 36,
    UOS_SYS_ALLOC_PAGES = 37,
    UOS_SYS_FREE_PAGES = 38,
    UOS_SYS_MEMORY_INFO = 39,
    UOS_SYS_PROCESSES = 40,
    UOS_SYS_CHILD_POLL = 41,
    UOS_SYS_CHILD_CANCEL = 42,
    UOS_SYS_STATFS = 43,
    UOS_SYS_RESIZE_PAGES = 44,
    UOS_SYS_MEMORY_PRESSURE = 45,
    UOS_SYS_UDP_OPEN = 46,
    UOS_SYS_UDP_SEND = 47,
    UOS_SYS_UDP_RECV = 48,
    UOS_SYS_UDP_CLOSE = 49,
    UOS_SYS_TCP_OPEN = 50,
    UOS_SYS_TCP_STATUS = 51,
    UOS_SYS_TCP_WRITE = 52,
    UOS_SYS_TCP_READ = 53,
    UOS_SYS_TCP_CLOSE = 54,
    UOS_SYS_UTC_TIME = 55,
    UOS_SYS_TRUST_CHECK = 56,
    UOS_SYS_RANDOM = 57,
    UOS_SYS_FSTAT = 58,
    UOS_SYS_PREAD = 59,
    UOS_SYS_PWRITE = 60,
    UOS_SYS_FTRUNCATE = 61,
    UOS_SYS_SPAWN_APPEND = 62,
    UOS_SYS_PIPE_APPEND = 63,
    UOS_SYS_FD_DUP = 64,
    UOS_SYS_FD_SET = 65,
    UOS_SYS_FD_LIST = 66,
    UOS_SYS_PIPE_CHAIN = 67,
    UOS_SYS_IPC_SEND = 68,
    UOS_SYS_IPC_RECV = 69,
    UOS_SYS_SIGNAL_SEND = 70,
    UOS_SYS_SIGNAL_WAIT = 71,
    UOS_SYS_CHILD_FAULT = 72,
    UOS_SYS_VM_CREATE = 73,
    UOS_SYS_VM_MAP = 74,
    UOS_SYS_VM_UNMAP = 75,
    UOS_SYS_PACKAGE_PATH = 76,
    UOS_SYS_SCHED_GET = 77,
    UOS_SYS_SCHED_SET = 78,
    UOS_SYS_SPAWN_EX = 79,
    UOS_SYS_VM_FILE = 80,
    UOS_SYS_VM_PROTECT = 81,
    UOS_SYS_VM_REVOKE = 82,
    UOS_SYS_VM_INFO = 83,
    UOS_SYS_PORT_LISTEN = 84,
    UOS_SYS_PORT_CONNECT = 85,
    UOS_SYS_PORT_ACCEPT = 86,
    UOS_SYS_PORT_CLOSE = 87,
    UOS_SYS_PORT_LIST = 88,
    UOS_SYS_CHANNEL_SEND = 89,
    UOS_SYS_CHANNEL_RECV = 90,
    UOS_SYS_EVENT_WAIT = 91,
    UOS_SYS_POLICY_GET = 92,
    UOS_SYS_POLICY_RESTRICT = 93,
    UOS_SYS_SPAWN_LIMITED = 94,
    UOS_SYS_SYSTEM_STATS = 95,
    UOS_SYS_PROCESS_EVENTS = 96,
    UOS_SYS_TIMER = 97,
    UOS_SYS_TCP_SHUTDOWN = 98,
    UOS_SYS_NET_STATS = 99,
    UOS_SYS_SOCKET_INFO = 100,
    UOS_SYS_VM_RESERVE = 101,
    UOS_SYS_TCP_LISTEN = 102,
    UOS_SYS_TCP_ACCEPT = 103,
    UOS_SYS_TIME_US = 104,
    UOS_SYS_SLEEP_US = 105,
    UOS_SYS_READLINE_EDIT = 106,
    UOS_SYS_VM_BOOT_FILE = 107,
    UOS_SYS_READKEY = 108,
    UOS_SYS_TERMINAL = 109,
    UOS_SYS_NUMBERED_FD = 110,
    UOS_SYS_FORK = 111,
    UOS_SYS_MMAP = 112,
    UOS_SYS_MUNMAP = 113,
    UOS_SYS_MPROTECT = 114,
    UOS_SYS_MSYNC = 115,
    UOS_SYS_FUTEX_WAIT = 116,
    UOS_SYS_FUTEX_WAKE = 117,
    UOS_SYS_THREAD_CREATE = 118,
    UOS_SYS_THREAD_JOIN = 119,
    UOS_SYS_GETTID = 120,
    UOS_SYS_CLONE = 121,
    UOS_SYS_SIGACTION = 122,
    UOS_SYS_SIGRETURN = 123,
    UOS_SYS_EXECVE = 124,
    UOS_SYS_WAITPID = 125,
    UOS_SYS_VFS_CONTROL = 126,
    UOS_SYS_CREDENTIALS = 127,
    UOS_SYS_IPV6_SOCKET = 128,
    UOS_SYS_SCHED_CONTROL = 129,
    UOS_SYS_FIREWALL = 130,
    UOS_SYS_CGROUP = 131,
    UOS_SYS_PTRACE = 132,
    UOS_SYS_ATTEST = 133,
    UOS_SYS_KEYCTL = 134,
    UOS_SYS_AUDIT = 135,
    UOS_SYS_CRYPTO_FEATURES = 136,
    UOS_SYS_CAPTURE = 137,
    UOS_SYS_SENDFILE = 138,
    UOS_SYS_IORING_SETUP = 139,
    UOS_SYS_IORING_ENTER = 140,
    UOS_SYS_RELEASE = 141,
    UOS_SYS_CHILD_CORE = 142
};
#define UOS_SYS_LAST UOS_SYS_CHILD_CORE
/* abi-v1:syscalls:end */
/* UOS_SYS_SYSTEM_STATS (buffer, capacity, UOS_STATS_ABI_CAPS) returns
 * a NUL-terminated capability report length excluding the terminator. */
#define UOS_STATS_ABI_CAPS 1u
enum { UOS_IORING_ENTRIES = 16 };
enum { UOS_IO_PREAD = 1, UOS_IO_PWRITE, UOS_IO_RECV, UOS_IO_SEND, UOS_IO_SENDFILE, UOS_IO_SPLICE };
struct uos_io_submission {
    uint64_t tag, address, offset, handle, file;
    uint32_t operation, bytes;
};
struct uos_io_completion {
    uint64_t tag;
    int64_t result;
};
/* Single producer/consumer. Users publish sq_tail and consume cq_head.
 * Enter takes (ring, min_complete, timeout_ms). Blocking enter preserves the
 * head on EAGAIN and waits in FIFO order. Minimum counts unread CQEs.
 * Timeout and interruption preserve published CQEs and complete the queued
 * batch with the corresponding error. Entries beyond that batch stay queued.
 * SPLICE uses numbered source handle and destination file, with a file offset
 * applied to the file endpoint. Counters wrap modulo 2^32. */
struct uos_ioring {
    uint32_t sq_head, sq_tail, cq_head, cq_tail;
    struct uos_io_submission submission[UOS_IORING_ENTRIES];
    struct uos_io_completion completion[UOS_IORING_ENTRIES];
};
enum {
    UOS_PTRACE_GETREGS = 1,
    UOS_PTRACE_PEEKTEXT,
    UOS_PTRACE_POKETEXT,
    UOS_PTRACE_CONT,
    UOS_PTRACE_STEP,
    UOS_PTRACE_SETPC,
    UOS_PTRACE_STATUS,
    UOS_PTRACE_SYSCALL,
    UOS_PTRACE_EVENT,
    UOS_PTRACE_WATCH,
    UOS_PTRACE_PEEKDATA,
    /* Sampling profiler (task 606). PROFILE starts recording a stopped debug
     * child: at each timer interrupt in user mode, its pc, its link register
     * (0 where the architecture has none; a leaf function's caller) and up
     * to UOS_PROFILE_DEPTH - 2 return addresses from its frame records.
     * SAMPLES copies up to value records of UOS_PROFILE_DEPTH words (unused
     * entries 0) to arg, also after the child exited and before it is
     * reaped, and returns how many it copied. */
    UOS_PTRACE_PROFILE,
    UOS_PTRACE_SAMPLES
};
enum { UOS_PROFILE_DEPTH = 8, UOS_PROFILE_SAMPLES = 2048 };
enum {
    UOS_DEBUG_ENTRY = 1,
    UOS_DEBUG_STEP,
    UOS_DEBUG_BREAK,
    UOS_DEBUG_SYSCALL_IN,
    UOS_DEBUG_SYSCALL_OUT,
    UOS_DEBUG_WATCH
};
struct uos_debug_regs {
    uint64_t x[31], pc, sp, pstate, reason;
};
struct uos_trace_event {
    uint64_t call, args[6], elapsed_us;
    int64_t result;
};
enum { UOS_CAPTURE_START, UOS_CAPTURE_READ, UOS_CAPTURE_STOP };
enum { UOS_CAPTURE_SNAP = 384 };
struct uos_capture_record {
    uint64_t time_us;
    uint32_t captured, original;
    uint8_t frame[UOS_CAPTURE_SNAP];
};
/* abi-v1:filters:begin */
enum {
    UOS_POLICY_FILTER = 256,
    UOS_FILTER_ALLOW = 0,
    UOS_FILTER_KILL = 255,
    UOS_FILTER_ERRNO_MAX = 127,
    UOS_POLICY_UNVEIL = 257,
    UOS_POLICY_FILTER_EXEC = 258
};
/* abi-v1:filters:end */
/* Task 577, through UOS_SYS_POLICY_RESTRICT:
 *   (UOS_POLICY_UNVEIL, path, length, rights) allows rights below path; once
 *   any path is unveiled, every other path is refused with EACCES and
 *   audited. (UOS_POLICY_UNVEIL, 0, 0, 0) locks the list. Children inherit
 *   it locked.
 *   (UOS_POLICY_FILTER_EXEC, filter, bytes) merges a syscall filter that
 *   takes effect at the next exec, as OpenBSD's execpromises. */
enum { UOS_UNVEIL_READ = 1, UOS_UNVEIL_WRITE = 2, UOS_UNVEIL_CREATE = 4, UOS_UNVEIL_EXEC = 8, UOS_UNVEIL_MAX = 16 };
struct uos_syscall_filter {
    uint8_t rule[UOS_SYS_LAST + 1];
};
enum {
    UOS_CGROUP_CREATE = 1,
    UOS_CGROUP_INFO = 2,
    UOS_CGROUP_CANCEL_IO = 3,
    UOS_CGROUP_IO_INFO = 4,
    UOS_CGROUP_VM_INFO = 5,
    UOS_CGROUP_PRESSURE_INFO = 6,
    UOS_CGROUP_WRITEBACK_INFO = 7,
    /* Per-process resource limits and CPU times (task 551). */
    UOS_CGROUP_RLIMIT_GET = 8,
    UOS_CGROUP_RLIMIT_SET = 9,
    UOS_CGROUP_TIMES = 10,
    /* Task 583: one control of the caller's group (struct uos_cgroup_control). */
    UOS_CGROUP_SET = 11,
    UOS_CGROUP_GET = 12
};
/* Weights run 1..10000 (default 100). memory.high (pages, 0 none) makes
 * faults above it reclaim within the group when swap is on; memory.max
 * (pages) refuses with ENOMEM; pids.max (0 none) refuses fork, spawn and
 * thread creation with EAGAIN. Only EUID 0 raises a limit or a weight.
 * The *_CURRENT, *_EVENTS and *_REFUSALS controls are read-only. */
enum {
    UOS_CG_CPU_WEIGHT = 1,
    UOS_CG_MEMORY_MAX,
    UOS_CG_MEMORY_HIGH,
    UOS_CG_PIDS_MAX,
    UOS_CG_IO_WEIGHT,
    UOS_CG_PIDS_CURRENT,
    UOS_CG_MEMORY_CURRENT,
    UOS_CG_MEMORY_HIGH_EVENTS,
    UOS_CG_PIDS_REFUSALS,
    UOS_CG_IO_COMPLETED,
    UOS_CG_CONTROLS
};
struct uos_cgroup_control {
    uint32_t control, reserved;
    uint64_t value;
};
_Static_assert(sizeof(struct uos_cgroup_control) == 16, "cgroup control ABI size");
enum {
    UOS_PRESSURE_WATERMARK = 1,
    UOS_PRESSURE_LOCAL,
    UOS_PRESSURE_GLOBAL,
    UOS_PRESSURE_QUOTA,
    UOS_PRESSURE_HISTORY = 8
};
struct uos_pressure_event {
    uint64_t sequence, time_us;
    uint32_t kind, pages;
};
struct uos_cgroup_pressure_info {
    uint64_t pressure, local_reclaims, global_reclaims, quota_refusals, sequence;
    struct uos_pressure_event events[UOS_PRESSURE_HISTORY];
};
struct uos_cgroup_writeback_info {
    uint64_t queued, peak, completed, failed, cancelled, max_wait_us, max_sync_us;
    uint64_t queue_depth, queue_limit;
};
struct uos_cgroup_io_info {
    uint64_t pinned_pages, peak_pinned_pages, pin_refusals;
};
struct uos_cgroup_vm_info {
    uint64_t mappings, resident, unique, swapped, pinned, charged, reclaimed;
};
struct uos_cgroup_limits {
    uint32_t pages, quota_us, period_us, reserved;
};
/* A limit of 0 is unlimited. Reaching one returns its error: NOFILE ENOSPC,
 * AS (bytes of mappings) ENOMEM, NPROC (live children) EAGAIN; CPU
 * (microseconds of user plus system time) stops the process with code 152;
 * STACK (bytes) refuses further stack growth. Without EUID 0 a limit may
 * only be lowered. Children inherit limits. */
enum { UOS_RLIMIT_NOFILE = 0, UOS_RLIMIT_AS, UOS_RLIMIT_CPU, UOS_RLIMIT_NPROC, UOS_RLIMIT_STACK, UOS_RLIMIT_COUNT };
enum { UOS_CPU_LIMIT_CODE = 152 };
struct uos_rlimit {
    uint32_t resource, reserved;
    uint64_t value;
};
struct uos_cpu_times {
    uint64_t user_us, system_us;
};
struct uos_cgroup_info {
    struct uos_cgroup_limits limits;
    uint32_t pages, peak_pages, depth, reserved;
    uint64_t cpu_us, period_cpu_us, throttled_periods, memory_refusals;
};
enum { UOS_FW_ADD = 1, UOS_FW_REMOVE, UOS_FW_CLEAR, UOS_FW_POLICY, UOS_FW_INFO, UOS_FW_GET };
enum {
    UOS_FW_PROFILE = 7,
    UOS_FW_ANY = 0,
    UOS_FW_QEMU,
    UOS_FW_ETH,
    UOS_FW_WIFI,
    UOS_FW_TUNNEL,
    UOS_FW_QEMU_PRIMARY,
    UOS_FW_QEMU_SECONDARY
};
enum { UOS_FW_IN = 1, UOS_FW_OUT = 2, UOS_FW_NEW = 1, UOS_FW_ESTABLISHED = 2, UOS_FW_MAX = 24 };
struct uos_firewall_rule {
    uint8_t direction, allow, family, protocol, source_prefix, target_prefix, state, interface;
    uint16_t source_port, target_port;
    uint8_t source[16], target[16];
};
struct uos_firewall_info {
    uint64_t allowed[2], dropped[2];
    uint32_t rules, flows, default_allow[2];
};
enum { UOS_IPV6_TCP_OPEN = 0, UOS_IPV6_TCP_LISTEN = 1, UOS_IPV6_UDP_OPEN = 2 };
/* An IPv6 TCP listener that also accepts IPv4 connections (task 588). */
enum { UOS_IPV6_TCP_LISTEN_DUAL = 3 };
struct uos_ipv6_peer {
    uint8_t address[16];
    uint16_t port, local_port;
};
enum { UOS_CREDENTIAL_INFO = 0, UOS_CREDENTIAL_LOGIN = 1, UOS_ACCOUNT_NAME = 24, UOS_PASSWORD_MAX = 96 };
enum { UOS_CREDENTIAL_ASSUME = 2, UOS_CREDENTIAL_ASSUME_HOME = 3 };
/* Task 549: real, effective and saved IDs and supplementary groups. Without
 * EUID 0 each ID may only be set to one of the current real, effective or
 * saved values, so dropping all three to an unprivileged ID is final. */
enum {
    UOS_CREDENTIAL_SETRES = 4,
    UOS_CREDENTIAL_GETRES = 5,
    UOS_CREDENTIAL_SETGROUPS = 6,
    UOS_CREDENTIAL_GETGROUPS = 7,
    UOS_GROUPS_MAX = 8
};
#define UOS_ID_KEEP UINT32_MAX
struct uos_resid {
    uint32_t ruid, euid, suid, rgid, egid, sgid;
};
struct uos_groups {
    uint32_t count, gids[UOS_GROUPS_MAX];
};
_Static_assert(sizeof(struct uos_resid) == 24 && sizeof(struct uos_groups) == 36, "credential ABI sizes");
struct uos_assume_account {
    char name[UOS_ACCOUNT_NAME];
};
struct uos_credentials {
    uint32_t uid, gid, capabilities, reserved;
};
struct uos_login {
    char name[UOS_ACCOUNT_NAME];
    uint32_t bytes;
    unsigned char password[UOS_PASSWORD_MAX];
};
enum {
    UOS_VFS_STAT = 1,
    UOS_VFS_LSTAT,
    UOS_VFS_CHMOD,
    UOS_VFS_LINK,
    UOS_VFS_SYMLINK,
    UOS_VFS_READLINK,
    UOS_VFS_UMASK,
    UOS_VFS_OPEN_BENEATH,
    UOS_VFS_REFLINK,
    UOS_VFS_PIVOT_ROOT,
    UOS_VFS_SNAPSHOT,
    UOS_VFS_CHOWN
};
enum { UOS_VFS_PUBLIC_PATH = 1 };
struct uos_file_metadata {
    uint64_t inode, bytes, created, modified;
    uint32_t mode, links, uid, gid;
};
#define UOS_SYS_WORD_WAIT UOS_SYS_FUTEX_WAIT
#define UOS_SYS_WORD_WAKE UOS_SYS_FUTEX_WAKE
#define UOS_FUTEX_PI UINT64_C(0x100000000)
enum {
    UOS_KEY_UP = 128,
    UOS_KEY_DOWN,
    UOS_KEY_RIGHT,
    UOS_KEY_LEFT,
    UOS_KEY_HOME,
    UOS_KEY_END,
    UOS_KEY_DELETE,
    UOS_KEY_PAGE_UP,
    UOS_KEY_PAGE_DOWN
};
/* SGR mouse key: one-based column and row, XTerm button number, release flag. */
enum {
    UOS_KEY_POINTER = 1u << 24,
    UOS_POINTER_COORD_MASK = 1023,
    UOS_POINTER_ROW_SHIFT = 10,
    UOS_POINTER_BUTTON_SHIFT = 20,
    UOS_POINTER_RELEASE = 1u << 22
};
enum { UOS_KEY_TIMEOUT_MAX_MS = 30000 };
enum {
    UOS_TERMINAL_INFO = 0,
    UOS_TERMINAL_CLEAR = 1,
    UOS_TERMINAL_GET_MODE = 2,
    UOS_TERMINAL_SET_MODE = 3,
    UOS_TERMINAL_CPU_TIME = 4,
    UOS_TERMINAL_PIPE_JOB = 5,
    /* Sessions and process groups (task 574), (action, a, b, c):
     * SETSID() -> sid; SETPGID(pid, pgid) for the caller or a child in its
     * session, 0 meaning the caller or the target's own PID; GETPGID(pid)
     * and GETSID(pid), 0 for the caller; TCSETPGRP(pgid) and TCGETPGRP() on
     * the caller's controlling terminal; JOB_INFO(pid, struct uos_job_info *,
     * size). Group leaders cannot start a session (UOS_EACCES). */
    UOS_TERMINAL_SETSID = 6,
    UOS_TERMINAL_SETPGID = 7,
    UOS_TERMINAL_GETPGID = 8,
    UOS_TERMINAL_GETSID = 9,
    UOS_TERMINAL_TCSETPGRP = 10,
    UOS_TERMINAL_TCGETPGRP = 11,
    UOS_TERMINAL_JOB_INFO = 12
};
/* Process checkpoints (task 579). UOS_SYS_CHILD_CORE (pid, path, length,
 * UOS_CHILD_CHECKPOINT, struct uos_checkpoint_report *) writes the caller's
 * stopped child to a file: its writable memory, registers, signal actions,
 * open files, pipes held at both ends and timers. The report's reason says
 * why a process cannot be saved. Restore with UOS_SPAWN_RESTORE: the child
 * runs the same image, which must be unchanged and not position-independent,
 * with the caller's identity, permissions and limits, and a call it was
 * blocked in returns UOS_EINTR. */
#define UOS_CHILD_CHECKPOINT 0x434b5054u
enum {
    UOS_CKPT_SAVED,
    UOS_CKPT_NOT_STOPPED,
    UOS_CKPT_THREADS,
    UOS_CKPT_CHILDREN,
    UOS_CKPT_SOCKET,
    UOS_CKPT_DESCRIPTOR,
    UOS_CKPT_PIPE_DATA,
    UOS_CKPT_MAPPING,
    UOS_CKPT_STREAMS,
    UOS_CKPT_SIGNAL,
    UOS_CKPT_POSITION_INDEPENDENT,
    UOS_CKPT_TOO_LARGE
};
struct uos_checkpoint_report {
    uint32_t reason, slot;
    uint64_t pages, bytes;
};
_Static_assert(sizeof(struct uos_checkpoint_report) == 24, "checkpoint report ABI size");
enum { UOS_JOB_TERMINAL = 1, UOS_JOB_FOREGROUND = 2, UOS_JOB_SESSION_LEADER = 4, UOS_JOB_GROUP_LEADER = 8 };
struct uos_job_info {
    uint64_t pid, pgid, sid, foreground, user_us, system_us;
    uint64_t limits[UOS_RLIMIT_COUNT];
    uint32_t vt, flags;
};
_Static_assert(sizeof(struct uos_job_info) == 96, "job info ABI size");
enum { UOS_TTY_ECHO = 1, UOS_TTY_ICANON = 2, UOS_TTY_ISIG = 4, UOS_TTY_OPOST = 8, UOS_TTY_DEFAULT = 15 };
struct uos_cpu_time {
    uint64_t elapsed, user[4];
    uint32_t online, reserved;
};
enum { UOS_TERMINAL_FRAMEBUFFER = 1, UOS_TERMINAL_OUTPUT_FILE = 2, UOS_TERMINAL_PTY = 4 };
struct uos_terminal_info {
    uint32_t columns, rows, flags, reserved;
};
_Static_assert(sizeof(struct uos_terminal_info) == 16, "terminal information ABI size");
/* Optional shell-owned history and NUL-separated builtin names for the
 * interactive editor. History uses 128-byte slots and a next-write index. */
enum { UOS_LINE_HISTORY_MAX = 16, UOS_LINE_COMMAND_MAX = 320 };
struct uos_line_options {
    uint64_t history, commands;
    uint32_t count, next, command_bytes, reserved;
};
_Static_assert(sizeof(struct uos_line_options) == 32, "edit options ABI size");
enum {
    UOS_SYSTEM_STATS_VERSION = 1,
    UOS_SYSTEM_TIMER = 1,
    UOS_SYSTEM_PMM = 2,
    UOS_SYSTEM_HEAP = 4,
    UOS_SYSTEM_HEAP_FAILED = 8,
    UOS_SYSTEM_BOOT = 16,
    UOS_SYSTEM_DATA = 32,
    UOS_SYSTEM_DATA_FAILED = 64,
    /* EL0 may use FP/SIMD (saved per process), and the CPU implements the
     * Armv8 AES and SHA-256 instructions. */
    UOS_SYSTEM_FPSIMD = 128,
    UOS_SYSTEM_AES = 256,
    UOS_SYSTEM_SHA2 = 512,
    UOS_SYSTEM_PMULL = 1024
};
/* Aggregate boot-CPU counters and worker state. No kernel addresses or
 * per-process data. x0 is the destination and x1 is its exact byte size. */
struct uos_system_stats {
    uint32_t version, flags;
    uint64_t uptime_ms, timer_delivered, timer_skipped, unexpected_irqs;
    uint64_t ram_bytes, managed_pages, free_pages, allocated_pages, peak_pages, allocation_failures;
    uint64_t heap_bytes, heap_failures;
    uint32_t workers_ready, workers_parked, workers_faulted, workers_transitioning;
    uint32_t foreground, foreground_limit, services, service_limit;
    uint32_t runnable, sleeping, blocked;
    uint32_t files, file_limit, claims, claim_limit;
    uint32_t heap_pages, heap_objects, reserved;
};
_Static_assert(sizeof(struct uos_system_stats) == 176, "system statistics ABI size");
/* abi-v1:permissions:begin */
enum uos_permission {
    UOS_ALLOW_FILE_WRITE = 1,
    UOS_ALLOW_NETWORK = 2,
    UOS_ALLOW_SPAWN = 4,
    UOS_ALLOW_FD_PASS = 8,
    UOS_POLICY_ALL = UOS_ALLOW_FILE_WRITE | UOS_ALLOW_NETWORK | UOS_ALLOW_SPAWN | UOS_ALLOW_FD_PASS
};
/* abi-v1:permissions:end */
enum { UOS_RANDOM_MAX = 64 };
/* Fixed 48-byte result; unused/reserved bytes are always zero. Directory
 * index is a fresh traversal, not a stable cursor across filesystem edits. */
struct uos_entry {
    uint64_t bytes;
    uint32_t type, reserved;
    char name[32];
};
enum { UOS_DIRECTORY_ENTRIES = 4096 };
enum { UOS_V7_DIRECTORY_ENTRIES = 16752, UOS_V7_STREAM_BYTES = 64 * 1024 };
/* Empty path keeps the terminal/default stream. Output creates a new file;
 * existing files are refused. Paths are relative to the spawning process. */
struct uos_stdio {
    char input[256], output[256];
};
_Static_assert(sizeof(struct uos_stdio) == 512, "standard stream ABI size");
enum {
    UOS_JOB_MAX = 4,
    UOS_SPAWN_STDOUT_APPEND = 1,
    UOS_SPAWN_TERMINAL_IDLE = 2,
    UOS_SPAWN_INHERIT_STREAMS = 4,
    UOS_SPAWN_DEBUG = 8,
    UOS_SPAWN_PGROUP = 16, /* the child leads a new process group (task 574) */
    /* With UOS_SPAWN_PGROUP: the new group also becomes the terminal's
     * foreground group, if the caller's group is the foreground now. */
    UOS_SPAWN_FOREGROUND = 32,
    /* Task 579: argv[0] names a checkpoint file; the child is the saved
     * process, restored from it (see UOS_CHILD_CHECKPOINT). */
    UOS_SPAWN_RESTORE = 64,
    UOS_SPAWN_TIMEOUT_MAX = 300
};
enum { UOS_FILE = 1, UOS_DIRECTORY = 2 };
_Static_assert(sizeof(struct uos_entry) == 48, "directory ABI size");
/* Private dynamic page arena, separate from the executable and stack. */
struct uos_memory_info {
    uint64_t page_bytes, limit_pages, live_pages, peak_pages, allocations, free_calls;
};
_Static_assert(sizeof(struct uos_memory_info) == 48, "memory info ABI size");
/* Caller-local heap diagnostics, including unsuccessful resize attempts. */
struct uos_memory_pressure {
    uint64_t free_pages, largest_run;
    uint64_t quota_failures, fragmentation_failures, backing_failures, mapping_failures;
};
_Static_assert(sizeof(struct uos_memory_pressure) == 48, "memory pressure ABI size");
struct uos_pressure_notice {
    uint64_t sequence, free_pages, min_pages, low_pages, reclaim_runs, oom_stops;
};
_Static_assert(sizeof(struct uos_pressure_notice) == 48, "pressure notice ABI size");
/* One coherent snapshot of the active foreground batch. No kernel addresses,
 * arguments, credentials, cwd or environment are exported. Unused bytes zero. */
enum { UOS_PROCESS_MAX = 3, UOS_PROCESS_VERSION = 1, UOS_PROCESS_SELF = 1, UOS_PROCESS_CHILD = 2 };
enum { UOS_PROCESS_MAX_V2 = 5, UOS_PROCESS_VERSION_V2 = 2 };
enum { UOS_PROCESS_MAX_V3 = 9, UOS_PROCESS_VERSION_V3 = 3, UOS_PROCESS_SERVICE = 4, UOS_PROCESS_THREAD = 8 };
enum { UOS_PROCESS_MAX_V4 = 11, UOS_PROCESS_VERSION_V4 = 4 };
enum { UOS_PROCESS_PAGE_MAX = 8, UOS_PROCESS_VERSION_PAGE = 5 };
enum { UOS_PIPE_STAGES = 7, UOS_PIPE_APPEND = 1, UOS_PIPE_INHERIT_STREAMS = 2 };
enum uos_process_state {
    UOS_PROCESS_RUNNING = 1,
    UOS_PROCESS_READY,
    UOS_PROCESS_SLEEPING,
    UOS_PROCESS_INPUT,
    UOS_PROCESS_WAIT_CHILD,
    UOS_PROCESS_PIPE_READ,
    UOS_PROCESS_PIPE_WRITE,
    UOS_PROCESS_EXITED,
    UOS_PROCESS_FAULTED,
    UOS_PROCESS_TIMEOUT,
    UOS_PROCESS_CANCELLED,
    UOS_PROCESS_UDP_WAIT,
    UOS_PROCESS_IPC_SEND,
    UOS_PROCESS_IPC_RECV,
    UOS_PROCESS_SIGNAL_WAIT,
    UOS_PROCESS_WORD_WAIT,
    UOS_PROCESS_THREAD_JOIN,
    UOS_PROCESS_STOPPED,
    UOS_PROCESS_FILE_LOCK_WAIT
};
enum { UOS_THREAD_CANCEL_WAIT = 1, UOS_THREAD_DETACH = 2 };
/* Threads per process (task 547: was 3). Each thread also takes a foreground
 * slot and charges its context and stack pages to the process budget. */
enum { UOS_THREADS_MAX = 64, UOS_THREAD_STACK_PAGES = 4 };
enum {
    UOS_CLONE_VM = 1,
    UOS_CLONE_FILES = 2,
    UOS_CLONE_THREAD = 4,
    UOS_CLONE_NEWPID = 8,
    UOS_CLONE_NEWNS = 16,
    UOS_CLONE_NEWNET = 32
};
struct uos_process_entry {
    uint64_t pid, parent_pid, syscalls, dispatches, heap_pages;
    uint32_t state, flags;
    int32_t exit_code;
    uint32_t reserved;
    char path[256];
};
struct uos_process_table {
    uint32_t version, count;
    uint64_t caller_pid;
    struct uos_process_entry entries[UOS_PROCESS_MAX];
};
struct uos_process_table_v2 {
    uint32_t version, count;
    uint64_t caller_pid;
    struct uos_process_entry entries[UOS_PROCESS_MAX_V2];
};
struct uos_process_entry_v3 {
    struct uos_process_entry process;
    uint64_t user_ticks, ready_ticks;
    uint32_t quantum_ticks, reserved;
};
/* Fixed compatibility snapshots. Services see only their own row. */
struct uos_process_table_v3 {
    uint32_t version, count;
    uint64_t caller_pid;
    struct uos_process_entry_v3 entries[UOS_PROCESS_MAX_V3];
};
struct uos_process_table_v4 {
    uint32_t version, count;
    uint64_t caller_pid;
    struct uos_process_entry_v3 entries[UOS_PROCESS_MAX_V4];
};
/* Start with cursor zero. A nonzero next_cursor resumes the slot scan. */
struct uos_process_page {
    uint32_t version, count;
    uint64_t caller_pid, next_cursor;
    struct uos_process_entry_v3 entries[UOS_PROCESS_PAGE_MAX];
};
struct uos_child_info {
    uint64_t pid;
    uint32_t state, finished;
    int32_t exit_code;
    uint32_t reserved;
};
_Static_assert(sizeof(struct uos_process_entry) == 312, "process entry ABI size");
_Static_assert(sizeof(struct uos_process_table) == 952, "process table ABI size");
_Static_assert(sizeof(struct uos_process_table_v2) == 1576, "process table v2 ABI size");
_Static_assert(sizeof(struct uos_process_entry_v3) == 336, "process entry v3 ABI size");
_Static_assert(sizeof(struct uos_process_table_v3) == 3040, "process table v3 ABI size");
_Static_assert(sizeof(struct uos_process_table_v4) == 3712, "process table v4 ABI size");
_Static_assert(sizeof(struct uos_process_page) == 2712, "process page ABI size");
_Static_assert(sizeof(struct uos_child_info) == 24, "child info ABI size");
enum { UOS_SCHED_LOW = 1, UOS_SCHED_NORMAL = 2, UOS_SCHED_HIGH = 4 };
/* Tick samples taken while EL0 is executing. Ready ticks count samples
 * when this process was runnable but another process was executing. */
struct uos_sched_info {
    uint64_t pid, user_ticks, ready_ticks;
    uint32_t quantum_ticks, reserved;
};
_Static_assert(sizeof(struct uos_sched_info) == 32, "scheduler info ABI size");
enum {
    UOS_SCHED_CPU_GET = 0,
    UOS_SCHED_AFFINITY = 1,
    UOS_SCHED_CPUSET = 2,
    UOS_SCHED_DEADLINE = 3,
    UOS_SCHED_WEIGHTED = 4,
    UOS_SCHED_SNAPSHOT = 5,
    /* Fixed-priority real-time class (task 542): argument 1..UOS_SCHED_RT_MAX
     * runs the task before every fair task; 0 returns it to the fair class. */
    UOS_SCHED_REALTIME = 6
};
enum { UOS_SCHED_RT_MAX = 99 };
enum {
    UOS_SNAPSHOT_PROCESS = 1,
    UOS_SNAPSHOT_ROOT = 2,
    UOS_SNAPSHOT_BOOT = 4,
    UOS_SNAPSHOT_DATA = 8,
    UOS_SNAPSHOT_LOOPBACK = 16,
    UOS_SNAPSHOT_CPU_SHIFT = 8
};
struct uos_cpu_schedule {
    uint32_t affinity, cpuset, online, cpu;
    uint32_t base_priority, effective_priority, deadline_cpu, reserved;
    uint64_t releases, throttles, misses, visited;
};
struct uos_deadline_schedule {
    uint32_t runtime_us, deadline_us, period_us, reserved;
};
enum { UOS_IPC_BYTES = 96, UOS_IPC_DEPTH = 4, UOS_WAIT_MAX_MS = 10000 };
/* Direct IPC send uses peer as the destination PID. Channel send requires
 * peer=0. Receive returns the sender PID. A transferred handle arrives CLOEXEC. */
struct uos_message {
    uint64_t peer, handle;
    uint32_t bytes, rights;
    unsigned char data[UOS_IPC_BYTES];
};
_Static_assert(sizeof(struct uos_message) == 120, "IPC message ABI size");
enum { UOS_PORT_MAX = 4, UOS_CHANNEL_MAX = 8, UOS_PORT_NAME_MAX = 15 };
struct uos_port_entry {
    uint64_t pid;
    uint32_t pending, active;
    char name[UOS_PORT_NAME_MAX + 1];
};
struct uos_port_table {
    uint32_t count, reserved;
    struct uos_port_entry entries[UOS_PORT_MAX];
};
_Static_assert(sizeof(struct uos_port_table) == 136, "IPC port inventory ABI size");
enum { UOS_EVENT_MAX = UOS_CHANNEL_MAX + 1 };
enum uos_event_source {
    UOS_EVENT_LISTENER = 1,
    UOS_EVENT_CHANNEL,
    UOS_EVENT_MAILBOX,
    UOS_EVENT_CHILD,
    UOS_EVENT_SIGNAL,
    UOS_EVENT_TIMER,
    UOS_EVENT_UDP,
    UOS_EVENT_TCP,
    UOS_EVENT_FD
};
enum {
    UOS_EVENT_READ = 1,
    UOS_EVENT_WRITE = 2,
    UOS_EVENT_HANGUP = 4,
    UOS_EVENT_ERROR = 8,
    UOS_EVENT_FIN_ACK = 16,
    UOS_EVENT_WRITE_CLOSED = 32,
    UOS_EVENT_INVALID = 64
};
/* READ includes file/pipe EOF and TCP data or EOF. WRITE applies to
 * channels, sockets and writable descriptors.
 * HANGUP and socket ERROR are output flags and wake any interest.
 * TCP accepts FIN_ACK as an interest and reports WRITE_CLOSED for WRITE.
 * Mailbox object zero watches any direct message. Signal uses zero. */
struct uos_event {
    uint64_t object;
    uint32_t source;
    uint16_t events, revents;
};
_Static_assert(sizeof(struct uos_event) == 16, "event wait ABI size");
/* Pass UOS_EVENT_POLL as argument four to UOS_SYS_EVENT_WAIT. The same
 * readiness bits apply. Negative descriptors are ignored. Start edge
 * subscriptions with cursor zero, then keep the returned cursor per row. */
enum { UOS_EVENT_POLL = 0x504f4c4c, UOS_POLL_EDGE = 1 };
struct uos_poll_fd {
    int32_t fd;
    uint16_t events, revents;
    uint32_t flags, reserved;
    uint64_t cursor;
};
_Static_assert(sizeof(struct uos_poll_fd) == 24, "poll descriptor ABI size");
/* Event sets (task 550): a persistent interest list over every event source.
 * Pass UOS_EVENT_SET as argument four of UOS_SYS_EVENT_WAIT:
 *   (UOS_ESET_CREATE, 0, 0, SET)                     -> set id
 *   (UOS_ESET_CTL, id, &uos_event_set_ctl, SET)       add, modify or delete
 *   (UOS_ESET_WAIT, id, out, SET, capacity, ms)       -> ready count
 *   (UOS_ESET_CLOSE, id, 0, SET)
 * Level entries report while ready, edge entries when a bit rises, one-shot
 * entries once until modified. Each report carries the entry's cookie. */
enum {
    UOS_EVENT_SET = 0x45534554,
    UOS_ESET_CREATE = 1,
    UOS_ESET_CTL,
    UOS_ESET_WAIT,
    UOS_ESET_CLOSE,
    UOS_ESET_ADD = 1,
    UOS_ESET_MOD,
    UOS_ESET_DEL,
    UOS_ESET_EDGE = 1,
    UOS_ESET_ONESHOT = 2,
    UOS_EVENT_SET_ENTRIES = 512,
    UOS_EVENT_SETS = 4
};
struct uos_event_set_ctl {
    uint32_t op, flags;
    uint64_t cookie;
    struct uos_event event;
};
struct uos_event_ready {
    uint64_t cookie;
    uint32_t source;
    uint16_t events, revents;
};
_Static_assert(sizeof(struct uos_event_set_ctl) == 32 && sizeof(struct uos_event_ready) == 16, "event set ABI sizes");
enum { UOS_NET_STATS_VERSION = 1, UOS_SOCKET_INFO_VERSION = 1 };
/* Session counters reset on a successful start and remain readable after
 * shutdown. Address and slot counts describe the current state. */
struct uos_net_session {
    uint64_t generation;
    uint32_t used, limit;
    uint8_t ipv4[4], prefix, online;
    uint16_t reserved;
};
struct uos_tcp_stats {
    struct uos_net_session session;
    uint32_t connecting, established, failed, closing, time_wait, reserved;
    uint64_t arp_requests, arp_failures, segments_tx, retransmissions, bytes_tx, bytes_rx, fin_acked, resets, timeouts;
};
struct uos_udp_stats {
    struct uos_net_session session;
    uint64_t arp_requests, arp_failures, datagrams_tx, datagrams_rx, bytes_tx, bytes_rx, full_drops, timeouts;
};
struct uos_net_stats {
    uint32_t version, reserved;
    struct uos_tcp_stats tcp;
    struct uos_udp_stats udp;
};
enum {
    UOS_SOCKET_DATAGRAM = 1,
    UOS_SOCKET_CONNECTING,
    UOS_SOCKET_ESTABLISHED,
    UOS_SOCKET_FAILED,
    UOS_SOCKET_LISTENING
};
enum { UOS_SOCKET_TX_PENDING = 1, UOS_SOCKET_RX_PENDING = 2, UOS_SOCKET_PEER_FIN = 4 };
/* Only the owning process can query a handle. This copies no payloads,
 * peer hardware addresses, sequence numbers or kernel addresses. */
struct uos_socket_info {
    uint32_t version, state, ready, flags;
    int64_t error;
    uint32_t tx_bytes, rx_bytes;
    uint8_t peer_ip[4];
    uint16_t local_port, peer_port;
};
_Static_assert(sizeof(struct uos_net_stats) == 216, "network statistics ABI size");
_Static_assert(sizeof(struct uos_socket_info) == 40, "socket information ABI size");
enum {
    UOS_TIMER_OPEN = 1,
    UOS_TIMER_ARM_REL,
    UOS_TIMER_ARM_ABS,
    UOS_TIMER_DISARM,
    UOS_TIMER_INFO,
    UOS_TIMER_READ,
    UOS_TIMER_CLOSE,
    UOS_TIMER_NOTIFY,
    UOS_TIMER_ARM_REL_US,
    UOS_TIMER_ARM_ABS_US,
    UOS_TIMER_INFO_US
};
enum { UOS_TIMER_MAX = 64, UOS_TIMER_OWNER_MAX = 64, UOS_TIMER_MAX_MS = 3600000 };
/* Times are milliseconds in the UOS_SYS_TIME_MS clock domain. A zero
 * deadline means disarmed. An interval of zero selects a one-shot. */
struct uos_timer_info {
    uint64_t deadline_ms, interval_ms, pending;
};
_Static_assert(sizeof(struct uos_timer_info) == 24, "timer object ABI size");
/* The same timer can also be queried in the UOS_SYS_TIME_US clock domain. */
struct uos_timer_info_us {
    uint64_t deadline_us, interval_us, pending;
};
_Static_assert(sizeof(struct uos_timer_info_us) == 24, "microsecond timer object ABI size");
enum {
    UOS_SIGINT = 2,
    UOS_SIGUSR1 = 10,
    /* Task 548: a SIGSEGV handler gets the fault address in its second
     * argument, and returning retries the faulting instruction. */
    UOS_SIGSEGV = 11,
    UOS_SIGALRM = 14,
    UOS_SIGTERM = 15,
    UOS_SIGCHLD = 17, /* posted to a parent with a handler when a child stops (task 548) */
    UOS_SIGCONT = 18,
    UOS_SIGTSTP = 20,
    UOS_SIGWINCH = 28,
    /* Task 574: a background job that reads its terminal gets SIGTTIN, which
     * stops its process group unless handled; blocked or ignored, the read
     * fails with UOS_EIO. Numbers differ from Linux, whose 21 and 22 are
     * real-time signals here. SIGTTOU is reserved. */
    UOS_SIGTTIN = 29,
    UOS_SIGTTOU = 30,
    UOS_SIGSYS = 31,
    /* Task 576: queued real-time signals, delivered lowest number first and
     * in order of sending within one number. Their default ends the process. */
    UOS_SIGRTMIN = 21,
    UOS_SIGRTMAX = 27
};
/* Task 576. A handler installed with UOS_SA_SIGINFO gets (signal, siginfo,
 * 0); the siginfo lives on the signal frame until the handler returns.
 * sigqueue: UOS_SYS_SIGNAL_SEND (pid, signal, value, UOS_SIGNAL_QUEUE).
 * Take one pending signal of a mask, blocked or not, without a handler:
 * UOS_SYS_SIGNAL_WAIT (mask, UOS_SIGNAL_TAKE, siginfo out or 0) -> signal or
 * UOS_EAGAIN; wait for it with a UOS_EVENT_SIGNAL entry whose object is the
 * mask. A full queue makes sigqueue return UOS_EAGAIN. */
enum {
    UOS_SIGNAL_QUEUE = 0x53494751,
    UOS_SIGNAL_TAKE = 2,
    UOS_SIGQUEUE_MAX = 32,
    UOS_SI_USER = 0,
    UOS_SI_QUEUE = -1,
    UOS_SI_TIMER = -2,
    UOS_SI_KERNEL = 0x80,
    UOS_SEGV_MAPERR = 1,
    UOS_SEGV_ACCERR = 2,
    UOS_CLD_STOPPED = 5
};
struct uos_siginfo {
    int32_t signo, code;
    uint64_t pid;
    uint32_t uid, reserved;
    uint64_t addr, value;
};
_Static_assert(sizeof(struct uos_siginfo) == 40, "siginfo ABI size");
struct uos_sigaction {
    uint64_t handler, restorer;
};
enum {
    UOS_SIG_EXTENDED = 1,
    UOS_SIG_MASK = 2,
    UOS_SIG_STACK = 3,
    UOS_SA_ONSTACK = 1,
    UOS_SA_NODEFER = 2,
    UOS_SA_RESTART = 4, /* restart an interrupted wait instead of returning EINTR (task 548) */
    UOS_SA_SIGINFO = 8, /* the handler gets a struct uos_siginfo (task 576) */
    UOS_SS_DISABLE = 1,
    UOS_SS_ONSTACK = 2,
    UOS_SIG_BLOCK = 0,
    UOS_SIG_UNBLOCK = 1,
    UOS_SIG_SETMASK = 2,
    UOS_SIGSTACK_MIN = 4096
};
enum { UOS_SIGNAL_SUSPEND = 1 };
struct uos_sigaction_ex {
    struct uos_sigaction code;
    uint64_t mask, flags;
};
struct uos_sigstack {
    uint64_t base, bytes, flags;
};
struct uos_signal_frame {
    uint64_t cookie, signal;
};
enum { UOS_WNOHANG = 1 };
enum { UOS_STOP_EXIT = 1, UOS_STOP_FAULT, UOS_STOP_TIMEOUT, UOS_STOP_SIGNAL, UOS_STOP_KERNEL, UOS_STOP_OOM };
enum { UOS_PROCESS_EVENT_VERSION = 1, UOS_PROCESS_EVENT_ROWS = 8 };
enum { UOS_PROCESS_EVENT_START = 1, UOS_PROCESS_EVENT_EXEC, UOS_PROCESS_EVENT_STOP, UOS_PROCESS_EVENT_REAP };
enum {
    UOS_PROCESS_ROLE_ROOT = 1,
    UOS_PROCESS_ROLE_CHILD,
    UOS_PROCESS_ROLE_PIPE,
    UOS_PROCESS_ROLE_SERVICE,
    UOS_PROCESS_ROLE_THREAD
};
enum { UOS_PROCESS_EVENT_CLEANUP_FAILED = 1 };
struct uos_process_event {
    uint64_t sequence, uptime_ms, pid, ppid;
    uint32_t event, role, reason, code, signal, flags;
};
/* 'after' is the last sequence processed. 'cursor' advances through hidden
 * records as well as returned records. 'expired' counts overwritten
 * global sequence positions, independent of the current reader's scope. */
struct uos_process_events {
    uint64_t cursor, latest, expired;
    uint32_t version, count;
    struct uos_process_event rows[UOS_PROCESS_EVENT_ROWS];
};
_Static_assert(sizeof(struct uos_process_event) == 56, "process event row ABI size");
_Static_assert(sizeof(struct uos_process_events) == 480, "process events ABI size");
enum { UOS_FAULT_FAR_VALID = 1 };
struct uos_fault_info {
    uint64_t pid, pc, esr, far;
    uint32_t reason, code, signal, flags;
};
_Static_assert(sizeof(struct uos_fault_info) == 48, "process stop ABI size");
/* Register-only user core. Architecture uses the ELF machine ID. The
 * x86_64 order is r15..r8, rbp, rdi, rsi, rdx, rcx, rbx, rax.
 * AArch64 and RV64 use architectural x-register order. In fault.esr,
 * AArch64 stores ESR_EL1, RV64 stores scause, and x86_64 stores the CPU error code. */
enum { UOS_CORE_VERSION = 1, UOS_CORE_X86_64 = 62, UOS_CORE_AARCH64 = 183, UOS_CORE_RISCV64 = 243 };
struct uos_child_core {
    uint32_t version, architecture, register_count, reserved;
    struct uos_fault_info fault;
    uint64_t stack_pointer, status, registers[32];
    unsigned char image_sha256[32];
};
_Static_assert(sizeof(struct uos_child_core) == 368, "user core ABI size");
enum { UOS_VM_MAX_PAGES = 32, UOS_VM_MAX_REGIONS = 4 };
enum { UOS_VM_FILE_BACKED = 1, UOS_VM_SHARED = 2, UOS_VM_PEER = 4, UOS_VM_DEMAND = 8 };
enum {
    UOS_MAP_PRIVATE = 1,
    UOS_MAP_SHARED = 2,
    UOS_MAP_ANON = 4,
    UOS_MAP_NUMBERED = 8,
    UOS_MAP_HUGETLB = 16,
    UOS_MAP_JIT = 32,
    /* Never back this mapping with transparent 2 MiB blocks (task 567), like
     * MADV_NOHUGEPAGE: for programs that measure 4 KiB paging. */
    UOS_MAP_NOHUGE = 64
};
enum { UOS_PROT_EXEC = 4 };
#define UOS_HUGE_PAGE_SIZE (2ULL << 20)
struct uos_vm_entry {
    uint64_t token, address, file_offset;
    uint32_t bytes, pages, rights, ceiling, flags, resident_pages;
};
/* PID zero queries the caller. Direct-child queries omit tokens, virtual
 * addresses and file offsets. resident_pages is zero for non-demand rows. */
struct uos_vm_info {
    uint64_t pid;
    uint32_t count, pages, page_limit, reserved;
    struct uos_vm_entry entries[UOS_VM_MAX_REGIONS];
};
_Static_assert(sizeof(struct uos_vm_entry) == 48, "VM entry ABI size");
_Static_assert(sizeof(struct uos_vm_info) == 216, "VM inventory ABI size");
/* Query an existing path's mount; zero write limit means read-only. */
enum {
    UOS_FS_RAM = 1,
    UOS_FS_FAT = 2,
    UOS_FS_SNAPSHOT = 3,
    UOS_FS_PROC = 4,
    UOS_FS_DEV = 5,
    UOS_FS_9P = 6,
    UOS_FS_ISO = 7,
    UOS_FS_FUSE = 8,
    UOS_FS_READONLY = 1,
    UOS_FS_VOLATILE = 2,
    UOS_FS_MODE_BITS = 4
};
struct uos_fs_info {
    uint64_t max_write_bytes;
    uint32_t type, version, node_limit, used_nodes;
    uint64_t flags;
};
_Static_assert(sizeof(struct uos_fs_info) == 32, "filesystem info ABI size");
enum { UOS_READ = 1, UOS_WRITE = 2, UOS_CREATE = 4, UOS_TRUNC = 8, UOS_EXCL = 16, UOS_APPEND = 32, UOS_CLOEXEC = 64 };
/* File length and offset in bytes. Flags contain only READ, WRITE and APPEND. */
struct uos_file_info {
    uint64_t bytes, offset;
    uint32_t flags, reserved;
};
_Static_assert(sizeof(struct uos_file_info) == 24, "file-handle info ABI size");
enum { UOS_FD_MAX = 16 }; /* Legacy fd-list ABI width. */
enum { UOS_AARCH64_FILE_HANDLES = 128 };
enum { UOS_NUMBERED_FD_MAX = 68 };
enum uos_numbered_fd_op {
    UOS_NFD_OPEN = 1,
    UOS_NFD_READ,
    UOS_NFD_WRITE,
    UOS_NFD_CLOSE,
    UOS_NFD_DUP2,
    UOS_NFD_SEEK,
    UOS_NFD_UDP_OPEN,
    UOS_NFD_TCP_OPEN,
    UOS_NFD_TCP_LISTEN,
    UOS_NFD_TCP_ACCEPT,
    UOS_NFD_TCP_SHUTDOWN,
    UOS_NFD_TIMER_OPEN,
    UOS_NFD_TIMER_ARM_US,
    UOS_NFD_TIMER_DISARM,
    UOS_NFD_PORT_LISTEN,
    UOS_NFD_PORT_CONNECT,
    UOS_NFD_PORT_ACCEPT,
    UOS_NFD_CHANNEL_SEND,
    UOS_NFD_CHANNEL_RECV,
    UOS_NFD_SOCKET,
    UOS_NFD_BIND,
    UOS_NFD_LISTEN,
    UOS_NFD_CONNECT,
    UOS_NFD_ACCEPT,
    UOS_NFD_SENDMSG,
    UOS_NFD_RECVMSG,
    UOS_NFD_PIPE,
    UOS_NFD_IOCTL,
    UOS_NFD_OPEN_MODE,
    UOS_NFD_WATCH,
    UOS_NFD_LOCK,
    UOS_NFD_PTY,
    UOS_NFD_SYNC,
    UOS_NFD_TCP_LISTEN_CONFIG,
    UOS_NFD_FSTAT,
    /* Open a memory-pressure descriptor (task 536): readable when reclaim,
     * a refused user allocation or an OOM stop happened since the last read,
     * or while free memory is below the low watermark. Read one notice. */
    UOS_NFD_PRESSURE_OPEN,
    /* Shared memory (task 578). SHM_OPEN(name, length, flags) opens or, with
     * UOS_CREATE, creates a named object; names are "/" plus up to 30
     * printable characters without "/". flags take UOS_READ, UOS_WRITE,
     * UOS_CREATE, UOS_EXCL, UOS_TRUNC and UOS_CLOEXEC. SHM_UNLINK(name,
     * length) removes a name; MEMFD(0, 0, flags) makes an unnamed object;
     * SHM_TRUNCATE(fd, bytes) sets the size, at most UOS_SHM_MAX_BYTES, and
     * refuses to shrink a mapped object with EBUSY. Map with UOS_MAP_NUMBERED;
     * UOS_NFD_FSTAT reports the size. */
    UOS_NFD_SHM_OPEN,
    UOS_NFD_SHM_UNLINK,
    UOS_NFD_MEMFD,
    UOS_NFD_SHM_TRUNCATE
};
#define UOS_SHM_MAX_BYTES (64ULL << 20)
enum { UOS_FS_CREATE = 1, UOS_FS_MODIFY = 2, UOS_FS_DELETE = 4, UOS_FS_RENAME = 8, UOS_FS_OVERFLOW = 16 };
enum { UOS_FS_RECURSIVE = 32 };
struct uos_fs_event {
    uint32_t kind, reserved;
    char path[256], target[256];
};
enum { UOS_LOCK_UNLOCK = 0, UOS_LOCK_SHARED = 1, UOS_LOCK_EXCLUSIVE = 2, UOS_LOCK_WHOLE = 4 };
struct uos_file_lock {
    uint64_t first, length;
    uint32_t mode, timeout_ms;
};
enum {
    UOS_IOCTL_TTY_SIZE = 1,
    UOS_IOCTL_FB_MODE = 2,
    UOS_IOCTL_BLOCK_BYTES = 3,
    UOS_IOCTL_PTY_RESIZE = 4,
    UOS_IOCTL_PTY_EOF = 5,
    UOS_IOCTL_PTY_PEER = 6,
    UOS_IOCTL_TTY_MODE = 7,
    UOS_IOCTL_TTY_SET_MODE = 8,
    UOS_IOCTL_TUN_ATTACH = 9,
    UOS_IOCTL_TUN_DETACH = 10,
    UOS_IOCTL_TUN_READ = 11,
    UOS_IOCTL_TUN_WRITE = 12,
    UOS_IOCTL_GPIO_INFO = 13,
    UOS_IOCTL_GPIO_CONFIG = 14,
    UOS_IOCTL_GPIO_READ = 15,
    UOS_IOCTL_GPIO_WRITE = 16,
    UOS_IOCTL_AUDIO_INFO = 17,
    UOS_IOCTL_AUDIO_CAPTURE = 18
};

struct uos_audio_info {
    uint32_t sample_rate, channels, bits, streaming, capturing, tx_room, rx_available;
};
enum { UOS_GPIO_OUTPUT = 1, UOS_GPIO_IRQ_RISING = 2, UOS_GPIO_IRQ_FALLING = 4, UOS_GPIO_IRQ_LEVEL_HIGH = 8 };
struct uos_gpio_info {
    uint32_t pins, irq_intid;
    uint64_t base, total_irqs;
    uint32_t dir_mask, data_mask, irq_mask, reserved;
};
struct uos_gpio_pin {
    uint32_t pin, flags, value, events;
};
enum { UOS_TUN_MTU = 1280, UOS_TUN_FORWARD = 1 };
struct uos_tun_config {
    uint8_t peer4[4], peer6[16];
    uint32_t flags;
    uint16_t carrier, reserved;
};
struct uos_tun_io {
    uint32_t bytes;
    uint8_t packet[UOS_TUN_MTU];
};
struct uos_fb_mode {
    uint32_t width, height, stride, format;
    uint64_t bytes;
};
struct uos_tty_size {
    uint32_t columns, rows;
};
enum { UOS_AF_UNIX = 1, UOS_SOCK_STREAM = 1, UOS_SOCK_DGRAM = 2 };
enum { UOS_LOCAL_NAME_MAX = 47, UOS_LOCAL_MSG_MAX = 512, UOS_LOCAL_BACKLOG_MAX = 8 };
enum { UOS_MSG_TRUNC = 1, UOS_MSG_CTRUNC = 2, UOS_MSG_DISCARD_RIGHTS = 4, UOS_MSG_INHERIT_RIGHTS = 8 };
/* Name is a destination on send and the source on receive. fd=-1 omits
 * ancillary data on send. Received files get a numbered CLOEXEC slot. */
struct uos_local_message {
    uint64_t data;
    uint32_t bytes, flags;
    int32_t fd;
    uint32_t rights;
    char name[UOS_LOCAL_NAME_MAX + 1];
};
_Static_assert(sizeof(struct uos_local_message) == 72, "local socket message ABI");
enum { UOS_LOCAL_RIGHTS_MAX = 16, UOS_LOCAL_MSG_VECTOR = 1 };
struct uos_local_right {
    int32_t fd;
    uint32_t rights;
};
/* count is the control array length on send and its capacity on receive.
 * A successful receive sets it to the number of installed descriptors. */
struct uos_local_msgvec {
    struct uos_local_message message;
    uint32_t count, reserved;
    struct uos_local_right entries[UOS_LOCAL_RIGHTS_MAX];
};
_Static_assert(sizeof(struct uos_local_msgvec) == 208, "local socket vector ABI");
/* Timer reads return one uint64_t expiry count. Socket and timer I/O can
 * return UOS_EAGAIN; wait on UOS_EVENT_FD before retrying. */
struct uos_fd_entry {
    uint64_t token;
    uint32_t bytes, offset, flags, descriptor_flags;
};
struct uos_fd_table {
    uint32_t count, reserved;
    struct uos_fd_entry entries[UOS_FD_MAX];
};
_Static_assert(sizeof(struct uos_fd_table) == 392, "file-handle table ABI size");
enum { UOS_PROFILE_SAVE = 1, UOS_PROFILE_LOAD = 2 };
enum { UOS_SEEK_SET = 0, UOS_SEEK_CUR = 1, UOS_SEEK_END = 2 };
enum { UOS_UDP_MAX_BYTES = 256, UOS_UDP_MAX_WAIT_MS = 10000 };
enum { UOS_UDP_DNS = 1, UOS_UDP_DNS_BYTES = 512 };
/* Open mode for one datagram per tunnel packet (task 589): IPv4 payloads up
 * to UOS_UDP_LARGE_BYTES. A link whose driver cannot carry the frame fails
 * the send with UOS_EMSGSIZE. */
enum { UOS_UDP_LARGE = 2, UOS_UDP_LARGE_BYTES = 1452 };
/* Connected IPv4 for a single LAN peer. Port fields use host byte order.
 * Zero local_port selects an available ephemeral port. */
struct uos_udp_peer {
    uint8_t ipv4[4];
    uint16_t port, local_port;
};
_Static_assert(sizeof(struct uos_udp_peer) == 8, "UDP peer ABI size");
enum { UOS_TCP_MAX_BYTES = 512 };
struct uos_tcp_peer {
    uint8_t ipv4[4];
    uint16_t port, reserved;
};
enum { UOS_TCP_CLOSE_ABORT = 1 };
_Static_assert(sizeof(struct uos_tcp_peer) == 8, "TCP peer ABI size");
struct uos_utc_time {
    uint64_t unix_seconds;
    uint32_t age_seconds, remaining_seconds;
};
_Static_assert(sizeof(struct uos_utc_time) == 16, "UTC time ABI size");
enum {
    UOS_REL_TRUST_LIST = 1,
    UOS_REL_TRUST_CLEAR = 2,
    UOS_REL_TRUST_SET = 3,
    UOS_REL_TRUST_ADD = 4,
    UOS_REL_TRUST_DROP = 5,
    UOS_REL_TRUST_SAVE = 6,
    UOS_REL_TRUST_ROTATE = 7,
    UOS_REL_PKG_REFRESH = 8,
    UOS_REL_PKG_INSTALL = 9,
    UOS_REL_OS_STATUS = 10,
    UOS_REL_OS_INSTALL = 11,
    UOS_REL_OS_UPGRADE = 12,
    UOS_REL_OS_COMMIT = 13,
    UOS_REL_OS_ROLLBACK = 14,
    UOS_REL_OS_RECOVER = 15,
    UOS_REL_PKG_AVAILABLE = 16,
    UOS_REL_PKG_INSTALLED,
    UOS_REL_PKG_PREVIEW,
    UOS_REL_PKG_APPLY,
    UOS_REL_PKG_REMOVE,
    UOS_REL_PKG_ROLLBACK
};
enum { UOS_PKG_PLAN_ROWS = 4 };
struct uos_pkg_row {
    char name[17], version[16];
    uint8_t stage;
};
struct uos_pkg_report {
    uint32_t count;
    uint32_t reserved;
    uint64_t stage_bytes;
    unsigned char signer[32], catalog[32], plan[32];
    struct uos_pkg_row rows[UOS_PKG_PLAN_ROWS];
};
struct uos_trust_info {
    uint64_t epoch;
    uint32_t count, reserved;
    unsigned char pins[4][32];
};
_Static_assert(sizeof(struct uos_trust_info) == 144, "trust info ABI size");
struct uos_release_status {
    uint32_t version, state, generation, active_slot, staged_slot, pending_slot;
    uint32_t attempts_left, active_sequence, staged_sequence, last_error;
    unsigned char active_digest[32], staged_digest[32];
};
_Static_assert(sizeof(struct uos_release_status) == 104, "release status ABI size");
struct uos_release_request {
    uint32_t flags, cut_step, reserved[2];
    char target[32];
    char version[32];
    char primary[256];
    char secondary[256];
    unsigned char pin[32];
};
_Static_assert(sizeof(struct uos_release_request) == 624, "release request ABI size");
/* abi-v1:errors:begin */
#define UOS_ERROR (-1LL)
#define UOS_EFAULT (-2LL)
#define UOS_EOF (-3LL)
#define UOS_ENOTTY (-4LL)
#define UOS_EPIPE (-5LL)
#define UOS_ENOENT (-6LL)
#define UOS_EEXIST (-7LL)
#define UOS_EBUSY (-8LL)
#define UOS_EXDEV (-9LL)
#define UOS_EROFS (-10LL)
#define UOS_EISDIR (-11LL)
#define UOS_ENOSPC (-12LL)
#define UOS_ENOMEM (-13LL)
#define UOS_ECHILD (-14LL)
#define UOS_EAGAIN (-15LL)
#define UOS_ENETDOWN (-16LL)
#define UOS_ETIMEDOUT (-17LL)
#define UOS_EMSGSIZE (-18LL)
#define UOS_EBADF (-19LL)
#define UOS_EHOSTUNREACH (-20LL)
#define UOS_ECONNRESET (-21LL)
#define UOS_ENOTIME (-22LL)
#define UOS_ECERTTIME (-23LL)
#define UOS_ENORANDOM (-24LL)
#define UOS_EINTR (-25LL)
#define UOS_EACCES (-26LL)
#define UOS_ELOOP (-27LL)
#define UOS_EDEADLK (-28LL)
#define UOS_EOWNERDEAD (-29LL)
#define UOS_ESTOPPED (-30LL)
#define UOS_EIO (-31LL)
/* abi-v1:errors:end */
_Static_assert(
    UOS_ESTOPPED == -30 && UOS_ESTOPPED != UOS_EDEADLK && UOS_ESTOPPED != UOS_EOWNERDEAD,
    "ABI v1.1 unique UOS_ESTOPPED");
#define UOS_TID_ERRNO_SLOT 1
#endif
