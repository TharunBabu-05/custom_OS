/* Private process and syscall contracts. Public entry points remain in process.h. */
#ifndef OUROS_PROCESS_INTERNAL_H
#define OUROS_PROCESS_INTERNAL_H

/* Ordinary process owners start at sequence 1, which is public PID 2.
 * The boot-selected init uses the reserved sequence-zero owner (PID 1). */
#define PROCESS_INIT_OWNER (1ULL << 63)
#define PROCESS_PIPE_OUTPUT_OWNER (UINT64_MAX - 4)

#include "fb_desktop.h"
/* The boot CPU owns process and driver state. Optional SMP batches run
 * lower-EL slices on workers and broker their exceptions on the boot CPU. */
#include "process.h"
#include "nospec.h"
#include "fd_table.h"
#include "syscall_policy.h"
#include "platform_health.h"
#include "flight.h"
#include "packet_capture.h"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "debug_rsp.h"
#include "ourhv.h"
#include "ourhv_abi.h"
#endif
#include "firewall.h"
#include "process_events.h"
#include "user_timers.h"
#include "deadline_queue.h"
#include "run_queue.h"
#include "virtio_balloon.h"
#include "page_budget.h"
#include "page_swap.h"
#include "package.h"
#include "installer.h"
#include "elf_app.h"
#include "attest.h"
#include "keyring.h"
#include "security_audit.h"
#include "crypto_ce.h"
#include "user_mmu.h"
#include "user_vm.h"
#include "secmon.h"
#include "user_abi.h"
#include "memory.h"
#include "mmu.h"
#include "kfile.h"
#include "fuse.h"
#include "vfs.h"
#include "ourfs_v7.h"
#include "namespace.h"
#include "heap.h"
#include "irq.h"
#include "smp.h"
#include "smp_lock.h"
#include "resources.h"
#include "cpu.h"
#include "console.h"
#include "framebuffer.h"
#include "terminal.h"
#include "sha256.h"
#include "byte_pipe.h"
#include "app_profile.h"
#include "user_heap.h"
#include "network_worker.h"
#include "udp.h"
#include "tcp.h"
#include "local_socket.h"
#include "trust_time.h"
#include "rng200.h"
#include "crypto.h"
#include "fpsimd.h"
#include "accounts.h"
#include "crash.h"
#include "edf.h"
#include "rcu.h"
#include "task.h"
#include "net_wire.h"
#include "desktop_clipboard.h"
#include <string.h>
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "qemu_peripherals.h"
#endif
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "virtio_net.h"
#include "tunnel.h"
#endif
/* The boot CPU serializes ELF loads and bulk file syscalls. */

union process_io_state {
    /* Larger files spill to kvmalloc in the loader. */
    unsigned char elf[16 * PAGE_SIZE];
    unsigned char file[VFS_FILE_MAX];
};

enum status {
    UNUSED,
    READY,
    SLEEPING,
    INPUT_WAIT,
    CHILD_WAIT,
    PIPE_READ_WAIT,
    PIPE_WRITE_WAIT,
    UDP_WAIT,
    IPC_SEND_WAIT,
    IPC_RECV_WAIT,
    IPC_ACCEPT_WAIT,
    SIGNAL_WAIT,
    EVENT_WAIT,
    POLL_WAIT,
    WORD_WAIT,
    THREAD_JOIN,
    HASH_WAIT,
    FILE_LOCK_WAIT,
    WRITEBACK_WAIT,
    STORAGE_WRITE_WAIT,
    COMPUTE_WAIT, /* long kernel work runs for this caller (compute.c) */
    EXITED,
    FAULTED,
    TIMED_OUT,
    CANCELLED,
    OOM_KILLED
};

struct ipc_entry {
    struct uos_message message;
    uint64_t link;
};

enum descriptor_kind {
    FD_CLOSED,
    FD_FILE,
    FD_INPUT,
    FD_OUTPUT,
    FD_CONSOLE,
    FD_UDP,
    FD_TCP,
    FD_TCP_LISTENER,
    FD_TIMER,
    FD_IPC_LISTENER,
    FD_IPC_CHANNEL,
    FD_LOCAL,
    FD_WATCH,
    FD_PRESSURE,
    FD_SHM, /* task 578: token is a struct user_shm */
    FD_KIND_COUNT
};

enum { NUMBERED_NO_READ = 1, NUMBERED_NO_WRITE = 2, NUMBERED_PIPE = 4, NUMBERED_INHERIT = 8, NUMBERED_PTY = 16 };

struct process;

struct process_pi_mutex;

struct legacy_elf {
    struct legacy_elf *next;
    struct app_segment segment;
    unsigned refs;
    bool share;
    unsigned char data[];
};

enum { POLL_READY_BITS = 6 };

struct poll_watch {
    uint64_t generation;
    struct numbered_fd fd;
    uint64_t rising[POLL_READY_BITS];
    unsigned ready;
    bool proc_active;
};

struct poll_table {
    struct poll_table *next;
    struct process *owner;
    uint64_t sequence;
    struct poll_watch watches[UOS_NUMBERED_FD_MAX];
};

struct descriptor_ops {
    int64_t (*transfer)(
        struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy);
    unsigned (*ready)(struct process *p, struct numbered_fd fd, uint64_t now);
    void (*close)(struct process *p, struct numbered_fd fd);
};

enum { SIGNAL_NEST_LIMIT = 4 };
struct signal_context {
    struct exception_frame interrupted;
    struct fp_state fp;
    uint64_t frame, sp, thread_pointer, cookie;
    unsigned mask, signal;
    bool fp_used, on_stack;
};
struct signal_delivery {
    struct uos_sigaction_ex actions[UOS_SIGSYS + 1]; /* up to SIGTTIN and SIGTTOU (task 574) */
    /* Task 576: who sent each pending standard signal, and the queue of
     * real-time signals in order of sending. */
    struct uos_siginfo info[UOS_SIGSYS + 1];
    struct uos_siginfo queue[UOS_SIGQUEUE_MAX];
    unsigned queued;
    struct signal_context contexts[SIGNAL_NEST_LIMIT];
    struct uos_sigstack stack;
    uint64_t cookie;
    unsigned depth;
};

struct file_hash_job {
    struct sha256 hash;
    uint64_t handle, output;
    uint32_t remaining;
    size_t buffered;
    unsigned char chunk[512];
};

enum { PID_NAMESPACE_DEPTH = 4 };

struct pid_binding {
    uint64_t namespace_id, pid;
};

struct process_namespaces {
    struct pid_binding pids[PID_NAMESPACE_DEPTH];
    unsigned depth;
    uint64_t mount, network, ipc;
    char root[RAMFS_PATH_MAX];
    bool signed_sandbox;
    uint8_t sandbox_peer[4], sandbox_interface;
    uint16_t sandbox_port;
};

struct resource_group {
    struct resource_group *parent;
    struct page_budget memory;
    struct uos_cgroup_limits limits;
    struct uos_cgroup_io_info io;
    struct uos_cgroup_pressure_info pressure;
    struct uos_cgroup_writeback_info writeback;
    uint64_t writeback_turn;
    uint64_t period, quota, start, used, reserved, proc_total, throttled, reclaimed;
    unsigned refs, depth;
    bool exhausted;
    /* Task 583: weights (1..10000), memory.high in pages, and live
     * processes in this group and its children against pids.max. */
    unsigned cpu_weight, io_weight, memory_high, pids, pids_max;
    uint64_t high_events, pids_refused, io_completed, io_active;
};
/* Task 577: unveiled paths. */
struct proc_unveil;
void proc_unveil_inherit(struct process *child, const struct process *parent);
void proc_unveil_release(struct process *p);
bool proc_unveiled(const struct process *p);
bool proc_unveil_allows(const struct process *p, const char *absolute, unsigned rights);
int64_t proc_unveil_path(const struct process *p, const char *requested, unsigned rights);
int64_t proc_unveil_user(const struct process *p, uint64_t address, uint64_t length, unsigned rights);
int64_t proc_unveil_call(struct process *p, uint64_t address, uint64_t length, uint64_t rights);
int64_t proc_exec_filter_call(struct process *p, uint64_t address, uint64_t bytes);
/* Room for one more process in parent's groups; counts the refusal if not. */
bool proc_group_admit(const struct process *parent);
/* A process leaves its groups: they stop counting it, then lose its reference. */
void proc_group_leave(struct resource_group *group);

struct pending_io_ring {
    struct uos_ioring ring;
    struct user_vm_io_pins pins;
    struct user_vm_space *vm;
    bool park_sampled;
};

struct process {
    struct legacy_elf *lazy_elf;
    unsigned package_pins[PACKAGE_LINK_PINS];
    struct process *next;
    struct run_link ready_link;
    struct futex_link futex_link;
    struct user_tables tables;
    struct user_vm_space vm;
    struct user_mapping maps[USER_MAPPING_LIMIT];
    unsigned map_count;
    struct user_heap heap;
    struct uos_memory_pressure pressure;
    struct exception_frame context;
    unsigned char image_sha256[32];
    uint64_t sp, stack_low, stack_top, thread_pointer, thread_stack, owner, calls, dispatches, esr, far, pc;
    uint64_t kstack_top; /* this thread's kernel stack (0: the per-CPU stack); see proc_kernel_stack() */
    struct task_context kctx; /* the parked kernel path while kparked */
    struct compute_job *compute; /* work running for this caller (compute.c) */
    /* Ticks the current system call spent parked, kept by the dispatcher in
     * its own frame: the process record may be freed before dispatch ends. */
    uint64_t *parked_sink;
    bool kparked;
    bool thread_detached;
    uint64_t user_ticks, ready_ticks, user_tick_remainder, ready_tick_remainder, symbol_bias;
    /* Fair class (task 542): CPU time scaled by UOS_SCHED_NORMAL / weight,
     * in counter ticks. rt_priority > 0 puts the task in the fixed-priority
     * real-time class, which runs before every fair task. */
    uint64_t vruntime;
    unsigned rt_priority;
    /* Real-time priority inherited through PI mutexes (task 546). */
    unsigned rt_inherited, rt_boost;
    /* SA_RESTART (task 548): first argument of the current system call. */
    uint64_t restart_arg0;
    bool restart_valid;
    unsigned slot, last_cpu, page_charge, page_limit, descriptor_limit;
    unsigned quantum_ticks, slice_left, permissions, affinity, cpuset, boost, inherited, visited;
    struct edf_task edf;
    uint64_t edf_rejoin;
    struct process_pi_mutex *pi_wait;
    struct file_hash_job *file_hash;
    uint64_t writeback_owner, writeback_handle, writeback_queued, writeback_ticket;
    unsigned file_mask, uid, gid; /* uid and gid are the effective IDs */
    /* Real and saved IDs and supplementary groups (task 549). With split
     * clear, the real and saved IDs equal the effective ones, so a copy
     * site that forgets these fields can only lose privilege. */
    /* Resource limits (task 551), indexed by UOS_RLIMIT_*; 0 is unlimited.
     * system_ticks counts kernel time spent on the process's exceptions. */
    uint64_t limits[UOS_RLIMIT_COUNT], system_ticks;
    struct proc_credentials {
        unsigned ruid, suid, rgid, sgid, groups[UOS_GROUPS_MAX], group_count;
        bool split;
    } cred;
    struct tcp_binding listen_binding;
    unsigned tty_flags_xor, vt;
    bool tty_stream;
    uint64_t suspended_at;
    uint64_t pgid, sid; /* task 574: 0 means the VT's session and group */
    bool debug_child, debug_step, debug_pending;
    struct proc_profile *profile; /* task 606: samples while profiled */
    uint64_t debug_watch;
    unsigned debug_stop, syscall_trace;
    uint64_t trace_begin;
    struct uos_trace_event trace_event;
    uint16_t asid;
    enum status status;
    int code;
    char path[RAMFS_PATH_MAX];
    char cwd[RAMFS_PATH_MAX];
    struct vfs_mount_ref *cwd_mount;
    struct app_args args;
    struct process_namespaces namespaces;
    struct uos_syscall_filter syscall_filter;
    /* Task 577: unveiled paths (shared, immutable once locked) and the
     * syscall filter waiting for the next exec. */
    struct proc_unveil *unveil;
    struct uos_syscall_filter exec_filter;
    struct resource_group *group;
    uint64_t next_namespace_pid;
    struct app_environment environment;
    struct deadline_entry wake;
    uint64_t sleeps, wakes, execs;
    uint64_t input_address, lines;
    unsigned input_capacity;
    unsigned parent, wait_child;
    uint64_t deadline, terminal_idle_since;
    bool terminal_idle;
    uint64_t stdin_handle, stdout_handle;
    bool io_failed;
    bool net_server; /* task 597: listened on or accepted a TCP connection */
    struct numbered_fd numbered[UOS_NUMBERED_FD_MAX];
    uint64_t fd_generation[UOS_NUMBERED_FD_MAX], wait_fd_generation[UOS_NUMBERED_FD_MAX];
    /* Taken by threads changing the table inside a round (fd_table.h). */
    struct smp_lock fd_lock;
    struct fd_deferred fd_deferred;
    struct poll_table *poll_table;
    struct uos_poll_fd *poll_items;
    /* Event sets (task 550) and the set a blocked wait watches (1-based). */
    struct event_set *event_sets[UOS_EVENT_SETS];
    unsigned event_set_wait;
    size_t local_stdio_bytes;
    unsigned ring_minimum, ring_completed;
    struct pending_io_ring *ring_pending;
    unsigned io_page_charge;
    bool io_cancelled;
    bool local_stdio_read, worker_stream_wait;
    struct terminal_keys pty_keys;
    uint64_t pipe_address;
    size_t pipe_bytes;
    unsigned char pipe_buffer[512];
    unsigned pipe_stage;
    unsigned worker_pipe_slot;
    uint64_t worker_pipe_generation, ready_since;
    bool worker_pipe_wait, wake_dispatch;
    bool pipe_legacy;
    uint64_t udp_handle, udp_address;
    size_t udp_capacity;
    struct ipc_entry inbox[UOS_IPC_DEPTH];
    union {
        struct uos_message outgoing;
        struct uos_event events[UOS_EVENT_MAX];
    } wait_data;
    uint64_t proc_ipc_peer, wait_address, ipc_image, ipc_wait_link;
    unsigned inbox_count, event_count, stop_signal;
    unsigned pending_signals, blocked_signals;
    unsigned suspend_mask;
    bool signal_suspended;
    struct signal_delivery *signals;
    uint64_t wait_status_address;
    bool wait_posix;
    bool has_exception, oom_reaped;
    /* EL0 FP/SIMD context. fp_used becomes true on the first trapped access;
     * until then EL0 FP traps and the saved state is unused. */
    bool fp_used;
    struct fp_state fp;
};

struct proc_inventory {
    size_t count;
    uint64_t pids[];
};

#define THREAD_STACK_BYTES ((UOS_THREAD_STACK_PAGES + 1) * PAGE_SIZE)

/* Retain monitor/test results after the foreground allocations are freed. */
struct process_report {
    enum status status;
    int code;
    char path[RAMFS_PATH_MAX];
    uint64_t calls, dispatches, sleeps, wakes, lines, execs;
    unsigned heap_live, heap_peak;
    uint64_t heap_allocations, heap_frees;
    bool has_exception;
    struct uos_fault_info fault;
};

struct ipc_listener {
    uint64_t token, owner;
    char name[UOS_PORT_NAME_MAX + 1];
};

struct ipc_link {
    uint64_t token, listener, client;
    bool accepted;
};

struct supervised_service {
    struct supervised_service *next;
    unsigned slot;
    struct process *task;
    struct app_args args;
    char cwd[RAMFS_PATH_MAX], name[SERVICE_NAME_MAX + 1], dependency[SERVICE_NAME_MAX + 1];
    struct uos_fault_info last;
    uint64_t retry_at, launches, restarts;
    uint64_t interval, next_run, budget;
    uint64_t roll_owner, roll_deadline;
    unsigned roll_port, roll_state;
    unsigned retries_left, retry_limit, permissions, uid, gid, page_limit, bind_port;
    unsigned cpu_quota_ms, cpu_period_ms, descriptors;
    bool critical; /* never chosen by the OOM policy */
    struct tcp_binding binding;
    char sandbox_root[96];
    uint8_t sandbox_peer[4], sandbox_interface;
    uint16_t sandbox_port;
    bool enabled, cleanup_failed, dependency_wait;
};
int64_t
proc_service_listen(struct process *, uint64_t owner, unsigned port, bool v6, unsigned connections, unsigned bytes);
const struct tcp_binding *proc_service_binding(const struct process *);
bool proc_sandbox_tcp(const struct process *, const struct uos_tcp_peer *);

enum {
    ASID_LIMIT = 4095, /* 16-bit ASIDs; 255 with 8-bit ones */
    PROCESS_CONTEXT_PAGES = (sizeof(struct process) + PAGE_SIZE - 1) / PAGE_SIZE,
    SERVICE_RECORD_PAGES = (sizeof(struct supervised_service) + PAGE_SIZE - 1) / PAGE_SIZE
};

#define SERVICE_SLOT_BASE (UINT32_C(1) << 31)

#define NO_TASK UINT32_MAX

enum { PI_MUTEX_LIMIT = 32 };

struct process_pi_mutex {
    struct shared_word word;
    struct process *owner;
    /* Task 578: a mutex in a shared memory object stays "died" when its
     * owner exits with nobody waiting, so the next locker gets EOWNERDEAD. */
    bool shared, died;
};

enum { ALL_CPUS = (1u << RUN_QUEUE_CPUS) - 1 };

/* The boot CPU changes these references with EL0 workers quiesced. Entries
 * name live immutable /boot pages or COW templates and hold no extra ref. */
/* Shared read-only and text ELF pages system-wide (task 540; was 32). */
enum { ELF_SHARED_LIMIT = 256 };

/* One bit per entry in background_usage. */
struct shared_elf_page {
    struct user_mapping map;
    unsigned bytes, refs;
    bool cow;
};

struct vm_region {
    uint64_t token, creator, peer, file_offset, boot_handle;
    uint64_t physical[USER_VM_REGION_PAGES];
    unsigned bytes, pages, owner_rights, peer_rights, live_rights, boot_bytes;
    bool peer_mapped, file_backed, demand;
};

struct oom_state {
    uint64_t requests, victims, unresolved, reclaimed, last_pid, last_score;
    /* Last stop report (task 536): memory in pages, score per mille of the
     * victim's allowance. */
    uint64_t last_charge, last_heap, last_resident, last_allowance;
    char last_path[48];
    bool last_service;
};

enum { VT_COUNT = 4 };

struct channel_state {
    bool proc_active, cancelled;
    bool attached, managed, stopped;
    unsigned parent, count, slots[UOS_PIPE_STAGES];
    uint64_t staged_output;
    struct byte_pipe rings[UOS_PIPE_STAGES - 1];
    struct smp_lock ring_locks[UOS_PIPE_STAGES - 1];
};

/* The top of the thread's kernel stack, allocated on first use; 0 means
 * the thread takes its exceptions on the per-CPU stack. */
uint64_t proc_kernel_stack(struct process *p);
/* After the wait for p was armed (proc_wait_arm), wait inside the kernel:
 * the handler's state stays on p's kernel stack, the kernel loop runs other
 * work, and the call returns once the wait completed, with f updated from
 * p->context (the result proc_wait_complete stored). Returns false where
 * the handler must still return through proc_schedule instead: no kernel
 * stack, multicore slices, services or brokered calls. */
bool proc_kernel_wait(struct process *p, struct exception_frame *f);
/* Finish a system call whose handler may have armed a wait: when p waits,
 * wait inside the kernel if possible, otherwise give the CPU away with
 * proc_schedule() as before. */
bool proc_wait_or_schedule(struct process *p, struct exception_frame *f);
/* Run run(state) as preemptible kernel work while p waits inside the kernel
 * (task 526). bytes of state are copied out and back. Returns false, having
 * run nothing, when that is not possible here; the caller then runs it. */
bool proc_compute(struct process *p, struct exception_frame *f, void (*run)(void *), void *state, size_t bytes);
void proc_service_compute(uint64_t flags);
bool proc_compute_pending(void);
extern uint64_t proc_compute_flags;

extern unsigned char process_arch_return[];

enum { LINK_OBJECTS = 5 };

struct link_object {
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
    unsigned char *image, digest[32];
    bool verified;
    char name[RAMFS_NAME_MAX + 1];
};

struct link_job {
    struct process *process;
    struct link_object module[LINK_OBJECTS];
    unsigned count;
};

struct line_editor {
    struct uos_line_options options;
    unsigned depth, draft_length, draft_cursor;
    char draft[TERMINAL_BYTES];
    bool enabled;
};

struct vt_input {
    bool dropping;
    unsigned head, count;
    unsigned char queue[TERMINAL_BYTES];
    struct terminal_line line;
    struct line_editor editor;
    struct terminal_keys keys;
};

#define input_dropping (proc_vt_inputs[proc_virtual_focus].dropping)

#define input_head (proc_vt_inputs[proc_virtual_focus].head)

#define input_count (proc_vt_inputs[proc_virtual_focus].count)

#define input_queue (proc_vt_inputs[proc_virtual_focus].queue)

#define input_line (proc_vt_inputs[proc_virtual_focus].line)

#define input_editor (proc_vt_inputs[proc_virtual_focus].editor)

#define raw_keys (proc_vt_inputs[proc_virtual_focus].keys)

struct completion {
    const char *prefix;
    char match[TERMINAL_BYTES];
    unsigned proc_length, seen;
};

enum { TRACE_OFF, TRACE_ARMED, TRACE_RESUME, TRACE_RUNNING };

struct directory_query {
    uint64_t wanted, index;
    bool found, bad;
    struct uos_entry entry;
};

struct descriptor_control {
    struct local_control local;
    unsigned count;
    struct {
        struct numbered_fd fd;
        unsigned rights;
    } entries[UOS_LOCAL_RIGHTS_MAX];
};

enum scalar_kind { SCALAR_TIME = 1, SCALAR_PID = 2, SCALAR_ARGC = 4, SCALAR_POLICY = 8, SCALAR_RCU = 128 };

enum { SCALAR_ARG = 16, SCALAR_CWD = 32, SCALAR_ENV_ENTRY = 64, SCALAR_CREDENTIALS = 256 };

enum {
    LOCAL_ENV_GET = 1,
    LOCAL_MEMORY = 2,
    LOCAL_PRESSURE = 4,
    LOCAL_READ = 8,
    LOCAL_PREAD = 16,
    LOCAL_NUMBERED_READ = 32,
    LOCAL_STDIN = 64,
    LOCAL_FSTAT = 128,
    LOCAL_PIPE_STDIN = 256,
    LOCAL_PIPE_STDOUT = 512,
    LOCAL_PIPE_READ = 1024,
    LOCAL_PIPE_WRITE = 2048,
    LOCAL_TCP = 4096,
    LOCAL_UDP = 8192,
    LOCAL_FILE_SEEK = 16384,
    LOCAL_FILE_WRITE = 32768,
    LOCAL_STREAM = 65536,
    LOCAL_NAMESPACE = 131072,
    LOCAL_PATH_STAT = 262144,
    LOCAL_DESCRIPTOR = 524288
};

struct sendfile_input {
    uint64_t owner, handle, offset;
};

struct background_resources {
    unsigned pages, handles;
    bool cleanup_failed;
};

int64_t syscall_file(struct process *p, struct exception_frame *f);

int64_t syscall_process(struct process *p, struct exception_frame *f);

int64_t syscall_security(struct process *p, struct exception_frame *f);

int64_t syscall_net(struct process *p, struct exception_frame *f);

int64_t syscall_ipc(struct process *p, struct exception_frame *f);

int64_t syscall_release(struct process *p, struct exception_frame *f);

int64_t syscall_result(struct process *, struct exception_frame *);

bool syscall_dispatch(struct process *, struct process *, struct exception_frame *);

int64_t syscall_net_async(struct process *p, struct exception_frame *f);

int64_t syscall_vm(struct process *p, struct exception_frame *f);

extern union process_io_state process_io;

extern unsigned char proc_profile_bytes[APP_PROFILE_BYTES];

extern struct poll_table *proc_poll_tables;

extern struct process *proc_tasks;

extern bool proc_inventory_dirty;

struct process *proc_address_space(struct process *p);

const char *process_root(const struct process *p);

const char *proc_visible_path(const struct process *p, const char *path);

const char *proc_visible_cwd(const struct process *p);
void proc_set_cwd(struct process *p, const char *path);

extern unsigned proc_foreground_limit, proc_service_limit;

extern struct deadline_queue proc_foreground_waits, service_waits;

extern struct process_report proc_reports[PROCESS_LIMIT], *proc_full_reports;

extern struct ipc_link proc_links[UOS_CHANNEL_MAX];

extern struct supervised_service *proc_services;

extern unsigned proc_service_extent;

extern uint64_t proc_service_tick;

extern unsigned proc_service_cursor;

extern bool proc_service_slice;

extern struct run_queue proc_runnable;

extern struct futex_queue proc_futex_waits;

extern struct futex_queue proc_pi_waits;

extern struct process_pi_mutex proc_pi_mutexes[PI_MUTEX_LIMIT];

extern struct page_budget proc_foreground_budget, proc_service_budget;

extern unsigned proc_hashes_pending;

extern struct file_hash_job *proc_hash_computing;

unsigned proc_effective_quantum(const struct process *p);
/* Charge elapsed counter ticks of CPU time to the fair class. */
void proc_fair_charge(struct process *p, uint64_t elapsed);
/* Monitor-loop idle wait (task 543). */
void proc_monitor_wait(uint64_t flags);
void proc_thp_collapse_step(void);
/* The real-time priority a task runs at: its own or an inherited one. */
unsigned proc_effective_rt(const struct process *p);

void proc_group_advance(struct resource_group *group, uint64_t now);

uint64_t proc_group_remaining(struct resource_group *group, uint64_t now);

void proc_group_account(struct resource_group *group, uint64_t begin, uint64_t end);

void proc_inherit_group(struct process *child, const struct process *parent);

void proc_drop_group(struct resource_group *group);
unsigned proc_descriptor_room(const struct process *p);
unsigned proc_descriptor_count(const struct process *p);

void proc_enqueue_ready(struct process *p);

void proc_refresh_ready(struct process *p);

void proc_inherit_cpu_policy(struct process *child, const struct process *parent);

bool proc_resize_charge(struct process *p, unsigned pages);

unsigned proc_image_charge(unsigned pages, const struct user_tables *tables, const struct user_vm_space *vm);

bool proc_charge_image(struct process *p, unsigned pages, const struct user_tables *tables);
void proc_group_vm_info(const struct resource_group *, struct uos_cgroup_vm_info *);

void proc_poll_close(struct process *p);
void proc_ring_drop(struct process *p);
unsigned proc_cancel_group_io(struct resource_group *group);

void proc_clear_file_hash(struct process *p);

void proc_set_status(struct process *p, enum status status);

extern struct process *proc_asid_owners[ASID_LIMIT + 1];

extern bool proc_asid_used[ASID_LIMIT + 1], proc_asid_pinned[ASID_LIMIT + 1];

extern unsigned proc_asid_victim, proc_asid_evictions;

extern uint64_t proc_asid_assignments, proc_asid_reuses, proc_asid_updates, proc_asid_retirements;

extern struct shared_elf_page proc_shared_elf[ELF_SHARED_LIMIT];

extern uint64_t proc_elf_reuses, proc_elf_private_fallbacks;

extern unsigned proc_elf_saved, proc_elf_peak_saved;

extern uint64_t proc_cow_copies, proc_cow_promotions, proc_cow_failures;

extern uint64_t proc_forks, proc_fork_failures, proc_fork_copies, proc_fork_promotions, proc_fork_cow_failures;

extern struct process process_staging;

extern struct vm_region proc_regions[USER_VM_REGIONS];

extern uint64_t proc_region_sequence;

extern bool proc_running, proc_last_clean, proc_child_cleanup_failed;

extern uintptr_t proc_entropy_dtb;

extern struct oom_state proc_oom;

extern bool proc_remote_dispatch;

extern struct smp_user_slice *proc_boot_slice;
/* When the call the broker is handling was made: the end of the slice that
 * trapped, so a sleep counts from the call, not from the round end (task 582). */
extern uint64_t proc_call_ticks;

extern unsigned proc_current, proc_total;

extern uint64_t proc_cpu_user_time[RUN_QUEUE_CPUS];

extern unsigned proc_cpu_online;

extern unsigned proc_virtual_count, proc_virtual_focus;

extern uint64_t proc_epoch, proc_kernel_root, proc_started, proc_switches, proc_preemptions, proc_yields, proc_idles;

extern uint64_t proc_pid_sequence, proc_children_spawned, proc_children_reaped;

extern int proc_child_last_code;

extern uint64_t proc_desktop_masters[VT_COUNT];

extern bool proc_desktop_session;

extern bool proc_interactive, proc_vt_prefix;

extern unsigned proc_budget_seconds;

extern struct channel_state proc_channel;

extern uint64_t proc_pipe_runs, proc_pipe_completions, proc_pipe_written, proc_pipe_read, proc_pipe_read_waits,
    proc_pipe_write_waits;

extern int proc_pipe_left_code, proc_pipe_right_code;

void proc_zero(void *p, size_t n);

void proc_copy(void *d, const void *s, size_t n);

uint64_t proc_ticks_ms(uint64_t ticks, uint64_t hz);

uint64_t proc_ticks_us(uint64_t ticks, uint64_t hz);

void proc_close_sockets(uint64_t owner);

uint64_t proc_numbered_owner(uint64_t owner);

bool proc_numbered_socket(unsigned kind);

bool proc_numbered_socket_token(const struct process *p, uint64_t token, bool udp);

bool proc_numbered_ipc(unsigned kind);

bool proc_numbered_ipc_token(const struct process *p, uint64_t token);

void proc_close_process_files(uint64_t owner);

size_t proc_length(const char *s);

bool proc_ancestor(const char *parent, const char *path);

void proc_save_user_registers(struct process *p);

void proc_restore_user_registers(uint64_t sp, uint64_t thread_pointer);

bool process_translation(const struct process *p, uint64_t va, struct user_translation *out);

const struct legacy_elf *proc_legacy_elf_at(const struct process *p, uint64_t page);

bool proc_image_executable(const struct process *p, uint64_t address);

enum user_vm_fault_result proc_general_fault(struct process *p, uint64_t va, bool write, bool reclaim);
enum user_vm_fault_result proc_general_fault_whole(struct process *p, uint64_t va, bool write);
/* Sampling profiler (task 606, kernel/process/profile.c). */
bool proc_profile_start(struct process *child);
void proc_profile_sample(struct process *p, const struct exception_frame *f);
int64_t proc_profile_copy(struct process *parent, struct process *child, uint64_t address, uint64_t records);
void proc_profile_free(struct process *p);

bool proc_stack_pending(const struct process *p, uint64_t address, unsigned allowance);

bool proc_user_range(struct process *p, uint64_t address, size_t bytes, bool write);

/* Copy after proc_user_range validated the range. If a page has no
 * translation anyway, or a write finds a page that is not writable, the copy
 * stops, the unread part of a kernel buffer is zeroed, and the process is
 * recorded for proc_settle_copy_fault(), which stops only that process.
 * Returns false then, so callers may ignore the result. */
bool proc_user_copy(const struct process *p, uint64_t address, void *buffer, size_t bytes, bool to_user);
/* Stop a process recorded by a failed proc_user_copy. Returns the updated
 * "handled" result for the exception that is about to return. */
bool proc_settle_copy_fault(struct exception_frame *f, bool handled);

bool proc_allocate(struct process *p, uint64_t va, enum user_page_kind kind);

unsigned proc_shared_elf_slot(const struct user_mapping *map);

bool proc_cow_present(const struct process *p, uint64_t va, const struct user_translation *translation);

bool proc_retain_mapping(const struct user_mapping *map);

int64_t proc_load(
    struct process *p, const char *path, const char *cwd, const struct app_args *args,
    const struct app_environment *env);
int64_t proc_load_init(struct process *p, const char *path, const char *cwd, const struct app_args *args);
struct uos_process_event proc_describe_event(const struct process *p, unsigned event);
void proc_record_event(const struct process *p, unsigned kind, unsigned flags);
bool proc_load_elf_page(
    struct process *p, uint64_t va, enum user_page_kind kind, const unsigned char *data, unsigned bytes,
    bool allow_sharing);

extern const struct user_table_ops proc_table_ops;

uint64_t proc_vm_file_owner(uint64_t owner);

void proc_allocate_asid(struct process *space);

uint64_t process_ttbr0(struct process *p);

bool proc_release_memory(struct process *p);

bool proc_release_vm(struct process *p);

void proc_close_shared_descriptors(struct process *p);

bool proc_release(struct process *p);

bool proc_image_entropy(uint64_t *value);

bool proc_active(const struct process *p);

bool proc_live(const struct process *p);

extern struct process *proc_fp_hw;

extern uint64_t proc_fp_traps, proc_fp_saves, proc_fp_loads;

void proc_fp_release(void);

void proc_fp_switch_to(struct process *next);

void proc_fp_forget(struct process *p);

struct supervised_service **proc_service_link(unsigned slot);

struct process *proc_task_at(unsigned slot);

struct process *proc_allocate_task(unsigned slot);

bool proc_free_task(unsigned slot);

unsigned proc_foreground_slot(const struct process *p);

unsigned proc_free_foreground_slot(void);

unsigned proc_scheduled_slots(void);

unsigned proc_scheduled_slot(unsigned ordinal);

unsigned proc_scheduled_ordinal(unsigned slot);

int64_t proc_system_stats(struct process *caller, uint64_t output, uint64_t bytes);

uint64_t process_pid(const struct process *p);

uint64_t proc_pid_namespace(const struct process *p);

uint64_t proc_visible_pid(const struct process *viewer, const struct process *target);

void proc_assign_namespace_pids(struct process *child, bool new_namespace);

bool proc_is_child(unsigned parent, const struct process *child);

bool proc_pipeline_job(const struct process *p);

struct process *proc_child_of(const struct process *p, uint64_t pid);

struct process *proc_owned_child(uint64_t pid);

bool proc_has_children(void);

int64_t proc_scheduling_call(struct process *p, struct exception_frame *f);

int64_t proc_cpu_sched_control(struct process *p, const struct exception_frame *f);

struct uos_fault_info proc_stop_info(const struct process *p);

void proc_stop_process(struct process *p, enum status status, int code, unsigned signal);

bool proc_reap_process(struct process *p);

bool proc_stop_for_oom(struct process *p);

int64_t proc_events_call(struct process *p, uint64_t output, uint64_t bytes, uint64_t after);

int64_t process_control(struct process *p, struct exception_frame *f);

extern struct vt_input proc_vt_inputs[VT_COUNT];

void proc_input_clear_on(unsigned vt);

unsigned proc_terminal_owner_on(unsigned vt);

unsigned proc_terminal_owner(void);

bool proc_terminal_access(const struct process *p);

bool proc_terminal_can_read(const struct process *p);

unsigned proc_tty_mode(const struct process *p);

struct process *proc_task(uint64_t id, bool by_owner);

void proc_publish_proc_inventory(void);

void proc_clear_proc_inventory(void);

uint64_t proc_cpu_snapshot(uint64_t pid, unsigned cpu, bool published);

uint64_t process_pty(const struct process *p);

void proc_tty_output(const struct process *p, const unsigned char *data, size_t bytes);

unsigned proc_tty_available(const struct process *p);

size_t proc_tty_dequeue(struct process *p, unsigned char *data, size_t bytes);

void proc_terminal_deadlines(uint64_t now);

int64_t proc_terminal_control(struct process *p, uint64_t action, uint64_t out);

struct byte_pipe *proc_descriptor_pipe(const struct process *p, unsigned kind);

uint64_t proc_descriptor_file(const struct process *p, struct numbered_fd fd, uint64_t *owner);

uint64_t proc_fd_owner(const struct process *p, struct numbered_fd fd);

bool proc_fd_reference_get(struct fd_reference *object);

void proc_numbered_close(struct process *p, unsigned slot);

void proc_pipeline_cancel(void);

void proc_pipeline_refresh(void);

int proc_collect_child(struct process *root);

int64_t proc_posix_wait(struct process *p, uint64_t pid, uint64_t status, uint64_t options);

void proc_children_refresh(void);

bool proc_in_job(const struct process *p, const struct process *root);

void proc_job_signal(struct process *root, bool stop);

void proc_pipeline_stop(bool stop);

void proc_terminal_poll(void);
bool proc_cpu_session_request(unsigned cpu, bool enable);

int64_t proc_pty_read_key(struct process *p);

int64_t proc_pty_read_line(struct process *p, uint64_t address, unsigned capacity);

void proc_udp_complete(struct process *p, int64_t result);

void proc_udp_wait_ready(struct process *p);

struct process *proc_ipc_peer(const struct process *p, uint64_t pid);

struct process *proc_ipc_owner(uint64_t owner);

uint64_t proc_ipc_escrow(const struct process *p);

void proc_ipc_remove_entry(struct process *p, unsigned index);

void proc_ipc_drop_entry(struct process *p, unsigned index);

void proc_ipc_discard(struct process *p);

int64_t proc_ipc_target(struct process *p, uint64_t pid, uint64_t token, struct process **peer);

int64_t proc_ipc_open(struct process *p, uint64_t address, uint64_t bytes, uint64_t pid, bool listen);

int64_t proc_ipc_accept(struct process *p, uint64_t token);

int64_t proc_ipc_close(struct process *p, uint64_t token);

bool proc_can_pass_file(const struct process *p, unsigned rights);

unsigned proc_syscall_rule(const uint8_t *rules, const struct exception_frame *f);

int64_t proc_ipc_enqueue(struct process *p, struct process *peer, const struct uos_message *message, uint64_t link);

unsigned proc_ipc_entry_index(const struct process *p, uint64_t peer, uint64_t link);

uint64_t proc_wait_until(uint64_t ms);

bool proc_wait_arm(struct process *p, enum status status, uint64_t when);

void proc_wait_complete(struct process *p, int64_t result);
int64_t proc_queue_writeback(struct process *, uint64_t owner, uint64_t handle);
enum proc_storage_write_kind {
    STORAGE_WRITE_NUMBERED,
    STORAGE_WRITE_STDOUT,
    STORAGE_WRITE_RAW,
    STORAGE_WRITE_POSITIONED
};
bool proc_queue_storage_write(
    uint64_t owner, uint64_t handle, const void *data, size_t bytes, uint64_t offset, enum proc_storage_write_kind);
void proc_group_writeback_info(const struct resource_group *, struct uos_cgroup_writeback_info *);

void proc_service_file_hashes(uint64_t flags);

int64_t
proc_ipc_message_call(struct process *p, bool sending, uint64_t link, uint64_t peer_pid, uint64_t address, uint64_t ms);

int64_t proc_ipc_call(struct process *p, const struct exception_frame *f);

int64_t proc_port_call(struct process *p, const struct exception_frame *f);

unsigned proc_ipc_ready(struct process *p, uint64_t token, bool listener);

unsigned proc_ipc_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now);

void proc_remember_wait_fds(struct process *p);

void proc_poll_observe_all(uint64_t now);

void proc_poll_refresh(struct process *p, uint64_t now, bool expired);

int64_t proc_event_call(struct process *p, const struct exception_frame *f);

void proc_event_refresh(struct process *p, uint64_t now, bool expired);

void proc_pty_notify(uint64_t master);

int64_t proc_configure_signal(struct process *p, const struct exception_frame *f);

static inline unsigned proc_ready_signals(const struct process *p) { return p->pending_signals & ~p->blocked_signals; }
bool proc_deliver_signal(struct process *p, struct exception_frame *f);
/* Deliver SIGSEGV for a user fault at address to an installed handler. */
bool proc_fault_signal(struct process *p, struct exception_frame *f, uint64_t address);
/* Post SIGCHLD to a parent that handles it (task 548). */
void proc_signal_child(struct process *child);

bool proc_restore_signal(struct process *p, struct exception_frame *f);

void proc_timer_signal(uint64_t owner);

int64_t proc_signal_call(struct process *p, struct exception_frame *f);

void proc_ipc_refresh(struct process *p, uint64_t now);

void proc_service_refresh(uint64_t now);

void proc_refresh(void);

extern bool proc_network_checkpoint;

extern uint64_t proc_group_entered;

uint64_t proc_timer_deadline_ticks(uint64_t us, uint64_t hz);

void proc_idle_wait(uint64_t flags);

bool proc_foreground_live(void);

void proc_debug_suspend(struct process *p, unsigned reason);

bool proc_trace_return(struct process *p, const struct exception_frame *frame);

unsigned proc_next_ready(unsigned first, unsigned base, unsigned count);

void proc_dispatch(unsigned next, bool timer);

void proc_account_tick(struct process *p);

bool proc_reschedule(struct exception_frame *frame, bool timer, bool deadline);

bool proc_schedule(struct exception_frame *frame, bool timer);

void proc_group_enter(struct process *p);
void proc_account_tickless(struct process *p);

int64_t proc_string_out(struct process *p, uint64_t address, uint64_t capacity, const char *text);

int64_t proc_file_error(enum fs_result result, bool extended);

int64_t proc_descriptor_call(struct process *p, struct exception_frame *f);

int64_t proc_numbered_error(enum fs_result r);

int64_t proc_numbered_control(struct process *p, const struct exception_frame *f);

int64_t
proc_descriptor_transfer(struct process *p, uint64_t slot, uint64_t address, uint64_t bytes, bool reading, bool legacy);

int64_t proc_timer_call(struct process *p, const struct exception_frame *f);

unsigned proc_scalar_syscall(
    struct exception_frame *f, uint64_t pid, uint64_t tid, unsigned argc, unsigned permissions, uint64_t hz);

void proc_file_defaults(unsigned mask);

enum fs_result proc_namespace_root(const struct process *p, const char *requested, char *root);

int64_t proc_sendfile_call(struct process *p, uint64_t socket, uint64_t file, uint64_t offset, uint64_t bytes);

bool proc_numbered_timer_token(const struct process *p, uint64_t token);
unsigned proc_timer_fd_ready(struct process *p, struct numbered_fd fd, uint64_t now);
void proc_fd_reference_put(struct fd_reference *object);
void proc_fd_drain(struct process *space);
uint64_t proc_fd_drained(void);
int64_t proc_local_name_call(struct process *p, uint64_t token, uint64_t address, uint64_t bytes, bool bind);
int64_t proc_local_sendmsg(struct process *p, uint64_t token, const struct uos_local_msgvec *vec);
int64_t
proc_local_recvmsg(struct process *p, uint64_t token, uint64_t address, struct uos_local_msgvec *vec, bool vector);
unsigned proc_numbered_ready(struct process *space, unsigned slot, uint64_t now);
bool proc_waited_fd_closed(struct process *p, uint64_t slot);
int64_t proc_local_fd_transfer(
    struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy);
int64_t proc_socket_fd_transfer(
    struct process *p, struct numbered_fd fd, uint64_t address, size_t bytes, bool reading, bool legacy);
int64_t proc_ring_submit(
    struct process *p, uint64_t address, unsigned minimum, bool *complete, struct uos_ioring *ring, int64_t cancel);
int64_t proc_ioring_call(struct process *p, uint64_t address, bool setup, uint64_t minimum, uint64_t timeout);

bool proc_heap_publish(void *context, const struct user_mapping *maps, unsigned count);

bool proc_legacy_elf_fault(struct process *p, uint64_t address, bool write);

bool proc_cow_write(struct process *p, uint64_t first, uint64_t last);

bool proc_stack_grow(struct process *p, uint64_t first);

uint64_t proc_region_address(const struct vm_region *region);

unsigned proc_thread_count(const struct process *owner);

void proc_pi_priorities(void);

void proc_pi_revoke(const struct process *space, uint64_t start, uint64_t bytes);

void proc_pi_cleanup(struct process *p);
/* Sessions and process groups (task 574, kernel/process/job_control.c). */
extern uint64_t proc_vt_foreground[VT_COUNT];
uint64_t proc_pgid(const struct process *p);
uint64_t proc_sid(const struct process *p);
void proc_job_inherit(struct process *child, const struct process *parent, bool new_group);
int64_t proc_job_control(struct process *p, uint64_t action, uint64_t a, uint64_t b, uint64_t c);
bool proc_terminal_read_call(const struct process *p, const struct exception_frame *f);
/* 0: not in the background; 1: the group was stopped and the call must be
 * restarted; otherwise the error to return. */
int64_t proc_terminal_background(struct process *p);
void proc_job_foreground(const struct process *caller, const struct process *child);
int64_t proc_signal_ttin(struct process *p);
/* Security monitor events (task 597, kernel/process/secmon_events.c). */
void proc_secmon(struct process *p, unsigned kind, unsigned flags, unsigned detail, uint64_t value, const char *path);
void proc_secmon_path(struct process *p, const char *requested, unsigned rights);
void proc_secmon_user_path(struct process *p, uint64_t address, uint64_t length, unsigned rights);
/* A shared memory object is gone: drop its mutexes (task 578). */
void proc_pi_forget(const void *identity);
/* Shared memory descriptors (task 578): UOS_NFD_SHM_* operations. */
int64_t proc_shm_call(struct process *p, uint64_t operation, uint64_t a, uint64_t b, uint64_t flags);
int64_t proc_numbered_object(struct process *p, unsigned kind, uint64_t token, unsigned flags);
int64_t proc_numbered_restore(struct process *p, unsigned slot, unsigned kind, uint64_t token, unsigned flags);
/* Process checkpoints (task 579, kernel/process/checkpoint.c). */
int64_t proc_checkpoint_save(struct process *p, struct process *child, uint64_t path, uint64_t length, uint64_t report);
int64_t proc_checkpoint_restore(struct process *p, struct process *child, const char *path);

int64_t proc_word_call(struct process *p, const struct exception_frame *f);

void proc_word_unmapped(const struct process *space, uint64_t start, uint64_t bytes);

void proc_word_heap_trimmed(struct process *space);

const struct vm_region *proc_vm_demand_at(const struct process *p, uint64_t address);

int64_t proc_vm_call(struct process *p, struct exception_frame *f);

int64_t proc_general_vm_call(struct process *p, const struct exception_frame *f);

struct uos_memory_info proc_memory_snapshot(const struct process *p);

struct uos_memory_pressure proc_pressure_snapshot(const struct process *p);

int64_t proc_memory_call(struct process *p, struct exception_frame *f);

int64_t proc_replace_image(
    struct process *p, uint64_t address, uint64_t path_address, uint64_t env_address, struct exception_frame *f);

int64_t proc_fork_process(struct process *p, const struct exception_frame *f, unsigned ns_flags, const char *root);

int64_t proc_clone_namespaces(struct process *p, const struct exception_frame *f);

int64_t proc_spawn(struct process *p, const struct exception_frame *f);

int64_t proc_pipeline_start(struct process *p, struct exception_frame *f);

int64_t proc_thread_create(struct process *p, const struct exception_frame *f);

int64_t proc_thread_cancel_wait(struct process *, uint64_t tid);
int64_t proc_thread_join(struct process *p, uint64_t tid);
int64_t proc_thread_detach(struct process *p, uint64_t tid);

void proc_debug_prepare(struct process *p, struct exception_frame *frame);

int64_t proc_ptrace_call(struct process *p, const struct exception_frame *frame);

bool proc_dispatch_exception(struct exception_frame *f, unsigned events, bool irq_ok);

/* Kernel blocking time per handled EL0 exception (kernel_latency.c). Slots
 * are syscall numbers, then IRQs, then non-syscall exceptions by kind.
 * A data or instruction abort that ends the process counts as fatal. */
enum {
    PROC_LATENCY_IRQ = UOS_SYS_LAST + 1,
    PROC_LATENCY_DATA_ABORT,
    PROC_LATENCY_INSTRUCTION_ABORT,
    PROC_LATENCY_FP_TRAP,
    PROC_LATENCY_FATAL_FAULT,
    PROC_LATENCY_FAULT
};
void proc_latency_record(uint64_t slot, uint64_t ticks);
void proc_slice_call_counts(uint64_t number, uint64_t *local, uint64_t *brokered);
uint64_t proc_slice_socket_cpu(unsigned cpu);
void proc_slice_calls_reset(void);
bool proc_broker_owns(uint64_t number);
void proc_debug_page_owners(const char *where);
uint64_t proc_memory_pressure_sequence(void);
uint64_t proc_broker_violations(uint64_t *last_call);

void proc_run_remote(unsigned worker_mask, unsigned workers, uint64_t flags);

int proc_run(
    const char *const *paths, unsigned count, unsigned repeat, const struct app_args *args, bool terminal,
    unsigned seconds, bool multicore, bool system_init);

int proc_shell(bool multicore);

#endif
