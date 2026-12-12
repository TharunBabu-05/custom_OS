#include "fb_desktop.h"
/* The boot CPU owns process and driver state. Optional SMP batches run
 * lower-EL slices on workers and broker their exceptions on the boot CPU. */
#include "process.h"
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
static union {
    unsigned char elf[APP_LEGACY_IMAGE_PAGES*PAGE_SIZE];
    unsigned char file[VFS_FILE_MAX];
} process_io __attribute__((section(".bss.cpu_only")));
static unsigned char profile_bytes[APP_PROFILE_BYTES];
enum status { UNUSED,READY,SLEEPING,INPUT_WAIT,CHILD_WAIT,PIPE_READ_WAIT,PIPE_WRITE_WAIT,UDP_WAIT,
              IPC_SEND_WAIT,IPC_RECV_WAIT,IPC_ACCEPT_WAIT,SIGNAL_WAIT,EVENT_WAIT,POLL_WAIT,WORD_WAIT,THREAD_JOIN,HASH_WAIT,
              FILE_LOCK_WAIT,EXITED,FAULTED,TIMED_OUT,CANCELLED,OOM_KILLED };
struct ipc_entry { struct uos_message message;uint64_t link; };
enum descriptor_kind {
    FD_CLOSED,FD_FILE,FD_INPUT,FD_OUTPUT,FD_CONSOLE,FD_UDP,FD_TCP,FD_TCP_LISTENER,FD_TIMER,
    FD_IPC_LISTENER,FD_IPC_CHANNEL,FD_LOCAL,FD_WATCH,FD_KIND_COUNT
};
enum { NUMBERED_NO_READ=1,NUMBERED_NO_WRITE=2,NUMBERED_PIPE=4,NUMBERED_INHERIT=8,NUMBERED_PTY=16 };
struct fd_reference { uint64_t owner,token;unsigned kind,refs; };
struct numbered_fd { uint64_t token;struct fd_reference *object;uint8_t kind,flags; };
struct process;
struct process_pi_mutex;
struct legacy_elf {
    struct legacy_elf *next;
    struct app_segment segment;
    unsigned refs;
    bool share;
    unsigned char data[];
};
enum { POLL_READY_BITS=6 };
struct poll_watch {
    struct numbered_fd fd;
    uint64_t rising[POLL_READY_BITS];
    unsigned ready;
    bool active;
};
struct poll_table {
    struct poll_table *next;
    struct process *owner;
    uint64_t sequence;
    struct poll_watch watches[UOS_NUMBERED_FD_MAX];
};
static struct poll_table *poll_tables;
struct descriptor_ops {
    int64_t (*transfer)(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                        bool reading,bool legacy);
    unsigned (*ready)(struct process *p,struct numbered_fd fd,uint64_t now);
    void (*close)(struct process *p,struct numbered_fd fd);
};
struct signal_delivery {
    struct uos_sigaction actions[UOS_SIGWINCH+1];
    struct exception_frame interrupted;
    struct fp_state fp;
    uint64_t frame,sp,thread_pointer,cookie;
    bool fp_used;
};
static const struct descriptor_ops fd_ops[FD_KIND_COUNT];
struct file_hash_job {
    struct sha256 hash;
    uint64_t handle,output;
    uint32_t remaining;
    size_t buffered;
    unsigned char chunk[512];
};
enum { PID_NAMESPACE_DEPTH=4 };
struct pid_binding { uint64_t namespace_id,pid; };
struct process_namespaces {
    struct pid_binding pids[PID_NAMESPACE_DEPTH];
    unsigned depth;
    uint64_t mount,network,ipc;
    char root[RAMFS_PATH_MAX];
};
struct resource_group {
    struct resource_group *parent;
    struct page_budget memory;
    struct uos_cgroup_limits limits;
    uint64_t period,quota,start,used,reserved,total,throttled;
    unsigned refs,depth;
    bool exhausted;
};
struct process {
    struct legacy_elf *lazy_elf;
    struct process *next;
    struct run_link ready_link;
    struct futex_link futex_link;
    struct user_tables tables;
    struct user_vm_space vm;
    struct user_mapping maps[USER_MAPPING_LIMIT];unsigned map_count;
    struct user_heap heap;
    struct uos_memory_pressure pressure;
    struct exception_frame context;
    uint64_t sp,stack_low,stack_top,thread_pointer,thread_stack,owner,calls,dispatches,esr,far,pc;
    uint64_t user_ticks,ready_ticks,user_tick_remainder,ready_tick_remainder,symbol_bias;
    unsigned slot,last_cpu,page_charge;
    unsigned quantum_ticks,slice_left,permissions,affinity,cpuset,boost,inherited,visited;
    struct edf_task edf;
    uint64_t edf_rejoin;
    struct process_pi_mutex *pi_wait;
    struct file_hash_job *file_hash;
    unsigned file_mask,uid,gid;
    unsigned tty_flags_xor,vt;
    bool tty_stream;
    uint64_t suspended_at;
    bool debug_child,debug_step,debug_pending;
    uint64_t debug_watch;
    unsigned debug_stop,syscall_trace;
    uint64_t trace_begin;
    struct uos_trace_event trace_event;
    uint8_t asid;
    enum status status;int code;
    char path[RAMFS_PATH_MAX];
    char cwd[RAMFS_PATH_MAX];struct app_args args;
    struct process_namespaces namespaces;
    struct uos_syscall_filter syscall_filter;
    struct resource_group *group;
    uint64_t next_namespace_pid;
    struct app_environment environment;
    struct deadline_entry wake;
    uint64_t sleeps,wakes,execs;
    uint64_t input_address,lines;unsigned input_capacity;
    unsigned parent,wait_child;uint64_t deadline,terminal_idle_since;
    bool terminal_idle;
    uint64_t stdin_handle,stdout_handle;bool io_failed;
    struct numbered_fd numbered[UOS_NUMBERED_FD_MAX];
    uint64_t fd_generation[UOS_NUMBERED_FD_MAX],wait_fd_generation[UOS_NUMBERED_FD_MAX];
    struct poll_table *poll_table;
    struct uos_poll_fd *poll_items;
    size_t local_stdio_bytes;
    unsigned ring_minimum,ring_completed;
    bool local_stdio_read;
    struct terminal_keys pty_keys;
    uint64_t pipe_address;size_t pipe_bytes;unsigned char pipe_buffer[512];unsigned pipe_stage;
    bool pipe_legacy;
    uint64_t udp_handle,udp_address;size_t udp_capacity;
    struct ipc_entry inbox[UOS_IPC_DEPTH];
    union {
        struct uos_message outgoing;
        struct uos_event events[UOS_EVENT_MAX];
    } wait_data;
    uint64_t ipc_peer,wait_address,ipc_image,ipc_wait_link;
    unsigned inbox_count,event_count,stop_signal;
    unsigned pending_signals;
    struct signal_delivery *signals;
    uint64_t wait_status_address;
    bool wait_posix;
    bool has_exception,oom_reaped;
    /* EL0 FP/SIMD context. fp_used becomes true on the first trapped access;
     * until then EL0 FP traps and the saved state is unused. */
    bool fp_used;
    struct fp_state fp;
};
static struct process *tasks;
static uint64_t proc_view_owner;
static struct rcu_domain proc_inventory_rcu;
static struct proc_inventory { size_t count;uint64_t pids[]; } *proc_inventory[RCU_SLOTS];
static bool proc_inventory_dirty=true;
static struct process *task_at(unsigned slot);
/* A nonzero thread_stack denotes a joinable thread record. Its parent slot
 * keeps the shared root and all mappings until its threads are collected. */
#define THREAD_STACK_BYTES ((UOS_THREAD_STACK_PAGES+1)*PAGE_SIZE)
static struct process *address_space(struct process *p)
{ return p->thread_stack ? task_at(p->parent) : p; }
static const char *process_root(const struct process *p)
{ return p->namespaces.root[0] ? p->namespaces.root : NULL; }
static const char *visible_path(const struct process *p,const char *path)
{
    const char *root=process_root(p);
    if (!root) { return path; }
    while (*root && *root==*path) { ++root;++path; }
    return !*root && *path=='/' ? path : !*root && !*path ? "/" : "";
}
static const char *visible_cwd(const struct process *p)
{
    return net_equal((const uint8_t *)p->cwd,(const uint8_t *)"/proc",5) &&
        (!p->cwd[5] || p->cwd[5]=='/') ? p->cwd : visible_path(p,p->cwd);
}
static unsigned foreground_limit=PROCESS_LIMIT,service_limit=SERVICE_LIMIT;
/* Services also run from the monitor and keep their waits across sessions. */
static struct deadline_queue foreground_waits,service_waits;
void process_wait_info(void)
{
    console_write("Timed waits: foreground=");console_u64(foreground_waits.count);
    console_write(" services=");console_u64(service_waits.count);console_write("\n");
}
/* Retain monitor/test results after the foreground allocations are freed. */
static struct process_report {
    enum status status;
    int code;
    char path[RAMFS_PATH_MAX];
    uint64_t calls,dispatches,sleeps,wakes,lines,execs;
    unsigned heap_live,heap_peak;
    uint64_t heap_allocations,heap_frees;
    bool has_exception;
    struct uos_fault_info fault;
} reports[PROCESS_LIMIT],*full_reports;
struct ipc_listener { uint64_t token,owner;char name[UOS_PORT_NAME_MAX+1]; };
struct ipc_link { uint64_t token,listener,client;bool accepted; };
static struct ipc_listener listeners[UOS_PORT_MAX];
static struct ipc_link links[UOS_CHANNEL_MAX];
static uint64_t ipc_sequence;
struct supervised_service {
    struct supervised_service *next;
    unsigned slot;
    struct process *task;
    struct app_args args;
    char cwd[RAMFS_PATH_MAX],name[SERVICE_NAME_MAX+1],dependency[SERVICE_NAME_MAX+1];
    struct uos_fault_info last;
    uint64_t retry_at,launches,restarts;
    unsigned retries_left,permissions;
    bool enabled,cleanup_failed;
};
static struct supervised_service *services;
static unsigned service_extent;
static uint64_t service_tick=UINT64_MAX;
static unsigned service_cursor;
static bool service_slice;
enum { ASID_LIMIT=UINT8_MAX,
       PROCESS_CONTEXT_PAGES=(sizeof(struct process)+PAGE_SIZE-1)/PAGE_SIZE,
       SERVICE_RECORD_PAGES=(sizeof(struct supervised_service)+PAGE_SIZE-1)/PAGE_SIZE };
#define SERVICE_SLOT_BASE (UINT32_C(1)<<31)
#define NO_TASK UINT32_MAX
_Static_assert(RUN_QUEUE_CPUS==SMP_WORKER_LIMIT+1,"run queue lanes must match SMP lanes");
static struct run_queue runnable;
static struct futex_queue futex_waits;
static struct futex_queue pi_waits;
enum { PI_MUTEX_LIMIT=32 };
static struct process_pi_mutex {
    struct shared_word word;
    struct process *owner;
} pi_mutexes[PI_MUTEX_LIMIT];
static void pi_priorities(void);
static void pi_cleanup(struct process *);
static void pi_revoke(const struct process *,uint64_t start,uint64_t bytes);
static struct page_budget foreground_budget,service_budget;
static unsigned hashes_pending;
static struct file_hash_job *hash_computing;

enum { ALL_CPUS=(1u<<RUN_QUEUE_CPUS)-1 };
static unsigned process_cpuset(const struct process *p) { return p->cpuset ? p->cpuset : ALL_CPUS; }
static unsigned process_affinity(const struct process *p)
{ return p->affinity ? p->affinity : process_cpuset(p); }
static unsigned effective_quantum(const struct process *p)
{ return p->boost>p->quantum_ticks ? p->boost : p->quantum_ticks; }
static bool runnable_edf(const struct process *p)
{ return !p->edf.period || (!p->edf.closed && p->edf.remaining); }

static void group_advance(struct resource_group *group,uint64_t now)
{
    if (now<group->start || now-group->start<group->period) { return; }
    uint64_t periods=(now-group->start)/group->period;
    group->start+=periods*group->period;
    /* A late timer or a descheduled QEMU vCPU must not mint CPU budget. */
    group->used=periods>group->used/group->quota ? 0 : group->used-periods*group->quota;
    group->exhausted=group->used>=group->quota;
    if (group->exhausted) { ++group->throttled; }
}

static uint64_t group_remaining(struct resource_group *group,uint64_t now)
{
    uint64_t limit=UINT64_MAX;
    for (;group;group=group->parent) {
        group_advance(group,now);
        uint64_t spent=group->used+group->reserved;
        uint64_t quota=spent<group->quota ? group->quota-spent : 0;
        uint64_t time=group->start+group->period-now;
        if (quota<limit) { limit=quota; }
        if (time<limit) { limit=time; }
    }
    return limit;
}

static void group_account(struct resource_group *group,uint64_t begin,uint64_t end)
{
    if (end<=begin) { return; }
    for (;group;group=group->parent) {
        group->total+=end-begin;
        uint64_t at=begin;
        while (at<end) {
            group_advance(group,at);
            uint64_t stop=group->start+group->period;
            if (stop>end) { stop=end; }
            group->used+=stop-at;
            if (group->used>=group->quota && !group->exhausted) {
                group->exhausted=true;
                ++group->throttled;
            }
            at=stop;
        }
    }
}

static void inherit_group(struct process *child,const struct process *parent)
{
    child->group=parent->group;
    if (child->group) { ++child->group->refs; }
}

static void drop_group(struct resource_group *group)
{
    while (group && !--group->refs) {
        struct resource_group *parent=group->parent;
        (void)kfree(group);
        group=parent;
    }
}

static void enqueue_ready(struct process *p)
{
    if (!runnable_edf(p) || (p->group && !group_remaining(p->group,timer_ticks()))) { return; }
    unsigned affinity=p->edf.period ? 1u<<p->edf.cpu : process_affinity(p);
    run_queue_push_policy(&runnable,&p->ready_link,p->slot,p->last_cpu,affinity,effective_quantum(p),
        p->boost>p->quantum_ticks,
        p->edf.period ? p->edf.deadline : 0);
}

static void refresh_ready(struct process *p)
{
    run_queue_remove(&runnable,&p->ready_link);
    if (p->status==READY && !p->suspended_at) { enqueue_ready(p); }
}

static void inherit_cpu_policy(struct process *child,const struct process *parent)
{
    child->cpuset=parent->cpuset;child->affinity=parent->affinity;
}

static struct page_budget *process_budget(const struct process *p)
{ return p->slot<SERVICE_SLOT_BASE ? &foreground_budget : &service_budget; }

static bool resize_charge(struct process *p,unsigned pages)
{
    unsigned old=p->page_charge;
    for (struct resource_group *g=p->group;g;g=g->parent) {
        if (!page_budget_allows(&g->memory,old,pages)) { ++g->memory.refused;return false; }
    }
    if (!page_budget_resize(process_budget(p),&p->page_charge,pages)) { return false; }
    for (struct resource_group *g=p->group;g;g=g->parent) {
        unsigned charge=old;
        (void)page_budget_resize(&g->memory,&charge,pages);
    }
    return true;
}

/* Charge resident and swapped mappings so eviction cannot bypass quotas. */
static unsigned image_charge(unsigned pages,const struct user_tables *tables,const struct user_vm_space *vm)
{ return PROCESS_CONTEXT_PAGES+pages+2+tables->count+vm->resident+vm->swapped+vm->table_pages; }

static bool charge_image(struct process *p,unsigned pages,const struct user_tables *tables)
{
    return resize_charge(p,image_charge(pages,tables,&p->vm));
}

static unsigned available_budget(const struct process *p)
{
    const struct page_budget *budget=process_budget(p);
    unsigned available=budget->limit ? budget->limit-budget->used : UINT32_MAX;
    for (const struct resource_group *g=p->group;g;g=g->parent) {
        unsigned remaining=g->memory.limit-g->memory.used;
        if (remaining<available) { available=remaining; }
    }
    return available;
}

static void poll_close(struct process *p)
{
    struct poll_table *table=p->poll_table;
    if (!table) { return; }
    struct poll_table **link=&poll_tables;
    while (*link!=table) { link=&(*link)->next; }
    *link=table->next;
    p->poll_table=NULL;
    (void)kfree(table);
}

static void clear_file_hash(struct process *p)
{
    struct file_hash_job *job=p->file_hash;
    if (!job) { return; }
    if (job==hash_computing) { task_compute_cancel(job);hash_computing=NULL; }
    p->file_hash=NULL;--hashes_pending;
    (void)kfile_close(p->owner,job->handle);
    (void)kfree(job);
}

static uint64_t numbered_owner(uint64_t owner);
static void set_status(struct process *p,enum status status)
{
    if (p->status==HASH_WAIT && status!=HASH_WAIT) { clear_file_hash(p); }
    if (p->status==FILE_LOCK_WAIT && status!=FILE_LOCK_WAIT) { kfile_lock_cancel(numbered_owner(p->owner)); }
    bool withdrew=false;
    if (p->status==WORD_WAIT && status!=WORD_WAIT) {
        withdrew=p->pi_wait!=NULL;
        futex_remove(withdrew ? &pi_waits : &futex_waits,&p->futex_link);
        p->pi_wait=NULL;
    }
    if (p->status==POLL_WAIT && status!=POLL_WAIT) {
        (void)kfree(p->poll_items);
        p->poll_items=NULL;p->local_stdio_bytes=0;
        p->ring_minimum=p->ring_completed=0;
    }
    p->status=status;
    if (status==READY && !p->suspended_at) { enqueue_ready(p); }
    else { run_queue_remove(&runnable,&p->ready_link); }
    if (withdrew) { pi_priorities(); }
}
/* Tag 0 belongs to the kernel. One extra tag permits transactional exec. */
static struct process *asid_owners[ASID_LIMIT+1];
static bool asid_used[ASID_LIMIT+1],asid_pinned[ASID_LIMIT+1];
static unsigned asid_victim,asid_evictions;
static uint64_t asid_assignments,asid_reuses,asid_updates,asid_retirements;
/* The boot CPU changes these references with EL0 workers quiesced. Entries
 * name live immutable /boot pages or COW templates and hold no extra ref. */
enum { ELF_SHARED_LIMIT=32 }; /* One bit per entry in background_usage. */
static struct shared_elf_page {
    struct user_mapping map;
    unsigned bytes,refs;
    bool cow;
} shared_elf[ELF_SHARED_LIMIT];
static uint64_t elf_reuses,elf_private_fallbacks;
static unsigned elf_saved,elf_peak_saved;
static uint64_t cow_copies,cow_promotions,cow_failures;
static uint64_t forks,fork_failures,fork_copies,fork_promotions,fork_cow_failures;
static struct process process_staging __attribute__((section(".bss.cpu_only")));
struct vm_region {
    uint64_t token,creator,peer,file_offset,boot_handle;
    uint64_t physical[USER_VM_REGION_PAGES];
    unsigned bytes,pages,owner_rights,peer_rights,live_rights,boot_bytes;
    bool peer_mapped,file_backed,demand;
};
static struct vm_region regions[USER_VM_REGIONS];
static uint64_t region_sequence;
static bool running,last_clean,child_cleanup_failed;
static uintptr_t entropy_dtb;
void process_setup(uintptr_t dtb) { entropy_dtb=dtb; }
static struct { uint64_t requests,victims,unresolved,reclaimed,last_pid,last_score; } oom;
static bool remote_dispatch;
static struct smp_user_slice *boot_slice;
static unsigned current,total;
static uint64_t cpu_user_time[RUN_QUEUE_CPUS];
static unsigned cpu_online=1;
static unsigned virtual_count,virtual_focus;
static uint64_t epoch,kernel_root,started,switches,preemptions,yields,idles;
static uint64_t pid_sequence,children_spawned,children_reaped;static int child_last_code;
enum { VT_COUNT=4 };
static uint64_t desktop_masters[VT_COUNT];
static bool desktop_session;
static void pty_notify(uint64_t);
static bool interactive,vt_prefix;
static unsigned budget_seconds;
static struct {
    bool active,cancelled;
    bool attached,managed,stopped;
    unsigned parent,count,slots[UOS_PIPE_STAGES];
    struct byte_pipe rings[UOS_PIPE_STAGES-1];
    struct smp_lock ring_locks[UOS_PIPE_STAGES-1];
} channel;
static void pipeline_cancel(void);
static bool in_job(const struct process *p,const struct process *root);
static uint64_t pipe_runs,pipe_completions,pipe_written,pipe_read,pipe_read_waits,pipe_write_waits;
static int pipe_left_code,pipe_right_code;
extern void process_arch_enter(const struct exception_frame *frame,uint64_t stack,uint64_t thread_pointer);
extern unsigned char process_arch_return[];
static void zero(void *p,size_t n) { volatile unsigned char *d=p;while (n--) { *d++=0; } }
static void copy(void *d,const void *s,size_t n) { unsigned char *a=d;const unsigned char *b=s;while (n--) { *a++=*b++; } }
static uint64_t ticks_ms(uint64_t ticks,uint64_t hz)
{ return hz ? (ticks/hz)*1000+(ticks%hz)*1000/hz : 0; }
static uint64_t ticks_us(uint64_t ticks,uint64_t hz)
{ return hz ? (ticks/hz)*1000000+(ticks%hz)*1000000/hz : 0; }
static void close_sockets(uint64_t owner)
{
    (void)packet_capture_stop(owner);
    udp_close_owner(owner);tcp_close_owner(owner,ticks_ms(timer_ticks(),timer_frequency()));
}
static uint64_t numbered_owner(uint64_t owner) { return owner|(1ULL<<60); }
static bool numbered_socket(unsigned kind)
{ return kind==FD_UDP || kind==FD_TCP || kind==FD_TCP_LISTENER; }
static bool numbered_socket_token(const struct process *p,uint64_t token,bool udp)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (fd.token==token && (udp ? fd.kind==FD_UDP : fd.kind==FD_TCP || fd.kind==FD_TCP_LISTENER)) { return true; }
    }
    return false;
}
static bool numbered_timer_token(const struct process *p,uint64_t token)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        if (p->numbered[i].kind==FD_TIMER && p->numbered[i].token==token) { return true; }
    }
    return false;
}
static bool numbered_ipc(unsigned kind)
{ return kind==FD_IPC_LISTENER || kind==FD_IPC_CHANNEL; }
static bool numbered_ipc_token(const struct process *p,uint64_t token)
{
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (numbered_ipc(fd.kind) && fd.token==token) { return true; }
    }
    return false;
}
static void close_process_files(uint64_t owner)
{
    fuse_cancel(numbered_owner(owner));
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    ourhv_close_owner(numbered_owner(owner));
    tunnel_release(owner);
    tunnel_release(numbered_owner(owner));
#endif
    fb_desktop_canvas_release(owner);
    fb_desktop_canvas_release(numbered_owner(owner));
    (void)kfile_close_owner(owner);
    (void)kfile_close_owner(numbered_owner(owner));
}
static size_t length(const char *s) { size_t n=0;while (s[n]) { ++n; }return n; }
static bool ancestor(const char *parent,const char *path)
{ size_t n=length(parent);for (size_t i=0;i<n;++i) { if (parent[i]!=path[i]) { return false; } }return n==1 || !path[n] || path[n]=='/'; }
static void save_user_registers(struct process *p)
{ __asm__ volatile("mrs %0, sp_el0; mrs %1, tpidr_el0" : "=r"(p->sp),"=r"(p->thread_pointer)); }
static void restore_user_registers(uint64_t sp,uint64_t thread_pointer)
{ __asm__ volatile("msr sp_el0, %0; msr tpidr_el0, %1" :: "r"(sp),"r"(thread_pointer) : "memory"); }
static bool vm_fault_in(struct process *p,uint64_t first,uint64_t last);
static const struct vm_region *vm_demand_at(const struct process *p,uint64_t address);
static bool stack_grow(struct process *p,uint64_t first);
static bool cow_present(const struct process *p,uint64_t va,const struct user_translation *translation);
static bool cow_write(struct process *p,uint64_t first,uint64_t last);
static bool process_translation(const struct process *p,uint64_t va,struct user_translation *out)
{
    const struct process *space=p->thread_stack ? task_at(p->parent) : p;
    return user_mmap_address(va) ? user_vm_lookup(&space->vm,va,out) : user_mmu_lookup(&space->tables,va,out);
}

static bool oom_reap(struct process *requester);
static bool reclaim_page(struct process *requester,uint64_t address);
static bool legacy_elf_fault(struct process *,uint64_t,bool);
static const struct legacy_elf *legacy_elf_at(const struct process *p,uint64_t page)
{
    for (const struct legacy_elf *s=p->lazy_elf;s;s=s->next) {
        if (page>=s->segment.vaddr && page-s->segment.vaddr<s->segment.memsz) { return s; }
    }
    return NULL;
}
static bool image_executable(const struct process *p,uint64_t address)
{
    const struct legacy_elf *s=legacy_elf_at(p,address&~(PAGE_SIZE-1));
    return (s && (s->segment.flags&APP_PF_X)) || user_vm_executable(&p->vm,address);
}
static enum user_vm_fault_result general_fault(struct process *p,uint64_t va,bool write,bool reclaim)
{
    struct process *space=address_space(p);
    if (reclaim && page_swap_has_disk() && pages_stats().free_pages<24 &&
        !user_vm_lookup(&space->vm,va,&(struct user_translation){0})) {
        (void)reclaim_page(space,va);
    }
    enum user_vm_fault_result result=user_vm_fault(&space->vm,space->tables.root.entries,space->asid,va,write,available_budget(space));
    while (result==USER_VM_FAULT_NO_PAGES && reclaim && reclaim_page(space,va)) {
        result=user_vm_fault(&space->vm,space->tables.root.entries,space->asid,va,write,available_budget(space));
    }
    if (result==USER_VM_FAULT_NO_PAGES && reclaim && oom_reap(p)) {
        result=user_vm_fault(&space->vm,space->tables.root.entries,space->asid,va,write,available_budget(space));
    }
    if (result==USER_VM_FAULT_NO_PAGES && reclaim) { ++oom.unresolved; }
    if (result==USER_VM_FAULT_OK && !charge_image(space,space->map_count,&space->tables)) { return USER_VM_FAULT_DENIED; }
    return result;
}
static bool stack_pending(const struct process *p,uint64_t address,unsigned allowance)
{
    uint64_t low=p->stack_top-USER_STACK_PAGES*PAGE_SIZE;
    return !p->thread_stack && p->sp>=low && p->sp<=p->stack_top && !(p->sp&15) &&
        address>=low && address<p->stack_low &&
        (address>=p->sp || p->sp-address<=allowance);
}
static bool user_range(struct process *p,uint64_t address,size_t bytes,bool write)
{
    if (!bytes) { return true; }if (address>=1ULL<<39 || bytes>(1ULL<<39)-address) { return false; }
    struct process *space=address_space(p);
    uint64_t first=address&~4095ULL,last=(address+bytes-1)&~4095ULL;
    bool missing=false,cow=false,general=false;
    uint64_t stack_page=0;
    for (uint64_t va=first;va<=last;va+=4096) {
        if (user_mmap_address(va)) {
            if (!user_vm_access(&space->vm,va,write)) { return false; }
            general=true;
            continue;
        }
        struct user_translation t;
        if (user_mmu_lookup(&space->tables,va,&t)) {
            if (write && t.kind!=USER_PAGE_RW) {
                if (!cow_present(space,va,&t)) { return false; }
                cow=true;
            }
        } else if (stack_pending(p,va==first ? address : va,0)) {
            if (!stack_page) { stack_page=va; }
        } else {
            const struct legacy_elf *segment=legacy_elf_at(space,va);
            if (segment) {
                if (write && !(segment->segment.flags&APP_PF_W)) { return false; }
                continue;
            }
            const struct vm_region *region=vm_demand_at(space,va);
            if (!region || (write && !(region->live_rights&UOS_WRITE))) { return false; }
            missing=true;
        }
    }
    if (stack_page && !stack_grow(p,stack_page)) { return false; }
    if (missing && !vm_fault_in(space,first,last)) { return false; }
    for (uint64_t va=first;space->lazy_elf && va<=last;va+=PAGE_SIZE) {
        if (legacy_elf_at(space,va) && !user_mmu_lookup(&space->tables,va,&(struct user_translation){0}) &&
            !legacy_elf_fault(space,va,write)) { return false; }
    }
    for (uint64_t va=first;general && va<=last;va+=PAGE_SIZE) {
        if (!user_mmap_address(va)) { continue; }
        struct user_translation t;
        if ((!user_vm_lookup(&space->vm,va,&t) || (write && t.kind!=USER_PAGE_RW)) &&
            general_fault(p,va,write,false)!=USER_VM_FAULT_OK) { return false; }
        user_vm_touch(&space->vm,space->asid,va);
    }
    return !cow || cow_write(space,first,last);
}
static void user_copy(const struct process *p,uint64_t address,void *buffer,size_t bytes,bool to_user)
{
    unsigned char *b=buffer;
    while (bytes) {
        struct user_translation t;if (!process_translation(p,address,&t)) { exception_frame_fatal(&p->context); }
        size_t n=4096-(size_t)(address&4095);if (n>bytes) { n=bytes; }
        if (to_user) { copy((void *)(uintptr_t)t.physical,b,n); }else { copy(b,(const void *)(uintptr_t)t.physical,n); }
        address+=n;b+=n;bytes-=n;
    }
}
static bool allocate_backing(struct process *p,uint64_t *physical)
{
    struct memory_range pool=page_pool_range(PAGE_POOL_USER);
    if (!(pool.size ? page_pool_alloc(PAGE_POOL_USER,1,pool,physical) : page_alloc(physical))) { return false; }
    if (!mmu_user_page(*physical)) {
        if (!page_free(*physical)) { p->heap.failed=true;child_cleanup_failed=true; }
        return false;
    }
    (void)page_zero(*physical);return true;
}
static bool allocate(struct process *p,uint64_t va,enum user_page_kind kind)
{
    if (p->map_count==USER_MAPPING_LIMIT) { return false; }uint64_t physical;
    if (!allocate_backing(p,&physical)) { return false; }
    p->maps[p->map_count++]=(struct user_mapping){va,physical,kind};return true;
}

static bool same_elf_bytes(const unsigned char *disk,uint64_t physical,size_t bytes)
{
    const unsigned char *resident=(const void *)(uintptr_t)physical;
    for (size_t i=0;i<bytes;++i) { if (disk[i]!=resident[i]) { return false; } }
    return true;
}
static unsigned shared_elf_slot(const struct user_mapping *map)
{
    if ((map->kind==USER_PAGE_RO || map->kind==USER_PAGE_RX) &&
        map->virtual_address<USER_VA_BASE+USER_IMAGE_PAGES*PAGE_SIZE) {
        for (unsigned i=0;i<ELF_SHARED_LIMIT;++i) {
            const struct shared_elf_page *entry=&shared_elf[i];
            if (entry->refs && entry->map.physical==map->physical && entry->map.virtual_address==map->virtual_address &&
                entry->map.kind==map->kind) { return i; }
        }
    }
    return ELF_SHARED_LIMIT;
}
static bool cow_present(const struct process *p,uint64_t va,const struct user_translation *translation)
{
    if (translation->kind==USER_PAGE_COW) { return true; }
    if (translation->kind!=USER_PAGE_RO) { return false; }
    /* In the image arena COW and immutable data have identical EL0 PTEs.
     * The process map records which read-only PTE may be promoted. */
    for (unsigned i=0;i<p->map_count;++i) {
        if (p->maps[i].virtual_address==va && p->maps[i].kind==USER_PAGE_COW) { return true; }
    }
    const struct user_mapping map={va,translation->physical,USER_PAGE_RO};
    unsigned slot=shared_elf_slot(&map);
    return slot<ELF_SHARED_LIMIT && shared_elf[slot].cow;
}
static bool retain_mapping(const struct user_mapping *map)
{
    unsigned slot=shared_elf_slot(map);
    if (slot==ELF_SHARED_LIMIT) { return page_retain(map->physical); }
    ++shared_elf[slot].refs;
    if (!shared_elf[slot].cow) {
        ++elf_saved;
        if (elf_saved>elf_peak_saved) { elf_peak_saved=elf_saved; }
    }
    return true;
}
static bool release_mapping(const struct user_mapping *map)
{
    unsigned slot=shared_elf_slot(map);
    if (slot<ELF_SHARED_LIMIT && --shared_elf[slot].refs) {
        if (!shared_elf[slot].cow) { --elf_saved; }
        return true;
    }
    return page_release_user(map->physical);
}
static bool load_elf_page(struct process *p,uint64_t va,enum user_page_kind kind,
                          const unsigned char *data,unsigned bytes,bool allow_sharing)
{
    if (p->map_count==USER_MAPPING_LIMIT) { return false; }
    struct shared_elf_page *empty=NULL;
    bool cow=kind==USER_PAGE_RW;
    enum user_page_kind shared_kind=cow ? USER_PAGE_RO : kind;
    if (allow_sharing) {
        for (unsigned i=0;i<ELF_SHARED_LIMIT;++i) {
            struct shared_elf_page *entry=&shared_elf[i];
            if (!entry->refs) { if (!empty) { empty=entry; }continue; }
            if (entry->map.virtual_address!=va || entry->map.kind!=shared_kind || entry->cow!=cow || entry->bytes!=bytes ||
                !same_elf_bytes(data,entry->map.physical,bytes)) { continue; }
            /* Bytes beyond the file segment were zeroed on allocation. */
            p->maps[p->map_count++]=entry->map;
            ++entry->refs;
            if (!cow) {
                ++elf_reuses;++elf_saved;
                if (elf_saved>elf_peak_saved) { elf_peak_saved=elf_saved; }
            }
            return true;
        }
    }
    if (!allocate(p,va,empty ? shared_kind : kind)) { return false; }
    const struct user_mapping *map=&p->maps[p->map_count-1];
    copy((void *)(uintptr_t)map->physical,data,bytes);
    if (kind==USER_PAGE_RX) { mmu_clean_user_code(map->physical); }
    if (empty) { *empty=(struct shared_elf_page){.map=*map,.bytes=bytes,.refs=1,.cow=cow}; }
    else if (allow_sharing) { ++elf_private_fallbacks; }
    return true;
}

void process_elf_share_info(void)
{
    unsigned rx=0,ro=0,refs=0;
    unsigned templates=0,cow_refs=0;
    for (unsigned i=0;i<ELF_SHARED_LIMIT;++i) {
        const struct shared_elf_page *entry=&shared_elf[i];
        if (!entry->refs) { continue; }
        if (entry->cow) { ++templates;cow_refs+=entry->refs;continue; }
        if (entry->map.kind==USER_PAGE_RX) { ++rx; } else { ++ro; }
        refs+=entry->refs;
    }
    console_write("ELF shared pages rx=");console_u64(rx);console_write(" ro=");console_u64(ro);
    console_write(" refs=");console_u64(refs);console_write(" saved=");console_u64(elf_saved);
    console_write(" peak_saved=");console_u64(elf_peak_saved);console_write(" reuses=");console_u64(elf_reuses);
    console_write(" private_fallbacks=");console_u64(elf_private_fallbacks);console_write(" limit=");console_u64(ELF_SHARED_LIMIT);
    console_write("\n");
    unsigned object_refs;unsigned object_pages=user_vm_image_shared(&object_refs);
    console_write("ELF shared object pages=");console_u64(object_pages);
    console_write(" refs=");console_u64(object_refs);console_write("\n");
    console_write("ELF COW templates pages=");console_u64(templates);console_write(" refs=");console_u64(cow_refs);
    console_write(" saved=");console_u64(cow_refs-templates);console_write(" copies=");console_u64(cow_copies);
    console_write(" promotions=");console_u64(cow_promotions);console_write(" failures=");console_u64(cow_failures);
    console_write("\n");
}
void process_fork_info(void)
{
    console_write("Forks=");console_u64(forks);
    console_write(" refused=");console_u64(fork_failures);
    console_write(" shared_pages=");console_u64(page_shared_count());
    console_write(" copies=");console_u64(fork_copies);
    console_write(" promotions=");console_u64(fork_promotions);
    console_write(" cow_failures=");console_u64(fork_cow_failures);
    console_write("\n");
}
static bool allocate_table(struct user_table_page *out)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return false; }
    if (!mmu_dma_buffer(physical,PAGE_SIZE)) {
        if (!page_free(physical)) { child_cleanup_failed=true; }
        return false;
    }
    *out=(struct user_table_page){physical,(void *)(uintptr_t)physical};
    return true;
}
static bool free_table(uint64_t physical)
{
    (void)page_zero(physical);
    return page_free(physical);
}
static const struct user_table_ops table_ops={allocate_table,free_table};
_Static_assert((unsigned)USER_VM_REGION_PAGES==(unsigned)UOS_VM_MAX_PAGES,"VM page limit ABI");
_Static_assert((unsigned)USER_VM_REGIONS==(unsigned)UOS_VM_MAX_REGIONS,"VM table capacity ABI");
/* Distinct from user handle owners and the IPC descriptor escrow bit. */
static uint64_t vm_file_owner(uint64_t owner) { return owner|(1ULL<<62); }
static bool vm_release(struct vm_region *region,uint64_t owner)
{
    if (!owner) { return true; }
    bool good=true;
    if (region->creator==owner) {
        if (region->boot_handle) {
            good=kfile_close(vm_file_owner(owner),region->boot_handle)==FS_OK;
            region->boot_handle=0;
        }
        region->creator=0;
        if (!region->peer_mapped) { region->peer=0; }
    }
    if (region->peer==owner) { region->peer=0;region->peer_mapped=false; }
    if (!region->token || region->creator || region->peer) { return good; }
    for (unsigned i=0;i<region->pages;++i) {
        if (!region->physical[i]) { continue; }
        (void)page_zero(region->physical[i]);
        if (!page_free(region->physical[i])) { good=false; }
    }
    zero(region,sizeof(*region));
    return good;
}
static unsigned asid_budget(void)
{
    uint64_t requested=(uint64_t)foreground_limit+service_limit+1;
    return !foreground_limit || !service_limit || requested>ASID_LIMIT ? ASID_LIMIT : (unsigned)requested;
}
static void allocate_asid(struct process *space)
{
    unsigned limit=asid_budget(),tag=1;
    while (tag<=limit && asid_owners[tag]) { ++tag; }
    if (tag>limit) {
        /* Admission and dispatch run between user slices. Earlier picks
         * keep their tags until the next round has been assembled. */
        do { asid_victim=asid_victim<limit ? asid_victim+1 : 1; } while (asid_pinned[asid_victim]);
        tag=asid_victim;
        mmu_invalidate_asid((uint8_t)tag);
        asid_owners[tag]->asid=0;
        ++asid_evictions;
        ++asid_retirements;
    }
    ++asid_assignments;
    if (asid_used[tag]) { ++asid_reuses; }
    asid_used[tag]=true;
    asid_owners[tag]=space;
    space->asid=(uint8_t)tag;
}
static uint64_t process_ttbr0(struct process *p)
{
    struct process *space=address_space(p);
    if (!space->asid) { allocate_asid(space); }
    return mmu_tagged_root(space->tables.root.physical,space->asid);
}

void process_asid_info(void)
{
    console_write("EL0 ASIDs bits=8 kernel=0 in_use=");console_u64(asid_assignments-asid_retirements);
    console_write(" limit=");console_u64(asid_budget());
    console_write(" assignments=");console_u64(asid_assignments);
    console_write(" reuses=");console_u64(asid_reuses);
    console_write(" mapping_invalidations=");console_u64(asid_updates);
    console_write(" retirements=");console_u64(asid_retirements);
    if (asid_evictions) { console_write(" evictions=");console_u64(asid_evictions); }
    console_write("\n");
}

static bool release_memory(struct process *p)
{
    bool good=true;
    while (p->lazy_elf) {
        struct legacy_elf *segment=p->lazy_elf;
        p->lazy_elf=segment->next;
        if (!--segment->refs && !kfree(segment)) { good=false; }
    }
    if (p->asid) {
        /* The boot CPU owns this tag, and the scheduler has returned every
         * slice to the kernel root. Reuse only after the broadcast completes. */
        mmu_invalidate_asid(p->asid);
        asid_owners[p->asid]=NULL;
        p->asid=0;
        ++asid_retirements;
    }
    for (unsigned i=0;i<p->map_count;++i) {
        const struct user_mapping *map=&p->maps[i];
        if (user_vm_address(map->virtual_address)) { continue; }
        if (!release_mapping(map)) { good=false; }
    }
    p->map_count=0;
    if (!user_mmu_release(&p->tables,&table_ops)) { good=false; }
    if (!user_vm_destroy(&p->vm,true)) { good=false; }
    zero(&p->environment,sizeof(p->environment));
    zero(p->heap.runs,sizeof(p->heap.runs));p->heap.live=0;
    zero(p->pipe_buffer,sizeof(p->pipe_buffer));p->pipe_bytes=p->pipe_address=0;return good;
}
static bool release_vm(struct process *p)
{
    bool good=true;
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        if (!vm_release(&regions[i],p->owner)) { good=false; }
    }
    return good;
}
static void ipc_discard(struct process *p);
static int64_t ipc_close(struct process *p,uint64_t token);
static void word_unmapped(const struct process *space,uint64_t start,uint64_t bytes);
static void numbered_close(struct process *p,unsigned slot);
static void close_shared_descriptors(struct process *p)
{
    for (unsigned slot=0;slot<UOS_NUMBERED_FD_MAX;++slot) {
        if (p->numbered[slot].kind==FD_LOCAL || p->numbered[slot].object) { numbered_close(p,slot); }
    }
}
static bool release(struct process *p)
{
    clear_file_hash(p);
    pi_cleanup(p);
    run_queue_remove(&runnable,&p->ready_link);
    deadline_remove(&p->wake);
    futex_remove(&futex_waits,&p->futex_link);
    poll_close(p);
    (void)kfree(p->signals);
    p->signals=NULL;
    if (p->thread_stack) {
        struct process *space=address_space(p);
        if (space && space->tables.ready) {
            uint64_t base=p->thread_stack;
            if (user_vm_unmap(&space->vm,space->tables.root.entries,space->asid,base,THREAD_STACK_BYTES)) { return false; }
            word_unmapped(space,base,THREAD_STACK_BYTES);
            if (!charge_image(space,space->map_count,&space->tables)) { return false; }
        }
        return resize_charge(p,0);
    }
    keyring_drop(p->owner);
    close_shared_descriptors(p);
    close_sockets(p->owner);ipc_discard(p);close_process_files(p->owner);
    bool good=release_memory(p);
    if (!release_vm(p) || !good) { return false; }
    return resize_charge(p,0);
}
static bool load_segments(struct process *p,const struct app_image_plan *plan,
                          const unsigned char *image,bool share)
{
    for (unsigned i=0;i<plan->count;++i) {
        const struct app_segment *s=&plan->segments[i];
        if (user_mmap_address(s->vaddr)) { continue; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        bool eager=p->debug_child || debug_rsp_attached();
#else
        bool eager=p->debug_child;
#endif
        if (!eager) {
            struct legacy_elf *backing=kvmalloc(sizeof(*backing)+s->filesz);
            if (!backing) { return false; }
            *backing=(struct legacy_elf){.next=p->lazy_elf,.segment=*s,.refs=1,.share=share};
            copy(backing->data,image+s->offset,s->filesz);
            p->lazy_elf=backing;
            continue;
        }
        enum user_page_kind kind=s->flags&APP_PF_X ? USER_PAGE_RX : s->flags&APP_PF_W ? USER_PAGE_RW : USER_PAGE_RO;
        for (uint64_t at=0;at<s->memsz;at+=PAGE_SIZE) {
            unsigned bytes_here=at<s->filesz ? (unsigned)(s->filesz-at) : 0;
            if (bytes_here>PAGE_SIZE) { bytes_here=PAGE_SIZE; }
            if (!load_elf_page(p,s->vaddr+at,kind,image+s->offset+(bytes_here ? at : 0),bytes_here,share)) { return false; }
        }
    }
    for (uint64_t va=p->stack_top-USER_STACK_INITIAL_PAGES*PAGE_SIZE;va<p->stack_top;va+=PAGE_SIZE) {
        if (!allocate(p,va,USER_PAGE_RW)) { return false; }
    }
    enum user_mmu_result ur=user_mmu_build(&p->tables,(const uint64_t *)(uintptr_t)kernel_root,
        p->maps,p->map_count,page_pool_range(PAGE_POOL_USER),&table_ops);
    if (ur==USER_MMU_RELEASE) { child_cleanup_failed=true; }
    if (ur!=USER_MMU_OK) { console_write("User mapping failed: ");console_write(user_mmu_result_text(ur));console_write("\n");return false; }
    for (unsigned i=0;i<plan->count;++i) {
        const struct app_segment *s=&plan->segments[i];
        if (user_mmap_address(s->vaddr) && !user_vm_load_segment(&p->vm,p->tables.root.entries,s,image,false)) { return false; }
    }
    return true;
}
static bool image_entropy(uint64_t *value)
{
    if (platform_random_bytes(value,sizeof(*value))==BLOCK_OK) { return true; }
    if (entropy_dtb && platform_rng_prepare(entropy_dtb) &&
        platform_random_bytes(value,sizeof(*value))==BLOCK_OK) { return true; }
    uint64_t isar;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar));
    if (!(isar>>60)) { return false; }
    for (unsigned i=0;i<16;++i) {
        unsigned valid;
        __asm__ volatile("mrs %0, S3_3_C2_C4_0; cset %w1, ne" : "=r"(*value),"=r"(valid) :: "cc");
        if (valid) { return true; }
    }
    return false;
}
static bool relocation_store(void *context,uint64_t address,uint64_t value)
{
    struct process *p=context;
    struct user_translation page;
    if (!user_vm_lookup(&p->vm,address,&page) &&
        user_vm_fault(&p->vm,p->tables.root.entries,0,address&~(PAGE_SIZE-1),true,UINT32_MAX)!=USER_VM_FAULT_OK) {
        return false;
    }
    if (!user_vm_lookup(&p->vm,address,&page) || page.kind!=USER_PAGE_RW) { return false; }
    copy((void *)(uintptr_t)page.physical,&value,sizeof(value));return true;
}
enum { LINK_OBJECTS=5 };
struct link_object {
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
    unsigned char *image,digest[32];
    bool verified;
    char name[RAMFS_NAME_MAX+1];
};
struct link_job { struct process *process;struct link_object module[LINK_OBJECTS];unsigned count; };

static bool link_symbol(void *context,const char *name,uint64_t *value)
{
    const struct link_job *job=context;
    for (unsigned i=0;i<job->count;++i) {
        const struct link_object *m=&job->module[i];
        if (app_elf_symbol(m->image,&m->plan,&m->dynamic,name,value)) { return true; }
    }
    return false;
}
static bool link_store(void *context,uint64_t address,uint64_t value)
{ return relocation_store(((struct link_job *)context)->process,address,value); }
static bool object_name(const char *name)
{
    if (!name || !*name || *name=='.' || length(name)>RAMFS_NAME_MAX) { return false; }
    for (const char *s=name;*s;++s) {
        char ch=*s;
        if ((ch<'a' || ch>'z') && (ch<'A' || ch>'Z') &&
            (ch<'0' || ch>'9') && ch!='.' && ch!='-' && ch!='_') { return false; }
    }
    return true;
}
static bool link_path(const struct process *p,const char *name,bool library,bool installed,char path[RAMFS_PATH_MAX])
{
    const char *const roots[]={"/boot/lib/","/boot/","/data/lib/"};
    for (unsigned i=library ? 0 : 1;i<(library && installed ? 3u : 2u);++i) {
        char requested[RAMFS_PATH_MAX];
        size_t prefix=length(roots[i]);
        copy(requested,roots[i],prefix);
        copy(requested+prefix,name,length(name)+1);
        bool directory;
        enum fs_result result=vfs_resolve_in(process_root(p),"/",requested,path,&directory,true);
        if (result==FS_NOT_FOUND) { continue; }
        /* A namespace or symlink must not redirect executable dependencies
         * out of the volume selected by the search. */
        return result==FS_OK && !directory && ancestor(i==2 ? "/data/lib" : "/boot",path);
    }
    return false;
}
static bool open_link_object(struct process *p,struct link_object *module,const char *name,uint64_t bias,
                             bool library,bool installed)
{
    char path[RAMFS_PATH_MAX];
    if (!link_path(p,name,library,installed,path)) { return false; }
    uint64_t handle;
    enum fs_result result=kfile_open(UINT64_MAX-1,"/",path,KFILE_READ,&handle);
    if (result!=FS_OK) { return false; }
    uint32_t bytes=0;size_t got=0;
    result=vfs_file_size(path,&bytes);
    if (result==FS_OK && bytes>=64 && bytes<=APP_ELF_MAX_BYTES+APP_ELF_SIGNATURE_BYTES) { module->image=kvmalloc(bytes); }
    bool read=module->image && kfile_read(UINT64_MAX-1,handle,module->image,bytes,&got)==FS_OK && got==bytes;
    (void)kfile_close(UINT64_MAX-1,handle);
    size_t payload;
    if (!read) { return false; }
    if (!app_elf_authenticate(module->image,bytes,&payload,module->digest,&module->verified)) {
        audit_record(UOS_AUDIT_SIGNATURE,0,p->uid,(uint64_t)library);
        console_write("ELF dependency signature refused: ");console_write(name);console_write("\n");
        return false;
    }
    if (app_elf_plan_at(module->image,payload,bias,library,&module->plan)!=APP_ELF_OK ||
        !module->plan.bias || module->plan.interpreter_bytes ||
        !app_elf_dynamic(module->image,&module->plan,&module->dynamic)) { return false; }
    for (unsigned i=0;i<module->plan.count;++i) {
        if (!user_vm_load_segment(&p->vm,p->tables.root.entries,&module->plan.segments[i],module->image,true)) {
            return false;
        }
    }
    copy(module->name,name,length(name)+1);
    return true;
}
static bool dynamic_link(struct process *p,const unsigned char *image,const struct app_image_plan *plan,
                         const struct app_elf_dynamic *dynamic,bool installed,uint64_t *entry)
{
    static const char interpreter[]="/boot/LD-OUROS.SO";
    if (plan->interpreter_bytes!=sizeof(interpreter)) { return false; }
    for (unsigned i=0;i<sizeof(interpreter);++i) {
        if ((unsigned char)interpreter[i]!=image[plan->interpreter+i]) { return false; }
    }
    struct link_job job={.process=p};
    struct link_object loader={0};
    struct app_elf_dynamic needed=*dynamic;
    const unsigned char *request_image=image;
    const struct app_image_plan *request_plan=plan;
    uint64_t high=plan->end;
    bool good=false;
    for (unsigned parent=0;;++parent) {
        for (unsigned i=0;i<needed.needed_count;++i) {
            const char *name=app_elf_string(request_image,request_plan,&needed,needed.needed[i]);
            if (!object_name(name)) { goto done; }
            bool seen=false;
            for (unsigned j=0;j<job.count;++j) {
                const char *a=name,*b=job.module[j].name;
                while (*a && *a==*b) { ++a;++b; }
                if (*a==*b) { seen=true;break; }
            }
            if (seen) { continue; }
            if (job.count==LINK_OBJECTS) { goto done; }
            struct link_object *module=&job.module[job.count++];
            if (!open_link_object(p,module,name,high,true,installed)) { goto done; }
            high=module->plan.end;
        }
        if (parent>=job.count) { break; }
        const struct link_object *source=&job.module[parent];
        request_image=source->image;request_plan=&source->plan;needed=source->dynamic;
    }
    if (!open_link_object(p,&loader,interpreter+6,high,false,false) || loader.dynamic.needed_count) { goto done; }
    for (unsigned i=0;i<job.count;++i) {
        const struct link_object *m=&job.module[i];
        if (!app_elf_relocate(m->image,&m->plan,&m->dynamic,link_symbol,link_store,&job)) { goto done; }
    }
    if (!app_elf_relocate(image,plan,dynamic,link_symbol,link_store,&job) ||
        !app_elf_relocate(loader.image,&loader.plan,&loader.dynamic,link_symbol,link_store,&job)) { goto done; }
    for (unsigned i=0;i<job.count;++i) {
        const struct link_object *module=&job.module[i];
        attest_elf(module->name,module->digest,module->verified);
    }
    attest_elf(loader.name,loader.digest,loader.verified);
    *entry=loader.plan.entry;good=true;
done:
    for (unsigned i=0;i<job.count;++i) { (void)kfree(job.module[i].image); }
    (void)kfree(loader.image);
    return good;
}
static bool load_at(struct process *p,const char *path,const char *cwd,const struct app_args *args,const struct app_environment *env,uint64_t owner)
{
    /* Keep process owners clear of the reserved kernel file-owner IDs. */
    if (!owner && pid_sequence>=(1ULL<<60)-1) { return false; }
    p->owner=owner ? owner : (1ULL<<63)|++pid_sequence;p->status=UNUSED;p->parent=p->wait_child=SERVICE_SLOT_BASE;
    uint64_t h=0;uint32_t bytes=0;size_t n=0;
    unsigned char *image=process_io.elf;
    char absolute[RAMFS_PATH_MAX];bool directory;
    enum fs_result r=vfs_resolve_in(process_root(p),cwd,path,absolute,&directory,true);
    if (r==FS_OK && directory) { r=FS_IS_DIR; }
    if (r==FS_OK) { r=kfile_open(UINT64_MAX-1,"/",absolute,KFILE_READ,&h); }
    if (r==FS_OK) { r=vfs_file_size(absolute,&bytes); }
    if (r==FS_OK && bytes>APP_ELF_MAX_BYTES+APP_ELF_SIGNATURE_BYTES) { r=FS_FILE_TOO_LARGE; }
    if (r==FS_OK && bytes>sizeof(process_io.elf)) {
        image=kvmalloc(bytes);
        if (!image) { r=FS_NO_MEMORY; }
    }
    if (r==FS_OK) { r=kfile_read(UINT64_MAX-1,h,image,bytes,&n);if (r==FS_OK && n!=bytes) { r=FS_IO; } }
    if (h) { (void)kfile_close(UINT64_MAX-1,h); }
    if (r!=FS_OK) {
        if (image!=process_io.elf) { (void)kfree(image); }
        console_write("App load failed: ");console_write(ramfs_error(r));console_write(": ");
        for (const unsigned char *s=(const unsigned char *)path;*s;++s) { console_putc(*s>=32 && *s<127 ? (char)*s : '.'); }
        console_write("\n");return false;
    }
    size_t payload;
    unsigned char digest[32];
    bool verified;
    if (!app_elf_authenticate(image,bytes,&payload,digest,&verified)) {
        audit_record(UOS_AUDIT_SIGNATURE,0,p->uid,0);
        console_write("ELF signature refused.\n");
        if (image!=process_io.elf) { (void)kfree(image); }
        return false;
    }
    bytes=(uint32_t)payload;
    struct app_image_plan plan;
    uint64_t bias=0;
    p->stack_top=USER_STACK_TOP;
    if (app_elf_pie(image,bytes)) {
        uint64_t entropy;
        if (!image_entropy(&entropy)) {
            console_write("App load refused: PIE needs platform entropy.\n");
            if (image!=process_io.elf) { (void)kfree(image); }
            return false;
        }
        bias=APP_LARGE_BASE+(entropy%USER_ASLR_SLOTS)*PAGE_SIZE;
        p->heap.base=USER_HEAP_ASLR_BASE+((entropy>>8)%USER_ASLR_SLOTS)*PAGE_SIZE;
        p->stack_top=USER_STACK_ASLR_BASE+(USER_STACK_PAGES+((entropy>>16)%USER_ASLR_SLOTS))*PAGE_SIZE;
    }
    enum app_elf_result er=app_elf_plan_at(image,bytes,bias,false,&plan);
    if (er!=APP_ELF_OK) { console_write("ELF rejected: ");console_write(app_elf_error(er));console_write("\n"); }
    struct app_elf_dynamic dynamic;
    uint64_t entry=er==APP_ELF_OK ? plan.entry : 0;
    bool loaded=er==APP_ELF_OK && (!p->debug_child || !plan.interpreter_bytes) &&
        app_elf_dynamic(image,&plan,&dynamic) && load_segments(p,&plan,image,!p->debug_child && ancestor("/boot",absolute));
    if (loaded) {
        loaded=plan.interpreter_bytes ? dynamic_link(p,image,&plan,&dynamic,ancestor("/data",absolute),&entry) :
            !dynamic.needed_count && app_elf_relocate(image,&plan,&dynamic,NULL,relocation_store,p);
        if (!loaded) { console_write("ELF rejected: dynamic linking failed.\n"); }
    }
    if (image!=process_io.elf) { (void)kfree(image); }
    if (!loaded) { return false; }
    attest_elf(absolute,digest,verified);
    allocate_asid(p);
    p->context=(struct exception_frame){.elr=entry,.spsr=0x340};
    if (plan.interpreter_bytes) { p->context.x[0]=plan.entry; }
    /* A new image never inherits FP/SIMD contents from an earlier occupant. */
    p->fp_used=false;zero(&p->fp,sizeof(p->fp));
    p->stack_low=p->stack_top-USER_STACK_INITIAL_PAGES*PAGE_SIZE;p->sp=p->stack_top-16;p->status=READY;
    p->symbol_bias=plan.bias;
    p->quantum_ticks=UOS_SCHED_NORMAL;p->permissions=UOS_POLICY_ALL;
    p->numbered[0].kind=FD_INPUT;p->numbered[1].kind=FD_OUTPUT;p->numbered[2].kind=FD_CONSOLE;
    size_t i=0;do { p->path[i]=absolute[i]; } while (absolute[i++]);
    copy(p->cwd,cwd,length(cwd)+1);
    if (args) { p->args=*args; }
    else { p->args.count=1;p->args.used=(unsigned)length(absolute)+1;copy(p->args.bytes,absolute,p->args.used); }
    if (env) { p->environment=*env; }else { app_env_init(&p->environment); }
    return true;
}
static int64_t load(struct process *p,const char *path,const char *cwd,const struct app_args *args,const struct app_environment *env)
{
    if (!load_at(p,path,cwd,args,env,0)) { return UOS_ERROR; }
    if (!charge_image(p,p->map_count,&p->tables)) {
        p->status=UNUSED;
        console_write("App load refused: process page budget exhausted.\n");
        return UOS_ENOMEM;
    }
    return 0;
}
static bool active(const struct process *p)
{ return p && p->status>=READY && p->status<EXITED; }
static bool live(const struct process *p)
{
    if (!active(p)) { return false; }
    const struct process *space=p->thread_stack ? task_at(p->parent) : p;
    return active(space) && space->tables.ready;
}
/* Boot-CPU FP/SIMD ownership outside multicore slices. fp_hw names the
 * process whose registers are live in hardware with EL0 access enabled;
 * fp_hw_owner guards against a reused slot. Workers and the boot lane of a
 * multicore round save and restore per slice instead. */
static struct process *fp_hw;
static uint64_t fp_hw_owner;
static uint64_t fp_traps,fp_saves,fp_loads;
static void fp_release(void)
{
    if (fp_hw && fp_hw->owner==fp_hw_owner && live(fp_hw)) { fp_save(&fp_hw->fp);++fp_saves; }
    if (fp_hw) { fp_hw=NULL;fp_hw_owner=0;fp_access(false); }
}
static void fp_switch_to(struct process *next)
{
    if (next && fp_hw==next && fp_hw_owner==next->owner) { return; }
    fp_release();
    if (next && live(next) && next->fp_used) {
        fp_access(true);fp_load(&next->fp);++fp_loads;
        fp_hw=next;fp_hw_owner=next->owner;
    } else { fp_access(false); }
}
/* First EL0 FP access: start from zeroed registers and retry the instruction. */
static void fp_first_use(struct process *p)
{
    ++fp_traps;
    p->fp_used=true;zero(&p->fp,sizeof(p->fp));
    fp_release();
    fp_access(true);fp_zero();
    fp_hw=p;fp_hw_owner=p->owner;
}
/* An image replacement drops FP state that belonged to the old image. */
static void fp_forget(struct process *p)
{
    if (fp_hw==p) { fp_hw=NULL;fp_hw_owner=0;fp_access(false); }
    p->fp_used=false;zero(&p->fp,sizeof(p->fp));
}
static struct supervised_service **service_link(unsigned slot)
{
    struct supervised_service **link=&services;
    while (*link && (*link)->slot<slot) { link=&(*link)->next; }
    return link;
}
static struct process **task_link(unsigned slot)
{
    struct process **link=&tasks;
    while (*link && (*link)->slot<slot) { link=&(*link)->next; }
    return link;
}
static struct process *task_at(unsigned slot)
{
    if (slot<SERVICE_SLOT_BASE) {
        struct process *p=*task_link(slot);
        return p && p->slot==slot ? p : NULL;
    }
    unsigned index=slot-SERVICE_SLOT_BASE;
    const struct supervised_service *s=*service_link(index);
    return s && s->slot==index ? s->task : NULL;
}
static struct process *allocate_task(unsigned slot)
{
    if (slot>=SERVICE_SLOT_BASE || (foreground_limit && slot>=foreground_limit)) { return NULL; }
    struct process **link=task_link(slot);
    if (*link && (*link)->slot==slot) { return NULL; }
    struct process *p=kmalloc(sizeof(*p));
    if (p) { p->slot=slot;p->last_cpu=RUN_QUEUE_CPUS;p->next=*link;*link=p; }
    return p;
}
static bool free_task(unsigned slot)
{
    struct process **link=task_link(slot);
    struct process *p=*link;
    if (!p || p->slot!=slot) { return false; }
    if (fp_hw==p) { fp_release(); }
    *link=p->next;
    drop_group(p->group);
    proc_inventory_dirty=true;
    return kfree(p);
}
static unsigned foreground_slot(const struct process *p)
{
    return p && p->slot<SERVICE_SLOT_BASE ? p->slot : SERVICE_SLOT_BASE;
}
static unsigned free_foreground_slot(void)
{
    unsigned slot=0;
    for (const struct process *p=tasks;p && p->slot==slot;p=p->next) { ++slot; }
    return slot<SERVICE_SLOT_BASE && (!foreground_limit || slot<foreground_limit) ? slot : NO_TASK;
}
static unsigned scheduled_slots(void)
{ return total+service_extent; }
static unsigned scheduled_slot(unsigned ordinal)
{ return ordinal<total ? ordinal : SERVICE_SLOT_BASE+(ordinal-total); }
static unsigned scheduled_ordinal(unsigned slot)
{
    if (slot==NO_TASK) { return 0; }
    return slot<SERVICE_SLOT_BASE ? slot : total+(slot-SERVICE_SLOT_BASE);
}
void process_capacity(unsigned *foreground,unsigned *service_slots)
{
    *foreground=foreground_limit;
    *service_slots=service_limit;
}
bool process_set_capacity(unsigned foreground,unsigned service_slots)
{
    if (running || foreground>=SERVICE_SLOT_BASE || service_slots>=SERVICE_SLOT_BASE ||
        (service_slots && service_slots<service_extent)) { return false; }
    foreground_limit=foreground;
    service_limit=service_slots;
    service_cursor=0;
    return true;
}
bool process_set_page_budgets(unsigned foreground,unsigned services_limit)
{
    if (running || (foreground && foreground<foreground_budget.used) ||
        (services_limit && services_limit<service_budget.used)) { return false; }
    foreground_budget.limit=foreground;
    service_budget.limit=services_limit;
    return true;
}
static void print_budget(const char *name,const struct page_budget *budget)
{
    console_write(name);console_write(" pages used=");console_u64(budget->used);
    console_write(" limit=");console_u64(budget->limit);
    console_write(" peak=");console_u64(budget->peak);
    console_write(" refused=");console_u64(budget->refused);console_write("\n");
}
void process_page_budget_info(void)
{
    print_budget("Foreground", &foreground_budget);
    print_budget("Services", &service_budget);
}
static int64_t system_stats(struct process *caller,uint64_t output,uint64_t bytes)
{
    struct uos_system_stats snapshot={0};
    if (bytes!=sizeof(snapshot)) { return UOS_ERROR; }
    if (!user_range(caller,output,sizeof(snapshot),true)) { return UOS_EFAULT; }

    snapshot.version=UOS_SYSTEM_STATS_VERSION;
    snapshot.uptime_ms=ticks_ms(cpu_uptime_ticks(),timer_frequency());
    struct irq_counters irqs=irq_read_counters();
    snapshot.timer_delivered=irqs.delivered;
    snapshot.timer_skipped=irqs.skipped;
    snapshot.unexpected_irqs=irqs.unexpected;
    if (irqs.timer_running) { snapshot.flags|=UOS_SYSTEM_TIMER; }

    struct page_stats pages=pages_stats();
    snapshot.ram_bytes=pages.ram_bytes;
    snapshot.managed_pages=pages.managed_pages;
    snapshot.free_pages=pages.free_pages;
    snapshot.allocated_pages=pages.allocated_pages;
    snapshot.peak_pages=pages.peak_allocated_pages;
    snapshot.allocation_failures=pages.exhausted_allocations;
    if (pages.ready) { snapshot.flags|=UOS_SYSTEM_PMM; }
    struct heap_stats heap=heap_get_stats();
    snapshot.heap_pages=heap.pages;
    snapshot.heap_objects=heap.objects;
    snapshot.heap_bytes=heap.capacity_bytes;
    snapshot.heap_failures=heap.failures;
    if (heap.ready) { snapshot.flags|=UOS_SYSTEM_HEAP; }
    if (heap.poisoned) { snapshot.flags|=UOS_SYSTEM_HEAP_FAILED; }

    struct smp_worker_counts workers=smp_count_workers();
    snapshot.workers_ready=workers.ready;
    snapshot.workers_parked=workers.parked;
    snapshot.workers_faulted=workers.faulted;
    snapshot.workers_transitioning=workers.transitioning;
    snapshot.foreground_limit=foreground_limit;
    snapshot.service_limit=service_limit;
    for (unsigned i=0;i<scheduled_slots();++i) {
        const struct process *task=task_at(scheduled_slot(i));
        if (!live(task)) { continue; }
        if (task->slot<SERVICE_SLOT_BASE) { ++snapshot.foreground; }
        else { ++snapshot.services; }
        switch (task->status) {
        case READY: ++snapshot.runnable; break;
        case SLEEPING: ++snapshot.sleeping; break;
        default: ++snapshot.blocked; break;
        }
    }

    snapshot.files=kfile_count();
    snapshot.file_limit=KFILE_LIMIT;
    snapshot.claim_limit=RESOURCE_SLOTS;
    struct resource_claim claim;
    for (unsigned i=0;i<RESOURCE_SLOTS;++i) {
        if (resource_get(i,&claim)) { ++snapshot.claims; }
    }
    if (vfs_boot_mounted()) { snapshot.flags|=UOS_SYSTEM_BOOT; }
    if (vfs_data_mounted()) { snapshot.flags|=UOS_SYSTEM_DATA; }
    if (vfs_data_failed()) { snapshot.flags|=UOS_SYSTEM_DATA_FAILED; }
    snapshot.flags|=crypto_ce_features();
    user_copy(caller,output,&snapshot,sizeof(snapshot),true);
    return 0;
}
_Static_assert(PROCESS_LIMIT+1==UOS_PROCESS_MAX_V3,"v3 snapshot default capacity");
_Static_assert(PROCESS_LIMIT+SERVICE_LIMIT==UOS_PROCESS_MAX_V4,"v4 snapshot default capacity");
_Static_assert(PROCESS_LIMIT==UOS_PIPE_STAGES+1,"default pipeline and parent capacity");
static uint64_t process_pid(const struct process *p) { return p && p->owner ? (p->owner&~(1ULL<<63))+1 : 0; }
static uint64_t pid_namespace(const struct process *p)
{
    unsigned depth=p ? p->namespaces.depth : 0;
    return depth ? p->namespaces.pids[depth-1].namespace_id : 0;
}
static uint64_t visible_pid(const struct process *viewer,const struct process *target)
{
    uint64_t id=pid_namespace(viewer);
    if (!id) { return process_pid(target); }
    for (unsigned i=0;target && i<target->namespaces.depth;++i) {
        if (target->namespaces.pids[i].namespace_id==id) { return target->namespaces.pids[i].pid; }
    }
    return 0;
}
static void assign_namespace_pids(struct process *child,bool new_namespace)
{
    struct process_namespaces *ns=&child->namespaces;
    for (unsigned i=0;i<ns->depth;++i) {
        struct pid_binding *binding=&ns->pids[i];
        for (struct process *init=tasks;init;init=init->next) {
            if (init->owner==binding->namespace_id) { binding->pid=++init->next_namespace_pid;break; }
        }
    }
    if (new_namespace) {
        ns->pids[ns->depth++]=(struct pid_binding){child->owner,1};
        child->next_namespace_pid=1;
    }
}
static unsigned public_state(const struct process *p)
{
    if (p->suspended_at && live(p)) { return UOS_PROCESS_STOPPED; }
    switch (p->status) {
    case READY:return p==task_at(current) ? UOS_PROCESS_RUNNING : UOS_PROCESS_READY;
    case SLEEPING:case HASH_WAIT:return UOS_PROCESS_SLEEPING;case INPUT_WAIT:return UOS_PROCESS_INPUT;
    case CHILD_WAIT:return UOS_PROCESS_WAIT_CHILD;case PIPE_READ_WAIT:return UOS_PROCESS_PIPE_READ;
    case PIPE_WRITE_WAIT:return UOS_PROCESS_PIPE_WRITE;case UDP_WAIT:return UOS_PROCESS_UDP_WAIT;case EXITED:return UOS_PROCESS_EXITED;
    case IPC_SEND_WAIT:return UOS_PROCESS_IPC_SEND;
    case IPC_RECV_WAIT:case IPC_ACCEPT_WAIT:case EVENT_WAIT:case POLL_WAIT:return UOS_PROCESS_IPC_RECV;
    case SIGNAL_WAIT:return UOS_PROCESS_SIGNAL_WAIT;
    case WORD_WAIT:return UOS_PROCESS_WORD_WAIT;
    case THREAD_JOIN:return UOS_PROCESS_THREAD_JOIN;
    case FILE_LOCK_WAIT:return UOS_PROCESS_FILE_LOCK_WAIT;
    case FAULTED:return UOS_PROCESS_FAULTED;case TIMED_OUT:return UOS_PROCESS_TIMEOUT;
    case CANCELLED:case OOM_KILLED:return UOS_PROCESS_CANCELLED;default:return 0;
    }
}
static bool is_child(unsigned parent,const struct process *child)
{
    return parent<SERVICE_SLOT_BASE && child && child->status!=UNUSED && child->parent==parent;
}
static bool pipeline_job(const struct process *p)
{ return channel.active && channel.managed && p && p->slot==channel.slots[0]; }
static struct process *child_of(const struct process *p,uint64_t pid)
{
    unsigned parent=foreground_slot(p);
    if (parent==SERVICE_SLOT_BASE) { return NULL; }
    for (unsigned i=0;i<total;++i) {
        struct process *child=task_at(i);
        if (is_child(parent,child) && !child->thread_stack && (!child->pipe_stage || pipeline_job(child)) &&
            visible_pid(p,child)==pid) { return child; }
    }
    return NULL;
}
static struct process *owned_child(uint64_t pid) { return child_of(task_at(current),pid); }
static bool has_children(void)
{
    for (unsigned i=0;i<total;++i) { if (is_child(current,task_at(i))) { return true; } }
    return false;
}
static int64_t scheduling_call(struct process *p,struct exception_frame *f)
{
    uint64_t pid=f->x[0],arg=f->x[1];
    if (f->x[8]==UOS_SYS_SCHED_SET) {
        struct process *child=owned_child(pid);
        if (!child || !live(child)) { return UOS_ECHILD; }
        if (arg!=UOS_SCHED_LOW && arg!=UOS_SCHED_NORMAL && arg!=UOS_SCHED_HIGH) { return UOS_ERROR; }
        child->quantum_ticks=(unsigned)arg;
        child->slice_left=0;
        pi_priorities();
        refresh_ready(child);
        return 0;
    }
    const struct process *target=pid ? owned_child(pid) : p;
    if (!target) { return UOS_ECHILD; }
    if (!user_range(p,arg,sizeof(struct uos_sched_info),true)) { return UOS_EFAULT; }
    struct uos_sched_info info={.pid=visible_pid(p,target),.user_ticks=target->user_ticks,
        .ready_ticks=target->ready_ticks,.quantum_ticks=target->quantum_ticks};
    user_copy(p,arg,&info,sizeof(info),true);
    return 0;
}

static bool within_cpu_subtree(const struct process *task,const struct process *root)
{
    for (;task;task=task->parent<SERVICE_SLOT_BASE ? task_at(task->parent) : NULL) {
        if (task==root) { return true; }
    }
    return false;
}

static struct process *cpu_schedule_target(struct process *p,uint64_t pid)
{
    if (!pid || pid==visible_pid(p,p)) { return p; }
    for (struct process *child=tasks;child;child=child->next) {
        if (child->parent==p->slot && visible_pid(p,child)==pid && live(child)) { return child; }
    }
    return NULL;
}

static uint64_t cpu_snapshot(uint64_t pid,unsigned cpu,bool published);

static int64_t cpu_sched_control(struct process *p,const struct exception_frame *f)
{
    uint64_t action=f->x[0],argument=f->x[2];
    if (action>UOS_SCHED_SNAPSHOT) { return UOS_ERROR; }
    if (action==UOS_SCHED_SNAPSHOT) {
        if (p->namespaces.ipc) { return UOS_EACCES; }
        namespace_publish_mounts();
        return (int64_t)cpu_snapshot(process_pid(p),0,false);
    }
    struct process *target=cpu_schedule_target(p,f->x[1]);
    if (!target) { return UOS_ECHILD; }
    unsigned online=runnable.online ? runnable.online : 1;
    if (action==UOS_SCHED_CPU_GET) {
        struct uos_cpu_schedule info={
            .affinity=process_affinity(target),.cpuset=process_cpuset(target),.online=online,.cpu=target->last_cpu,
            .base_priority=target->quantum_ticks,.effective_priority=effective_quantum(target),
            .deadline_cpu=target->edf.period ? target->edf.cpu : RUN_QUEUE_CPUS,
            .releases=target->edf.releases,.throttles=target->edf.throttles,.misses=target->edf.misses,
            .visited=target->visited
        };
        if (!user_range(p,argument,sizeof(info),true)) { return UOS_EFAULT; }
        user_copy(p,argument,&info,sizeof(info),true);
        return 0;
    }
    if (target->slot>=SERVICE_SLOT_BASE) { return UOS_EACCES; }
    if (action==UOS_SCHED_WEIGHTED) {
        if (argument && argument!=UOS_SCHED_LOW && argument!=UOS_SCHED_NORMAL && argument!=UOS_SCHED_HIGH) {
            return UOS_ERROR;
        }
        if (target->edf.period) { target->edf_rejoin=target->edf.release; }
        target->edf=(struct edf_task){0};
        if (argument) { target->quantum_ticks=(unsigned)argument;target->slice_left=0; }
        pi_priorities();
        refresh_ready(target);
        return 0;
    }
    if (action==UOS_SCHED_DEADLINE) {
        if (!runnable.online) { return UOS_EACCES; }
        uint64_t now=timer_ticks();
        if (target->edf.period || now<target->edf_rejoin) { return UOS_EBUSY; }
        struct uos_deadline_schedule request;
        if (!user_range(p,argument,sizeof(request),false)) { return UOS_EFAULT; }
        user_copy(p,argument,&request,sizeof(request),false);
        struct edf_task candidate;
        if (request.reserved || !edf_prepare(&candidate,now,timer_frequency(),
            request.runtime_us,request.deadline_us,request.period_us)) { return UOS_ERROR; }
        uint64_t used[RUN_QUEUE_CPUS]={0};
        for (const struct process *peer=tasks;peer;peer=peer->next) {
            if (peer!=target && live(peer) && peer->edf.period) { used[peer->edf.cpu]+=peer->edf.density; }
        }
        unsigned mask=online&process_affinity(target),cpu=RUN_QUEUE_CPUS;
        for (unsigned i=0;i<RUN_QUEUE_CPUS;++i) {
            if ((mask&(1u<<i)) && used[i]+candidate.density<=EDF_BANDWIDTH_LIMIT &&
                (cpu==RUN_QUEUE_CPUS || used[i]<used[cpu])) { cpu=i; }
        }
        if (cpu==RUN_QUEUE_CPUS) { return UOS_EBUSY; }
        candidate.cpu=cpu;target->edf=candidate;
        refresh_ready(target);
        return 0;
    }
    if (!argument || argument>ALL_CPUS || !(argument&online)) { return UOS_ERROR; }
    unsigned mask=(unsigned)argument,allowed=process_cpuset(target);
    if (mask&~allowed) { return UOS_EACCES; }
    if (action==UOS_SCHED_AFFINITY) {
        if (target->edf.period && !(mask&(1u<<target->edf.cpu))) { return UOS_EBUSY; }
        target->affinity=mask;target->visited=0;
        refresh_ready(target);
        return 0;
    }
    /* Validate the whole subtree before publishing the narrower cpuset. */
    for (struct process *peer=tasks;peer;peer=peer->next) {
        if (!live(peer) || !within_cpu_subtree(peer,target)) { continue; }
        if (!(process_affinity(peer)&mask&online) ||
            (peer->edf.period && !(mask&(1u<<peer->edf.cpu)))) { return UOS_EBUSY; }
    }
    for (struct process *peer=tasks;peer;peer=peer->next) {
        if (!live(peer) || !within_cpu_subtree(peer,target)) { continue; }
        peer->affinity=process_affinity(peer)&mask;
        peer->cpuset=process_cpuset(peer)&mask;
        peer->visited=0;
        refresh_ready(peer);
    }
    return 0;
}
static struct uos_fault_info stop_info(const struct process *p)
{
    struct uos_fault_info out={.pid=process_pid(p),.code=(uint32_t)p->code,.signal=p->stop_signal};
    switch (p->status) {
    case EXITED:out.reason=UOS_STOP_EXIT;break;
    case TIMED_OUT:out.reason=UOS_STOP_TIMEOUT;break;
    case CANCELLED:out.reason=UOS_STOP_SIGNAL;break;
    case OOM_KILLED:out.reason=UOS_STOP_OOM;break;
    case FAULTED:
        out.reason=p->has_exception ? UOS_STOP_FAULT : UOS_STOP_KERNEL;
        if (p->has_exception) {
            unsigned ec=(unsigned)(p->esr>>26);
            out.pc=p->pc;out.esr=p->esr;
            if ((ec==0x20 || ec==0x24) && !(p->esr&(1ULL<<10))) {
                out.flags=UOS_FAULT_FAR_VALID;out.far=p->far;
            }
        }
        break;
    default:break;
    }
    return out;
}
static struct uos_process_event describe_event(const struct process *p,unsigned event)
{
    bool service=foreground_slot(p)==SERVICE_SLOT_BASE;
    uint64_t parent=p->parent<total ? process_pid(task_at(p->parent)) : 0;
    unsigned role=service ? UOS_PROCESS_ROLE_SERVICE : p->thread_stack ? UOS_PROCESS_ROLE_THREAD :
                  p->pipe_stage ? UOS_PROCESS_ROLE_PIPE :
                  parent ? UOS_PROCESS_ROLE_CHILD : UOS_PROCESS_ROLE_ROOT;
    struct uos_fault_info stop=stop_info(p);
    return (struct uos_process_event){
        .uptime_ms=ticks_ms(cpu_uptime_ticks(),timer_frequency()),.pid=stop.pid,.ppid=parent,
        .event=event,.role=role,.reason=stop.reason,.code=stop.code,.signal=stop.signal
    };
}
static void record_event(const struct process *p,unsigned kind,unsigned flags)
{
    struct uos_process_event event=describe_event(p,kind);
    event.flags=flags;
    process_event_append(event.role==UOS_PROCESS_ROLE_SERVICE ? 0 : epoch,event);
    proc_inventory_dirty=true;
}
static void stop_process(struct process *p,enum status status,int code,unsigned signal)
{
    deadline_remove(&p->wake);
    set_status(p,status);
    pi_cleanup(p);
    p->code=code;
    p->stop_signal=signal;
    keyring_drop(p->owner);
    user_timers_close_owner(p->owner);
    record_event(p,UOS_PROCESS_EVENT_STOP,0);
    if (p->owner && pid_namespace(p)==p->owner) {
        for (struct process *child=tasks;child;child=child->next) {
            if (child!=p && live(child) && visible_pid(p,child)) {
                stop_process(child,CANCELLED,143,UOS_SIGTERM);
            }
        }
    }
}
static bool reap_process(struct process *p)
{
    if (p->oom_reaped) { return p->code==137; }
    bool clean=release(p);
    record_event(p,UOS_PROCESS_EVENT_REAP,clean ? 0 : UOS_PROCESS_EVENT_CLEANUP_FAILED);
    return clean;
}
static bool stop_for_oom(struct process *p)
{
    stop_process(p,OOM_KILLED,137,0);
    bool clean=reap_process(p);
    p->oom_reaped=true;
    if (!clean) { child_cleanup_failed=true;p->code=126; }
    return clean;
}
static bool reclaim_page(struct process *requester,uint64_t address)
{
    /* First prefer inactive pages of other address spaces. If scanning
     * clears access flags, give active pages one more pass before OOM. */
    for (unsigned pass=0;pass<3;++pass) {
        for (unsigned i=0;i<scheduled_slots();++i) {
            struct process *p=task_at(scheduled_slot(i));
            if (!p || p==requester || !live(p) || p->thread_stack) { continue; }
            if (user_vm_reclaim(&p->vm,p->asid,0,pass==1)) { return true; }
        }
        if (user_vm_reclaim(&requester->vm,requester->asid,address,pass==1)) { return true; }
    }
    return false;
}

bool process_restore_disk_swap(void)
{
    for (unsigned i=0;i<scheduled_slots();++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (p && p->asid && !user_vm_restore_disk(&p->vm,p->asid)) { return false; }
    }
    return true;
}

static bool oom_reap(struct process *requester)
{
    ++oom.requests;
    const struct process *request_space=address_space(requester);
    struct process *victim=NULL;
    uint64_t best_score=0,best_pid=0;
    for (unsigned i=1;i<total;++i) {
        struct process *p=task_at(i);
        if (!live(p) || p==request_space || p->parent>=total ||
            p->pipe_stage || p->thread_stack) { continue; }
        bool has_children=false;
        for (unsigned j=1;j<total;++j) { has_children|=is_child(i,task_at(j)); }
        if (has_children || !user_vm_discardable(&p->vm)) { continue; }
        uint64_t score=page_budget_oom_score(p->page_charge,p->heap.live,p->vm.resident);
        uint64_t pid=process_pid(p);
        if (page_budget_oom_prefer(score,pid,best_score,best_pid)) {
            victim=p;best_score=score;best_pid=pid;
        }
    }
    if (!victim) { return false; }
    /* User roots on other cores are quiescent during brokered faults. Keep
     * the exit record available to wait after returning all backing. */
    struct memory_range general={0,PMM_ADDRESS_LIMIT};
    uint64_t free_before=page_window_layout(general).free;
    bool clean=stop_for_oom(victim);
    uint64_t free_after=page_window_layout(general).free;
    if (free_after>free_before) { oom.reclaimed+=free_after-free_before; }
    ++oom.victims;
    oom.last_pid=best_pid;
    oom.last_score=best_score;
    return clean;
}
void process_oom_info(void)
{
    console_write("OOM requests=");console_u64(oom.requests);
    console_write(" victims=");console_u64(oom.victims);
    console_write(" unresolved=");console_u64(oom.unresolved);
    console_write(" reclaimed_pages=");console_u64(oom.reclaimed);
    console_write(" last_pid=");console_u64(oom.last_pid);
    console_write(" last_score=");console_u64(oom.last_score);console_write("\n");
}
static bool move_service_page(uint64_t source,uint64_t destination)
{
    for (const struct supervised_service *s=services;s;s=s->next) {
        struct process *p=s->task;
        if (live(p) && user_vm_move_page(&p->vm,p->asid,source,destination)) { return true; }
    }
    return false;
}
static bool compact_probe(void *context,uint64_t source)
{
    return context ? user_vm_move_page(context,0,source,0) : move_service_page(source,0);
}
static void compact_move(void *context,uint64_t source,uint64_t destination)
{
    if (context) { (void)user_vm_move_page(context,0,source,destination); }
    else { (void)move_service_page(source,destination); }
}
static const struct page_move_ops compact_ops={compact_probe,compact_move};

bool process_compact_run(uint64_t physical,unsigned pages,unsigned *moved)
{
    /* Services run through the same broker as shell processes. At the
     * monitor there are no live slices or user-copy translations. */
    return !running && page_compact_run(physical,pages,&compact_ops,NULL,moved);
}
bool process_compact_test(void)
{
    enum { TEST_PAGES=24 };
    uint64_t *root=kmalloc(PAGE_SIZE);
    if (!root) { return false; }
    zero(root,PAGE_SIZE);
    struct user_vm_space vm={0};
    const uint64_t base=USER_MMAP_BASE,permissions=UOS_READ|UOS_WRITE;
    bool ok=user_vm_map(&vm,root,base,TEST_PAGES*PAGE_SIZE,permissions,UOS_MAP_ANON|UOS_MAP_PRIVATE,
                        0,0,0,false)==(int64_t)base;
    uint64_t frames[TEST_PAGES],run=0;
    unsigned moved=0;
    for (unsigned i=0;ok && i<TEST_PAGES;++i) {
        uint64_t va=base+i*PAGE_SIZE;
        struct user_translation translation;
        ok=user_vm_fault(&vm,root,0,va,true,UINT32_MAX)==USER_VM_FAULT_OK &&
           user_vm_lookup(&vm,va,&translation);
        if (ok) {
            frames[i]=translation.physical;
            *(uint64_t *)(uintptr_t)frames[i]=va;
        }
    }
    for (unsigned i=0;ok && !run && i<TEST_PAGES;++i) {
        if (page_compact_run(frames[i],2,&compact_ops,&vm,&moved)) { run=frames[i]; }
    }
    unsigned relocated=0;
    for (unsigned i=0;ok && i<TEST_PAGES;++i) {
        uint64_t va=base+i*PAGE_SIZE;
        struct user_translation translation;
        ok=user_vm_lookup(&vm,va,&translation) && translation.kind==USER_PAGE_RW &&
           *(const uint64_t *)(uintptr_t)translation.physical==va;
        if (ok && translation.physical!=frames[i]) { ++relocated; }
    }
    bool clean=!run || page_free_run(run,2);
    clean=user_vm_destroy(&vm,false) && clean;
    clean=kfree(root) && clean;
    return ok && run && moved && relocated==moved && clean;
}
static int64_t events_call(struct process *p,uint64_t output,uint64_t bytes,uint64_t after)
{
    struct uos_process_events events;
    if (bytes!=sizeof(events)) { return UOS_ERROR; }
    if (!user_range(p,output,sizeof(events),true)) { return UOS_EFAULT; }
    process_events_read(after,current<SERVICE_SLOT_BASE ? epoch : 0,process_pid(p),&events);
    if (after>events.latest) { return UOS_ERROR; }
    user_copy(p,output,&events,sizeof(events),true);
    return 0;
}
static void process_snapshot_row(const struct process *viewer,unsigned slot,const struct process *source,
                                 struct uos_process_entry *entry,bool extended)
{
    entry->pid=visible_pid(viewer,source);
    if (source->parent<total) { entry->parent_pid=visible_pid(viewer,task_at(source->parent)); }
    entry->state=public_state(source);
    entry->syscalls=source->calls;
    entry->dispatches=source->dispatches;
    entry->heap_pages=source->heap.live;
    if (!live(source)) { entry->exit_code=source->code; }
    entry->flags=(slot==current ? UOS_PROCESS_SELF : 0) |
        (source==owned_child(entry->pid) ? UOS_PROCESS_CHILD : 0) |
        (extended && slot>=SERVICE_SLOT_BASE ? UOS_PROCESS_SERVICE : 0) |
        (extended && source->thread_stack ? UOS_PROCESS_THREAD : 0);
    const char *path=visible_path(viewer,source->path);
    size_t n=0;
    while (n+1<sizeof(entry->path) && path[n]) { entry->path[n]=path[n];++n; }
}
static void process_snapshot_extended(const struct process *viewer,unsigned slot,const struct process *source,
                                      struct uos_process_entry_v3 *row)
{
    row->quantum_ticks=source->quantum_ticks;
    row->user_ticks=source->user_ticks;
    row->ready_ticks=source->ready_ticks;
    process_snapshot_row(viewer,slot,source,&row->process,true);
}
static int64_t process_snapshot_page(struct process *p,uint64_t address,uint64_t cursor)
{
    if (cursor>UINT32_MAX) { return UOS_ERROR; }
    struct uos_process_page page={.version=UOS_PROCESS_VERSION_PAGE,.caller_pid=visible_pid(p,p)};
    if (!user_range(p,address,sizeof(page),true)) { return UOS_EFAULT; }
    bool service=current>=SERVICE_SLOT_BASE;
    unsigned first=service ? scheduled_ordinal(current) : 0,end=service ? first+1 : scheduled_slots();
    if (cursor>first) { first=(unsigned)cursor; }
    for (unsigned i=first;i<end;++i) {
        unsigned slot=scheduled_slot(i);
        const struct process *source=task_at(slot);
        if (!source || source->status==UNUSED || !visible_pid(p,source)) { continue; }
        if (page.count==UOS_PROCESS_PAGE_MAX) { page.next_cursor=i;break; }
        process_snapshot_extended(p,slot,source,&page.entries[page.count++]);
    }
    user_copy(p,address,&page,sizeof(page),true);
    return 0;
}
static int64_t process_snapshot(struct process *p,uint64_t address,uint64_t bytes)
{
    bool legacy=bytes==sizeof(struct uos_process_table),all=bytes==sizeof(struct uos_process_table_v4);
    bool extended=all || bytes==sizeof(struct uos_process_table_v3);
    if (!legacy && !extended && bytes!=sizeof(struct uos_process_table_v2)) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,true)) { return UOS_EFAULT; }
    unsigned limit=all ? UOS_PROCESS_MAX_V4 : extended ? UOS_PROCESS_MAX_V3 : legacy ? UOS_PROCESS_MAX : UOS_PROCESS_MAX_V2;
    union {
        struct uos_process_table_v2 v2;
        struct uos_process_table_v4 v4;
    } table={.v4={0}};
    unsigned first=current>=SERVICE_SLOT_BASE ? scheduled_ordinal(current) : 0;
    unsigned end=current>=SERVICE_SLOT_BASE ? first+1 : extended ? scheduled_slots() : total;
    unsigned count=0;
    for (unsigned i=first;i<end && count<limit;++i) {
        unsigned slot=scheduled_slot(i);
        const struct process *source=task_at(slot);
        if (!source || source->status==UNUSED || !visible_pid(p,source)) { continue; }
        /* The caller must fit even when an older table truncates the batch. */
        if (slot<current && count==limit-1) { continue; }
        if (extended) {
            process_snapshot_extended(p,slot,source,&table.v4.entries[count]);
        } else {
            process_snapshot_row(p,slot,source,&table.v2.entries[count],false);
        }
        ++count;
    }
    if (extended) {
        table.v4.version=all ? UOS_PROCESS_VERSION_V4 : UOS_PROCESS_VERSION_V3;
        table.v4.count=count;table.v4.caller_pid=visible_pid(p,p);
    } else {
        table.v2.version=legacy ? UOS_PROCESS_VERSION : UOS_PROCESS_VERSION_V2;
        table.v2.count=count;table.v2.caller_pid=visible_pid(p,p);
    }
    user_copy(p,address,&table,(size_t)bytes,true);return 0;
}
static int64_t process_control(struct process *p,struct exception_frame *f)
{
    if (f->x[8]==UOS_SYS_PROCESSES) {
        return f->x[1]==sizeof(struct uos_process_page) ? process_snapshot_page(p,f->x[0],f->x[2]) :
            process_snapshot(p,f->x[0],f->x[1]);
    }
    struct process *child=owned_child(f->x[0]);if (!child) { return UOS_ECHILD; }
    if (f->x[8]==UOS_SYS_CHILD_FAULT) {
        if (!user_range(p,f->x[1],sizeof(struct uos_fault_info),true)) { return UOS_EFAULT; }
        if (live(child) || pipeline_job(child)) { return UOS_EAGAIN; }
        struct uos_fault_info out=stop_info(child);
        out.pid=visible_pid(p,child);
        user_copy(p,f->x[1],&out,sizeof(out),true);
        return 0;
    }
    if (f->x[8]==UOS_SYS_CHILD_CANCEL) {
        /* Preserve completed outcomes. Reaping remains explicit: retaining the
         * slot keeps poll idempotent and old PIDs cannot name a reused slot. */
        if (pipeline_job(child)) { channel.cancelled=true;pipeline_cancel(); }
        else if (live(child)) { stop_process(child,CANCELLED,130,UOS_SIGINT);close_sockets(child->owner); }
        return 0;
    }
    if (!user_range(p,f->x[1],sizeof(struct uos_child_info),true)) { return UOS_EFAULT; }
    struct uos_child_info result={0};result.pid=visible_pid(p,child);result.state=public_state(child);result.finished=!live(child);
    if (pipeline_job(child)) { result.finished=0;result.state=channel.stopped ? UOS_PROCESS_STOPPED : UOS_PROCESS_READY; }
    if (result.finished) { result.exit_code=child->code; }user_copy(p,f->x[1],&result,sizeof(result),true);return 0;
}
struct line_editor {
    struct uos_line_options options;
    unsigned depth,draft_length,draft_cursor;
    char draft[TERMINAL_BYTES];
    bool enabled;
};
static struct vt_input {
    bool dropping;
    unsigned head,count;
    unsigned char queue[TERMINAL_BYTES];
    struct terminal_line line;
    struct line_editor editor;
    struct terminal_keys keys;
} vt_inputs[VT_COUNT];
#define input_dropping (vt_inputs[virtual_focus].dropping)
#define input_head (vt_inputs[virtual_focus].head)
#define input_count (vt_inputs[virtual_focus].count)
#define input_queue (vt_inputs[virtual_focus].queue)
#define input_line (vt_inputs[virtual_focus].line)
#define input_editor (vt_inputs[virtual_focus].editor)
#define raw_keys (vt_inputs[virtual_focus].keys)
_Static_assert((int)CONSOLE_KEY_UP==(int)UOS_KEY_UP && (int)CONSOLE_KEY_DELETE==(int)UOS_KEY_DELETE,"terminal key ABI");
static void input_clear_on(unsigned vt) { zero(&vt_inputs[vt],sizeof(vt_inputs[vt])); }
static void input_clear(void) { input_clear_on(virtual_focus); }
static unsigned terminal_owner_on(unsigned vt)
{
    if (!interactive || vt>=virtual_count || !live(task_at(vt))) { return SERVICE_SLOT_BASE; }
    unsigned owner=vt;
    while (owner<total && task_at(owner) && task_at(owner)->status==CHILD_WAIT &&
           task_at(owner)->numbered[0].kind==FD_INPUT && !task_at(owner)->stdin_handle) {
        owner=task_at(owner)->wait_child;
    }
    return owner;
}
static unsigned terminal_owner(void) { return terminal_owner_on(virtual_focus); }
static bool terminal_access(const struct process *p)
{
    if (!interactive || p->vt>=virtual_count || !live(task_at(p->vt)) || p->stdin_handle ||
        (channel.active && channel.attached && task_at(channel.parent)->vt==p->vt)) { return false; }
    unsigned slot=foreground_slot(p);
    /* A descendant may prepare a read early. Only the current terminal
     * owner consumes input, and redirected stdin ends the delegation. */
    if (slot<total && task_at(slot)==p) {
        if (slot==p->vt) { return true; }
        slot=p->parent;
        while (slot<total && task_at(slot) && task_at(slot)->numbered[0].kind==FD_INPUT && !task_at(slot)->stdin_handle) {
            if (slot==p->vt) { return true; }
            slot=task_at(slot)->parent;
        }
    }
    return false;
}
static bool terminal_can_read(const struct process *p)
{ return p->numbered[0].kind==FD_INPUT && terminal_access(p); }
static unsigned tty_mode(const struct process *p) { return p->tty_flags_xor^UOS_TTY_DEFAULT; }

static struct process *proc_task(uint64_t id,bool by_owner)
{
    for (struct process *p=tasks;p;p=p->next) {
        if (p->status==UNUSED) { continue; }
        if (by_owner ? (p->owner==id || numbered_owner(p->owner)==id) : process_pid(p)==id) { return p; }
    }
    return NULL;
}
bool process_proc_access(uint64_t owner,unsigned permission)
{
    struct process *p=proc_task(owner,true);
    return !owner || (p && (p->permissions&permission)==permission);
}
bool process_hv_access(uint64_t owner)
{
    struct process *p=proc_task(owner,true);
    return p && !p->uid && p->permissions==UOS_POLICY_ALL && !p->namespaces.mount &&
        !p->namespaces.network && !pid_namespace(p) && !p->thread_stack && !service_slice;
}
unsigned process_merge_anonymous(uint64_t first,uint64_t second)
{
    struct process *a=proc_task(first,false),*b=proc_task(second,false);
    if (!a || !b || a==b || !live(a) || !live(b) || a->thread_stack || b->thread_stack || a->uid!=b->uid ||
        service_slice || a->namespaces.mount!=b->namespaces.mount ||
        pid_namespace(a)!=pid_namespace(b)) { return 0; }
    return user_vm_merge(&a->vm,a->asid,&b->vm,b->asid);
}
static const struct process *proc_viewer(void)
{ return proc_view_owner ? proc_task(proc_view_owner,true) : NULL; }
static struct process *proc_visible_task(uint64_t pid)
{
    const struct process *viewer=proc_viewer();
    if (!pid_namespace(viewer)) { return proc_task(pid,false); }
    for (struct process *task=tasks;task;task=task->next) {
        if (task->status!=UNUSED && visible_pid(viewer,task)==pid) { return task; }
    }
    return NULL;
}
bool process_proc_restricted(void)
{
    const struct process *viewer=proc_viewer();
    return viewer && (viewer->namespaces.mount || viewer->namespaces.network || pid_namespace(viewer));
}
bool process_proc_pid(uint64_t pid) { return proc_visible_task(pid)!=NULL; }
bool process_proc_maps_access(uint64_t owner,uint64_t pid)
{
    const struct process *caller=proc_task(owner,true),*target=proc_visible_task(pid);
    return !owner || (caller && target && (caller==target || task_at(target->parent)==caller));
}
static void publish_proc_inventory(void)
{
    if (!proc_inventory_dirty) { return; }
    unsigned slot;
    if (!rcu_write_slot(&proc_inventory_rcu,&slot)) { return; }
    size_t count=0;
    for (const struct process *p=tasks;p;p=p->next) { count+=p->status!=UNUSED; }
    if (count>(SIZE_MAX-sizeof(struct proc_inventory))/sizeof(uint64_t)) { return; }
    struct proc_inventory *list=kmalloc(sizeof(*list)+count*sizeof(uint64_t));
    if (!list) { return; }
    list->count=0;
    for (const struct process *p=tasks;p;p=p->next) {
        if (p->status!=UNUSED) { list->pids[list->count++]=process_pid(p); }
    }
    (void)kfree(proc_inventory[slot]);proc_inventory[slot]=list;
    rcu_publish(&proc_inventory_rcu);proc_inventory_dirty=false;
}

static void clear_proc_inventory(void)
{
    /* All worker slices are quiescent when the session returns. */
    for (unsigned i=0;i<RCU_SLOTS;++i) { (void)kfree(proc_inventory[i]);proc_inventory[i]=NULL; }
    proc_inventory_dirty=true;
}

static uint64_t cpu_snapshot(uint64_t pid,unsigned cpu,bool published)
{
    uint64_t status=(uint64_t)cpu<<UOS_SNAPSHOT_CPU_SHIFT;
    status|=(uint64_t)namespace_mount_mask(cpu)<<1;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (qemu_loopback_route(cpu)) { status|=UOS_SNAPSHOT_LOOPBACK; }
#endif
    if (published) {
        unsigned slot=rcu_read_lock(&proc_inventory_rcu,cpu);
        const struct proc_inventory *list=proc_inventory[slot];
        for (size_t i=0;list && i<list->count;++i) {
            if (list->pids[i]==pid) { status|=UOS_SNAPSHOT_PROCESS;break; }
        }
        rcu_read_unlock(&proc_inventory_rcu,cpu);
    } else if (proc_task(pid,false)) { status|=UOS_SNAPSHOT_PROCESS; }
    return status;
}

static void emit_pid(ramfs_emit emit,void *context,uint64_t pid)
{
    char digits[24]={0};struct proc_output out={.data=digits,.capacity=sizeof(digits)-1};
    proc_number(&out,pid,10,0);emit(digits,true,0,context);
}

void process_proc_list(ramfs_emit emit,void *context)
{
    const struct process *viewer=proc_viewer();
    if (runnable.online && !pid_namespace(viewer)) {
        publish_proc_inventory();
        unsigned slot=rcu_read_lock(&proc_inventory_rcu,0);
        const struct proc_inventory *list=proc_inventory[slot];
        if (!proc_inventory_dirty && list) {
            for (size_t i=0;i<list->count;++i) { emit_pid(emit,context,list->pids[i]); }
            rcu_read_unlock(&proc_inventory_rcu,0);return;
        }
        rcu_read_unlock(&proc_inventory_rcu,0);
    }
    for (struct process *p=tasks;p;p=p->next) {
        uint64_t pid=visible_pid(viewer,p);
        if (p->status!=UNUSED && pid) { emit_pid(emit,context,pid); }
    }
}
static const char *proc_state(unsigned state)
{
    static const char *const names[]={"invalid","running","ready","sleeping","input","wait-child","pipe-read",
        "pipe-write","exited","faulted","timeout","cancelled","udp-wait","ipc-send","ipc-recv","signal-wait",
        "word-wait","join-thread","stopped","file-lock"};
    return state<sizeof(names)/sizeof(*names) ? names[state] : names[0];
}
static void proc_path_text(struct proc_output *out,const char *path)
{
    for (;*path;++path) {
        char text[2]={*path,0};
        if ((unsigned char)*path<32 || (unsigned char)*path>=127) { text[0]='?'; }
        proc_text(out,text);
    }
}
static uint64_t proc_parent(const struct process *viewer,const struct process *p)
{ return p->parent<total ? visible_pid(viewer,task_at(p->parent)) : 0; }
void process_proc_table(bool detailed,struct proc_output *out)
{
    const struct process *viewer=proc_viewer();
    proc_text(out,detailed ? "PID PPID STATE PAGES QUANTUM USER_TICKS READY_TICKS ROLE PATH\n" : "PID PPID STATE PAGES PATH\n");
    for (unsigned i=0;i<scheduled_slots();++i) {
        unsigned slot=scheduled_slot(i);
        const struct process *p=task_at(slot);
        uint64_t pid=visible_pid(viewer,p);
        if (!p || p->status==UNUSED || !pid) { continue; }
        proc_number(out,pid,10,0);proc_text(out," ");
        proc_number(out,proc_parent(viewer,p),10,0);proc_text(out," ");
        proc_text(out,proc_state(public_state(p)));proc_text(out," ");
        proc_number(out,p->heap.live,10,0);proc_text(out," ");
        if (detailed) {
            proc_number(out,p->quantum_ticks,10,0);proc_text(out," ");
            proc_number(out,p->user_ticks,10,0);proc_text(out," ");
            proc_number(out,p->ready_ticks,10,0);
            proc_text(out,slot>=SERVICE_SLOT_BASE ? " service " : p->thread_stack ? " thread " : " app ");
        }
        proc_path_text(out,viewer ? visible_path(viewer,p->path) : p->path);proc_text(out,"\n");
    }
}
static void proc_map(uint64_t first,uint64_t end,unsigned protection,bool shared,void *context)
{
    struct proc_output *out=context;
    char mode[]={protection&1 ? 'r' : '-',protection&2 ? 'w' : '-',protection&4 ? 'x' : '-',shared ? 's' : 'p',0};
    proc_number(out,first,16,12);proc_text(out,"-");proc_number(out,end,16,12);
    proc_text(out," ");proc_text(out,mode);proc_text(out," 00000000 00:00 0\n");
}
bool process_proc_write(uint64_t pid,bool maps,struct proc_output *out)
{
    struct process *p=proc_visible_task(pid);
    if (!p) { return false; }
    if (!maps) {
        const struct process *viewer=proc_viewer();
        proc_text(out,"Name:\t");proc_path_text(out,viewer ? visible_path(viewer,p->path) : p->path);
        proc_text(out,"\nState:\t");proc_text(out,proc_state(public_state(p)));
        proc_text(out,"\nPid:\t");proc_number(out,pid,10,0);
        proc_text(out,"\nPPid:\t");proc_number(out,proc_parent(viewer,p),10,0);
        proc_text(out,"\nVmRSS:\t");proc_number(out,(uint64_t)p->page_charge*4,10,0);proc_text(out," kB\n");
    } else if (live(p)) {
        struct process *space=address_space(p);
        for (unsigned i=0;i<space->map_count;++i) {
            const struct user_mapping *map=&space->maps[i];
            unsigned rights=map->kind==USER_PAGE_RX ? 5 : map->kind==USER_PAGE_RO ? 1 : 3;
            proc_map(map->virtual_address,map->virtual_address+PAGE_SIZE,rights,false,out);
        }
        user_vm_ranges(&space->vm,proc_map,out);
    }
    return true;
}
static uint64_t process_pty(const struct process *p)
{
    if (!p || p->numbered[0].kind!=FD_LOCAL) { return 0; }
    uint64_t token=p->numbered[0].token;
    return local_socket_pty_slave(token) ? token : 0;
}
bool process_tty_write(uint64_t owner)
{
    struct process *p=proc_task(owner,true);
    return !owner || process_pty(p) || (p && interactive && foreground_slot(p)<SERVICE_SLOT_BASE);
}
bool process_pty_size(uint64_t owner,unsigned *columns,unsigned *rows)
{
    uint64_t token=process_pty(proc_task(owner,true));
    struct uos_tty_size size;
    if (!token || local_socket_pty_ioctl(token,UOS_IOCTL_TTY_SIZE,&size)) { return false; }
    *columns=size.columns;*rows=size.rows;return true;
}
static void tty_output(const struct process *p,const unsigned char *data,size_t bytes)
{
    unsigned flags=p ? tty_mode(p) : UOS_TTY_DEFAULT;
    bool raw=interactive && !(flags&UOS_TTY_ICANON);
    for (size_t i=0;i<bytes;++i) {
        unsigned char ch=data[i];
        char c=(ch>=32 && ch!=127) || ch=='\n' || ch=='\r' || ch=='\t' ||
            (raw && (ch==27 || ch==8 || ch==7)) ? (char)ch : '.';
        if (!p || p->vt==virtual_focus) { console_terminal_putc(c,(flags&UOS_TTY_OPOST)!=0); }
        else { framebuffer_console_vt_putc(p->vt,c); }
    }
}
bool process_tty_output(uint64_t owner,const void *data,size_t bytes)
{
    struct process *p=proc_task(owner,true);
    uint64_t token=process_pty(p);
    if (token) {
        if (bytes>UOS_LOCAL_MSG_MAX) { return false; }
        return local_socket_send(token,&(struct local_packet){.data=data,.bytes=(unsigned)bytes})==(int64_t)bytes;
    }
    if (owner && (!p || !interactive || foreground_slot(p)>=SERVICE_SLOT_BASE)) { return false; }
    tty_output(p,data,bytes);return true;
}
static unsigned tty_available(const struct process *p)
{
    if (terminal_owner()!=foreground_slot(p)) { return 0; }
    if (!(tty_mode(p)&UOS_TTY_ICANON)) { return input_count; }
    for (unsigned i=0;i<input_count;++i) {
        unsigned char ch=input_queue[(input_head+i)%TERMINAL_BYTES];
        if (ch=='\r' || ch=='\n') { return i+1; }
    }
    return 0;
}
static size_t tty_dequeue(struct process *p,unsigned char *data,size_t bytes)
{
    unsigned available=tty_available(p);
    if (bytes>available) { bytes=available; }
    for (size_t i=0;i<bytes;++i) {
        data[i]=input_queue[input_head];input_queue[input_head]=0;
        input_head=(input_head+1)%TERMINAL_BYTES;--input_count;
    }
    return bytes;
}
unsigned process_tty_ready(uint64_t owner)
{
    struct process *p=proc_task(owner,true);
    uint64_t token=process_pty(p);
    if (token) { return local_socket_ready(token); }
    if (!p || !terminal_access(p)) { return process_tty_write(owner) ? UOS_EVENT_WRITE : UOS_EVENT_ERROR; }
    return UOS_EVENT_WRITE|(tty_available(p) ? UOS_EVENT_READ : 0);
}
enum fs_result process_tty_read(uint64_t owner,void *data,size_t bytes,size_t *count)
{
    struct process *p=proc_task(owner,true);
    uint64_t token=process_pty(p);
    if (token) {
        int64_t n=local_socket_pty_read(token,data,bytes);
        if (n<0) { return n==UOS_EAGAIN ? FS_AGAIN : FS_NOT_TTY; }
        *count=(size_t)n;return FS_OK;
    }
    if (!p || !terminal_access(p)) { return FS_NOT_TTY; }
    p->tty_stream=true;
    *count=tty_dequeue(p,data,bytes);
    return *count || !bytes ? FS_OK : FS_AGAIN;
}
bool process_random(void *buffer,size_t bytes)
{
    unsigned char *out=buffer;
    while (bytes) {
        uint64_t entropy;
        if (!image_entropy(&entropy)) { zero(buffer,(size_t)(out-(unsigned char *)buffer));return false; }
        size_t n=bytes<sizeof(entropy) ? bytes : sizeof(entropy);
        copy(out,&entropy,n);out+=n;bytes-=n;
    }
    return true;
}

/* Only input waits of the current terminal owner suspend a child deadline. */
static void terminal_deadlines(uint64_t now)
{
    for (unsigned i=0;i<total;++i) {
        struct process *p=task_at(i);
        if (!live(p) || !p->terminal_idle) { continue; }
        bool waiting=i==terminal_owner_on(p->vt) && p->status==INPUT_WAIT && !p->suspended_at;
        if (p->terminal_idle_since) {
            if (waiting) { continue; }
            p->deadline+=now-p->terminal_idle_since;
            p->terminal_idle_since=0;
        }
        if (waiting && (int64_t)(now-p->deadline)<0) { p->terminal_idle_since=now; }
    }
}
static int64_t terminal_control(struct process *p,uint64_t action,uint64_t out)
{
    if (action==UOS_TERMINAL_PIPE_JOB) {
        if (out || !channel.active || !channel.managed || channel.parent!=p->slot) { return UOS_ECHILD; }
        return (int64_t)visible_pid(p,task_at(channel.slots[0]));
    }
    if (action==UOS_TERMINAL_CPU_TIME) {
        struct uos_cpu_time sample={.elapsed=cpu_uptime_ticks(),.online=cpu_online};
        for (unsigned i=0;i<RUN_QUEUE_CPUS;++i) { sample.user[i]=cpu_user_time[i]; }
        if (!user_range(p,out,sizeof(sample),true)) { return UOS_EFAULT; }
        user_copy(p,out,&sample,sizeof(sample),true);return 0;
    }
    if (p->numbered[0].kind==FD_LOCAL && local_socket_pty_slave(p->numbered[0].token)) {
        uint64_t token=p->numbered[0].token;
        if (action==UOS_TERMINAL_GET_MODE) { return out ? UOS_ERROR : local_socket_pty_mode(token,0,false); }
        if (action==UOS_TERMINAL_SET_MODE) {
            if (out>UOS_TTY_DEFAULT) { return UOS_ERROR; }
            p->pty_keys=(struct terminal_keys){0};
            return local_socket_pty_mode(token,(unsigned)out,true);
        }
        if (action==UOS_TERMINAL_CLEAR) {
            if (out || p->numbered[1].token!=token || p->numbered[1].kind!=FD_LOCAL) { return UOS_ENOTTY; }
            static const uint8_t clear[]="\033[2J\033[H";
            int64_t n=local_socket_send(token,&(struct local_packet){.data=clear,.bytes=sizeof(clear)-1});
            return n==(int64_t)sizeof(clear)-1 ? 0 : n;
        }
        struct uos_tty_size size;
        if (action==UOS_TERMINAL_INFO && !local_socket_pty_ioctl(token,UOS_IOCTL_TTY_SIZE,&size)) {
            struct uos_terminal_info info={size.columns,size.rows,UOS_TERMINAL_PTY,0};
            if (!user_range(p,out,sizeof(info),true)) { return UOS_EFAULT; }
            user_copy(p,out,&info,sizeof(info),true);return 0;
        }
    }
    if (!terminal_can_read(p)) { return UOS_ENOTTY; }
    if (action==UOS_TERMINAL_GET_MODE) { return out ? UOS_ERROR : (int64_t)tty_mode(p); }
    if (action==UOS_TERMINAL_SET_MODE) {
        if (out>UOS_TTY_DEFAULT) { return UOS_ERROR; }
        if (current!=terminal_owner_on(p->vt)) { return UOS_ENOTTY; }
        p->tty_flags_xor=(unsigned)out^UOS_TTY_DEFAULT;
        vt_inputs[p->vt].keys=(struct terminal_keys){0};return 0;
    }
    if (action==UOS_TERMINAL_CLEAR) {
        if (out) { return UOS_ERROR; }
        if (current!=terminal_owner_on(p->vt) || p->numbered[1].kind!=FD_OUTPUT || p->stdout_handle) { return UOS_ENOTTY; }
        if (p->vt==virtual_focus) { framebuffer_console_clear_outputs(); }
        else { framebuffer_console_vt_clear(p->vt); }
        return 0;
    }
    if (action!=UOS_TERMINAL_INFO) { return UOS_ERROR; }
    if (!user_range(p,out,sizeof(struct uos_terminal_info),true)) { return UOS_EFAULT; }
    unsigned columns=80,rows=24;
    bool mirrored=framebuffer_console_size(&columns,&rows);
    struct uos_terminal_info info={columns,rows,(mirrored ? UOS_TERMINAL_FRAMEBUFFER : 0) |
        (p->stdout_handle || p->numbered[1].kind==FD_FILE ? UOS_TERMINAL_OUTPUT_FILE : 0),0};
    user_copy(p,out,&info,sizeof(info),true);
    return 0;
}
static struct byte_pipe *descriptor_pipe(const struct process *p,unsigned kind)
{
    if (!channel.active || !p->pipe_stage) { return NULL; }
    if (kind==FD_INPUT && p->pipe_stage>1) { return &channel.rings[p->pipe_stage-2]; }
    if (kind==FD_OUTPUT && p->pipe_stage<channel.count) { return &channel.rings[p->pipe_stage-1]; }
    return NULL;
}
static uint64_t descriptor_file(const struct process *p,struct numbered_fd fd,uint64_t *owner)
{
    *owner=p->owner;
    if (fd.kind==FD_INPUT) { return p->stdin_handle; }
    if (fd.kind==FD_OUTPUT) { return p->stdout_handle; }
    if (fd.kind!=FD_FILE) { return 0; }
    *owner=numbered_owner(p->owner);
    return fd.token;
}
static uint64_t fd_owner(const struct process *p,struct numbered_fd fd)
{ return fd.object ? fd.object->owner : p->owner; }
static void fd_object_close(uint64_t owner,uint64_t token,unsigned kind)
{
    if (kind==FD_TIMER) { (void)user_timer_close(owner,token); }
    else if (kind==FD_UDP) { (void)udp_close(owner,token); }
    else if (kind==FD_WATCH) { vfs_watch_close((void *)(uintptr_t)token); }
    else { (void)tcp_close(owner,token,ticks_ms(timer_ticks(),timer_frequency())); }
}
static bool fd_reference_get(struct fd_reference *object)
{
    if (object->refs==UINT32_MAX) { return false; }
    ++object->refs;return true;
}
static void fd_reference_put(struct fd_reference *object)
{
    if (--object->refs) { return; }
    fd_object_close(object->owner,object->token,object->kind);
    (void)kfree(object);
}
static void ipc_fd_close(struct process *p,struct numbered_fd fd)
{ (void)ipc_close(p,fd.token); }
static void stream_fd_close(struct process *p,struct numbered_fd fd)
{
    struct byte_pipe *pipe=descriptor_pipe(p,fd.kind);
    if (pipe) {
        if (fd.kind==FD_INPUT) { byte_pipe_close_reader(pipe); }
        else { byte_pipe_close_writer(pipe); }
    }
    uint64_t owner,token=descriptor_file(p,fd,&owner);
    if (token) { (void)kfile_close(owner,token); }
    if (fd.kind==FD_INPUT) { p->stdin_handle=0; }
    if (fd.kind==FD_OUTPUT) { p->stdout_handle=0; }
}
static void numbered_close(struct process *p,unsigned slot)
{
    struct numbered_fd old=p->numbered[slot];
    p->numbered[slot]=(struct numbered_fd){0};
    if (!old.kind) { return; }
    ++p->fd_generation[slot];
    if (old.object) { fd_reference_put(old.object);return; }
    if (old.kind==FD_LOCAL) { local_socket_close(old.token);return; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        if (old.kind==p->numbered[i].kind && old.token==p->numbered[i].token) { return; }
    }
    const struct descriptor_ops *ops=&fd_ops[old.kind];
    if (ops->close) { ops->close(p,old); }
}
static int64_t pipe_transfer(struct process *p,bool reading,bool *blocked)
{
    *blocked=false;size_t n=0;enum byte_pipe_result r;
    struct byte_pipe *ring=&channel.rings[p->pipe_stage-1-(reading ? 1u : 0u)];
    if (reading) {
        if (!user_range(p,p->pipe_address,p->pipe_bytes,true)) { return UOS_EFAULT; }
        r=byte_pipe_read(ring,p->pipe_buffer,p->pipe_bytes,&n);
    } else { r=byte_pipe_write(ring,p->pipe_buffer,p->pipe_bytes);n=p->pipe_bytes; }
    if (r==BYTE_PIPE_AGAIN) { *blocked=true;return 0; }
    if (r!=BYTE_PIPE_OK) {
        if (p->pipe_legacy) { p->io_failed=true; }
        return r==BYTE_PIPE_BROKEN ? UOS_EPIPE : UOS_ERROR;
    }
    if (reading) { user_copy(p,p->pipe_address,p->pipe_buffer,n,true);pipe_read+=n; }else { pipe_written+=n; }
    return (int64_t)n;
}
static void pipeline_cancel(void)
{
    for (unsigned i=0;i<channel.count;++i) {
        struct process *p=task_at(channel.slots[i]);
        if (live(p)) { stop_process(p,CANCELLED,130,UOS_SIGINT); }
    }
}
/* All pipe progress/collection runs under the canonical kernel root. */
static void pipeline_refresh(void)
{
    if (!channel.active) { return; }
    struct process *parent=task_at(channel.parent);
    if (!live(parent)) { pipeline_cancel(); }
    else if (channel.stopped && !channel.cancelled) { return; }
    for (unsigned i=0;i+1<channel.count;++i) {
        struct byte_pipe *ring=&channel.rings[i];
        if (!live(task_at(channel.slots[i])) && ring->writer) { byte_pipe_close_writer(ring); }
        if (!live(task_at(channel.slots[i+1])) && ring->reader) { byte_pipe_close_reader(ring); }
    }
    for (unsigned round=0;round<2;++round) {
        for (unsigned i=0;i<channel.count;++i) {
            struct process *p=task_at(channel.slots[i]);
            if (p->status!=PIPE_READ_WAIT && p->status!=PIPE_WRITE_WAIT) { continue; }
            bool blocked;int64_t result=pipe_transfer(p,p->status==PIPE_READ_WAIT,&blocked);
            if (!blocked) { p->context.x[0]=(uint64_t)result;set_status(p,READY);p->pipe_bytes=0;zero(p->pipe_buffer,sizeof(p->pipe_buffer)); }
        }
    }
    for (unsigned i=0;i<channel.count;++i) { if (live(task_at(channel.slots[i]))) { return; } }
    pipe_left_code=task_at(channel.slots[0])->code;pipe_right_code=task_at(channel.slots[channel.count-1])->code;
    int result=0;
    bool clean=true;
    bool retain=channel.managed && !channel.attached && live(parent);
    struct process *leader=task_at(channel.slots[0]);
    for (unsigned i=0;i<channel.count;++i) {
        struct process *stage=task_at(channel.slots[i]);
        if (stage->code) { result=stage->code; }
        if (!i && retain) { continue; }
        if (!reap_process(stage)) { clean=false; }
        if (!free_task(channel.slots[i])) { clean=false; }
    }
    if (channel.cancelled) { result=130; }
    if (!clean) { child_cleanup_failed=true;result=126; }
    children_reaped+=channel.count-(unsigned)retain;child_last_code=result;++pipe_completions;
    if (retain) {
        leader->pipe_stage=0;leader->suspended_at=0;leader->code=result;
    } else if (live(parent)) {
        parent->wait_child=SERVICE_SLOT_BASE;
        parent->context.x[0]=(uint64_t)result;set_status(parent,READY);
        input_clear_on(parent->vt);
    }
    zero(&channel,sizeof(channel));
}
static int collect_record(struct process *child)
{
    if (active(child)) { stop_process(child,CANCELLED,130,UOS_SIGINT); }
    unsigned slot=foreground_slot(child);
    int code=child->code;
    if (!reap_process(child)) { child_cleanup_failed=true;code=126; }
    if (!free_task(slot)) { child_cleanup_failed=true;code=126; }
    ++children_reaped;child_last_code=code;return code;
}
static int collect_child(struct process *root)
{
    if (active(root)) { stop_process(root,CANCELLED,130,UOS_SIGINT); }
    if (channel.active) {
        struct process *parent=task_at(channel.parent);
        if (in_job(parent,root)) {
            if (live(parent)) { stop_process(parent,CANCELLED,130,UOS_SIGINT); }
            pipeline_refresh();
        }
    }
    /* Drain leaves while their parents still hold the address spaces.
     * The depth of the process tree does not consume kernel stack. */
    for (;;) {
        struct process *leaf=root;
        for (;;) {
            struct process *next=tasks;
            while (next && !is_child(leaf->slot,next)) { next=next->next; }
            if (!next) { break; }
            leaf=next;
        }
        if (leaf==root) { return collect_record(leaf); }
        (void)collect_record(leaf);
    }
}
static int64_t collect_waitpid(struct process *p,struct process *child,uint64_t address)
{
    if (address && !user_range(p,address,sizeof(int),true)) { return UOS_EFAULT; }
    uint64_t pid=visible_pid(p,child);
    unsigned signal=child->stop_signal;
    if (child->status==FAULTED) { signal=11; }
    int code=collect_child(child);
    int status=signal ? (int)signal : (code&255)<<8;
    if (address) { user_copy(p,address,&status,sizeof(status),true); }
    return (int64_t)pid;
}
static int64_t posix_wait(struct process *p,uint64_t pid,uint64_t status,uint64_t options)
{
    if (options>UOS_WNOHANG || (!pid || (pid>INT64_MAX && pid!=UINT64_MAX))) { return UOS_ERROR; }
    if (status && !user_range(p,status,sizeof(int),true)) { return UOS_EFAULT; }
    struct process *chosen=NULL;
    if (pid==UINT64_MAX) {
        for (struct process *child=tasks;child;child=child->next) {
            if (!is_child(p->slot,child) || child->thread_stack || child->pipe_stage) { continue; }
            if (!live(child)) { return collect_waitpid(p,child,status); }
            chosen=child;
        }
    } else { chosen=child_of(p,pid); }
    if (!chosen || chosen->pipe_stage) { return UOS_ECHILD; }
    if (!live(chosen)) { return collect_waitpid(p,chosen,status); }
    if (options&UOS_WNOHANG) { return 0; }
    p->wait_child=pid==UINT64_MAX ? NO_TASK : chosen->slot;
    p->wait_status_address=status;p->wait_posix=true;set_status(p,CHILD_WAIT);
    return 0;
}
/* Called only with the kernel root active. Never clear/free active user tables. */
static void children_refresh(void)
{
    for (unsigned i=0;i<total;++i) {
        struct process *child=task_at(i);
        if (!child) { continue; }
        unsigned owner=child->parent;
        if (child->status==UNUSED || owner>=total || child->pipe_stage) { continue; }
        struct process *p=task_at(owner);
        if (!live(p)) {
            (void)collect_child(child);
        } else if (p->status==CHILD_WAIT && p->wait_posix && !live(child) && !child->thread_stack &&
                   (p->wait_child==i || p->wait_child==NO_TASK)) {
            bool owned_terminal=terminal_owner_on(p->vt)==i;
            p->context.x[0]=(uint64_t)collect_waitpid(p,child,p->wait_status_address);
            p->wait_posix=false;p->wait_status_address=0;p->wait_child=SERVICE_SLOT_BASE;
            set_status(p,READY);
            if (owned_terminal) { input_clear_on(p->vt); }
        } else if (p->status==(child->thread_stack ? THREAD_JOIN : CHILD_WAIT) &&
                   p->wait_child==i && !live(child)) {
            bool owned_terminal=terminal_owner_on(p->vt)==i;
            p->context.x[0]=(uint64_t)collect_child(child);
            p->wait_child=SERVICE_SLOT_BASE;set_status(p,READY);
            if (owned_terminal) { input_clear_on(p->vt); }
        }
    }
}
static void terminal_cancel(struct process *p,int code)
{
    stop_process(p,CANCELLED,code,code==130 ? UOS_SIGINT : 0);
    input_clear();
    console_write(code==130 ? "^C\n" : "\nTerminal queue overflow; application cancelled.\n");
}
static void terminal_interrupt(struct process *p)
{
    if (!budget_seconds && p==task_at(virtual_focus) && !p->execs && p->status==INPUT_WAIT &&
        user_range(p,p->input_address,1,true)) {
        char empty='\0';
        user_copy(p,p->input_address,&empty,1,true);
        p->context.x[0]=0;
        p->input_address=0;
        set_status(p,READY);
        input_clear();
        console_write("^C\n");
        return;
    }
    terminal_cancel(p,130);
}
static bool in_job(const struct process *p,const struct process *root)
{
    while (p && p->slot<SERVICE_SLOT_BASE) {
        if (p==root) { return true; }
        p=task_at(p->parent);
    }
    return false;
}
static void job_signal(struct process *root,bool stop)
{
    uint64_t now=timer_ticks();
    for (struct process *p=tasks;p;p=p->next) {
        if (!live(p) || !in_job(p,root)) { continue; }
        if (stop && !p->suspended_at) {
            p->suspended_at=now ? now : 1;
            run_queue_remove(&runnable,&p->ready_link);
        } else if (!stop && p->suspended_at && !p->debug_stop) {
            if (p->deadline && now>=p->suspended_at) { p->deadline+=now-p->suspended_at; }
            p->suspended_at=0;
            if (p->status==READY) { enqueue_ready(p); }
        }
    }
}
static void pipeline_stop(bool stop)
{
    for (unsigned i=0;i<channel.count;++i) {
        struct process *p=task_at(channel.slots[i]);
        if (live(p)) { job_signal(p,stop); }
    }
    channel.stopped=stop;
}
static void pipeline_suspend(void)
{
    struct process *shell=task_at(channel.parent);
    if (!live(shell) || shell->slot!=virtual_focus || task_at(channel.slots[0])->stdin_handle) { return; }
    pipeline_stop(true);
    channel.attached=false;channel.managed=true;
    shell->wait_child=SERVICE_SLOT_BASE;
    shell->context.x[0]=(uint64_t)UOS_ESTOPPED;
    set_status(shell,READY);
    input_clear();console_write("^Z\n");
}
static bool terminal_suspend(void)
{
    struct process *shell=task_at(virtual_focus);
    if (!live(shell) || shell->status!=CHILD_WAIT || shell->wait_posix || shell->execs) { return false; }
    struct process *job=task_at(shell->wait_child);
    if (!live(job) || job->parent!=shell->slot || job->stdin_handle) { return false; }
    job_signal(job,true);
    shell->wait_child=SERVICE_SLOT_BASE;
    shell->context.x[0]=(uint64_t)UOS_ESTOPPED;
    set_status(shell,READY);
    input_clear();console_write("^Z\n");
    return true;
}
static bool completion_char(char c)
{
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') ||
        c=='.' || c=='_' || c=='-' || c=='/';
}
struct completion { const char *prefix;char match[TERMINAL_BYTES];unsigned length,seen; };
static void completion_match(const char *name,bool directory,size_t bytes,void *context)
{
    (void)bytes;struct completion *c=context;
    if (c->seen>256) { return; }
    unsigned i=0,valid=0;
    while (c->prefix[i]) { if (c->prefix[i]!=name[i]) { return; }++i; }
    while (name[valid] && completion_char(name[valid])) { ++valid; }
    if (name[valid] || valid+2>sizeof(c->match)) { return; }
    if (++c->seen>256) { return; }
    unsigned size=valid+(unsigned)directory;
    if (!c->length) {
        copy(c->match,name,valid);if (directory) { c->match[valid]='/'; }c->length=size;
    } else {
        while (i<c->length && i<size && c->match[i]==(i<valid ? name[i] : '/')) { ++i; }
        c->length=i;
    }
}
static void terminal_complete(struct process *p)
{
    struct terminal_line *line=&input_line;
    unsigned cursor=line->cursor;
    if (cursor<line->length && completion_char(line->bytes[cursor])) { return; }
    unsigned start=0,base=0;
    bool command_word=true,plain=true,escaped=false;
    char quote=0;
    for (unsigned i=0;i<cursor;++i) {
        char ch=line->bytes[i];
        if (escaped) { escaped=false;continue; }
        if (ch=='\\') { plain=false;escaped=true;continue; }
        if (quote) {
            if (ch==quote) { quote=0; }
            continue;
        }
        if (ch=='\'' || ch=='"') { quote=ch;plain=false;continue; }
        if (ch==' ' || ch==';' || ch=='|' || ch=='&' || ch=='<' || ch=='>') {
            if (ch==';' || ch=='|' || ch=='&') { command_word=true; }
            else if (ch!=' ' || i>start) { command_word=false; }
            start=base=i+1;plain=true;
        }
        else if (!completion_char(ch)) { plain=false; }
        else if (ch=='/') { base=i+1; }
    }
    if (!plain || escaped || quote || (command_word && start==cursor)) { return; }
    char prefix[TERMINAL_BYTES];
    copy(prefix,line->bytes+base,cursor-base);prefix[cursor-base]=0;
    struct completion c={.prefix=prefix};
    if (command_word && base==start) {
        uint64_t address=input_editor.options.commands;
        unsigned bytes=input_editor.options.command_bytes;
        if (!bytes || !user_range(p,address,bytes,false)) { return; }
        char names[UOS_LINE_COMMAND_MAX];user_copy(p,address,names,bytes,false);names[bytes-1]=0;
        for (unsigned i=0;i<bytes && names[i];i+=(unsigned)length(names+i)+1) {
            completion_match(names+i,false,0,&c);
        }
    } else {
        char folder[TERMINAL_BYTES]=".",absolute[RAMFS_PATH_MAX];bool directory;
        if (base>start) { copy(folder,line->bytes+start,base-start);folder[base-start]=0; }
        if (vfs_resolve_in(process_root(p),p->cwd,folder,absolute,&directory,true)!=FS_OK || !directory ||
            vfs_list(absolute,completion_match,&c)!=FS_OK) { return; }
    }
    if (c.seen>256 || c.length<=cursor-base) { return; }
    unsigned extra=c.length-(cursor-base);
    if (extra>=line->capacity-line->length) { return; }
    for (unsigned i=line->length+1;i>cursor;--i) { line->bytes[i-1+extra]=line->bytes[i-1]; }
    copy(line->bytes+base,c.match,c.length);line->cursor+=extra;line->length+=extra;
}
static void terminal_history(struct process *p,bool up)
{
    struct terminal_line *line=&input_line;
    unsigned depth=input_editor.depth;
    if (up ? depth>=input_editor.options.count : !depth) { return; }
    if (up && !depth) {
        input_editor.draft_length=line->length;input_editor.draft_cursor=line->cursor;
        copy(input_editor.draft,line->bytes,line->length+1);
    }
    depth=up ? depth+1 : depth-1;
    if (!depth) {
        line->length=input_editor.draft_length;line->cursor=input_editor.draft_cursor;
        copy(line->bytes,input_editor.draft,line->length+1);
    } else {
        unsigned slot=(input_editor.options.next+UOS_LINE_HISTORY_MAX-depth)%UOS_LINE_HISTORY_MAX;
        uint64_t address=input_editor.options.history+slot*TERMINAL_BYTES;
        if (!user_range(p,address,TERMINAL_BYTES,false)) { return; }
        char entry[TERMINAL_BYTES];user_copy(p,address,entry,sizeof(entry),false);
        unsigned n=0;
        while (n<line->capacity && entry[n]>=' ' && entry[n]<='~') { ++n; }
        if (n>=line->capacity || entry[n]) { return; }
        copy(line->bytes,entry,n+1);line->length=line->cursor=n;
    }
    input_editor.depth=depth;
}
static void terminal_deliver(struct process *p,int ch)
{
    if (!p->input_capacity) {
        int key=terminal_key(&raw_keys,ch);
        if (key==CONSOLE_NO_INPUT || !key || key>CONSOLE_KEY_PAGE_DOWN) { return; }
        if ((tty_mode(p)&(UOS_TTY_ICANON|UOS_TTY_ECHO))==UOS_TTY_ECHO && key>=32 && key<=126) { console_putc((char)key); }
        p->context.x[0]=(uint64_t)(key==CONSOLE_RX_ERROR ? UOS_ERROR : key=='\r' ? '\n' : key);
        deadline_remove(&p->wake);
        set_status(p,READY);
        return;
    }
    if ((ch==3 || ch==26) && !(tty_mode(p)&UOS_TTY_ISIG)) { return; }
    unsigned previous=input_line.length,cursor=input_line.cursor;
    enum terminal_action a=terminal_feed(&input_line,ch);
    bool echo=(tty_mode(p)&UOS_TTY_ECHO)!=0;
    if (a==TERM_ECHO && echo) { console_putc((char)ch); }
    else if (a==TERM_ERASE && echo) { console_write("\b \b"); }
    else if ((a==TERM_CLEAR || a==TERM_REDRAW) && echo) { terminal_redraw(&input_line,previous,cursor); }
    else if (a==TERM_CANCEL) { terminal_interrupt(p); }
    else if (input_editor.enabled && (a==TERM_COMPLETE || a==TERM_UP || a==TERM_DOWN)) {
        if (a==TERM_COMPLETE) { terminal_complete(p); }
        else { terminal_history(p,a==TERM_UP); }
        if (echo && (previous!=input_line.length || cursor!=input_line.cursor || a!=TERM_COMPLETE)) { terminal_redraw(&input_line,previous,cursor); }
    } else if (a==TERM_LINE || a==TERM_REJECT || a==TERM_EOF || a==TERM_RX_REJECT) {
        if (a==TERM_RX_REJECT || echo) { console_write(a==TERM_RX_REJECT ? "\nSerial receive error; input discarded.\n" : "\n"); }
        p->context.x[0]=(uint64_t)(a==TERM_EOF ? UOS_EOF : UOS_ERROR);
        if (a==TERM_LINE) {
            /* The blocked process cannot change its mappings while waiting.
             * Recheck before the final copy so future mapping changes fail closed. */
            if (user_range(p,p->input_address,input_line.length+1,true)) {
                user_copy(p,p->input_address,input_line.bytes,input_line.length+1,true);
                p->context.x[0]=input_line.length;++p->lines;
            } else { p->context.x[0]=(uint64_t)UOS_EFAULT; }
        }
        set_status(p,READY);p->input_address=0;zero(&input_line,sizeof(input_line));zero(&input_editor,sizeof(input_editor));
    }
}
static void vt_select(unsigned vt)
{
    if (vt==virtual_focus || vt>=virtual_count || !live(task_at(vt))) { return; }
    virtual_focus=vt;
    framebuffer_console_vts_select(vt);
    uart_putc('\r');uart_putc('\n');
    const char *label="[OurOS VT ";
    while (*label) { uart_putc(*label++); }
    uart_putc((char)('1'+vt));uart_putc(']');uart_putc('\r');uart_putc('\n');
}
static int vt_key(void)
{
    int ch=console_getc();
    if (virtual_count<=1) { return ch; }
    if (ch>=CONSOLE_KEY_VT1 && ch<=CONSOLE_KEY_VT4) {
        vt_select((unsigned)(ch-CONSOLE_KEY_VT1));return CONSOLE_NO_INPUT;
    }
    if (vt_prefix && ch!=CONSOLE_NO_INPUT) {
        vt_prefix=false;
        if (ch>='1' && ch<='4') { vt_select((unsigned)(ch-'1'));return CONSOLE_NO_INPUT; }
    }
    if (ch==30) { vt_prefix=true;return CONSOLE_NO_INPUT; }
    return ch;
}
static bool stream_key(const struct process *p,int *key)
{
    unsigned flags=tty_mode(p);
    int ch=*key;
    if (flags&UOS_TTY_ICANON) {
        if (ch==8 || ch==127) {
            if (input_count) {
                unsigned tail=(input_head+input_count-1)%TERMINAL_BYTES;
                if (input_queue[tail]!='\n' && input_queue[tail]!='\r') {
                    input_queue[tail]=0;--input_count;
                    if (flags&UOS_TTY_ECHO) { console_write("\b \b"); }
                }
            }
            return false;
        }
        if (ch=='\r') { ch='\n'; }
        if (ch!='\n' && ch!='\t' && (ch<32 || ch>=127)) { return false; }
        *key=ch;
    }
    if ((flags&UOS_TTY_ECHO) && (ch=='\n' || ch=='\t' || (ch>=32 && ch<127))) {
        console_terminal_putc((char)ch,(flags&UOS_TTY_OPOST)!=0);
    }
    return true;
}
static void terminal_poll(void)
{
    if (virtual_count>1 && !live(task_at(virtual_focus))) {
        for (unsigned vt=0;vt<virtual_count;++vt) { if (live(task_at(vt))) { vt_select(vt);break; } }
    }
    if (desktop_session) {
        for (unsigned vt=0;vt<VT_COUNT;++vt) {
            if (!desktop_masters[vt]) { continue; }
            uint8_t bytes[256];
            int64_t n=local_socket_pty_read(desktop_masters[vt],bytes,sizeof(bytes));
            for (int64_t i=0;i<n;++i) {
                framebuffer_console_vt_putc(vt,(char)bytes[i]);
                if (vt==virtual_focus) { uart_putc((char)bytes[i]); }
            }
        }
        static const char *const keys[]={"\033[A","\033[B","\033[C","\033[D","\033[H","\033[F","\033[3~","\033[5~","\033[6~"};
        for (unsigned i=0;i<32;++i) {
            int key=vt_key();
            if (key<0) { break; }
            uint8_t ch=(uint8_t)key;
            struct local_packet packet={.data=&ch,.bytes=1};
            if (key>=CONSOLE_KEY_UP && key<=CONSOLE_KEY_PAGE_DOWN) {
                packet.data=(const uint8_t *)keys[key-CONSOLE_KEY_UP];packet.bytes=(unsigned)length((const char *)packet.data);
            }
            uint64_t master=desktop_masters[virtual_focus];
            if (master) { (void)local_socket_send(master,&packet);pty_notify(master); }
        }
        return;
    }
    if (channel.active && channel.attached && task_at(channel.parent)->vt==virtual_focus) {
        if (!interactive || !live(task_at(channel.parent))) { return; }
        for (unsigned i=0;i<32;++i) {
            int ch=vt_key();if (ch<0) { break; }
            if (ch==26) { pipeline_suspend();break; }
            if (ch!=3) { continue; }
            channel.cancelled=true;pipeline_cancel();
            input_clear();console_write("^C\n");break;
        }
        return;
    }
    unsigned owner=terminal_owner();if (owner>=total || !live(task_at(owner))) { return; }struct process *p=task_at(owner);
    unsigned work=0;
    while (p->status==INPUT_WAIT && input_count && work++<32) {
        int ch=input_queue[input_head];input_queue[input_head]=0;input_head=(input_head+1)%TERMINAL_BYTES;--input_count;terminal_deliver(p,ch);
    }
    /* Bounded polling on timer/idle scheduling points, never a blocking
     * UART read in exception context. Ctrl+C also stops non-reading loops. */
    for (unsigned i=0;i<32 && live(p);++i) {
        int ch=vt_key();
        if (ch==CONSOLE_NO_INPUT) { break; }
        if (ch==CONSOLE_RX_ERROR) {
            if (input_dropping) { terminal_cancel(p,75); }
            else if (p->status==INPUT_WAIT) { terminal_deliver(p,ch);input_clear(); }
            else { input_clear();console_write("\nSerial receive error; input discarded.\n"); }
            break;
        }
        if ((tty_mode(p)&UOS_TTY_ISIG) && ch==3) { terminal_interrupt(p);break; }
        if ((tty_mode(p)&UOS_TTY_ISIG) && ch==26) { (void)terminal_suspend();break; }
        if (input_dropping) { if (ch=='\r' || ch=='\n') { terminal_cancel(p,75); }continue; }
        if (p->tty_stream && !stream_key(p,&ch)) { continue; }
        if (p->status==INPUT_WAIT && !input_count) { terminal_deliver(p,ch); }
        else if (input_count<TERMINAL_BYTES) { input_queue[(input_head+input_count)%TERMINAL_BYTES]=(unsigned char)ch;++input_count; }
        else {
            input_dropping=true;input_count=input_head=0;
            if (ch=='\r' || ch=='\n') { terminal_cancel(p,75); }
        }
    }
}
void process_desktop_size(unsigned vt,unsigned columns,unsigned rows)
{
    if (desktop_session && vt<VT_COUNT && desktop_masters[vt]) {
        uint64_t master=desktop_masters[vt];
        struct uos_tty_size size={columns,rows};
        if (!local_socket_pty_ioctl(master,UOS_IOCTL_PTY_RESIZE,&size)) { pty_notify(master); }
    }
}
unsigned process_desktop_paste(unsigned vt,const void *text,unsigned bytes)
{
    if (!desktop_session || vt>=VT_COUNT || !desktop_masters[vt] || !bytes) { return 0; }
    uint64_t master=desktop_masters[vt];
    struct local_packet packet={.data=text,.bytes=bytes};
    int64_t written=local_socket_send(master,&packet);
    pty_notify(master);
    return written>0 ? (unsigned)written : 0;
}
bool process_desktop_client(uint64_t owner)
{
    const struct process *p=proc_task(owner,true);
    return desktop_session && foreground_slot(p)<SERVICE_SLOT_BASE && p->vt<VT_COUNT && !p->namespaces.ipc &&
           !p->namespaces.mount && p->permissions==UOS_POLICY_ALL;
}
static int64_t pty_read_key(struct process *p)
{
    for (unsigned i=0;i<16;++i) {
        unsigned char ch;
        int64_t n=local_socket_pty_read(p->numbered[0].token,&ch,1);
        if (n<=0) { return n ? n : UOS_EOF; }
        int key=terminal_key(&p->pty_keys,ch);
        if (key!=CONSOLE_NO_INPUT && key) { return key=='\r' ? '\n' : key; }
    }
    return UOS_EAGAIN;
}
static int64_t pty_read_line(struct process *p,uint64_t address,unsigned capacity)
{
    unsigned char line[UOS_LOCAL_MSG_MAX+1];
    uint64_t token=process_pty(p);
    if (!token || !(local_socket_pty_mode(token,0,false)&UOS_TTY_ICANON)) { return UOS_ENOTTY; }
    if (!user_range(p,address,capacity,true)) { return UOS_EFAULT; }
    int64_t n=local_socket_pty_read(token,line,sizeof(line)-1);
    if (n<=0) { return n ? n : UOS_EOF; }
    if (line[n-1]=='\n') { --n; }
    if (n>=capacity) { return UOS_EMSGSIZE; }
    line[n]=0;user_copy(p,address,line,(size_t)n+1,true);
    return n;
}
static int64_t udp_read_to_user(struct process *p,uint64_t handle,uint64_t address,size_t capacity)
{
    if (!user_range(p,address,capacity,true)) { return UOS_EFAULT; }
    unsigned char buffer[UOS_UDP_MAX_BYTES];
    int64_t result=udp_recv(p->owner,handle,buffer,capacity);
    if (result>0) { user_copy(p,address,buffer,(size_t)result,true);zero(buffer,(size_t)result); }
    return result;
}
static void udp_complete(struct process *p,int64_t result)
{
    p->udp_handle=p->udp_address=p->udp_capacity=0;
    p->context.x[0]=(uint64_t)result;
    deadline_remove(&p->wake);
    set_status(p,READY);
}
static void udp_wait_ready(struct process *p)
{
    int64_t result=udp_read_to_user(p,p->udp_handle,p->udp_address,p->udp_capacity);
    if (result!=UOS_EAGAIN) { udp_complete(p,result); }
}
static struct process *ipc_peer(const struct process *p,uint64_t pid)
{
    unsigned slot=foreground_slot(p);
    if (slot==SERVICE_SLOT_BASE) { return NULL; }
    for (unsigned i=0;i<total;++i) {
        struct process *peer=task_at(i);
        if (live(peer) && !peer->thread_stack && peer->namespaces.ipc==p->namespaces.ipc && visible_pid(p,peer)==pid &&
            (p->parent==i || peer->parent==slot)) { return peer; }
    }
    return NULL;
}
static struct process *ipc_owner(uint64_t owner)
{
    for (unsigned i=0;i<scheduled_slots();++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (live(p) && p->owner==owner) { return p; }
    }
    return NULL;
}
static struct ipc_listener *ipc_listener(uint64_t token)
{
    for (unsigned i=0;i<UOS_PORT_MAX;++i) {
        if (token && listeners[i].token==token) { return &listeners[i]; }
    }
    return NULL;
}
static struct ipc_link *ipc_link(uint64_t token)
{
    for (unsigned i=0;i<UOS_CHANNEL_MAX;++i) {
        if (token && links[i].token==token) { return &links[i]; }
    }
    return NULL;
}
static uint64_t ipc_escrow(const struct process *p) { return p->owner | (1ULL<<61); }
static void ipc_remove_entry(struct process *p,unsigned index)
{
    --p->inbox_count;
    for (unsigned i=index;i<p->inbox_count;++i) { p->inbox[i]=p->inbox[i+1]; }
    p->inbox[p->inbox_count]=(struct ipc_entry){0};
}
static void ipc_drop_entry(struct process *p,unsigned index)
{
    uint64_t handle=p->inbox[index].message.handle;
    if (handle) { (void)kfile_close(ipc_escrow(p),handle); }
    ipc_remove_entry(p,index);
}
static void ipc_close_link(struct ipc_link *link)
{
    for (unsigned i=0;i<scheduled_slots();++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (!p) { continue; }
        unsigned j=0;
        while (j<p->inbox_count) {
            struct ipc_entry *entry=&p->inbox[j];
            if (entry->link!=link->token) { ++j;continue; }
            ipc_drop_entry(p,j);
        }
    }
    *link=(struct ipc_link){0};
}
static void ipc_close_listener(struct ipc_listener *port)
{
    for (unsigned i=0;i<UOS_CHANNEL_MAX;++i) {
        if (links[i].listener==port->token) { ipc_close_link(&links[i]); }
    }
    *port=(struct ipc_listener){0};
}
static void ipc_discard(struct process *p)
{
    if (!p->owner) { return; }
    for (unsigned i=0;i<UOS_PORT_MAX;++i) {
        if (listeners[i].owner==p->owner) { ipc_close_listener(&listeners[i]); }
    }
    for (unsigned i=0;i<UOS_CHANNEL_MAX;++i) {
        if (links[i].client==p->owner) { ipc_close_link(&links[i]); }
    }
    if (p->inbox_count) {
        (void)kfile_close_owner(ipc_escrow(p));
        zero(p->inbox,sizeof(p->inbox));
        p->inbox_count=0;
    }
    zero(&p->wait_data,sizeof(p->wait_data));
    p->ipc_peer=p->wait_address=p->ipc_image=p->ipc_wait_link=0;
    p->event_count=0;
}
/* Only an admitted channel grants access to its counterpart. Direct PID
 * mail remains limited to the existing parent-child relationship. */
static int64_t ipc_target(struct process *p,uint64_t pid,uint64_t token,struct process **peer)
{
    if (!token) {
        *peer=ipc_peer(p,pid);
        return *peer ? 0 : UOS_EPIPE;
    }
    const struct ipc_link *link=ipc_link(token);
    const struct ipc_listener *port=link ? ipc_listener(link->listener) : NULL;
    if (!port) { return UOS_EPIPE; }
    uint64_t owner;
    if (p->owner==link->client) { owner=port->owner; }
    else if (p->owner==port->owner && link->accepted) { owner=link->client; }
    else { return UOS_EPIPE; }
    *peer=ipc_owner(owner);
    if (!*peer) { return UOS_EPIPE; }
    return link->accepted ? 0 : UOS_EAGAIN;
}
static int64_t ipc_open(struct process *p,uint64_t address,uint64_t bytes,uint64_t pid,bool listen)
{
    char name[UOS_PORT_NAME_MAX+1]={0};
    if (!bytes || bytes>UOS_PORT_NAME_MAX) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    user_copy(p,address,name,(size_t)bytes,false);
    for (unsigned i=0;i<bytes;++i) {
        char c=name[i];
        if (!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='-' || c=='_' || c=='.')) { return UOS_ERROR; }
    }
    struct ipc_listener *port=NULL,*free_port=NULL;
    for (unsigned i=0;i<UOS_PORT_MAX;++i) {
        struct ipc_listener *row=&listeners[i];
        if (!row->token) { if (!free_port) { free_port=row; }continue; }
        const struct process *owner=ipc_owner(row->owner);
        if (!owner || owner->namespaces.ipc!=p->namespaces.ipc) { continue; }
        unsigned n=0;
        while (n<bytes && row->name[n]==name[n]) { ++n; }
        if (n==bytes && !row->name[n]) { port=row;break; }
    }
    if (ipc_sequence==INT64_MAX) { return UOS_ENOSPC; }
    if (listen) {
        if (port) { return UOS_EEXIST; }
        if (!free_port) { return UOS_ENOSPC; }
        free_port->token=++ipc_sequence;
        free_port->owner=p->owner;
        copy(free_port->name,name,sizeof(name));
        return (int64_t)free_port->token;
    }
    const struct process *server=port ? ipc_owner(port->owner) : NULL;
    if (!server || (pid && pid!=visible_pid(p,server))) { return UOS_ENOENT; }
    if (server==p) { return UOS_EACCES; }
    for (unsigned i=0;i<UOS_CHANNEL_MAX;++i) {
        if (links[i].token) { continue; }
        links[i]=(struct ipc_link){.token=++ipc_sequence,.listener=port->token,.client=p->owner};
        return (int64_t)links[i].token;
    }
    return UOS_ENOSPC;
}
static struct ipc_link *ipc_pending(uint64_t listener)
{
    struct ipc_link *first=NULL;
    for (unsigned i=0;i<UOS_CHANNEL_MAX;++i) {
        struct ipc_link *link=&links[i];
        if (link->listener==listener && !link->accepted && (!first || link->token<first->token) &&
            ipc_owner(link->client)) { first=link; }
    }
    return first;
}
static int64_t ipc_accept(struct process *p,uint64_t token)
{
    const struct ipc_listener *port=ipc_listener(token);
    if (!port || port->owner!=p->owner) { return UOS_EPIPE; }
    struct ipc_link *first=ipc_pending(token);
    if (!first) { return UOS_EAGAIN; }
    first->accepted=true;
    return (int64_t)first->token;
}
static int64_t ipc_close(struct process *p,uint64_t token)
{
    struct ipc_listener *port=ipc_listener(token);
    if (port && port->owner==p->owner) { ipc_close_listener(port);return 0; }
    struct ipc_link *link=ipc_link(token);
    port=link ? ipc_listener(link->listener) : NULL;
    if (!port || (link->client!=p->owner && (port->owner!=p->owner || !link->accepted))) { return UOS_EPIPE; }
    ipc_close_link(link);
    return 0;
}
static int64_t ipc_list(struct process *p,uint64_t address)
{
    struct uos_port_table table={0};
    if (!user_range(p,address,sizeof(table),true)) { return UOS_EFAULT; }
    for (unsigned i=0;i<UOS_PORT_MAX;++i) {
        const struct ipc_listener *port=&listeners[i];
        const struct process *owner=port->token ? ipc_owner(port->owner) : NULL;
        if (!owner || owner->namespaces.ipc!=p->namespaces.ipc) { continue; }
        struct uos_port_entry *entry=&table.entries[table.count++];
        entry->pid=visible_pid(p,owner);
        copy(entry->name,port->name,sizeof(entry->name));
        for (unsigned j=0;j<UOS_CHANNEL_MAX;++j) {
            if (links[j].listener!=port->token || !ipc_owner(links[j].client)) { continue; }
            if (links[j].accepted) { ++entry->active; }else { ++entry->pending; }
        }
    }
    user_copy(p,address,&table,sizeof(table),true);
    return 0;
}
static bool can_pass_file(const struct process *p,unsigned rights)
{
    unsigned needed=UOS_ALLOW_FD_PASS|(rights&UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0);
    return (p->permissions&needed)==needed;
}
static int64_t restrict_policy(struct process *p,uint64_t permissions)
{
    if (permissions>UOS_POLICY_ALL) { return UOS_ERROR; }
    if (permissions&~(uint64_t)p->permissions) { return UOS_EACCES; }
    unsigned lost=p->permissions&~(unsigned)permissions;
    if ((lost&UOS_ALLOW_FILE_WRITE) && !user_vm_restrict(&p->vm,p->asid)) { return UOS_ERROR; }
    p->permissions=(unsigned)permissions;
    if (lost&UOS_ALLOW_NETWORK) {
        for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
            if (numbered_socket(p->numbered[i].kind)) { numbered_close(p,i); }
        }
        close_sockets(p->owner);
    }
    if (lost&UOS_ALLOW_FILE_WRITE) {
        for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
            if (p->numbered[i].kind!=FD_FILE) { continue; }
            struct kfile_status status;
            if (kfile_stat(numbered_owner(p->owner),p->numbered[i].token,&status)==FS_OK &&
                (status.flags&KFILE_WRITE)) { numbered_close(p,i); }
        }
        (void)kfile_close_writers(p->owner);
    }
    if (lost&(UOS_ALLOW_FILE_WRITE|UOS_ALLOW_FD_PASS)) {
        unsigned i=0;
        while (i<p->inbox_count) {
            const struct uos_message *message=&p->inbox[i].message;
            if (message->handle && !can_pass_file(p,message->rights)) { ipc_drop_entry(p,i); }
            else { ++i; }
        }
    }
    return 0;
}
static int64_t restrict_syscalls(struct process *p,uint64_t address,uint64_t bytes)
{
    struct uos_syscall_filter update={0};
    /* Preserve both earlier fixed-size filter ABIs. */
    if (bytes!=UOS_SYS_CGROUP+1 && bytes!=UOS_SYS_PTRACE+1 && bytes!=UOS_SYS_CAPTURE+1 && bytes!=sizeof(update)) { return UOS_ERROR; }
    if (!user_range(p,address,bytes,false)) { return UOS_EFAULT; }
    user_copy(p,address,&update,bytes,false);
    for (unsigned i=0;i<sizeof(update.rule);++i) {
        unsigned previous=p->syscall_filter.rule[i],rule=update.rule[i];
        if (rule && rule!=UOS_FILTER_KILL) {
            if (rule>UOS_FILTER_ERRNO_MAX) { return UOS_ERROR; }
            if (previous && previous!=rule) { return UOS_EACCES; }
        }
    }
    for (unsigned i=0;i<sizeof(update.rule);++i) {
        if (update.rule[i]) { p->syscall_filter.rule[i]=update.rule[i]; }
    }
    return 0;
}
static unsigned syscall_rule(const uint8_t *rules,const struct exception_frame *f)
{
    return rules && f->vector==8 && f->esr==UINT64_C(0x56000000) && f->x[8]<=UOS_SYS_LAST ? rules[f->x[8]] : 0;
}
static int64_t credential_call(struct process *p,uint64_t action,uint64_t address)
{
    struct process *space=address_space(p);
    if (action==UOS_CREDENTIAL_INFO) {
        struct uos_credentials info={.uid=space->uid,.gid=space->gid,.capabilities=space->permissions};
        if (!user_range(p,address,sizeof(info),true)) { return UOS_EFAULT; }
        user_copy(p,address,&info,sizeof(info),true);return 0;
    }
    if (action!=UOS_CREDENTIAL_LOGIN || !user_range(p,address,sizeof(struct uos_login),false)) { return UOS_EFAULT; }
    if (p->namespaces.ipc) { return UOS_EACCES; }
    if (p!=space || current!=terminal_owner_on(p->vt) || !terminal_can_read(p) ||
        p->stdin_handle || p->stdout_handle || p->pipe_stage || has_children()) { return UOS_EACCES; }
    struct uos_login request;
    struct uos_credentials result;
    user_copy(p,address,&request,sizeof(request),false);
    bool ok=request.bytes && request.bytes<=sizeof(request.password) &&
        accounts_authenticate(request.name,request.password,request.bytes,&result);
    crypto_wipe(&request,sizeof(request));
    if (!ok) { audit_record(UOS_AUDIT_LOGIN,process_pid(p),p->uid,0);return UOS_EACCES; }
    if (!user_vm_restrict(&p->vm,p->asid)) { return UOS_EBUSY; }
    int64_t changed=restrict_policy(p,p->permissions&result.capabilities);
    if (changed) { return changed; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) { numbered_close(p,i); }
    close_process_files(p->owner);close_sockets(p->owner);ipc_discard(p);
    p->numbered[0]=(struct numbered_fd){.kind=FD_INPUT};
    p->numbered[1]=(struct numbered_fd){.kind=FD_OUTPUT};
    p->numbered[2]=(struct numbered_fd){.kind=FD_CONSOLE};
    keyring_drop(p->owner);
    p->uid=result.uid;p->gid=result.gid;p->file_mask=077;
    copy(p->cwd,"/",2);
    app_env_init(&p->environment);
    return 0;
}
static int64_t ipc_enqueue(struct process *p,struct process *peer,const struct uos_message *message,uint64_t link)
{
    if (message->handle && (!can_pass_file(p,message->rights) || !can_pass_file(peer,message->rights))) { return UOS_EACCES; }
    if (peer->inbox_count==UOS_IPC_DEPTH) { return UOS_EAGAIN; }
    struct uos_message entry={.peer=visible_pid(peer,p),.bytes=message->bytes,.rights=message->rights};
    if (message->handle) {
        enum fs_result r=kfile_dup_to(p->owner,message->handle,ipc_escrow(peer),message->rights,
                                     KFILE_CLOEXEC,&entry.handle);
        if (r!=FS_OK) { return r==FS_NO_HANDLES ? UOS_ENOSPC : UOS_EBADF; }
    }
    copy(entry.data,message->data,entry.bytes);
    peer->inbox[peer->inbox_count++]=(struct ipc_entry){entry,link};
    return 0;
}
static unsigned ipc_entry_index(const struct process *p,uint64_t peer,uint64_t link)
{
    unsigned i=0;
    for (;i<p->inbox_count;++i) {
        const struct ipc_entry *entry=&p->inbox[i];
        if (entry->link==link && (!peer || entry->message.peer==peer)) { break; }
    }
    return i;
}
static int64_t ipc_dequeue(struct process *p,uint64_t peer,uint64_t address,uint64_t link)
{
    if (!user_range(p,address,sizeof(struct uos_message),true)) { return UOS_EFAULT; }
    if (link) {
        struct process *other;
        int64_t result=ipc_target(p,0,link,&other);
        if (result) { return result; }
    }
    unsigned i=ipc_entry_index(p,peer,link);
    if (i<p->inbox_count) {
        struct uos_message *entry=&p->inbox[i].message;
        if (entry->handle && kfile_receive(ipc_escrow(p),entry->handle,p->owner)!=FS_OK) { return UOS_EBADF; }
        user_copy(p,address,entry,sizeof(*entry),true);
        ipc_remove_entry(p,i);
        return 0;
    }
    return peer && !ipc_peer(p,peer) ? UOS_EPIPE : UOS_EAGAIN;
}
static uint64_t wait_until(uint64_t ms)
{ return timer_ticks()+(timer_frequency()*ms+999)/1000; }
static bool wait_arm(struct process *p,enum status status,uint64_t when)
{
    struct deadline_queue *queue=p->slot<SERVICE_SLOT_BASE ? &foreground_waits : &service_waits;
    if (!deadline_insert(queue,&p->wake,when,p->owner)) { return false; }
    set_status(p,status);
    return true;
}
static void wait_complete(struct process *p,int64_t result)
{
    p->context.x[0]=(uint64_t)result;
    set_status(p,READY);
    deadline_remove(&p->wake);
    p->ipc_peer=p->wait_address=p->ipc_image=p->ipc_wait_link=0;
    p->event_count=0;
    zero(&p->wait_data,sizeof(p->wait_data));
    p->udp_handle=p->udp_address=p->udp_capacity=0;
    ++p->wakes;
}

static void hash_compute(void *argument)
{
    struct file_hash_job *job=argument;
    for (size_t at=0;at<job->buffered;) {
        size_t bytes=job->buffered-at;
        if (bytes>512) { bytes=512; }
        /* Publish a complete hash-state update before honoring a deferred timer. */
        task_preempt_disable();
        sha256_update(&job->hash,job->chunk+at,bytes);
        at+=bytes;
        task_preempt_enable();
    }
}

static void service_file_hashes(uint64_t flags)
{
    if (!hashes_pending) { return; }
    for (struct process *p=tasks;p;p=p->next) {
        struct file_hash_job *job=p->file_hash;
        if (!job || (hash_computing && job!=hash_computing) || (p->suspended_at && !job->buffered)) { continue; }
        uint64_t tick=irq_timer_delivered();
        for (unsigned blocks=0;blocks<8 && job->remaining;++blocks) {
            if (!job->buffered) {
                if (p->suspended_at) { break; }
                size_t want=job->remaining<sizeof(job->chunk) ? job->remaining : sizeof(job->chunk);
                vfs_identity(p->uid,p->gid);
                enum fs_result read=kfile_read(p->owner,job->handle,job->chunk,want,&job->buffered);
                vfs_identity(0,0);
                if (read!=FS_OK || job->buffered!=want) { wait_complete(p,UOS_ERROR);break; }
            }
            if (!task_compute_step(hash_compute,job,flags)) { hash_computing=job;return; }
            hash_computing=NULL;
            job->remaining-=(uint32_t)job->buffered;job->buffered=0;
            if (irq_timer_delivered()!=tick) { break; }
        }
        if (!p->file_hash || job->remaining || p->suspended_at) { continue; }
        unsigned char digest[32];
        uint64_t output=job->output;
        sha256_final(&job->hash,digest);
        vfs_identity(p->uid,p->gid);
        bool valid=user_range(p,output,sizeof(digest),true);
        vfs_identity(0,0);
        if (!p->file_hash) { continue; }
        if (valid) { user_copy(p,output,digest,sizeof(digest),true); }
        wait_complete(p,valid ? 0 : UOS_EFAULT);
    }
}
static int64_t ipc_message_call(struct process *p,bool sending,uint64_t link,uint64_t peer_pid,
                                uint64_t address,uint64_t ms)
{
    if (ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    int64_t result;
    if (sending) {
        if (!user_range(p,address,sizeof(struct uos_message),false)) { return UOS_EFAULT; }
        struct uos_message message;
        user_copy(p,address,&message,sizeof(message),false);
        if ((link && message.peer) || message.bytes>UOS_IPC_BYTES || (message.handle && (!message.rights ||
            (message.rights&~(UOS_READ|UOS_WRITE)))) || (!message.handle && message.rights)) { return UOS_ERROR; }
        if (message.handle) {
            if (!can_pass_file(p,message.rights)) { return UOS_EACCES; }
            if (message.handle==p->stdin_handle || message.handle==p->stdout_handle) { return UOS_EBADF; }
        }
        struct process *peer;
        result=ipc_target(p,message.peer,link,&peer);
        if (!result) { result=ipc_enqueue(p,peer,&message,link); }
        if (result!=UOS_EAGAIN || !ms) { return result; }
        p->wait_data.outgoing=message;
        p->ipc_image=link ? 0 : peer->execs;
    } else {
        result=ipc_dequeue(p,peer_pid,address,link);
        if (result!=UOS_EAGAIN || !ms) { return result; }
        p->ipc_peer=peer_pid;
        p->wait_address=address;
    }
    p->ipc_wait_link=link;
    if (!wait_arm(p,sending ? IPC_SEND_WAIT : IPC_RECV_WAIT,wait_until(ms))) { return UOS_ERROR; }
    ++p->sleeps;
    return 0;
}
static int64_t ipc_call(struct process *p,const struct exception_frame *f)
{
    uint64_t call=f->x[8],a=f->x[0],b=f->x[1],c=f->x[2];
    if (call==UOS_SYS_IPC_SEND) { return ipc_message_call(p,true,0,0,a,b); }
    if (call==UOS_SYS_IPC_RECV) { return ipc_message_call(p,false,0,a,b,c); }
    if (c>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    if (!a) { return UOS_EPIPE; }
    if (numbered_ipc_token(p,a)) { return UOS_EBADF; }
    return ipc_message_call(p,call==UOS_SYS_CHANNEL_SEND,a,0,b,c);
}
static int64_t port_call(struct process *p,const struct exception_frame *f)
{
    uint64_t a=f->x[0],b=f->x[1];
    switch (f->x[8]) {
    case UOS_SYS_PORT_LISTEN:return ipc_open(p,a,b,0,true);
    case UOS_SYS_PORT_CONNECT:return ipc_open(p,a,b,f->x[2],false);
    case UOS_SYS_PORT_CLOSE:return numbered_ipc_token(p,a) ? UOS_EBADF : ipc_close(p,a);
    case UOS_SYS_PORT_LIST:return ipc_list(p,a);
    case UOS_SYS_PORT_ACCEPT: {
        if (b>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        if (numbered_ipc_token(p,a)) { return UOS_EBADF; }
        int64_t result=ipc_accept(p,a);
        if (result!=UOS_EAGAIN || !b) { return result; }
        if (!wait_arm(p,IPC_ACCEPT_WAIT,wait_until(b))) { return UOS_ERROR; }
        p->ipc_wait_link=a;
        ++p->sleeps;
        return 0;
    }
    default:return UOS_ERROR;
    }
}
static unsigned ipc_ready(struct process *p,uint64_t token,bool listener)
{
    if (listener) {
        const struct ipc_listener *port=ipc_listener(token);
        if (!port || port->owner!=p->owner) { return UOS_EVENT_HANGUP; }
        return ipc_pending(token) ? UOS_EVENT_READ : 0;
    }
    if (!token) { return UOS_EVENT_HANGUP; }
    struct process *peer;
    int64_t status=ipc_target(p,0,token,&peer);
    if (status==UOS_EPIPE) { return UOS_EVENT_HANGUP; }
    if (status) { return 0; }
    unsigned ready=ipc_entry_index(p,0,token)<p->inbox_count ? UOS_EVENT_READ : 0;
    if (peer->inbox_count<UOS_IPC_DEPTH) { ready|=UOS_EVENT_WRITE; }
    return ready;
}
static unsigned ipc_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)now;
    return ipc_ready(p,fd.token,fd.kind==FD_IPC_LISTENER);
}
static unsigned socket_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)now;
    if (!(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EVENT_ERROR; }
    uint64_t owner=fd_owner(p,fd);
    return fd.kind==FD_UDP ? udp_ready(owner,fd.token) : tcp_ready(owner,fd.token);
}
static unsigned timer_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    struct uos_timer_info_us info;
    if (user_timer_info(fd_owner(p,fd),fd.token,ticks_us(now,timer_frequency()),&info)) { return UOS_EVENT_HANGUP; }
    return info.pending ? UOS_EVENT_READ : 0;
}
static unsigned stream_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)now;
    struct byte_pipe *pipe=descriptor_pipe(p,fd.kind);
    if (pipe) {
        if (fd.kind==FD_INPUT) {
            return (pipe->count || !pipe->writer ? UOS_EVENT_READ : 0) |
                (!pipe->writer ? UOS_EVENT_HANGUP : 0);
        }
        return !pipe->reader ? UOS_EVENT_HANGUP : pipe->count<BYTE_PIPE_CAPACITY ? UOS_EVENT_WRITE : 0;
    }
    uint64_t owner,token=descriptor_file(p,fd,&owner);
    if (token) {
        unsigned ready=kfile_ready(owner,token);
        return p->permissions&UOS_ALLOW_FILE_WRITE ? ready : ready&~UOS_EVENT_WRITE;
    }
    if (fd.kind!=FD_INPUT) { return foreground_slot(p)<SERVICE_SLOT_BASE ? UOS_EVENT_WRITE : UOS_EVENT_HANGUP; }
    return terminal_access(p) ? (tty_available(p) ? UOS_EVENT_READ : 0) :
        UOS_EVENT_HANGUP;
}
static unsigned numbered_ready(struct process *space,unsigned slot,uint64_t now)
{
    if (slot>=UOS_NUMBERED_FD_MAX) { return UOS_EVENT_ERROR; }
    struct numbered_fd fd=space->numbered[slot];
    const struct descriptor_ops *ops=&fd_ops[fd.kind];
    return ops->ready ? ops->ready(space,fd,now) : UOS_EVENT_ERROR;
}

static unsigned readiness_mask(unsigned events)
{
    return events|UOS_EVENT_HANGUP|UOS_EVENT_ERROR|
        ((events&UOS_EVENT_WRITE) ? UOS_EVENT_WRITE_CLOSED : 0);
}

static unsigned event_ready(struct process *p,const struct uos_event *event,uint64_t now)
{
    uint64_t object=event->object;
    switch (event->source) {
    case UOS_EVENT_LISTENER:case UOS_EVENT_CHANNEL:
        return numbered_ipc_token(p,object) ? UOS_EVENT_HANGUP :
            ipc_ready(p,object,event->source==UOS_EVENT_LISTENER);
    case UOS_EVENT_MAILBOX:
        if (ipc_entry_index(p,object,0)<p->inbox_count) { return UOS_EVENT_READ; }
        return object && !ipc_peer(p,object) ? UOS_EVENT_HANGUP : 0;
    case UOS_EVENT_CHILD: {
        const struct process *child=child_of(p,object);
        if (!child) { return UOS_EVENT_HANGUP; }
        return live(child) ? 0 : UOS_EVENT_READ;
    }
    case UOS_EVENT_SIGNAL:return p->pending_signals ? UOS_EVENT_READ : 0;
    case UOS_EVENT_TIMER: {
        return numbered_timer_token(p,object) ? UOS_EVENT_HANGUP :
            timer_fd_ready(p,(struct numbered_fd){.token=object,.kind=FD_TIMER},now);
    }
    case UOS_EVENT_UDP:return numbered_socket_token(p,object,true) ? UOS_EVENT_HANGUP : udp_ready(p->owner,object);
    case UOS_EVENT_TCP:return numbered_socket_token(p,object,false) ? UOS_EVENT_HANGUP : tcp_ready(p->owner,object);
    case UOS_EVENT_FD:return object<UOS_NUMBERED_FD_MAX ?
        numbered_ready(address_space(p),(unsigned)object,now) : UOS_EVENT_ERROR;
    default:return 0;
    }
}
static bool waited_fd_closed(struct process *p,uint64_t slot)
{
    return slot<UOS_NUMBERED_FD_MAX &&
        p->wait_fd_generation[slot]!=address_space(p)->fd_generation[slot];
}

static void remember_wait_fds(struct process *p)
{
    copy(p->wait_fd_generation,address_space(p)->fd_generation,sizeof(p->wait_fd_generation));
}

static int64_t event_probe(struct process *p,struct uos_event *events,unsigned count,uint64_t now,bool waiting)
{
    unsigned ready=0;
    bool watches_signal=false;
    for (unsigned i=0;i<count;++i) {
        struct uos_event *event=&events[i];
        watches_signal|=event->source==UOS_EVENT_SIGNAL;
        unsigned mask=readiness_mask(event->events);
        unsigned bits=waiting && event->source==UOS_EVENT_FD && waited_fd_closed(p,event->object) ?
            UOS_EVENT_HANGUP|UOS_EVENT_ERROR : event_ready(p,event,now);
        event->revents=(uint16_t)(bits&mask);
        ready+=event->revents!=0;
    }
    return p->pending_signals && !watches_signal ? UOS_EINTR : (int64_t)ready;
}

/* Sample on the boot CPU while user workers are quiesced. Keep rising
 * generations per bit so independent callers can watch the same slot. */
static void poll_observe(struct poll_table *table,unsigned slot,uint64_t now)
{
    struct poll_watch *watch=&table->watches[slot];
    struct numbered_fd fd=table->owner->numbered[slot];
    if (watch->fd.kind!=fd.kind || watch->fd.token!=fd.token) {
        *watch=(struct poll_watch){.fd=fd,.active=true};
    }
    unsigned ready=numbered_ready(table->owner,slot,now),rising=ready&~watch->ready;
    if (rising) {
        uint64_t sequence=++table->sequence;
        for (unsigned bit=0;bit<POLL_READY_BITS;++bit) {
            if (rising&(1u<<bit)) { watch->rising[bit]=sequence; }
        }
    }
    watch->ready=ready;
}

static void poll_observe_all(uint64_t now)
{
    for (struct poll_table *table=poll_tables;table;table=table->next) {
        for (unsigned slot=0;slot<UOS_NUMBERED_FD_MAX;++slot) {
            if (table->watches[slot].active) { poll_observe(table,slot,now); }
        }
    }
}

static int64_t poll_probe(struct process *p,struct uos_poll_fd *items,unsigned count,uint64_t now,bool waiting)
{
    struct process *space=address_space(p);
    if (p->pending_signals || !live(space)) { return UOS_EINTR; }
    unsigned hits=0;
    for (unsigned i=0;i<count;++i) {
        struct uos_poll_fd *item=&items[i];
        unsigned ready=0;
        if (item->fd>=0) {
            unsigned slot=(unsigned)item->fd;
            if (waiting && waited_fd_closed(p,slot)) { ready=UOS_EVENT_HANGUP|UOS_EVENT_ERROR; }
            else if ((item->flags&UOS_POLL_EDGE) && slot<UOS_NUMBERED_FD_MAX) {
                struct poll_table *table=space->poll_table;
                poll_observe(table,slot,now);
                const struct poll_watch *watch=&table->watches[slot];
                if (!item->cursor) { ready=watch->ready; }
                else {
                    for (unsigned bit=0;bit<POLL_READY_BITS;++bit) {
                        if (watch->rising[bit]>item->cursor) { ready|=1u<<bit; }
                    }
                }
            } else { ready=numbered_ready(space,slot,now); }
        }
        item->revents=(uint16_t)(ready&readiness_mask(item->events));
        hits+=item->revents!=0;
    }
    return hits;
}

static void poll_publish(struct process *p,uint64_t address,struct uos_poll_fd *items,unsigned count)
{
    const struct poll_table *table=address_space(p)->poll_table;
    for (unsigned i=0;i<count;++i) {
        struct uos_poll_fd *item=&items[i];
        if (table && (item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX) {
            item->cursor=table->sequence;
        }
    }
    if (count) { user_copy(p,address,items,(size_t)count*sizeof(*items),true); }
}

static int64_t poll_call(struct process *p,const struct exception_frame *f)
{
    uint64_t address=f->x[0],count=f->x[1],ms=f->x[2];
    if (count>UINT32_MAX || count>SIZE_MAX/sizeof(struct uos_poll_fd) || ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    size_t bytes=(size_t)count*sizeof(struct uos_poll_fd);
    if (bytes && !user_range(p,address,bytes,true)) { return UOS_EFAULT; }
    struct uos_poll_fd *items=bytes ? kmalloc(bytes) : NULL;
    if (bytes && !items) { return UOS_ENOMEM; }
    if (bytes) { user_copy(p,address,items,bytes,false); }
    struct process *space=address_space(p);
    int64_t result=UOS_ERROR;
    bool edge=false;
    for (unsigned i=0;i<count;++i) {
        const struct uos_poll_fd *item=&items[i];
        if (item->reserved || (item->flags&~UOS_POLL_EDGE) ||
            (item->events&~(UOS_EVENT_READ|UOS_EVENT_WRITE|UOS_EVENT_FIN_ACK))) { goto done; }
        edge|=(item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX;
    }
    if (edge && !space->poll_table) {
        struct poll_table *table=kmalloc(sizeof(*table));
        if (!table) { result=UOS_ENOMEM;goto done; }
        *table=(struct poll_table){.next=poll_tables,.owner=space,.sequence=1};
        poll_tables=space->poll_table=table;
    }
    if (edge) {
        for (unsigned i=0;i<count;++i) {
            const struct uos_poll_fd *item=&items[i];
            if ((item->flags&UOS_POLL_EDGE) && item->fd>=0 && item->fd<UOS_NUMBERED_FD_MAX) {
                space->poll_table->watches[item->fd].active=true;
            }
        }
    }
    result=poll_probe(p,items,(unsigned)count,timer_ticks(),false);
    if (!result && ms) {
        if (!wait_arm(p,POLL_WAIT,wait_until(ms))) { result=UOS_ERROR;goto done; }
        remember_wait_fds(p);
        p->poll_items=items;p->wait_address=address;p->event_count=(unsigned)count;
        ++p->sleeps;return 0;
    }
    if (result>=0) { poll_publish(p,address,items,(unsigned)count); }
done:
    if (items) { (void)kfree(items); }
    return result;
}

static int64_t descriptor_transfer(struct process *,uint64_t,uint64_t,uint64_t,bool,bool);
static int64_t ring_submit(struct process *,uint64_t,unsigned,bool *);
static void poll_refresh(struct process *p,uint64_t now,bool expired)
{
    if (p->ring_minimum) {
        if (p->pending_signals) { wait_complete(p,UOS_EINTR);return; }
        if (expired) { wait_complete(p,UOS_ETIMEDOUT);return; }
        unsigned uid,gid;
        fs_get_identity(&uid,&gid);
        vfs_identity(p->uid,p->gid);
        bool complete=false;
        int64_t result=ring_submit(p,p->wait_address,p->ring_minimum,&complete);
        vfs_identity(uid,gid);
        if (result<0) { wait_complete(p,result);return; }
        p->ring_completed+=(unsigned)result;
        if (complete) { wait_complete(p,p->ring_completed); }
        return;
    }
    if (p->local_stdio_bytes) {
        bool reading=p->local_stdio_read;
        if (waited_fd_closed(p,reading ? 0 : 1)) { wait_complete(p,UOS_EBADF);return; }
        int64_t result=descriptor_transfer(p,reading ? 0 : 1,p->wait_address,p->local_stdio_bytes,reading,true);
        if (result!=UOS_EAGAIN || expired) { wait_complete(p,result==UOS_EAGAIN ? UOS_ETIMEDOUT : result); }
        return;
    }
    int64_t result=poll_probe(p,p->poll_items,p->event_count,now,true);
    if (!result && !expired) { return; }
    size_t bytes=(size_t)p->event_count*sizeof(*p->poll_items);
    if (result>=0 && bytes) {
        if (user_range(p,p->wait_address,bytes,true)) {
            poll_publish(p,p->wait_address,p->poll_items,p->event_count);
        } else { result=UOS_EFAULT; }
    }
    wait_complete(p,result);
}

static int64_t event_call(struct process *p,const struct exception_frame *f)
{
    if (f->x[3]==UOS_EVENT_POLL) { return poll_call(p,f); }
    uint64_t address=f->x[0],count=f->x[1],ms=f->x[2];
    if (!count || count>UOS_EVENT_MAX || ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    struct uos_event events[UOS_EVENT_MAX];
    size_t bytes=(size_t)count*sizeof(events[0]);
    if (!user_range(p,address,bytes,true)) { return UOS_EFAULT; }
    user_copy(p,address,events,bytes,false);
    const struct process *space=address_space(p);
    for (unsigned i=0;i<count;++i) {
        const struct uos_event *event=&events[i];
        if (p->thread_stack && event->source!=UOS_EVENT_FD) { return UOS_EACCES; }
        bool network=event->source==UOS_EVENT_UDP || event->source==UOS_EVENT_TCP;
        unsigned allowed=UOS_EVENT_READ|((network || event->source==UOS_EVENT_CHANNEL ||
                                         event->source==UOS_EVENT_FD) ? UOS_EVENT_WRITE : 0);
        if (event->source==UOS_EVENT_TCP || (event->source==UOS_EVENT_FD &&
            event->object<UOS_NUMBERED_FD_MAX && space->numbered[event->object].kind==FD_TCP)) { allowed|=UOS_EVENT_FIN_ACK; }
        if (event->source<UOS_EVENT_LISTENER || event->source>UOS_EVENT_FD ||
            !event->events || (event->events&~allowed) ||
            (event->source==UOS_EVENT_SIGNAL && event->object)) { return UOS_ERROR; }
        if (network && !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    }
    int64_t ready=event_probe(p,events,(unsigned)count,timer_ticks(),false);
    if (ready || !ms) {
        if (ready>=0) { user_copy(p,address,events,bytes,true); }
        return ready;
    }
    if (!wait_arm(p,EVENT_WAIT,wait_until(ms))) { return UOS_ERROR; }
    remember_wait_fds(p);
    copy(p->wait_data.events,events,bytes);
    p->wait_address=address;
    p->event_count=(unsigned)count;
    ++p->sleeps;
    return 0;
}
static void event_refresh(struct process *p,uint64_t now,bool expired)
{
    size_t bytes=p->event_count*sizeof(struct uos_event);
    if (!user_range(p,p->wait_address,bytes,true)) { wait_complete(p,UOS_EFAULT);return; }
    int64_t ready=event_probe(p,p->wait_data.events,p->event_count,now,true);
    if (!ready && !expired) { return; }
    if (ready>=0) { user_copy(p,p->wait_address,p->wait_data.events,bytes,true); }
    wait_complete(p,ready);
}
static void post_signal(struct process *p,unsigned signal)
{
    if (p->signals && p->signals->actions[signal].handler==1) { return; }
    if (p->status==SIGNAL_WAIT) { wait_complete(p,signal);return; }
    p->pending_signals|=1u<<signal;
    /* An event wait samples pending signals together with its sources. */
    if (p->status==IPC_SEND_WAIT || p->status==IPC_RECV_WAIT || p->status==IPC_ACCEPT_WAIT || p->status==UDP_WAIT ||
        p->status==SLEEPING || p->status==INPUT_WAIT || p->status==WORD_WAIT || p->status==POLL_WAIT ||
        p->status==HASH_WAIT || p->status==FILE_LOCK_WAIT) {
        if (p->status==INPUT_WAIT && foreground_slot(p)==terminal_owner_on(p->vt)) { input_clear_on(p->vt); }
        wait_complete(p,UOS_EINTR);
    }
}
static bool process_signal(unsigned signal)
{ return signal==UOS_SIGINT || signal==UOS_SIGTERM || signal==UOS_SIGUSR1 || signal==UOS_SIGALRM || signal==UOS_SIGWINCH; }
static void pty_notify(uint64_t master)
{
    unsigned signals=local_socket_pty_events(master);
    if (!signals) { return; }
    int64_t slave=local_socket_pty_peer(master,false);
    if (slave<0) { return; }
    for (struct process *p=tasks;p;p=p->next) {
        if (!live(p) || p->numbered[0].kind!=FD_LOCAL || p->numbered[0].token!=(uint64_t)slave) { continue; }
        if ((signals&(1u<<UOS_SIGWINCH)) && ((p->signals && p->signals->actions[UOS_SIGWINCH].handler>1) ||
            p->status==SIGNAL_WAIT)) { post_signal(p,UOS_SIGWINCH); }
        if ((signals&(1u<<UOS_SIGINT)) && p->status!=CHILD_WAIT) {
            if (p->signals && p->signals->actions[UOS_SIGINT].handler) { post_signal(p,UOS_SIGINT); }
            else { stop_process(p,CANCELLED,130,UOS_SIGINT); }
        }
        if ((signals&(1u<<UOS_SIGTSTP)) && p->status!=CHILD_WAIT && p->parent<SERVICE_SLOT_BASE) {
            job_signal(p,true);
        }
    }
}
static bool signal_code(struct process *p,uint64_t address)
{
    struct user_translation mapping;
    return !(address&3) && (image_executable(p,address) ||
        (process_translation(p,address,&mapping) && mapping.kind==USER_PAGE_RX));
}
static int64_t configure_signal(struct process *p,const struct exception_frame *f)
{
    unsigned signal=(unsigned)f->x[0];
    uint64_t updated=f->x[1],previous=f->x[2];
    if (f->x[0]!=signal || !process_signal(signal)) { return UOS_ERROR; }
    if ((updated && !user_range(p,updated,sizeof(struct uos_sigaction),false)) ||
        (previous && !user_range(p,previous,sizeof(struct uos_sigaction),true))) { return UOS_EFAULT; }
    struct uos_sigaction next={0},old=p->signals ? p->signals->actions[signal] : (struct uos_sigaction){0};
    if (updated) {
        user_copy(p,updated,&next,sizeof(next),false);
        if (next.handler>1 && (!signal_code(p,next.handler) || !signal_code(p,next.restorer))) { return UOS_EFAULT; }
        if (next.handler<=1) { next.restorer=0; }
        if (!p->signals && next.handler && !(p->signals=kcalloc(1,sizeof(*p->signals)))) { return UOS_ENOMEM; }
        if (p->signals) { p->signals->actions[signal]=next; }
        if (next.handler==1) { p->pending_signals&=~(1u<<signal); }
    }
    if (previous) { user_copy(p,previous,&old,sizeof(old),true); }
    return 0;
}
static bool deliver_signal(struct process *p,struct exception_frame *f)
{
    struct signal_delivery *delivery=p->signals;
    if (!delivery || delivery->frame || !p->pending_signals) { return true; }
    unsigned pending=p->pending_signals;
    while (pending) {
        unsigned signal=(unsigned)__builtin_ctz(pending);pending&=pending-1;
        struct uos_sigaction action=delivery->actions[signal];
        if (action.handler<=1) { continue; }
        uint64_t sp=p->sp,address=(sp-sizeof(struct uos_signal_frame))&~15ULL;
        if (address>=sp || !signal_code(p,action.handler) || !signal_code(p,action.restorer)) { return false; }
        p->sp=address;
        if (!user_range(p,address,sizeof(struct uos_signal_frame),true)) { p->sp=sp;return false; }
        struct uos_signal_frame frame={++delivery->cookie,signal};
        user_copy(p,address,&frame,sizeof(frame),true);
        p->pending_signals&=~(1u<<signal);
        if (fp_hw==p && p->fp_used) { fp_save(&p->fp);++fp_saves; }
        delivery->fp_used=p->fp_used;
        if (p->fp_used) { delivery->fp=p->fp; }
        delivery->interrupted=*f;delivery->frame=address;
        delivery->sp=sp;delivery->thread_pointer=p->thread_pointer;
        f->elr=action.handler;f->x[0]=signal;f->x[30]=action.restorer;
        return true;
    }
    return true;
}
static bool restore_signal(struct process *p,struct exception_frame *f)
{
    struct signal_delivery *delivery=p->signals;
    if (!delivery || !delivery->frame || f->x[0]!=delivery->frame) { return false; }
    uint64_t address=delivery->frame;
    struct uos_signal_frame frame;
    if (!user_range(p,address,sizeof(frame),false)) { return false; }
    user_copy(p,address,&frame,sizeof(frame),false);
    if (frame.cookie!=delivery->cookie) { return false; }
    fp_forget(p);
    p->fp_used=delivery->fp_used;
    if (p->fp_used) { p->fp=delivery->fp; }
    p->sp=delivery->sp;p->thread_pointer=delivery->thread_pointer;
    restore_user_registers(p->sp,p->thread_pointer);
    delivery->frame=0;*f=delivery->interrupted;
    return true;
}
static void timer_signal(uint64_t owner)
{
    struct process *p=ipc_owner(owner);
    if (p) { post_signal(p,UOS_SIGALRM); }
}
static int64_t signal_call(struct process *p,struct exception_frame *f)
{
    if (f->x[8]==UOS_SYS_SIGNAL_WAIT) {
        if (f->x[0]>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
        if (p->pending_signals) {
            unsigned signal=(unsigned)__builtin_ctz(p->pending_signals);
            p->pending_signals&=p->pending_signals-1;
            return signal;
        }
        if (!f->x[0]) { return UOS_EAGAIN; }
        if (!wait_arm(p,SIGNAL_WAIT,wait_until(f->x[0]))) { return UOS_ERROR; }
        ++p->sleeps;return 0;
    }
    unsigned signal=(unsigned)f->x[1];
    if ((uint64_t)signal!=f->x[1] || (!process_signal(signal) && signal!=UOS_SIGTSTP && signal!=UOS_SIGCONT)) { return UOS_ERROR; }
    struct process *child=visible_pid(p,p)==f->x[0] ? p : owned_child(f->x[0]);
    if (pipeline_job(child)) {
        if (signal==UOS_SIGTSTP || signal==UOS_SIGCONT) { pipeline_stop(signal==UOS_SIGTSTP);return 0; }
        if (signal==UOS_SIGINT || signal==UOS_SIGTERM) { channel.cancelled=true;pipeline_cancel();return 0; }
        return UOS_EACCES;
    }
    if (!child || !live(child)) { return UOS_ECHILD; }
    if (signal==UOS_SIGTSTP || signal==UOS_SIGCONT) {
        if (child==p || child->thread_stack || child->pipe_stage) { return UOS_EACCES; }
        job_signal(child,signal==UOS_SIGTSTP);return 0;
    }
    if ((signal==UOS_SIGINT || signal==UOS_SIGTERM) && (!child->signals || !child->signals->actions[signal].handler)) {
        stop_process(child,CANCELLED,128+(int)signal,signal);
    } else { post_signal(child,signal); }
    return 0;
}
static void ipc_refresh(struct process *p,uint64_t now)
{
    int64_t result=UOS_EAGAIN;
    if (p->status==IPC_RECV_WAIT) {
        result=ipc_dequeue(p,p->ipc_peer,p->wait_address,p->ipc_wait_link);
    } else if (p->status==IPC_SEND_WAIT) {
        const struct uos_message *message=&p->wait_data.outgoing;
        struct process *peer;
        result=ipc_target(p,message->peer,p->ipc_wait_link,&peer);
        if (!result) {
            result=p->ipc_wait_link || peer->execs==p->ipc_image ?
                ipc_enqueue(p,peer,message,p->ipc_wait_link) : UOS_EPIPE;
        }
    } else if (p->status==IPC_ACCEPT_WAIT) {
        result=ipc_accept(p,p->ipc_wait_link);
    } else if (p->status==EVENT_WAIT) {
        event_refresh(p,now,false);
        return;
    } else if (p->status==POLL_WAIT) {
        poll_refresh(p,now,false);
        return;
    } else if (p->status==FILE_LOCK_WAIT) {
        result=kfile_lock_retry(numbered_owner(p->owner));
    } else {
        return;
    }
    if (result!=UOS_EAGAIN) { wait_complete(p,result); }
}
static struct supervised_service *service_find(const char *name)
{
    for (struct supervised_service *s=services;s;s=s->next) {
        const char *a=s->name,*b=name;
        while (*a && *a==*b) { ++a;++b; }
        if (*a==*b) { return s; }
    }
    return NULL;
}
static bool service_dependency_live(const char *name)
{
    if (!name || !*name) { return true; }
    const struct supervised_service *s=service_find(name);
    return s && s->enabled && live(s->task);
}
static void service_return_pages(struct supervised_service *s,uint64_t physical)
{
    if (!page_free_run(physical,PROCESS_CONTEXT_PAGES)) { s->cleanup_failed=true; }
}
static void service_release(struct supervised_service *s,bool published)
{
    struct process *p=s->task;
    struct uos_process_event event=describe_event(p,UOS_PROCESS_EVENT_REAP);
    bool clean=release(p);
    s->task=NULL;
    zero(p,PROCESS_CONTEXT_PAGES*PAGE_SIZE);
    clean=page_free_run((uintptr_t)p,PROCESS_CONTEXT_PAGES) && clean;
    if (!clean) { s->cleanup_failed=true;event.flags=UOS_PROCESS_EVENT_CLEANUP_FAILED; }
    if (published) { process_event_append(0,event); }
}
static bool service_load(struct supervised_service *s)
{
    uint64_t physical;
    if (!page_alloc_run(PROCESS_CONTEXT_PAGES,&physical)) { goto failed; }
    if (!mmu_dma_buffer(physical,PROCESS_CONTEXT_PAGES*PAGE_SIZE)) {
        service_return_pages(s,physical);
        goto failed;
    }
    s->task=(struct process *)(uintptr_t)physical;
    zero(s->task,PROCESS_CONTEXT_PAGES*PAGE_SIZE);
    s->task->slot=SERVICE_SLOT_BASE+s->slot;
    s->task->last_cpu=RUN_QUEUE_CPUS;
    bool loaded=load(s->task,s->args.bytes,s->cwd,&s->args,NULL)==0;
    zero(process_io.elf,sizeof(process_io.elf));
    if (loaded) {
        s->task->permissions=s->permissions;
        set_status(s->task,READY);
        ++s->launches;
        record_event(s->task,UOS_PROCESS_EVENT_START,0);
        mmu_publish_user_code();
        return true;
    }
    service_release(s,false);
failed:
    s->last=(struct uos_fault_info){.reason=UOS_STOP_KERNEL,.code=126};
    return false;
}
static void service_collect(struct supervised_service *s)
{
    s->last=stop_info(s->task);
    service_release(s,true);
}
static void service_disable(struct supervised_service *s);
static void service_stop_dependents(const struct supervised_service *s)
{
    for (struct supervised_service *next=services;next;next=next->next) {
        if (!next->enabled || next==s) { continue; }
        const struct supervised_service *parent=next;
        for (unsigned depth=0;depth<service_extent && parent && parent->dependency[0];++depth) {
            parent=service_find(parent->dependency);
            if (parent!=s) { continue; }
            next->enabled=false;
            if (live(next->task)) { stop_process(next->task,CANCELLED,143,UOS_SIGTERM); }
            if (next->task) { service_collect(next); }
            break;
        }
    }
}
static void service_disable(struct supervised_service *s)
{
    s->enabled=false;
    service_stop_dependents(s);
    if (s->task) {
        if (live(s->task)) {
            stop_process(s->task,CANCELLED,143,UOS_SIGTERM);
        }
        service_collect(s);
    }
}
static void service_refresh(uint64_t now)
{
    for (struct supervised_service *s=services;s;s=s->next) {
        if (!s->enabled) { continue; }
        if (!irq_timer_running()) {
            if (live(s->task)) { stop_process(s->task,FAULTED,126,0); }
            if (s->task) { service_collect(s); }
            s->enabled=false;
            continue;
        }
        if (!service_dependency_live(s->dependency)) { service_disable(s);continue; }
        if (live(s->task)) { continue; }
        if (s->task) {
            service_stop_dependents(s);
            service_collect(s);
            s->retry_at=wait_until(250);
        }
        if (!s->last.code || !s->retries_left || s->cleanup_failed) { s->enabled=false;continue; }
        if ((int64_t)(now-s->retry_at)>=0) {
            --s->retries_left;
            ++s->restarts;
            s->enabled=service_load(s);
        }
    }
}
static void expire_waits(struct deadline_queue *queue,uint64_t now)
{
    struct deadline_entry *entry;
    while ((entry=deadline_first(queue)) && entry->at<=now) {
        struct process *p=(struct process *)((char *)entry - offsetof(struct process,wake));
        deadline_remove(entry);
        switch (p->status) {
        case SLEEPING:set_status(p,READY);++p->wakes;break;
        case INPUT_WAIT:
            if (p->context.x[0]==(uint64_t)UOS_ETIMEDOUT && foreground_slot(p)==terminal_owner_on(p->vt)) {
                vt_inputs[p->vt].keys=(struct terminal_keys){0};
            }
            set_status(p,READY);
            break;
        case UDP_WAIT:udp_complete(p,UOS_ETIMEDOUT);break;
        case EVENT_WAIT:event_refresh(p,now,true);break;
        case POLL_WAIT:poll_refresh(p,now,true);break;
        case IPC_SEND_WAIT:case IPC_RECV_WAIT:case IPC_ACCEPT_WAIT:case SIGNAL_WAIT:case WORD_WAIT:case FILE_LOCK_WAIT:
            wait_complete(p,UOS_ETIMEDOUT);break;
        default:child_cleanup_failed=true;break;
        }
    }
}
static void refresh(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    qemu_audio_service();
#endif
    uint64_t now=timer_ticks();bool expired=budget_seconds && now-started>=timer_frequency()*budget_seconds;
    user_timers_expire(ticks_us(now,timer_frequency()),timer_signal);
    if (!service_slice) { terminal_deadlines(now); }
    unsigned first=service_slice ? total : 0,slots=scheduled_slots();
    for (unsigned i=first;i<slots;++i) {
        struct process *p=task_at(scheduled_slot(i));if (!live(p)) { continue; }
        if (!irq_timer_running()) { stop_process(p,FAULTED,126,0); }
        else if ((p->slot<SERVICE_SLOT_BASE && expired) ||
                 (p->deadline && !p->suspended_at && !p->terminal_idle_since && (int64_t)(now-p->deadline)>=0)) {
            stop_process(p,TIMED_OUT,124,0);
        }
        else if (p->status==UDP_WAIT) { udp_wait_ready(p); }
        else if (p->status==INPUT_WAIT && process_pty(p)) {
            int64_t result=p->input_capacity ? pty_read_line(p,p->input_address,p->input_capacity) : pty_read_key(p);
            if (result!=UOS_EAGAIN) { wait_complete(p,result); }
        }
    }
    if (!service_slice) {
        terminal_poll();
        pipeline_refresh();
        children_refresh();
    }
    if (poll_tables) { poll_observe_all(now); }
    for (unsigned i=first;i<slots;++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (live(p)) { ipc_refresh(p,now); }
        else if (p && p->status!=UNUSED) {
            close_shared_descriptors(p);close_sockets(p->owner);ipc_discard(p);
        }
    }
    if (!service_slice) { expire_waits(&foreground_waits,now); }
    expire_waits(&service_waits,now);
    service_refresh(now);
    if (!service_slice) { terminal_deadlines(timer_ticks()); }
}
static bool network_checkpoint;
static uint64_t group_entered;

static uint64_t earlier_deadline(uint64_t current_deadline,uint64_t candidate)
{ return candidate && (!current_deadline || candidate<current_deadline) ? candidate : current_deadline; }

static uint64_t timer_deadline_ticks(uint64_t us,uint64_t hz)
{
    if (!us || !hz || hz>(UINT64_MAX-999999)/1000000) { return 0; }
    uint64_t fraction=((us%1000000)*hz+999999)/1000000;
    return us/1000000>(UINT64_MAX-fraction)/hz ? 0 : (us/1000000)*hz+fraction;
}

static uint64_t next_process_deadline(void)
{
    /* Merge the queue heads with execution budgets and service restart times. */
    uint64_t hz=timer_frequency();
    uint64_t deadline=budget_seconds ? started+hz*budget_seconds : 0;
    deadline=earlier_deadline(deadline,timer_deadline_ticks(user_timers_next_deadline(),hz));
    const struct deadline_entry *foreground=deadline_first(&foreground_waits),*service=deadline_first(&service_waits);
    if (foreground) { deadline=earlier_deadline(deadline,foreground->at); }
    if (service) { deadline=earlier_deadline(deadline,service->at); }
    unsigned slots=scheduled_slots();
    for (unsigned i=0;i<slots;++i) {
        const struct process *p=task_at(scheduled_slot(i));
        if (!live(p)) { continue; }
        if (!p->terminal_idle_since && !p->suspended_at) { deadline=earlier_deadline(deadline,p->deadline); }
        for (struct resource_group *g=p->group;g;g=g->parent) {
            group_advance(g,timer_ticks());
            deadline=earlier_deadline(deadline,g->start+g->period);
        }
        if (p->edf.period && !p->suspended_at) {
            deadline=earlier_deadline(deadline,p->edf.release);
            if (!p->edf.closed && p->edf.remaining) { deadline=earlier_deadline(deadline,p->edf.deadline); }
        }
    }
    for (const struct supervised_service *s=services;s;s=s->next) {
        if (s->enabled && !s->task) { deadline=earlier_deadline(deadline,s->retry_at); }
    }
    return deadline;
}
static void idle_wait(uint64_t flags)
{
    if (hashes_pending && !service_slice) {
        if (hash_computing) { return; }
        for (const struct process *p=tasks;p;p=p->next) {
            if (p->file_hash && !p->suspended_at) { return; }
        }
    }
    /* A synchronous USB checkpoint can outlast a child's shell budget.
     * Commit automatically between commands, when only root shells remain. */
    if (interactive && !budget_seconds) {
        bool shell_idle=true;
        for (const struct process *p=tasks;p;p=p->next) {
            if (live(p) && (p->parent!=SERVICE_SLOT_BASE || p->deadline)) { shell_idle=false;break; }
        }
        if (shell_idle) { audit_service();platform_health_service(true); }
    }
    ++idles;
    irq_idle_wait(flags,next_process_deadline(),interactive || network_worker_active() || balloon_poll_needed());
}

static bool foreground_live(void)
{
    for (unsigned i=0;i<total;++i) { if (live(task_at(i))) { return true; } }
    return false;
}
enum { TRACE_OFF,TRACE_ARMED,TRACE_RESUME,TRACE_RUNNING };

static void debug_suspend(struct process *p,unsigned reason)
{
    p->debug_stop=reason;
    p->debug_step=p->debug_pending=false;
    p->debug_watch=0;
    p->suspended_at=timer_ticks();
    run_queue_remove(&runnable,&p->ready_link);
}

static bool trace_return(struct process *p,const struct exception_frame *frame)
{
    if (p->syscall_trace!=TRACE_RUNNING || p->status!=READY || p->suspended_at) { return false; }
    p->trace_event.result=(int64_t)frame->x[0];
    p->trace_event.elapsed_us=ticks_us(timer_ticks()-p->trace_begin,timer_frequency());
    p->syscall_trace=TRACE_ARMED;
    debug_suspend(p,UOS_DEBUG_SYSCALL_OUT);
    return true;
}

static unsigned next_ready(unsigned first,unsigned base,unsigned count)
{
    if (!count) { return NO_TASK; }
    unsigned ordinal=first%count,best=NO_TASK,start=NO_TASK,priority=0;
    bool inherited=false;
    for (unsigned step=0;step<count;++step) {
        unsigned slot=scheduled_slot(base+ordinal);
        struct process *p=task_at(slot);
        if (live(p) && p->status==READY && !p->suspended_at && !trace_return(p,&p->context) &&
            (!p->group || group_remaining(p->group,timer_ticks()))) {
            if (start==NO_TASK) { start=slot; }
            unsigned effective=effective_quantum(p);
            if (best==NO_TASK || effective>priority) { best=slot;priority=effective; }
            inherited|=p->boost>p->quantum_ticks;
        }
        if (++ordinal==count) { ordinal=0; }
    }
    return inherited ? best : start;
}
static void dispatch(unsigned next,bool timer)
{
    if (next!=current) {
        if (flight_active()) { flight_record(FLIGHT_SWITCH,timer_ticks(),process_pid(task_at(current)),process_pid(task_at(next)),0); }
        ++switches;if (timer) { ++preemptions;flight_preempt(false); }
    }
    current=next;
    struct process *p=task_at(next);
    if (!runnable.online) { p->last_cpu=0; }
    p->visited|=1u<<p->last_cpu;
    p->slice_left=effective_quantum(p);
    ++p->dispatches;
}
static void account_tick(struct process *p)
{
    cpu_user_time[0]+=timer_frequency()/100;
    ++p->user_ticks;
    if (p->slice_left) { --p->slice_left; }
    for (unsigned i=0;i<scheduled_slots();++i) {
        struct process *peer=task_at(scheduled_slot(i));
        if (peer!=p && live(peer) && peer->status==READY) { ++peer->ready_ticks; }
    }
}
static bool reschedule(struct exception_frame *frame,bool timer,bool deadline)
{
    if (remote_dispatch) { return true; }
    vfs_identity(0,0);
    struct process *old=task_at(current);uint64_t owner=old->owner;
    old->context=*frame;old->context.spsr=(frame->spsr&0xf0000000ULL)|0x340;save_user_registers(old);
    refresh();
    if (service_slice || !foreground_live()) { goto kernel; }
    if (hashes_pending && timer) { goto kernel; }
    if (timer && network_worker_due()) {
        network_checkpoint=true;
        goto kernel;
    }
    /* Refresh can release a process context, including the one that trapped. */
    struct process *resume=task_at(current);
    unsigned slots=scheduled_slots();
    bool keep=timer && live(resume) && !resume->suspended_at && resume->owner==owner && resume->status==READY && resume->slice_left &&
        (!resume->group || group_remaining(resume->group,timer_ticks()));
    if (keep && !deadline) { return true; }
    unsigned next=next_ready(scheduled_ordinal(current)+1,0,slots);
    if (keep && next==current) { return true; }
    if (next!=NO_TASK) {
        dispatch(next,timer);
        struct process *p=task_at(next);
        restore_user_registers(p->sp,p->thread_pointer);*frame=p->context;return true;
    }
kernel:
    frame->elr=(uintptr_t)process_arch_return;frame->spsr=mmu_kernel_return_pstate();return true;
}
static bool schedule(struct exception_frame *frame,bool timer)
{ return reschedule(frame,timer,false); }
static void group_enter(const struct process *p)
{
    uint64_t deadline=next_process_deadline();
    group_entered=p->group ? timer_ticks() : 0;
    if (group_entered) {
        deadline=earlier_deadline(deadline,group_entered+group_remaining(p->group,group_entered));
    }
    irq_process_deadline(deadline);
}
static int64_t string_out(struct process *p,uint64_t address,uint64_t capacity,const char *text)
{
    size_t n=length(text);if (capacity>512 || capacity<=n) { return UOS_ERROR; }
    if (!user_range(p,address,n+1,true)) { return UOS_EFAULT; }
    user_copy(p,address,(void *)text,n+1,true);return (int64_t)n;
}
struct directory_query { uint64_t wanted,index;bool found,bad;struct uos_entry entry; };
static void directory_entry(const char *name,bool dir,size_t bytes,void *context)
{
    struct directory_query *q=context;if (q->index++!=q->wanted) { return; }
    size_t n=length(name);if (n>=sizeof(q->entry.name)) { q->bad=true;return; }
    q->found=true;q->entry.bytes=bytes;q->entry.type=dir ? UOS_DIRECTORY : UOS_FILE;copy(q->entry.name,name,n+1);
}
static void rooted_directory_entry(const char *name,bool dir,size_t bytes,void *context)
{
    if (length(name)!=4 || !net_equal((const uint8_t *)name,(const uint8_t *)"proc",4)) {
        directory_entry(name,dir,bytes,context);
    }
}
static int64_t path_call(struct process *p,struct exception_frame *f)
{
    uint64_t a=f->x[0],b=f->x[1],out=f->x[8]==UOS_SYS_READDIR ? f->x[3] : f->x[2];
    if (!b || b>=RAMFS_PATH_MAX) { return UOS_ERROR; }
    if (!user_range(p,a,(size_t)b,false)) { return UOS_EFAULT; }
    if (f->x[8]!=UOS_SYS_CHDIR && !user_range(p,out,sizeof(struct uos_entry),true)) { return UOS_EFAULT; }
    char requested[RAMFS_PATH_MAX],absolute[RAMFS_PATH_MAX];bool dir;
    user_copy(p,a,requested,(size_t)b,false);for (size_t i=0;i<b;++i) { if (!requested[i]) { return UOS_ERROR; } }requested[b]=0;
    const char *root=process_root(p);
    if (vfs_resolve_in(root,p->cwd,requested,absolute,&dir,true)!=FS_OK) { return UOS_ERROR; }
    if (f->x[8]==UOS_SYS_CHDIR) { if (!dir) { return UOS_ERROR; }copy(p->cwd,absolute,length(absolute)+1);return 0; }
    struct directory_query q={0};
    if (f->x[8]==UOS_SYS_STAT) {
        uint64_t bytes=0;if (!dir && vfs_file_bytes(absolute,&bytes)!=FS_OK) { return UOS_ERROR; }
        q.entry.bytes=bytes;q.entry.type=dir ? UOS_DIRECTORY : UOS_FILE;
    } else {
        _Static_assert((int)UOS_DIRECTORY_ENTRIES==(int)DATA_EXTENT_NODES,"extent directory bound");
        if (!dir || f->x[2]>(vfs_on_extents(absolute) ? UOS_DIRECTORY_ENTRIES : 1023)) { return UOS_ERROR; }
        q.wanted=f->x[2];
        bool root_listing=root && length(root)==length(absolute) && ancestor(root,absolute);
        if (root_listing) { directory_entry("proc",true,0,&q); }
        if (fuse_path(absolute)) {
            if (fuse_readdir(absolute,q.wanted,&q.entry,&q.found)!=FS_OK) { return UOS_ERROR; }
        } else if (vfs_list(absolute,root_listing ? rooted_directory_entry : directory_entry,&q)!=FS_OK || q.bad) { return UOS_ERROR; }
        if (!q.found) { return 0; }
    }
    user_copy(p,out,&q.entry,sizeof(q.entry),true);return f->x[8]==UOS_SYS_STAT ? 0 : 1;
}
static int64_t file_operation(struct process *p,struct exception_frame *f)
{
    bool copying=f->x[8]==UOS_SYS_COPY,dir;uint64_t a=f->x[0],b=f->x[1],c=f->x[2],d=f->x[3];
    if (!b || b>=RAMFS_PATH_MAX || (copying && (!d || d>=RAMFS_PATH_MAX))) { return UOS_ERROR; }
    if (!user_range(p,a,(size_t)b,false) || !user_range(p,c,copying ? (size_t)d : 32,!copying)) { return UOS_EFAULT; }
    char source[RAMFS_PATH_MAX],target[RAMFS_PATH_MAX],absolute[RAMFS_PATH_MAX];
    user_copy(p,a,source,(size_t)b,false);for (size_t i=0;i<b;++i) { if (!source[i]) { return UOS_ERROR; } }source[b]=0;
    if (copying) {
        user_copy(p,c,target,(size_t)d,false);for (size_t i=0;i<d;++i) { if (!target[i]) { return UOS_ERROR; } }target[d]=0;
        if (target[d-1]=='/' || vfs_resolve_in(process_root(p),p->cwd,target,absolute,&dir,true)!=FS_NOT_FOUND ||
            vfs_prepare_in(process_root(p),p->cwd,target,absolute)!=FS_OK) { return UOS_ERROR; }
    }
    uint64_t h=0,verify=0;uint32_t bytes=0;unsigned char buffer[512],digest[32];size_t n;int64_t result=UOS_ERROR;
    char resolved[RAMFS_PATH_MAX];
    enum fs_result resolved_result=vfs_resolve_in(process_root(p),p->cwd,source,resolved,&dir,true);
    if (resolved_result==FS_NOT_FOUND) { return UOS_ENOENT; }
    size_t limit=copying ? vfs_write_limit(absolute) : VFS_BOOT_FILE_MAX;
    if (copying && limit>OURFS_V7_WRITE_MAX) { limit=OURFS_V7_WRITE_MAX; }
    if (resolved_result!=FS_OK || dir || vfs_file_size(resolved,&bytes)!=FS_OK || bytes>limit) { return UOS_ERROR; }
    if (kfile_open(p->owner,"/",resolved,KFILE_READ,&h)!=FS_OK) { return UOS_ERROR; }
    if (!copying && bytes>4096 && !service_slice) {
        struct file_hash_job *job=kmalloc(sizeof(*job));
        if (!job) { (void)kfile_close(p->owner,h);return UOS_ENOMEM; }
        job->handle=h;job->output=c;job->remaining=bytes;job->buffered=0;sha256_init(&job->hash);
        p->file_hash=job;++hashes_pending;set_status(p,HASH_WAIT);
        return 0;
    }
    unsigned char *contents=process_io.file;
    if (copying && bytes>sizeof(process_io.file)) {
        contents=kvmalloc(bytes);
        if (!contents) { (void)kfile_close(p->owner,h);return UOS_ENOMEM; }
    }
    struct sha256 hash;sha256_init(&hash);
    for (uint32_t at=0;at<bytes;) {
        size_t wanted=bytes-at;if (wanted>sizeof(buffer)) { wanted=sizeof(buffer); }
        if (kfile_read(p->owner,h,buffer,wanted,&n)!=FS_OK || n!=wanted) { goto done; }
        if (copying) { copy(contents+at,buffer,n); }else { sha256_update(&hash,buffer,n); }at+=(uint32_t)n;
    }
    if (!copying) { sha256_final(&hash,digest);user_copy(p,c,digest,32,true);result=0;goto done; }
    /* Kernel calls are serialized with IRQs masked. Existence check, complete
     * source read and destination publication cannot race another process. */
    if (vfs_write(absolute,contents,bytes)!=FS_OK || kfile_open(p->owner,"/",absolute,KFILE_READ,&verify)!=FS_OK) { goto done; }
    for (uint32_t at=0;at<bytes;) {
        size_t wanted=bytes-at;if (wanted>sizeof(buffer)) { wanted=sizeof(buffer); }
        if (kfile_read(p->owner,verify,buffer,wanted,&n)!=FS_OK || n!=wanted) { goto done; }
        for (size_t i=0;i<n;++i) { if (buffer[i]!=contents[at+i]) { goto done; } }at+=(uint32_t)n;
    }
    result=bytes;
done:
    if (verify && kfile_close(p->owner,verify)!=FS_OK) { result=UOS_ERROR; }
    if (kfile_close(p->owner,h)!=FS_OK) { result=UOS_ERROR; }
    if (contents!=process_io.file) {
        zero(contents,bytes);
        if (!kfree(contents)) { result=UOS_ERROR; }
    }
    zero(process_io.file,sizeof(process_io.file));zero(buffer,sizeof(buffer));zero(digest,sizeof(digest));zero(&hash,sizeof(hash));return result;
}
static int64_t environment_call(struct process *p,struct exception_frame *f)
{
    uint64_t a=f->x[0],b=f->x[1],c=f->x[2],d=f->x[3];unsigned call=(unsigned)f->x[8];
    if (call==UOS_SYS_ENV_ENTRY) {
        if (a>=APP_ENV_LIMIT) { return UOS_ERROR; }
        if (!user_range(p,b,sizeof(struct app_env_entry),true)) { return UOS_EFAULT; }
        if (a>=p->environment.count) { return 0; }
        user_copy(p,b,&p->environment.entries[a],sizeof(struct app_env_entry),true);return 1;
    }
    if (!b || b>=APP_ENV_NAME_BYTES || (call==UOS_SYS_ENV_SET && d>=APP_ENV_VALUE_BYTES) ||
        (call==UOS_SYS_ENV_GET && (!d || d>APP_ENV_VALUE_BYTES))) { return UOS_ERROR; }
    if (!user_range(p,a,(size_t)b,false) ||
        ((call==UOS_SYS_ENV_GET || call==UOS_SYS_ENV_SET) && !user_range(p,c,(size_t)d,call==UOS_SYS_ENV_GET))) { return UOS_EFAULT; }
    char name[APP_ENV_NAME_BYTES],value[APP_ENV_VALUE_BYTES];user_copy(p,a,name,(size_t)b,false);
    for (size_t i=0;i<b;++i) { if (!name[i]) { return UOS_ERROR; } }name[b]=0;
    enum app_env_result result;size_t bytes=0;
    if (call==UOS_SYS_ENV_SET) {
        user_copy(p,c,value,(size_t)d,false);for (size_t i=0;i<d;++i) { if (!value[i]) { zero(value,sizeof(value));return UOS_ERROR; } }value[d]=0;
        result=app_env_set(&p->environment,name,value);
    } else if (call==UOS_SYS_ENV_UNSET) { result=app_env_unset(&p->environment,name); }
    else {
        result=app_env_get(&p->environment,name,value,(size_t)d,&bytes);
        if (result==APP_ENV_OK) { user_copy(p,c,value,bytes+1,true); }
    }
    zero(value,sizeof(value));
    if (result==APP_ENV_MISSING) { return UOS_ENOENT; }if (result==APP_ENV_FULL) { return UOS_ENOSPC; }
    return result==APP_ENV_OK ? (int64_t)bytes : UOS_ERROR;
}
static int64_t profile_call(struct process *p,struct exception_frame *f)
{
    uint64_t action=f->x[0],address=f->x[1],bytes=f->x[2];
    if ((action!=UOS_PROFILE_SAVE && action!=UOS_PROFILE_LOAD) || !bytes || bytes>=RAMFS_PATH_MAX) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    char requested[RAMFS_PATH_MAX],path[RAMFS_PATH_MAX];user_copy(p,address,requested,(size_t)bytes,false);
    for (size_t i=0;i<bytes;++i) { if (!requested[i]) { return UOS_ERROR; } }requested[bytes]=0;
    if (requested[bytes-1]=='/') { return UOS_ERROR; }
    bool directory;uint32_t size=0;uint64_t handle=0;size_t actual=0;struct app_environment next={0};
    enum fs_result r;int64_t result=UOS_ERROR;zero(profile_bytes,sizeof(profile_bytes));
    if (action==UOS_PROFILE_LOAD) {
        r=vfs_resolve_in(process_root(p),p->cwd,requested,path,&directory,true);
        if (r!=FS_OK) { goto done; }if (directory) { r=FS_IS_DIR;goto done; }
        r=vfs_file_size(path,&size);if (r!=FS_OK) { goto done; }if (!size || size>sizeof(profile_bytes)) { r=FS_CORRUPT;goto done; }
        r=kfile_open(p->owner,"/",path,KFILE_READ,&handle);if (r!=FS_OK) { goto done; }
        r=kfile_read(p->owner,handle,profile_bytes,size,&actual);
        enum fs_result closed=kfile_close(p->owner,handle);handle=0;if (r==FS_OK) { r=closed; }
        if (r!=FS_OK) { goto done; }if (actual!=size || !app_profile_decode(profile_bytes,size,&next)) { r=FS_CORRUPT;goto done; }
        p->environment=next;result=0;goto done;
    }
    r=vfs_prepare_in(process_root(p),p->cwd,requested,path);if (r!=FS_OK) { goto done; }
    const char *prefix="/data/";unsigned i=0;while (prefix[i] && prefix[i]==path[i]) { ++i; }
    if (prefix[i] || !path[i]) { r=FS_CROSS_DEVICE;goto done; }
    if (!app_profile_encode(&p->environment,profile_bytes,sizeof(profile_bytes),&actual)) { r=FS_CORRUPT;goto done; }
    r=vfs_write(path,profile_bytes,actual);if (r==FS_OK) { r=vfs_data_sync(); }if (r!=FS_OK) { goto done; }
    /* The existing data snapshot publishes all profile bytes in one commit.
     * Verify the whole readback; kernel filesystem work never yields. */
    r=vfs_file_size(path,&size);if (r!=FS_OK) { goto done; }if (size!=actual) { r=FS_IO;goto done; }
    for (uint32_t at=0;at<size;) {
        unsigned char block[512];size_t count=0,wanted=size-at;if (wanted>sizeof(block)) { wanted=sizeof(block); }
        r=vfs_read(path,at,block,wanted,&count);bool equal=r==FS_OK && count==wanted;
        for (size_t j=0;equal && j<count;++j) { if (block[j]!=profile_bytes[at+j]) { equal=false; } }zero(block,sizeof(block));
        if (!equal) { if (r==FS_OK) { r=FS_IO; }goto done; }at+=(uint32_t)count;
    }
    result=0;
done:
    if (handle) { (void)kfile_close(p->owner,handle); }
    zero(profile_bytes,sizeof(profile_bytes));zero(&next,sizeof(next));
    if (!result) { return 0; }
    switch (r) {
    case FS_NOT_FOUND:return UOS_ENOENT;case FS_BUSY:return UOS_EBUSY;case FS_READ_ONLY:return UOS_EROFS;
    case FS_CROSS_DEVICE:return UOS_EXDEV;case FS_IS_DIR:return UOS_EISDIR;default:return UOS_ERROR;
    }
}
static int64_t udp_call(struct process *p,struct exception_frame *f)
{
    uint64_t a=f->x[0],b=f->x[1],c=f->x[2],timeout=f->x[3];
    if (f->x[8]==UOS_SYS_UDP_OPEN) {
        struct uos_udp_peer endpoint;
        if (!user_range(p,a,sizeof(endpoint),false)) { return UOS_EFAULT; }
        user_copy(p,a,&endpoint,sizeof(endpoint),false);return udp_open(p->owner,&endpoint);
    }
    if (numbered_socket_token(p,a,true)) { return UOS_EBADF; }
    if (f->x[8]==UOS_SYS_UDP_CLOSE) { return udp_close(p->owner,a); }
    if (c>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
    uint64_t hz=timer_frequency(),now=timer_ticks();
    if (f->x[8]==UOS_SYS_UDP_SEND) {
        if (!user_range(p,b,(size_t)c,false)) { return UOS_EFAULT; }
        unsigned char buffer[UOS_UDP_MAX_BYTES];
        user_copy(p,b,buffer,(size_t)c,false);
        int64_t result=udp_send(p->owner,a,buffer,(size_t)c,ticks_ms(now,hz));
        zero(buffer,(size_t)c);return result;
    }
    if (timeout>UOS_UDP_MAX_WAIT_MS || (timeout && (!hz || hz>(UINT64_MAX-999)/UOS_UDP_MAX_WAIT_MS))) { return UOS_ERROR; }
    int64_t result=udp_read_to_user(p,a,b,(size_t)c);
    if (result==UOS_EAGAIN && timeout) {
        if (!wait_arm(p,UDP_WAIT,now+(hz*timeout+999)/1000)) { return UOS_ERROR; }
        p->udp_handle=a;p->udp_address=b;p->udp_capacity=(size_t)c;
    }
    return result;
}
static int64_t tcp_call(struct process *p,struct exception_frame *f)
{
    uint64_t handle=f->x[0],address=f->x[1],bytes=f->x[2],call=f->x[8];
    if (call!=UOS_SYS_TCP_LISTEN && call!=UOS_SYS_TCP_OPEN && numbered_socket_token(p,handle,false)) {
        return UOS_EBADF;
    }
    if (call==UOS_SYS_TCP_STATUS) { return tcp_status(p->owner,handle); }
    if (call==UOS_SYS_TCP_SHUTDOWN) { return tcp_shutdown_write(p->owner,handle); }
    if (call==UOS_SYS_TCP_LISTEN) { return handle && handle<=65535 ? tcp_listen(p->owner,(uint16_t)handle) : UOS_ERROR; }
    if (call==UOS_SYS_TCP_ACCEPT) { return tcp_accept(p->owner,handle); }
    if (call==UOS_SYS_TCP_OPEN) {
        struct uos_tcp_peer peer;
        if (!user_range(p,handle,sizeof(peer),false)) { return UOS_EFAULT; }
        user_copy(p,handle,&peer,sizeof(peer),false);return tcp_open(p->owner,&peer,ticks_ms(timer_ticks(),timer_frequency()));
    }
    if (call==UOS_SYS_TCP_CLOSE) { return tcp_close(p->owner,handle,ticks_ms(timer_ticks(),timer_frequency())); }
    if (bytes>UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
    bool reading=call==UOS_SYS_TCP_READ;
    if (!user_range(p,address,(size_t)bytes,reading)) { return UOS_EFAULT; }
    unsigned char data[UOS_TCP_MAX_BYTES];
    if (!reading) { user_copy(p,address,data,(size_t)bytes,false); }
    int64_t r=reading ? tcp_read(p->owner,handle,data,(size_t)bytes) : tcp_write(p->owner,handle,data,(size_t)bytes);
    if (reading && r>0) { user_copy(p,address,data,(size_t)r,true); }
    zero(data,reading ? (r>0 ? (size_t)r : 0) : (size_t)bytes);return r;
}
static int64_t net_stats(struct process *p,uint64_t output,uint64_t bytes)
{
    struct uos_net_stats snapshot={.version=UOS_NET_STATS_VERSION};
    if (bytes!=sizeof(snapshot)) { return UOS_ERROR; }
    if (!user_range(p,output,sizeof(snapshot),true)) { return UOS_EFAULT; }
    tcp_stats(&snapshot.tcp);
    udp_stats(&snapshot.udp);
    user_copy(p,output,&snapshot,sizeof(snapshot),true);
    return 0;
}
static int64_t firewall_call(struct process *p,uint64_t op,uint64_t a,uint64_t b)
{
    if (p->uid || !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    struct uos_firewall_rule rule;
    switch (op) {
    case UOS_FW_ADD:
        if (!user_range(p,a,sizeof(rule),false)) { return UOS_EFAULT; }
        user_copy(p,a,&rule,sizeof(rule),false);
        return firewall_add(&rule) ? 0 : UOS_ERROR;
    case UOS_FW_REMOVE:return a<=UOS_FW_MAX && firewall_remove((unsigned)a) ? 0 : UOS_ENOENT;
    case UOS_FW_POLICY:return a<=UOS_FW_OUT && b<=1 && firewall_policy((unsigned)a,b!=0) ? 0 : UOS_ERROR;
    case UOS_FW_CLEAR:firewall_clear();return 0;
    case UOS_FW_INFO: {
        struct uos_firewall_info info;
        if (!user_range(p,a,sizeof(info),true)) { return UOS_EFAULT; }
        firewall_info(&info);user_copy(p,a,&info,sizeof(info),true);return 0;
    }
    case UOS_FW_GET:
        if (a>UOS_FW_MAX || !firewall_get((unsigned)a,&rule)) { return UOS_ENOENT; }
        if (!user_range(p,b,sizeof(rule),true)) { return UOS_EFAULT; }
        user_copy(p,b,&rule,sizeof(rule),true);return 0;
    default:return UOS_ERROR;
    }
}
static int64_t socket_info(struct process *p,uint64_t source,uint64_t handle,uint64_t output,uint64_t bytes)
{
    struct uos_socket_info snapshot;
    if ((source!=UOS_EVENT_TCP && source!=UOS_EVENT_UDP) || bytes!=sizeof(snapshot)) { return UOS_ERROR; }
    if (numbered_socket_token(p,handle,source==UOS_EVENT_UDP)) { return UOS_EBADF; }
    if (!user_range(p,output,sizeof(snapshot),true)) { return UOS_EFAULT; }
    int64_t result=source==UOS_EVENT_TCP ? tcp_socket_info(p->owner,handle,&snapshot) :
                                        udp_socket_info(p->owner,handle,&snapshot);
    if (!result) { user_copy(p,output,&snapshot,sizeof(snapshot),true); }
    return result;
}
static int64_t file_error(enum fs_result result,bool extended)
{
    if (extended && result==FS_BAD_HANDLE) { return UOS_EBADF; }
    if (extended && result==FS_BUSY) { return UOS_EBUSY; }
    return UOS_ERROR;
}

_Static_assert((int)UOS_EXCL==(int)KFILE_EXCL && (int)UOS_APPEND==(int)KFILE_APPEND &&
               (int)UOS_CLOEXEC==(int)KFILE_CLOEXEC && (int)UOS_FD_MAX==(int)KFILE_LIMIT,"file handle ABI");
static int64_t descriptor_call(struct process *p,struct exception_frame *f)
{
    uint64_t handle=f->x[0],arg=f->x[1],value=f->x[2];
    if (f->x[8]==UOS_SYS_FD_LIST) {
        if (!user_range(p,handle,sizeof(struct uos_fd_table),true)) { return UOS_EFAULT; }
        struct kfile_entry entries[KFILE_LIMIT];
        struct uos_fd_table out={0};
        out.count=(uint32_t)kfile_list_owner(p->owner,p->stdin_handle,p->stdout_handle,entries);
        for (unsigned i=0;i<out.count;++i) {
            const struct kfile_entry *e=&entries[i];
            out.entries[i]=(struct uos_fd_entry){e->token,e->status.bytes,e->status.offset,e->status.flags,e->descriptor_flags};
        }
        user_copy(p,handle,&out,sizeof(out),true);
        return 0;
    }
    if (handle==p->stdin_handle || handle==p->stdout_handle) { return UOS_EBADF; }
    if (f->x[8]==UOS_SYS_FD_DUP) {
        if (arg>(UOS_READ|UOS_WRITE) || (value && value!=UOS_CLOEXEC)) { return UOS_ERROR; }
        uint64_t duplicate;
        enum fs_result r=kfile_dup(p->owner,handle,(unsigned)arg,(unsigned)value,&duplicate);
        if (r==FS_NO_HANDLES) { return UOS_ENOSPC; }
        return r==FS_OK ? (int64_t)duplicate : file_error(r,true);
    }
    if (value>1 || (arg!=UOS_CLOEXEC && arg!=UOS_APPEND)) { return UOS_ERROR; }
    enum fs_result r=arg==UOS_CLOEXEC ? kfile_set_cloexec(p->owner,handle,value!=0) :
                                         kfile_set_append(p->owner,handle,value!=0);
    return r==FS_OK ? 0 : file_error(r,true);
}
static int64_t numbered_error(enum fs_result r)
{
    switch (r) {
    case FS_BAD_HANDLE:return UOS_EBADF;
    case FS_NOT_FOUND:return UOS_ENOENT;
    case FS_EXISTS:return UOS_EEXIST;
    case FS_ACCESS:return UOS_EBADF;
    case FS_IS_DIR:return UOS_EISDIR;
    case FS_READ_ONLY:return UOS_EROFS;
    case FS_NO_HANDLES:return UOS_ENOSPC;
    case FS_BUSY:return UOS_EBUSY;
    case FS_NO_MEMORY:return UOS_ENOMEM;
    case FS_AGAIN:return UOS_EAGAIN;
    case FS_NOT_TTY:return UOS_ENOTTY;
    case FS_LOOP:return UOS_ELOOP;
    default:return UOS_ERROR;
    }
}
static unsigned numbered_free(const struct process *p)
{
    unsigned slot=0;
    while (slot<UOS_NUMBERED_FD_MAX && p->numbered[slot].kind) { ++slot; }
    return slot;
}
static int64_t numbered_install(struct process *p,unsigned slot,unsigned kind,int64_t token,unsigned flags)
{
    if (token<0) { return token; }
    p->numbered[slot]=(struct numbered_fd){.token=(uint64_t)token,.kind=(uint8_t)kind,.flags=(uint8_t)(flags&UOS_CLOEXEC)};
    return slot;
}
static int64_t numbered_install_object(struct process *p,unsigned slot,unsigned kind,int64_t token,uint64_t owner)
{
    if (token<0) { return token; }
    struct fd_reference *object=kmalloc(sizeof(*object));
    if (!object) { fd_object_close(owner,(uint64_t)token,kind);return UOS_ENOMEM; }
    *object=(struct fd_reference){owner,(uint64_t)token,kind,1};
    (void)numbered_install(p,slot,kind,token,0);
    p->numbered[slot].object=object;
    return slot;
}
static int64_t numbered_pair(struct process *p,uint64_t output,uint64_t flags,bool terminal)
{
    if (flags && flags!=UOS_CLOEXEC) { return UOS_ERROR; }
    if (!user_range(p,output,2*sizeof(int),true)) { return UOS_EFAULT; }
    int slots[2];unsigned count=0;
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX && count<2;++i) {
        if (!p->numbered[i].kind) { slots[count++]=(int)i; }
    }
    if (count<2) { return UOS_ENOSPC; }
    uint64_t tokens[2];
    int64_t result=terminal ? local_socket_pty(p->owner,tokens) : local_socket_pair(p->owner,tokens);
    if (result) { return result; }
    for (unsigned i=0;i<2;++i) {
        (void)numbered_install(p,(unsigned)slots[i],FD_LOCAL,(int64_t)tokens[i],(unsigned)flags);
        p->numbered[slots[i]].flags|=terminal ? NUMBERED_PTY : NUMBERED_PIPE|(i ? NUMBERED_NO_READ : NUMBERED_NO_WRITE);
    }
    user_copy(p,output,slots,sizeof(slots),true);return 0;
}
static int64_t numbered_open(struct process *p,uint64_t address,uint64_t bytes,uint64_t flags)
{
    if (!bytes || bytes>=RAMFS_PATH_MAX || flags>(UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC|UOS_EXCL|UOS_APPEND|UOS_CLOEXEC)) {
        return UOS_ERROR;
    }
    if (!user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    char path[RAMFS_PATH_MAX];
    user_copy(p,address,path,(size_t)bytes,false);
    for (size_t i=0;i<bytes;++i) { if (!path[i]) { return UOS_ERROR; } }
    path[bytes]=0;
    unsigned slot=numbered_free(p);
    if (slot==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner=numbered_owner(p->owner);
    char resolved[RAMFS_PATH_MAX];
    bool directory;
    if (vfs_resolve_in(process_root(p),p->cwd,path,resolved,&directory,true)==FS_OK && !directory &&
        net_equal((const uint8_t *)resolved,(const uint8_t *)"/dev/ptmx",sizeof("/dev/ptmx"))) {
        if ((flags&~UOS_CLOEXEC)!=(UOS_READ|UOS_WRITE)) { return UOS_EACCES; }
        int64_t result=numbered_install(p,slot,FD_LOCAL,local_socket_ptmx(owner),(unsigned)flags);
        if (result>=0) { p->numbered[slot].flags|=NUMBERED_PTY; }
        return result;
    }
    if ((flags&UOS_WRITE) && !(p->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    uint64_t token;
    enum fs_result r=kfile_open_in(owner,process_root(p),p->cwd,path,(unsigned)flags&~UOS_CLOEXEC,&token);
    if (r!=FS_OK) { return r==FS_ACCESS ? UOS_EACCES : numbered_error(r); }
    return numbered_install(p,slot,FD_FILE,(int64_t)token,(unsigned)flags);
}
static int64_t numbered_object_open(struct process *p,uint64_t operation,uint64_t arg,uint64_t bytes,uint64_t pid)
{
    if (operation>=UOS_NFD_UDP_OPEN && operation<=UOS_NFD_TCP_ACCEPT &&
        !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    unsigned slot=numbered_free(p);
    if (slot==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
    uint64_t owner=numbered_owner(p->owner);
    switch (operation) {
    case UOS_NFD_SOCKET:
        if (arg!=UOS_AF_UNIX || bytes>UINT32_MAX || (pid && pid!=UOS_CLOEXEC)) { return UOS_ERROR; }
        return numbered_install(p,slot,FD_LOCAL,local_socket_open_in(p->owner,(unsigned)bytes,p->namespaces.ipc),(unsigned)pid);
    case UOS_NFD_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_LOCAL) { return UOS_EBADF; }
        return numbered_install(p,slot,FD_LOCAL,local_socket_accept(p->numbered[arg].token),0);
    case UOS_NFD_UDP_OPEN: {
        struct uos_udp_peer peer;
        if (!user_range(p,arg,sizeof(peer),false)) { return UOS_EFAULT; }
        user_copy(p,arg,&peer,sizeof(peer),false);
        return numbered_install_object(p,slot,FD_UDP,udp_open(owner,&peer),owner);
    }
    case UOS_NFD_TCP_OPEN: {
        struct uos_tcp_peer peer;
        if (!user_range(p,arg,sizeof(peer),false)) { return UOS_EFAULT; }
        user_copy(p,arg,&peer,sizeof(peer),false);
        return numbered_install_object(p,slot,FD_TCP,tcp_open(owner,&peer,ticks_ms(timer_ticks(),timer_frequency())),owner);
    }
    case UOS_NFD_TCP_LISTEN:
        if (!arg || arg>65535) { return UOS_ERROR; }
        return numbered_install_object(p,slot,FD_TCP_LISTENER,tcp_listen(owner,(uint16_t)arg),owner);
    case UOS_NFD_TCP_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_TCP_LISTENER) { return UOS_EBADF; }
        owner=fd_owner(p,p->numbered[arg]);
        return numbered_install_object(p,slot,FD_TCP,tcp_accept(owner,p->numbered[arg].token),owner);
    case UOS_NFD_TIMER_OPEN:
        return numbered_install_object(p,slot,FD_TIMER,user_timer_open(owner),owner);
    case UOS_NFD_PORT_LISTEN:case UOS_NFD_PORT_CONNECT: {
        bool listen=operation==UOS_NFD_PORT_LISTEN;
        return numbered_install(p,slot,listen ? FD_IPC_LISTENER : FD_IPC_CHANNEL,ipc_open(p,arg,bytes,pid,listen),0);
    }
    case UOS_NFD_PORT_ACCEPT:
        if (arg>=UOS_NUMBERED_FD_MAX || p->numbered[arg].kind!=FD_IPC_LISTENER) { return UOS_EBADF; }
        return numbered_install(p,slot,FD_IPC_CHANNEL,ipc_accept(p,p->numbered[arg].token),0);
    default:return UOS_ERROR;
    }
}
static int64_t local_name_call(struct process *p,uint64_t token,uint64_t address,uint64_t bytes,bool bind)
{
    char name[UOS_LOCAL_NAME_MAX+1];
    if (!bytes || bytes>UOS_LOCAL_NAME_MAX) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
    user_copy(p,address,name,(size_t)bytes,false);
    for (unsigned i=0;i<bytes;++i) { if (!name[i]) { return UOS_ERROR; } }
    name[bytes]=0;
    return bind ? local_socket_bind(token,name) : local_socket_connect(token,name);
}
struct descriptor_control {
    struct local_control local;
    unsigned count;
    struct { struct numbered_fd fd;unsigned rights; } entries[UOS_LOCAL_RIGHTS_MAX];
};

static void discard_control(struct local_control *local)
{
    struct descriptor_control *control=(struct descriptor_control *)local;
    for (unsigned i=0;i<control->count;++i) {
        struct numbered_fd fd=control->entries[i].fd;
        if (fd.kind==FD_FILE) { (void)kfile_close(LOCAL_FILE_ESCROW,fd.token); }
        if (fd.object) { fd_reference_put(fd.object); }
    }
    (void)kfree(control);
}

int64_t process_send_file(uint64_t socket,struct local_packet *reply,uint64_t owner,uint64_t file)
{
    struct descriptor_control *control=kcalloc(1,sizeof(*control));
    if (!control) { return UOS_ENOMEM; }
    control->local.dispose=discard_control;
    uint64_t token;
    enum fs_result result=kfile_dup_to(owner,file,LOCAL_FILE_ESCROW,KFILE_READ,0,&token);
    if (result!=FS_OK) { discard_control(&control->local);return numbered_error(result); }
    control->count=1;
    control->local.files=1;
    control->entries[0].fd=(struct numbered_fd){.kind=FD_FILE,.flags=UOS_CLOEXEC,.token=token};
    control->entries[0].rights=UOS_READ;
    struct local_packet packet=*reply;
    packet.control=&control->local;
    int64_t sent=local_socket_send(socket,&packet);
    if (sent<0) { discard_control(&control->local); }
    return sent;
}

static int64_t export_descriptor(struct process *p,struct descriptor_control *control,struct uos_local_right input)
{
    if (input.fd<0 || input.fd>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[input.fd];
    uint64_t owner,file=descriptor_file(p,fd,&owner);
    unsigned rights=input.rights;
    if (file) {
        struct kfile_status status;
        if (kfile_stat(owner,file,&status)!=FS_OK) { return UOS_EBADF; }
        unsigned permitted=status.flags&(KFILE_READ|KFILE_WRITE);
        if (!rights) { rights=permitted; }
        if (!rights || (rights&~permitted) || !can_pass_file(p,rights)) { return UOS_EACCES; }
        fd=(struct numbered_fd){.kind=FD_FILE};
        enum fs_result result=kfile_dup_to(owner,file,LOCAL_FILE_ESCROW,rights,0,&fd.token);
        if (result!=FS_OK) { return numbered_error(result); }
        ++control->local.files;
    } else {
        if (!fd.object && fd.kind!=FD_LOCAL) { return UOS_EBADF; }
        if (rights) { return UOS_ERROR; }
        if (!(p->permissions&UOS_ALLOW_FD_PASS)) { return UOS_EACCES; }
        if (fd.object && !fd_reference_get(fd.object)) { return UOS_ENOSPC; }
        if (fd.kind==FD_LOCAL) { control->local.sockets[control->local.targets++]=fd.token; }
    }
    fd.flags|=UOS_CLOEXEC;
    control->entries[control->count].fd=fd;
    control->entries[control->count++].rights=rights;
    return 0;
}

static int64_t local_sendmsg(struct process *p,uint64_t token,const struct uos_local_msgvec *vec)
{
    const struct uos_local_message *msg=&vec->message;
    if (msg->flags || msg->name[UOS_LOCAL_NAME_MAX]) { return UOS_ERROR; }
    if (msg->bytes>UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    if (!user_range(p,msg->data,msg->bytes,false)) { return UOS_EFAULT; }
    unsigned char bytes[UOS_LOCAL_MSG_MAX];
    user_copy(p,msg->data,bytes,msg->bytes,false);
    struct local_packet packet={.data=bytes,.name=msg->name,.bytes=msg->bytes,
        .desktop_clipboard=desktop_session && process_desktop_client(p->owner)};
    if (vec->count) {
        struct descriptor_control *control=kcalloc(1,sizeof(*control));
        if (!control) { return UOS_ENOMEM; }
        control->local.dispose=discard_control;
        for (unsigned i=0;i<vec->count;++i) {
            int64_t result=export_descriptor(p,control,vec->entries[i]);
            if (result) { discard_control(&control->local);return result; }
        }
        packet.control=&control->local;
    }
    int64_t result=local_socket_send(token,&packet);
    if (result<0 && packet.control) { discard_control(packet.control); }
    return result;
}

static int64_t import_control(struct process *p,struct descriptor_control *control,struct uos_local_msgvec *vec)
{
    unsigned count=control ? control->count : 0;
    unsigned wanted=count;
    unsigned slots[UOS_LOCAL_RIGHTS_MAX],available=0;
    bool discard=(vec->message.flags&UOS_MSG_DISCARD_RIGHTS)!=0;
    bool inherit=(vec->message.flags&UOS_MSG_INHERIT_RIGHTS)!=0;
    if (!discard && count>vec->count) { return UOS_ENOSPC; }
    if (count>vec->count) { count=vec->count; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX && available<count;++i) {
        if (!p->numbered[i].kind) { slots[available++]=i; }
    }
    if (!discard && available<count) { return UOS_ENOSPC; }
    count=available;
    for (unsigned i=0;i<count;++i) {
        unsigned kind=control->entries[i].fd.kind;
        if ((numbered_socket(kind) && !(p->permissions&UOS_ALLOW_NETWORK)) ||
            (kind==FD_FILE && (control->entries[i].rights&UOS_WRITE) && !(p->permissions&UOS_ALLOW_FILE_WRITE))) {
            return UOS_EACCES;
        }
    }
    uint64_t owner=numbered_owner(p->owner);
    unsigned prepared=0;
    for (;prepared<count;++prepared) {
        struct numbered_fd fd=control->entries[prepared].fd;
        if ((fd.kind==FD_FILE && kfile_receive(LOCAL_FILE_ESCROW,fd.token,owner)!=FS_OK) ||
            (fd.kind==FD_LOCAL && !local_socket_retain(fd.token))) { break; }
    }
    if (prepared!=count) {
        while (prepared) {
            struct numbered_fd fd=control->entries[--prepared].fd;
            if (fd.kind==FD_FILE) { (void)kfile_receive(owner,fd.token,LOCAL_FILE_ESCROW); }
            if (fd.kind==FD_LOCAL) { local_socket_close(fd.token); }
        }
        return UOS_EBADF;
    }
    vec->count=count;
    vec->message.flags=count<wanted ? UOS_MSG_CTRUNC : 0;
    for (unsigned i=0;i<count;++i) {
        p->numbered[slots[i]]=control->entries[i].fd;
        if (inherit) { p->numbered[slots[i]].flags=(p->numbered[slots[i]].flags&~UOS_CLOEXEC)|NUMBERED_INHERIT; }
        vec->entries[i]=(struct uos_local_right){(int32_t)slots[i],control->entries[i].rights};
        control->entries[i].fd=(struct numbered_fd){0};
    }
    return 0;
}

static int64_t local_recvmsg(struct process *p,uint64_t token,uint64_t address,struct uos_local_msgvec *vec,bool vector)
{
    struct uos_local_message *msg=&vec->message;
    if ((msg->flags&~(vector ? UOS_MSG_DISCARD_RIGHTS|UOS_MSG_INHERIT_RIGHTS : 0u)) ||
        msg->bytes>UOS_LOCAL_MSG_MAX) { return UOS_ERROR; }
    struct local_packet packet;
    int64_t result=local_socket_peek(token,&packet);
    if (result<=0) { return result; }
    unsigned bytes=msg->bytes<packet.bytes ? msg->bytes : packet.bytes;
    if (!bytes && packet.bytes && !packet.datagram) { return UOS_EMSGSIZE; }
    if (!user_range(p,msg->data,bytes,true)) { return UOS_EFAULT; }
    result=import_control(p,(struct descriptor_control *)packet.control,vec);
    if (result) { return result; }
    msg->fd=!vector && vec->count ? vec->entries[0].fd : -1;
    msg->rights=!vector && vec->count ? vec->entries[0].rights : 0;
    msg->bytes=bytes;
    if (packet.datagram && bytes<packet.bytes) { msg->flags|=UOS_MSG_TRUNC; }
    copy(msg->name,packet.name,sizeof(msg->name));
    user_copy(p,msg->data,(void *)packet.data,bytes,true);
    user_copy(p,address,vec,vector ? sizeof(*vec) : sizeof(*msg),true);
    local_socket_consume(token,bytes);
    return bytes;
}
static int64_t numbered_control(struct process *p,const struct exception_frame *f)
{
    uint64_t operation=f->x[0],slot=f->x[1],arg=f->x[2],flags=f->x[3];
    if (operation==UOS_NFD_WATCH) {
        if (!arg || arg>=RAMFS_PATH_MAX || flags>UINT32_MAX) { return UOS_ERROR; }
        if (!user_range(p,slot,(size_t)arg,false)) { return UOS_EFAULT; }
        unsigned fd=numbered_free(p);
        if (fd==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
        char path[RAMFS_PATH_MAX];
        user_copy(p,slot,path,(size_t)arg,false);path[arg]=0;
        if (length(path)!=arg) { return UOS_ERROR; }
        struct fs_watch *watch;
        enum fs_result r=vfs_watch_open_in(process_root(p),p->cwd,path,(unsigned)flags,&watch);
        if (r!=FS_OK) { return numbered_error(r); }
        int64_t result=numbered_install_object(p,fd,FD_WATCH,(intptr_t)watch,p->owner);
        if (result>=0) { p->numbered[fd].flags=UOS_CLOEXEC; }
        return result;
    }
    if (operation==UOS_NFD_OPEN || operation==UOS_NFD_OPEN_MODE) { return numbered_open(p,slot,arg,flags); }
    if (operation==UOS_NFD_PIPE || operation==UOS_NFD_PTY) { return numbered_pair(p,slot,arg,operation==UOS_NFD_PTY); }
    if ((operation>=UOS_NFD_UDP_OPEN && operation<=UOS_NFD_TCP_ACCEPT) || operation==UOS_NFD_TIMER_OPEN ||
        (operation>=UOS_NFD_PORT_LISTEN && operation<=UOS_NFD_PORT_ACCEPT) ||
        operation==UOS_NFD_SOCKET || operation==UOS_NFD_ACCEPT) {
        return numbered_object_open(p,operation,slot,arg,flags);
    }
    if (slot>=UOS_NUMBERED_FD_MAX || !p->numbered[slot].kind) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[slot];
    if (operation==UOS_NFD_SYNC) {
        if (arg || flags) { return UOS_ERROR; }
        uint64_t owner,handle=descriptor_file(p,fd,&owner);
        if (!handle) { return UOS_EBADF; }
        enum fs_result result=kfile_sync(owner,handle);
        return result==FS_OK ? 0 : numbered_error(result);
    }
    if (operation==UOS_NFD_LOCK) {
        if (fd.kind!=FD_FILE) { return UOS_EBADF; }
        struct uos_file_lock lock;
        if (!user_range(p,arg,sizeof(lock),false)) { return UOS_EFAULT; }
        user_copy(p,arg,&lock,sizeof(lock),false);
        uint64_t owner=numbered_owner(p->owner);
        int64_t result=kfile_lock_begin(owner,fd.token,&lock);
        if (result!=UOS_EAGAIN || !lock.timeout_ms) { return result; }
        if (!wait_arm(p,FILE_LOCK_WAIT,wait_until(lock.timeout_ms))) {
            kfile_lock_cancel(owner);return UOS_ERROR;
        }
        return 0;
    }
    if (operation==UOS_NFD_IOCTL) {
        if (fd.kind==FD_LOCAL) {
            struct uos_tty_size size;
            if (arg==UOS_IOCTL_PTY_PEER && !f->x[4]) {
                unsigned peer=numbered_free(p);
                if (peer==UOS_NUMBERED_FD_MAX) { return UOS_ENOSPC; }
                int64_t result=numbered_install(p,peer,FD_LOCAL,local_socket_pty_peer(fd.token,true),UOS_CLOEXEC);
                if (result>=0) { p->numbered[peer].flags|=NUMBERED_PTY; }
                return result;
            }
            if (arg==UOS_IOCTL_TTY_MODE && !flags && !f->x[4]) { return local_socket_pty_mode(fd.token,0,false); }
            if (arg==UOS_IOCTL_TTY_SET_MODE && flags<=UOS_TTY_DEFAULT && !f->x[4]) {
                return local_socket_pty_mode(fd.token,(unsigned)flags,true);
            }
            if (arg==UOS_IOCTL_PTY_EOF && !f->x[4]) { return local_socket_pty_ioctl(fd.token,(unsigned)arg,NULL); }
            if ((arg!=UOS_IOCTL_TTY_SIZE && arg!=UOS_IOCTL_PTY_RESIZE) || f->x[4]!=sizeof(size)) { return UOS_ENOTTY; }
            bool read=arg==UOS_IOCTL_TTY_SIZE;
            if (!user_range(p,flags,sizeof(size),read)) { return UOS_EFAULT; }
            if (!read) { user_copy(p,flags,&size,sizeof(size),false); }
            int64_t result=local_socket_pty_ioctl(fd.token,(unsigned)arg,&size);
            if (read && !result) { user_copy(p,flags,&size,sizeof(size),true); }
            if (!read && !result) { pty_notify(fd.token); }
            return result;
        }
        if (fd.kind!=FD_FILE || arg>UINT32_MAX) { return UOS_ENOTTY; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (arg>=UOS_IOCTL_TUN_ATTACH && arg<=UOS_IOCTL_TUN_WRITE) {
            union { struct uos_tun_io packet;struct uos_tun_config config; } data;
            size_t bytes=arg==UOS_IOCTL_TUN_ATTACH ? sizeof(data.config) :
                arg==UOS_IOCTL_TUN_DETACH ? 0 : sizeof(data.packet);
            if (f->x[4]!=bytes || (bytes && !user_range(p,flags,bytes,arg==UOS_IOCTL_TUN_READ))) { return UOS_EFAULT; }
            zero(&data,sizeof(data));
            if (bytes && arg!=UOS_IOCTL_TUN_READ) { user_copy(p,flags,&data,bytes,false); }
            enum fs_result r=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,&data,bytes);
            if (r!=FS_OK) { return numbered_error(r); }
            if (arg==UOS_IOCTL_TUN_READ) { user_copy(p,flags,&data,bytes,true); }
            return 0;
        }
        if (arg==UOS_IOCTL_HV) {
            struct uos_hv_call io;
            if (f->x[4]!=sizeof(io) || !user_range(p,flags,sizeof(io),true)) { return UOS_EFAULT; }
            user_copy(p,flags,&io,sizeof(io),false);
            uint64_t source_slot=io.a;
            if (io.op==HV_LOAD_SEGMENT) {
                if (source_slot>=UOS_NUMBERED_FD_MAX || p->numbered[source_slot].kind!=FD_FILE) { return UOS_EBADF; }
                io.a=p->numbered[source_slot].token;
            }
            enum fs_result r=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,&io,sizeof(io));
            if (r!=FS_OK) { return numbered_error(r); }
            if (io.op==HV_LOAD_SEGMENT) { io.a=source_slot; }
            user_copy(p,flags,&io,sizeof(io),true);return 0;
        }
#endif
        if (arg>=UOS_IOCTL_FUSE_MOUNT && arg<=UOS_IOCTL_FUSE_UNMOUNT) {
            struct uos_fuse_message message;
            bool fetch=arg==UOS_IOCTL_FUSE_NEXT,reply=arg==UOS_IOCTL_FUSE_REPLY;
            size_t bytes=fetch || reply ? sizeof(message) : 0;
            if (f->x[4]!=bytes || (bytes && !user_range(p,flags,bytes,fetch))) { return UOS_EFAULT; }
            if (reply) { user_copy(p,flags,&message,bytes,false); }
            enum fs_result r=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,&message,bytes);
            if (r!=FS_OK) { return numbered_error(r); }
            if (fetch) { user_copy(p,flags,&message,bytes,true); }
            return 0;
        }
        if (arg==UOS_IOCTL_CANVAS_REGION) {
            struct canvas_region region;
            if (f->x[4]!=sizeof(region) || !user_range(p,flags,sizeof(region),false)) { return UOS_EFAULT; }
            user_copy(p,flags,&region,sizeof(region),false);
            enum fs_result result=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,&region,sizeof(region));
            return result==FS_OK ? 0 : numbered_error(result);
        }
        if (arg==UOS_IOCTL_AUDIO_CAPTURE) {
            uint32_t enable=0;
            if (f->x[4]!=sizeof(enable) || !user_range(p,flags,sizeof(enable),false)) { return UOS_EFAULT; }
            user_copy(p,flags,&enable,sizeof(enable),false);
            enum fs_result r=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,&enable,sizeof(enable));
            return r==FS_OK ? 0 : numbered_error(r);
        }
        if (f->x[4]>sizeof(struct uos_audio_info)) { return UOS_ENOTTY; }
        size_t bytes=(size_t)f->x[4];
        if (!user_range(p,flags,bytes,true)) { return UOS_EFAULT; }
        uint64_t data[(sizeof(struct uos_audio_info)+sizeof(uint64_t)-1)/sizeof(uint64_t)]={0};
        enum fs_result r=kfile_ioctl(numbered_owner(p->owner),fd.token,(unsigned)arg,data,bytes);
        if (r!=FS_OK) { return numbered_error(r); }
        user_copy(p,flags,data,bytes,true);return 0;
    }
    switch (operation) {
    case UOS_NFD_BIND:case UOS_NFD_CONNECT:
        return fd.kind==FD_LOCAL ? local_name_call(p,fd.token,arg,flags,operation==UOS_NFD_BIND) : UOS_EBADF;
    case UOS_NFD_LISTEN:
        return fd.kind==FD_LOCAL && arg<=UINT32_MAX ? local_socket_listen(fd.token,(unsigned)arg) : UOS_EBADF;
    case UOS_NFD_SENDMSG:case UOS_NFD_RECVMSG: {
        if (fd.kind!=FD_LOCAL || (fd.flags&NUMBERED_PIPE)) { return UOS_EBADF; }
        bool receive=operation==UOS_NFD_RECVMSG;
        if (flags>UOS_LOCAL_MSG_VECTOR) { return UOS_ERROR; }
        bool vector=flags==UOS_LOCAL_MSG_VECTOR;
        struct uos_local_msgvec message={0};
        size_t size=vector ? sizeof(message) : sizeof(message.message);
        if (!user_range(p,arg,size,receive)) { return UOS_EFAULT; }
        user_copy(p,arg,&message,size,false);
        if (vector) {
            if (message.count>UOS_LOCAL_RIGHTS_MAX || message.reserved ||
                message.message.fd!=-1 || message.message.rights) { return UOS_ERROR; }
        } else if (!receive) {
            if (message.message.fd < -1 || (message.message.fd==-1 && message.message.rights)) { return UOS_ERROR; }
            if (message.message.fd>=0) {
                message.count=1;
                message.entries[0]=(struct uos_local_right){message.message.fd,message.message.rights};
            }
        } else { message.count=1; }
        return receive ? local_recvmsg(p,fd.token,arg,&message,vector) : local_sendmsg(p,fd.token,&message);
    }
    case UOS_NFD_CHANNEL_SEND:case UOS_NFD_CHANNEL_RECV:
        if (fd.kind!=FD_IPC_CHANNEL) { return UOS_EBADF; }
        return ipc_message_call(p,operation==UOS_NFD_CHANNEL_SEND,fd.token,0,arg,flags);
    case UOS_NFD_TCP_SHUTDOWN:
        if (fd.kind!=FD_TCP) { return UOS_EBADF; }
        return p->permissions&UOS_ALLOW_NETWORK ? tcp_shutdown_write(fd_owner(p,fd),fd.token) : UOS_EACCES;
    case UOS_NFD_TIMER_ARM_US:case UOS_NFD_TIMER_DISARM: {
        if (fd.kind!=FD_TIMER) { return UOS_EBADF; }
        uint64_t now=ticks_us(timer_ticks(),timer_frequency());
        user_timers_expire(now,timer_signal);
        uint64_t owner=fd_owner(p,fd);
        return operation==UOS_NFD_TIMER_ARM_US ? user_timer_arm(owner,fd.token,now,arg,flags,false) :
            user_timer_disarm(owner,fd.token);
    }
    case UOS_NFD_CLOSE:numbered_close(p,(unsigned)slot);return 0;
    case UOS_NFD_DUP2:
        if (arg>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
        if (flags && flags!=UOS_CLOEXEC) { return UOS_ERROR; }
        if (slot!=arg) {
            if ((fd.object && !fd_reference_get(fd.object)) ||
                (fd.kind==FD_LOCAL && !local_socket_retain(fd.token))) { return UOS_ENOSPC; }
            numbered_close(p,(unsigned)arg);
            fd.flags=(fd.flags&~UOS_CLOEXEC)|(uint8_t)flags;p->numbered[arg]=fd;
        }
        return (int64_t)arg;
    case UOS_NFD_SEEK: {
        if (flags>UOS_SEEK_END) { return UOS_ERROR; }
        uint64_t owner,token=descriptor_file(p,fd,&owner);
        if (!token) { return UOS_ERROR; }
        uint32_t offset;
        enum fs_result r=kfile_seek(owner,token,(int64_t)arg,(enum kfile_whence)flags,&offset);
        return r==FS_OK ? (int64_t)offset : numbered_error(r);
    }
    default:return UOS_ERROR;
    }
}

static int64_t ipc_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                               bool reading,bool legacy)
{
    if (legacy && foreground_slot(p)>=SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    uint64_t token=fd.token;
    struct process *peer;
    int64_t result=ipc_target(p,0,token,&peer);
    if (result) { return result; }
    if (!reading) {
        if (bytes>UOS_IPC_BYTES) { return UOS_EMSGSIZE; }
        struct uos_message message={.bytes=(uint32_t)bytes};
        user_copy(p,address,message.data,bytes,false);
        result=ipc_enqueue(p,peer,&message,token);
        return result ? result : (int64_t)bytes;
    }
    unsigned i=ipc_entry_index(p,0,token);
    if (i==p->inbox_count) { return UOS_EAGAIN; }
    struct uos_message *message=&p->inbox[i].message;
    size_t count=message->bytes;
    if (message->handle || !count || bytes<count) { return UOS_EMSGSIZE; }
    user_copy(p,address,message->data,count,true);
    ipc_remove_entry(p,i);
    return (int64_t)count;
}
static int64_t socket_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                  bool reading,bool legacy)
{
    if (!(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    if (legacy && foreground_slot(p)>=SERVICE_SLOT_BASE && !reading) { return UOS_ENOTTY; }
    if (fd.kind==FD_TCP_LISTENER) { return UOS_EBADF; }
    if (fd.kind==FD_UDP && bytes>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
    unsigned char buffer[512];
    uint64_t owner=fd_owner(p,fd);
    if (reading) {
        int64_t result=fd.kind==FD_UDP ? udp_recv(owner,fd.token,buffer,bytes) :
            tcp_read(owner,fd.token,buffer,bytes);
        if (result>0) { user_copy(p,address,buffer,(size_t)result,true); }
        return result;
    }
    user_copy(p,address,buffer,bytes,false);
    return fd.kind==FD_UDP ? udp_send(owner,fd.token,buffer,bytes,ticks_ms(timer_ticks(),timer_frequency())) :
        tcp_write(owner,fd.token,buffer,bytes);
}
static int64_t timer_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                 bool reading,bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes<sizeof(uint64_t)) { return UOS_EMSGSIZE; }
    uint64_t count,now=ticks_us(timer_ticks(),timer_frequency());
    user_timers_expire(now,timer_signal);
    int64_t result=user_timer_read(fd_owner(p,fd),fd.token,now,&count);
    if (result) { return result; }
    user_copy(p,address,&count,sizeof(count),true);
    return sizeof(count);
}
static int64_t stream_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                  bool reading,bool legacy)
{
    if ((reading && (fd.kind==FD_OUTPUT || fd.kind==FD_CONSOLE)) || (!reading && fd.kind==FD_INPUT)) {
        return UOS_EBADF;
    }
    if (descriptor_pipe(p,fd.kind)) {
        if (!bytes) { return 0; }
        p->pipe_address=address;p->pipe_bytes=bytes;p->pipe_legacy=legacy;
        if (!reading) { user_copy(p,address,p->pipe_buffer,bytes,false); }
        bool blocked;
        int64_t result=pipe_transfer(p,reading,&blocked);
        if (blocked) {
            set_status(p,reading ? PIPE_READ_WAIT : PIPE_WRITE_WAIT);
            if (reading) { ++pipe_read_waits; }else { ++pipe_write_waits; }
        } else { p->pipe_bytes=0;zero(p->pipe_buffer,sizeof(p->pipe_buffer)); }
        return result;
    }
    unsigned char buffer[512];
    uint64_t owner,token=descriptor_file(p,fd,&owner);
    if (token) {
        if (!reading && !(p->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
        if (!reading) { user_copy(p,address,buffer,(size_t)bytes,false); }
        size_t count;
        enum fs_result r=reading ? kfile_read(owner,token,buffer,(size_t)bytes,&count) :
            kfile_write(owner,token,buffer,(size_t)bytes,&count);
        if (r!=FS_OK || (!reading && count!=bytes)) {
            if (legacy) { p->io_failed=true;return UOS_ERROR; }
            return numbered_error(r);
        }
        if (reading) { user_copy(p,address,buffer,count,true); }
        return (int64_t)count;
    }
    if (!reading) {
        if (foreground_slot(p)>=SERVICE_SLOT_BASE) { return UOS_ENOTTY; }
        user_copy(p,address,buffer,(size_t)bytes,false);
        tty_output(p,buffer,(size_t)bytes);
        return (int64_t)bytes;
    }
    if (legacy || !terminal_access(p)) { return UOS_ENOTTY; }
    if (!bytes) { return 0; }
    p->tty_stream=true;
    size_t count=tty_dequeue(p,buffer,(size_t)bytes);
    if (!count) { return UOS_EAGAIN; }
    user_copy(p,address,buffer,count,true);return (int64_t)count;
}
static unsigned local_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)p;(void)now;
    unsigned ready=local_socket_ready(fd.token);
    if (fd.flags&NUMBERED_NO_READ) { ready&=~UOS_EVENT_READ; }
    if (fd.flags&NUMBERED_NO_WRITE) { ready&=~UOS_EVENT_WRITE; }
    return ready;
}
static int64_t local_fd_transfer(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                                 bool reading,bool legacy)
{
    (void)legacy;
    if (fd.flags&(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE)) { return UOS_EBADF; }
    if (!bytes) { return 0; }
    if (reading) {
        struct local_packet packet;
        int64_t result=local_socket_peek(fd.token,&packet);
        if (result<=0) { return result; }
        unsigned copied=bytes<packet.bytes ? (unsigned)bytes : packet.bytes;
        user_copy(p,address,(void *)packet.data,copied,true);
        local_socket_consume(fd.token,copied);
        return copied;
    }
    unsigned char buffer[UOS_LOCAL_MSG_MAX];
    user_copy(p,address,buffer,bytes,false);
    int64_t result=local_socket_send(fd.token,&(struct local_packet){.data=buffer,.bytes=(unsigned)bytes});
    if (result>0 && (fd.flags&NUMBERED_PTY)) { pty_notify(fd.token); }
    return result;
}
static unsigned watch_fd_ready(struct process *p,struct numbered_fd fd,uint64_t now)
{
    (void)p;(void)now;
    return vfs_watch_ready((const void *)(uintptr_t)fd.token) ? UOS_EVENT_READ : 0;
}
static int64_t watch_fd_read(struct process *p,struct numbered_fd fd,uint64_t address,size_t bytes,
                             bool reading,bool legacy)
{
    (void)legacy;
    if (!reading) { return UOS_EBADF; }
    if (bytes<sizeof(struct uos_fs_event)) { return UOS_EMSGSIZE; }
    struct uos_fs_event event;
    if (!vfs_watch_read((void *)(uintptr_t)fd.token,&event)) { return UOS_EAGAIN; }
    if (process_root(p)) {
        char *paths[]={event.path,event.target};
        for (unsigned i=0;i<sizeof(paths)/sizeof(paths[0]);++i) {
            const char *view=visible_path(p,paths[i]);
            size_t n=length(view);
            copy(paths[i],view,n);
            zero(paths[i]+n,sizeof(event.path)-n);
        }
    }
    user_copy(p,address,&event,sizeof(event),true);
    return sizeof(event);
}
static const struct descriptor_ops fd_ops[FD_KIND_COUNT]={
    [FD_FILE]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_INPUT]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_OUTPUT]={stream_fd_transfer,stream_fd_ready,stream_fd_close},
    [FD_CONSOLE]={stream_fd_transfer,stream_fd_ready,NULL},
    [FD_UDP]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TCP]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TCP_LISTENER]={socket_fd_transfer,socket_fd_ready,NULL},
    [FD_TIMER]={timer_fd_transfer,timer_fd_ready,NULL},
    [FD_IPC_LISTENER]={NULL,ipc_fd_ready,ipc_fd_close},
    [FD_IPC_CHANNEL]={ipc_fd_transfer,ipc_fd_ready,ipc_fd_close},
    [FD_LOCAL]={local_fd_transfer,local_fd_ready,NULL},
    [FD_WATCH]={watch_fd_read,watch_fd_ready,NULL}
};
static int64_t descriptor_transfer(struct process *p,uint64_t slot,uint64_t address,uint64_t bytes,
                                   bool reading,bool legacy)
{
    if (slot>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[slot];
    size_t limit=fd.kind==FD_WATCH ? sizeof(struct uos_fs_event) : sizeof(p->pipe_buffer);
    if (bytes>limit) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,reading)) { return UOS_EFAULT; }
    const struct descriptor_ops *ops=&fd_ops[fd.kind];
    return ops->transfer ? ops->transfer(p,fd,address,(size_t)bytes,reading,legacy) : UOS_EBADF;
}
static int64_t timer_call(struct process *p,const struct exception_frame *f)
{
    uint64_t operation=f->x[0],token=f->x[1],argument=f->x[2];
    uint64_t now=ticks_us(timer_ticks(),timer_frequency());
    user_timers_expire(now,timer_signal);
    if (operation!=UOS_TIMER_OPEN && numbered_timer_token(p,token)) { return UOS_EBADF; }
    switch (operation) {
    case UOS_TIMER_OPEN:return user_timer_open(p->owner);
    case UOS_TIMER_CLOSE:return user_timer_close(p->owner,token);
    case UOS_TIMER_DISARM:return user_timer_disarm(p->owner,token);
    case UOS_TIMER_NOTIFY:return argument<=1 ? user_timer_notify(p->owner,token,argument!=0) : UOS_ERROR;
    case UOS_TIMER_ARM_REL:case UOS_TIMER_ARM_ABS:
        if (argument>UINT64_MAX/1000 || f->x[3]>UOS_TIMER_MAX_MS) { return UOS_ERROR; }
        return user_timer_arm(p->owner,token,now-now%1000,argument*1000,f->x[3]*1000,
                              operation==UOS_TIMER_ARM_ABS);
    case UOS_TIMER_ARM_REL_US:case UOS_TIMER_ARM_ABS_US:
        return user_timer_arm(p->owner,token,now,argument,f->x[3],operation==UOS_TIMER_ARM_ABS_US);
    case UOS_TIMER_INFO:case UOS_TIMER_INFO_US: {
        struct uos_timer_info_us info;
        if (!user_range(p,argument,sizeof(info),true)) { return UOS_EFAULT; }
        int64_t status=user_timer_info(p->owner,token,now,&info);
        if (status) { return status; }
        if (operation==UOS_TIMER_INFO_US) { user_copy(p,argument,&info,sizeof(info),true); }
        else {
            struct uos_timer_info ms={info.deadline_us/1000+(info.deadline_us%1000!=0),
                                      info.interval_us/1000+(info.interval_us%1000!=0),info.pending};
            user_copy(p,argument,&ms,sizeof(ms),true);
        }
        return 0;
    }
    case UOS_TIMER_READ: {
        uint64_t count;
        if (!user_range(p,argument,sizeof(count),true)) { return UOS_EFAULT; }
        int64_t status=user_timer_read(p->owner,token,now,&count);
        if (!status) { user_copy(p,argument,&count,sizeof(count),true); }
        return status;
    }
    default:return UOS_ERROR;
    }
}

enum scalar_kind { SCALAR_TIME=1,SCALAR_PID=2,SCALAR_ARGC=4,SCALAR_POLICY=8,SCALAR_RCU=128 };

/* Only unconditional scalar reads belong here. Process mutations, user
 * pointers and child lookups go through the boot CPU after quiescence. */
static unsigned scalar_syscall(struct exception_frame *f,uint64_t pid,uint64_t tid,unsigned argc,unsigned permissions,uint64_t hz)
{
    if (f->vector!=8 || (f->esr>>26)!=0x15 || (f->esr&0xffff)) { return 0; }
    switch (f->x[8]) {
    case UOS_SYS_TIME_MS:
        f->x[0]=ticks_ms(timer_ticks(),hz ? hz : timer_frequency());return SCALAR_TIME;
    case UOS_SYS_TIME_US: {
        uint64_t count=timer_ticks(),frequency=hz ? hz : timer_frequency();
        if (!frequency || frequency>UINT32_MAX || count/frequency>=(uint64_t)INT64_MAX/1000000) {
            f->x[0]=(uint64_t)UOS_ERROR;
        } else {
            f->x[0]=ticks_us(count,frequency);
        }
        return SCALAR_TIME;
    }
    case UOS_SYS_CRYPTO_FEATURES:f->x[0]=crypto_ce_features();return SCALAR_POLICY;
    case UOS_SYS_GETPID:f->x[0]=pid;return SCALAR_PID;
    case UOS_SYS_GETTID:
        if (f->x[0]) { return 0; }
        f->x[0]=tid;return SCALAR_PID;
    case UOS_SYS_ARGC:f->x[0]=argc;return SCALAR_ARGC;
    case UOS_SYS_POLICY_GET:
        if (f->x[0]) { return 0; }
        f->x[0]=permissions;return SCALAR_POLICY;
    default:return 0;
    }
}

/* Per-slice FP/SIMD handling on the CPU that runs the slice. State moves
 * through memory at slice boundaries, so a process may run its next slice
 * on any CPU. The kernel never uses FP/SIMD between enter and exit. */
void process_slice_fp_enter(struct smp_user_slice *slice)
{
    slice->fp_live=slice->fp && slice->fp_used;
    fp_access(slice->fp_live);
    if (slice->fp_live) { fp_load(slice->fp); }
}
void process_slice_fp_exit(struct smp_user_slice *slice)
{
    if (slice->fp_live) { fp_save(slice->fp);slice->fp_live=false; }
    fp_access(false);
}
/* Check EL0 permissions in the active translation regime. Demand paging,
 * stack growth, copy-on-write and bad pointers go to the broker. */
static bool slice_user_access(uint64_t address,size_t bytes,bool write)
{
    if (!bytes) { return true; }
    if (address>=1ULL<<39 || bytes>(1ULL<<39)-address) { return false; }
    for (uint64_t page=address&~4095ULL;page<=((address+bytes-1)&~4095ULL);page+=4096) {
        uint64_t par;
        if (write) {
            __asm__ volatile("at s1e0w, %1\n isb\n mrs %0, par_el1" : "=r"(par) : "r"(page) : "memory");
        } else {
            __asm__ volatile("at s1e0r, %1\n isb\n mrs %0, par_el1" : "=r"(par) : "r"(page) : "memory");
        }
        if (par&1) { return false; }
    }
    return true;
}
/* The translation checks above precede these copies. Unprivileged accesses
 * retain EL0 permissions even when the exception handler runs with PAN set. */
static void slice_usercopy(uint64_t address,void *buffer,size_t bytes,bool write)
{
    unsigned char *p=buffer;
    while (bytes>=8 && !(address&7)) {
        uint64_t word;
        if (write) {
            copy(&word,p,8);
            __asm__ volatile("sttr %0,[%1]" :: "r"(word),"r"(address) : "memory");
        } else {
            __asm__ volatile("ldtr %0,[%1]" : "=r"(word) : "r"(address) : "memory");
            copy(p,&word,8);
        }
        address+=8;p+=8;bytes-=8;
    }
    while (bytes--) {
        uint32_t byte;
        if (write) {
            byte=*p;
            __asm__ volatile("sttrb %w0,[%1]" :: "r"(byte),"r"(address) : "memory");
        } else {
            __asm__ volatile("ldtrb %w0,[%1]" : "=r"(byte) : "r"(address) : "memory");
            *p=(unsigned char)byte;
        }
        ++p;++address;
    }
}
/* Same contract as string_out on the boot CPU; false means "broker it". */
static bool slice_string_out(struct exception_frame *f,uint64_t address,uint64_t capacity,const char *text)
{
    size_t n=length(text);
    if (capacity>512 || capacity<=n) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
    if (!slice_user_access(address,n+1,true)) { return false; }
    slice_usercopy(address,(void *)text,n+1,true);
    f->x[0]=n;return true;
}
enum { SCALAR_ARG=16,SCALAR_CWD=32,SCALAR_ENV_ENTRY=64 };
enum { LOCAL_ENV_GET=1,LOCAL_MEMORY=2,LOCAL_PRESSURE=4,LOCAL_READ=8,LOCAL_PREAD=16,
       LOCAL_NUMBERED_READ=32,LOCAL_STDIN=64,LOCAL_FSTAT=128,
       LOCAL_PIPE_STDIN=256,LOCAL_PIPE_STDOUT=512,LOCAL_PIPE_READ=1024,LOCAL_PIPE_WRITE=2048,LOCAL_TCP=4096,LOCAL_UDP=8192,
       LOCAL_FILE_SEEK=16384,LOCAL_FILE_WRITE=32768,LOCAL_STREAM=65536,LOCAL_NAMESPACE=131072 };
static bool slice_env_get(const struct app_environment *env,struct exception_frame *f)
{
    uint64_t a=f->x[0],n=f->x[1],out=f->x[2],capacity=f->x[3];
    if (!n || n>=APP_ENV_NAME_BYTES || !capacity || capacity>APP_ENV_VALUE_BYTES) {
        f->x[0]=(uint64_t)UOS_ERROR;return true;
    }
    if (!slice_user_access(a,(size_t)n,false) || !slice_user_access(out,(size_t)capacity,true)) { return false; }
    char name[APP_ENV_NAME_BYTES],value[APP_ENV_VALUE_BYTES];size_t bytes=0;
    slice_usercopy(a,name,(size_t)n,false);
    for (unsigned i=0;i<n;++i) {
        if (!name[i]) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
    }
    name[n]=0;
    enum app_env_result result=app_env_get(env,name,value,(size_t)capacity,&bytes);
    if (result==APP_ENV_OK) { slice_usercopy(out,value,bytes+1,true); }
    zero(value,sizeof(value));
    f->x[0]=result==APP_ENV_OK ? bytes : result==APP_ENV_MISSING ? (uint64_t)UOS_ENOENT : (uint64_t)UOS_ERROR;
    return true;
}
static unsigned slice_local_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    if (f->vector!=8 || (f->esr>>26)!=0x15 || (f->esr&0xffff)) { return 0; }
    const void *snapshot;
    size_t bytes;
    unsigned kind;
    switch (f->x[8]) {
    case UOS_SYS_ENV_GET:
        if (slice->environment && slice_env_get(slice->environment,f)) { return LOCAL_ENV_GET; }
        ++slice->local_brokered;
        return 0;
    case UOS_SYS_MEMORY_INFO:
        snapshot=slice->memory;bytes=sizeof(*slice->memory);kind=LOCAL_MEMORY;break;
    case UOS_SYS_MEMORY_PRESSURE:
        snapshot=slice->pressure;bytes=sizeof(*slice->pressure);kind=LOCAL_PRESSURE;break;
    default:return 0;
    }
    if (!snapshot || !slice_user_access(f->x[0],bytes,true)) {
        ++slice->local_brokered;
        return 0;
    }
    slice_usercopy(f->x[0],(void *)snapshot,bytes,true);
    f->x[0]=0;
    return kind;
}
static unsigned slice_pipe_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    const struct process *p=slice->process;
    uint64_t slot,address,bytes;
    unsigned kind;
    bool reading;
    switch (f->x[8]) {
    case UOS_SYS_STDIN:case UOS_SYS_WRITE:
        reading=f->x[8]==UOS_SYS_STDIN;
        slot=reading ? 0 : 1;address=f->x[0];bytes=f->x[1];
        kind=reading ? LOCAL_PIPE_STDIN : LOCAL_PIPE_STDOUT;
        break;
    case UOS_SYS_NUMBERED_FD:
        if (f->x[0]!=UOS_NFD_READ && f->x[0]!=UOS_NFD_WRITE) { return 0; }
        reading=f->x[0]==UOS_NFD_READ;
        slot=f->x[1];address=f->x[2];bytes=f->x[3];
        kind=reading ? LOCAL_PIPE_READ : LOCAL_PIPE_WRITE;
        break;
    default:return 0;
    }
    if (!p->pipe_stage || slot>=UOS_NUMBERED_FD_MAX ||
        p->numbered[slot].kind!=(reading ? FD_INPUT : FD_OUTPUT)) { return 0; }
    struct byte_pipe *ring=descriptor_pipe(p,p->numbered[slot].kind);
    if (!ring) { return 0; }

    unsigned char buffer[512];
    if (bytes>sizeof(buffer) || !slice_user_access(address,(size_t)bytes,reading)) { goto brokered; }
    if (!reading) { slice_usercopy(address,buffer,(size_t)bytes,false); }
    /* Both lanes use the same per-ring bakery lock, usable on Normal-NC.
     * The scheduler touches rings only after every lane returns. Yield the
     * slice if the ring is busy or the operation needs to wait. */
    struct smp_lock *lock=&channel.ring_locks[ring-channel.rings];
    unsigned cpu=smp_current_slot();
    if (!smp_lock_acquire(lock,cpu,timer_ticks(),slice->counter_hz/10000)) { goto brokered; }
    size_t actual=(size_t)bytes;
    enum byte_pipe_result result=reading ? byte_pipe_read(ring,buffer,actual,&actual) :
        byte_pipe_write(ring,buffer,actual);
    smp_lock_release(lock,cpu);
    if (result!=BYTE_PIPE_OK) { goto brokered; }

    if (reading) {
        slice_usercopy(address,buffer,actual,true);
        slice->pipe_bytes_read+=actual;
    } else { slice->pipe_bytes_written+=actual; }
    f->x[0]=actual;
    return kind;
brokered:
    ++slice->local_brokered;
    return 0;
}
/* Descriptor installation and socket packet processing run at the round
 * boundary. Within a round, aliases serialize on the same socket token. */
static unsigned slice_socket_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    static struct smp_lock locks[16];
    const struct process *p=slice->descriptor_process;
    uint64_t slot=f->x[1],address=f->x[2],bytes=f->x[3];
    bool reading=f->x[0]==UOS_NFD_READ;
    if (!p || poll_tables || f->x[8]!=UOS_SYS_NUMBERED_FD || slot>=UOS_NUMBERED_FD_MAX ||
        (!reading && f->x[0]!=UOS_NFD_WRITE)) { return 0; }
    struct numbered_fd fd=p->numbered[slot];
    if (fd.kind==FD_LOCAL) {
        unsigned char data[UOS_LOCAL_MSG_MAX];
        if (network_worker_active() || bytes>sizeof(data) ||
            (fd.flags&(NUMBERED_PTY|(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) ||
            !slice_user_access(address,(size_t)bytes,reading)) { return 0; }
        if (!reading) { slice_usercopy(address,data,(size_t)bytes,false); }
        int64_t result;
        if (!local_socket_slice_io(fd.token,data,(size_t)bytes,reading,&result)) { return 0; }
        if (reading && result>0) { slice_usercopy(address,data,(size_t)result,true); }
        f->x[0]=(uint64_t)result;return LOCAL_STREAM;
    }
    if (!(slice->permissions&UOS_ALLOW_NETWORK)) { return 0; }
    bool udp=fd.kind==FD_UDP;
    if ((!udp && fd.kind!=FD_TCP) || bytes>(udp ? UOS_UDP_MAX_BYTES : UOS_TCP_MAX_BYTES) ||
        (fd.flags&(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE)) ||
        !slice_user_access(address,(size_t)bytes,reading)) { return 0; }
    unsigned char buffer[(unsigned)UOS_TCP_MAX_BYTES>(unsigned)UOS_UDP_MAX_BYTES ? UOS_TCP_MAX_BYTES : UOS_UDP_MAX_BYTES];
    if (!reading) { slice_usercopy(address,buffer,(size_t)bytes,false); }
    unsigned cpu=smp_current_slot();
    struct smp_lock *lock=&locks[fd.token%(sizeof(locks)/sizeof(*locks))];
    if (!smp_lock_acquire(lock,cpu,timer_ticks(),slice->counter_hz/10000)) { return 0; }
    uint64_t owner=fd_owner(p,fd);
    int64_t result;
    if (udp) {
        result=reading ? udp_recv(owner,fd.token,buffer,(size_t)bytes) :
            udp_send(owner,fd.token,buffer,(size_t)bytes,ticks_ms(timer_ticks(),slice->counter_hz));
    } else {
        result=reading ? tcp_read(owner,fd.token,buffer,(size_t)bytes) :
            tcp_write(owner,fd.token,buffer,(size_t)bytes);
    }
    smp_lock_release(lock,cpu);
    if (reading && result>0) { slice_usercopy(address,buffer,(size_t)result,true); }
    f->x[0]=(uint64_t)result;
    return udp ? LOCAL_UDP : LOCAL_TCP;
}

static unsigned slice_namespace_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    const struct process *p=slice->descriptor_process;
    uint64_t call=f->x[8],size=f->x[1];
    bool create=call==UOS_SYS_REPLACE;
    if ((!create && call!=UOS_SYS_MKDIR && (call!=UOS_SYS_REMOVE || f->x[2])) || !p || !slice->process || slice->process->thread_stack ||
        p->uid || process_root(p) ||
        !(slice->permissions&UOS_ALLOW_FILE_WRITE) || size<6 || size>=RAMFS_PATH_MAX ||
        !slice_user_access(f->x[0],(size_t)size,false)) { return 0; }
    char path[RAMFS_PATH_MAX];
    slice_usercopy(f->x[0],path,(size_t)size,false);
    for (size_t i=0;i<size;++i) { if (!path[i]) { return 0; } }
    path[size]=0;
    if (!ancestor("/tmp",path)) { return 0; }
    size_t bytes=0;
    char data[512];
    if (create) {
        if (f->x[3]>sizeof(data) || !slice_user_access(f->x[2],(size_t)f->x[3],false)) { return 0; }
        bytes=(size_t)f->x[3];
        slice_usercopy(f->x[2],data,bytes,false);
    }
    enum fs_result result;
    if (!kfile_slice_namespace(path,call,data,bytes,p->file_mask,slice->file_timestamp,&result)) { return 0; }
    f->x[0]=result==FS_OK ? bytes : (uint64_t)UOS_ERROR;
    return LOCAL_NAMESPACE;
}

static unsigned slice_file_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    uint64_t call=f->x[8];
    const struct process *p=call==UOS_SYS_NUMBERED_FD ? slice->descriptor_process : slice->process;
    if (!p) { return 0; }
    uint64_t owner=p->owner,token=f->x[0],address=f->x[1],bytes=f->x[2];
    bool ramfs_allowed=slice->descriptor_process && !slice->descriptor_process->uid;
    bool positioned=call==UOS_SYS_PREAD;
    unsigned kind=positioned ? LOCAL_PREAD : LOCAL_READ;
    if (call==UOS_SYS_SEEK) {
        uint32_t offset;
        enum fs_result result;
        if (bytes>2 || !kfile_slice_seek(owner,token,(int64_t)address,(enum kfile_whence)bytes,
                                        &offset,&result)) { goto brokered; }
        f->x[0]=result==FS_OK ? offset : (uint64_t)UOS_ERROR;
        return LOCAL_FILE_SEEK;
    }
    bool numbered_write=call==UOS_SYS_NUMBERED_FD && f->x[0]==UOS_NFD_WRITE;
    if (numbered_write) {
        uint64_t slot=f->x[1];
        if (slot>=UOS_NUMBERED_FD_MAX || p->numbered[slot].kind!=FD_FILE ||
            (p->numbered[slot].flags&NUMBERED_NO_WRITE)) { return 0; }
        token=descriptor_file(p,p->numbered[slot],&owner);
        address=f->x[2];bytes=f->x[3];
    }
    if (numbered_write || call==UOS_SYS_WRITE_FILE || call==UOS_SYS_PWRITE) {
        unsigned char buffer[512];
        if (!ramfs_allowed || !(slice->permissions&UOS_ALLOW_FILE_WRITE) ||
            bytes>sizeof(buffer) || !slice_user_access(address,(size_t)bytes,false)) {
            goto brokered;
        }
        slice_usercopy(address,buffer,(size_t)bytes,false);
        if (!kfile_slice_write(owner,token,buffer,(size_t)bytes,f->x[3],call==UOS_SYS_PWRITE,
                               slice->file_timestamp)) { goto brokered; }
        f->x[0]=bytes;
        return LOCAL_FILE_WRITE;
    }
    if (call==UOS_SYS_FSTAT) {
        struct kfile_status stat;
        struct uos_file_info out;
        if (!slice_user_access(address,sizeof(out),true) || !kfile_slice_stat(owner,token,&stat)) { goto brokered; }
        out=(struct uos_file_info){.bytes=stat.bytes,.offset=stat.offset,.flags=stat.flags};
        slice_usercopy(address,&out,sizeof(out),true);
        f->x[0]=0;
        return LOCAL_FSTAT;
    }
    if (call==UOS_SYS_STDIN || call==UOS_SYS_NUMBERED_FD) {
        bool legacy=call==UOS_SYS_STDIN;
        if (!legacy && f->x[0]!=UOS_NFD_READ) { return 0; }
        uint64_t slot=legacy ? 0 : f->x[1];
        if (slot>=UOS_NUMBERED_FD_MAX) { goto brokered; }
        struct numbered_fd fd=p->numbered[slot];
        if (fd.kind!=FD_FILE && fd.kind!=FD_INPUT) { goto brokered; }
        if (descriptor_pipe(p,fd.kind)) { return 0; }
        token=descriptor_file(p,fd,&owner);
        address=legacy ? f->x[0] : f->x[2];
        bytes=legacy ? f->x[1] : f->x[3];
        kind=legacy ? LOCAL_STDIN : LOCAL_NUMBERED_READ;
    } else if (call!=UOS_SYS_READ && !positioned) { return 0; }
    unsigned char buffer[512];
    size_t actual;
    if (bytes>sizeof(buffer) || !token || !slice_user_access(address,(size_t)bytes,true) ||
        !kfile_cached_read(owner,token,buffer,(size_t)bytes,f->x[3],positioned,ramfs_allowed,&actual)) { goto brokered; }
    slice_usercopy(address,buffer,actual,true);
    f->x[0]=actual;
    return kind;
brokered:
    ++slice->local_brokered;
    return 0;
}
static unsigned slice_string_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    if (f->vector!=8 || (f->esr>>26)!=0x15 || (f->esr&0xffff) || !slice->args || !slice->cwd) { return 0; }
    if (f->x[8]==UOS_SYS_ARG) {
        if (f->x[0]>=slice->args->count) { f->x[0]=(uint64_t)UOS_ERROR;return SCALAR_ARG; }
        return slice_string_out(f,f->x[1],f->x[2],slice->args->bytes+slice->args->offset[f->x[0]]) ? SCALAR_ARG : 0;
    }
    if (f->x[8]==UOS_SYS_GETCWD) { return slice_string_out(f,f->x[0],f->x[1],slice->cwd) ? SCALAR_CWD : 0; }
    if (f->x[8]==UOS_SYS_ENV_ENTRY && slice->environment) {
        uint64_t i=f->x[0],address=f->x[1];
        if (i>=APP_ENV_LIMIT) { f->x[0]=(uint64_t)UOS_ERROR;return SCALAR_ENV_ENTRY; }
        if (!slice_user_access(address,sizeof(struct app_env_entry),true)) { return 0; }
        f->x[0]=0;
        if (i<slice->environment->count) {
            slice_usercopy(address,(void *)&slice->environment->entries[i],sizeof(struct app_env_entry),true);f->x[0]=1;
        }
        return SCALAR_ENV_ENTRY;
    }
    return 0;
}
bool process_slice_syscall(struct smp_user_slice *slice,struct exception_frame *f)
{
    if (slice->budgeted && slice->begin && timer_ticks()>=smp_slice_deadline(slice,slice->begin)) { return false; }
    if (syscall_rule(slice->syscall_filter,f)) { return false; }
    if (f->vector==8 && ((f->esr>>26)&63)==0x07 && slice->fp && !slice->fp_live) {
        /* First FP access in this process: zeroed registers, then retry. */
        fp_access(true);fp_zero();
        slice->fp_used=slice->fp_live=true;
        return true;
    }
    unsigned kind=scalar_syscall(f,slice->caller_pid,slice->tid,slice->argc,slice->permissions,slice->counter_hz);
    if (!kind && f->vector==8 && f->esr==UINT64_C(0x56000000) &&
        f->x[8]==UOS_SYS_SCHED_CONTROL && f->x[0]==UOS_SCHED_SNAPSHOT && !slice->isolated && !proc_inventory_dirty) {
        unsigned cpu=smp_current_worker() ? smp_current_slot()+1 : 0;
        f->x[0]=cpu_snapshot(slice->pid,cpu,true);kind=SCALAR_RCU;
    }
    if (!kind && slice->process) { kind=slice_string_syscall(slice,f); }
    if (!kind) {
        unsigned local=slice->process ? slice_local_syscall(slice,f) : 0;
        if (!local && f->vector==8 && f->esr==UINT64_C(0x56000000)) {
            /* Keep both sides of a watched pipe visible to the observer. */
            if (slice->process && !poll_tables) { local=slice_pipe_syscall(slice,f); }
            if (!local) { local=slice_socket_syscall(slice,f); }
            if (!local) { local=slice_namespace_syscall(slice,f); }
            if (!local) { local=slice_file_syscall(slice,f); }
        }
        if (!local) { return false; }
        slice->local_mask|=local;
        ++slice->local_calls;
    }
    ++slice->scalar_calls;
    slice->scalar_kinds|=kind;
    return true;
}

static void file_defaults(unsigned mask)
{
    struct utc_sample at;
    vfs_file_defaults(mask,system_utc(&at)==UTC_OK ? at.seconds : 0);
}
static int64_t group_call(struct process *p,uint64_t action,uint64_t address,uint64_t bytes)
{
    struct resource_group *group=p->group;
    if (action==UOS_CGROUP_INFO) {
        if (!group) { return UOS_ENOENT; }
        struct uos_cgroup_info info;
        if (bytes!=sizeof(info)) { return UOS_ERROR; }
        if (!user_range(p,address,sizeof(info),true)) { return UOS_EFAULT; }
        group_advance(group,timer_ticks());
        uint64_t hz=timer_frequency();
        info=(struct uos_cgroup_info){.limits=group->limits,.pages=group->memory.used,.peak_pages=group->memory.peak,
            .depth=group->depth,.cpu_us=ticks_us(group->total,hz),.period_cpu_us=ticks_us(group->used,hz),
            .throttled_periods=group->throttled,.memory_refusals=group->memory.refused};
        user_copy(p,address,&info,sizeof(info),true);
        return 0;
    }
    struct uos_cgroup_limits limits;
    if (action!=UOS_CGROUP_CREATE || bytes!=sizeof(limits)) { return UOS_ERROR; }
    if (p->slot>=SERVICE_SLOT_BASE || has_children() || (group && group->depth==8)) { return UOS_EBUSY; }
    if (!user_range(p,address,sizeof(limits),false)) { return UOS_EFAULT; }
    user_copy(p,address,&limits,sizeof(limits),false);
    if (limits.reserved || !limits.pages || limits.pages<p->page_charge || limits.period_us>1000000 ||
        limits.quota_us<1000 || limits.quota_us>(uint64_t)limits.period_us*RUN_QUEUE_CPUS) { return UOS_ERROR; }
    uint64_t hz=timer_frequency();
    uint64_t quota=timer_deadline_ticks(limits.quota_us,hz),period=timer_deadline_ticks(limits.period_us,hz);
    if (!quota || !period) { return UOS_ERROR; }
    struct resource_group *child=kmalloc(sizeof(*child));
    if (!child) { return UOS_ENOMEM; }
    *child=(struct resource_group){.parent=group,.memory={limits.pages,p->page_charge,p->page_charge,0},
        .limits=limits,.period=period,.quota=quota,.start=timer_ticks(),.refs=1,.depth=group ? group->depth+1 : 1};
    p->group=child;
    return 0;
}
static enum fs_result namespace_root(const struct process *p,const char *requested,char *root)
{
    bool directory;
    enum fs_result result=vfs_resolve_in(process_root(p),p->cwd,requested,root,&directory,true);
    if (result!=FS_OK) { return result; }
    if (!directory) { return FS_NOT_DIR; }
    return !root[1] || vfs_virtual(root) ? FS_ACCESS : FS_OK;
}
bool process_namespace_directory_busy(const char *path)
{
    for (const struct process *p=tasks;p;p=p->next) {
        const char *root=process_root(p);
        if (live(p) && root && (ancestor(path,root) || ancestor(path,p->cwd))) { return true; }
    }
    return false;
}
static int64_t pivot_root(struct process *p,const char *requested)
{
    if (!p->namespaces.mount) { return UOS_EACCES; }
    if (has_children() || user_vm_external(&p->vm)) { return UOS_EBUSY; }
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        if (regions[i].creator==p->owner || regions[i].peer==p->owner) { return UOS_EBUSY; }
    }
    for (const struct process *peer=tasks;peer;peer=peer->next) {
        if (peer!=p && live(peer) && peer->namespaces.mount==p->namespaces.mount) { return UOS_EBUSY; }
    }
    char root[RAMFS_PATH_MAX];
    enum fs_result result=namespace_root(p,requested,root);
    if (result!=FS_OK) { return numbered_error(result); }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) { numbered_close(p,i); }
    close_process_files(p->owner);close_sockets(p->owner);ipc_discard(p);
    p->stdin_handle=p->stdout_handle=0;
    p->numbered[0]=(struct numbered_fd){.kind=FD_INPUT};
    p->numbered[1]=(struct numbered_fd){.kind=FD_OUTPUT};
    p->numbered[2]=(struct numbered_fd){.kind=FD_CONSOLE};
    p->namespaces.ipc=p->owner;
    copy(p->namespaces.root,root,length(root)+1);
    copy(p->cwd,root,length(root)+1);
    return 0;
}
static int64_t vfs_control(struct process *p,const struct exception_frame *f)
{
    uint64_t op=f->x[0],size=f->x[2],arg=f->x[3],bytes=f->x[4];
    if (op==UOS_VFS_UMASK) {
        if (f->x[1]>0777) { return UOS_ERROR; }
        unsigned old=p->file_mask;p->file_mask=(unsigned)f->x[1];return old;
    }
    if (!size || size>=RAMFS_PATH_MAX) { return UOS_ERROR; }
    if (!user_range(p,f->x[1],(size_t)size,false)) { return UOS_EFAULT; }
    char source[RAMFS_PATH_MAX],absolute[RAMFS_PATH_MAX];
    user_copy(p,f->x[1],source,(size_t)size,false);source[size]=0;
    for (size_t i=0;i<size;++i) { if (!source[i]) { return UOS_ERROR; } }
    if (op==UOS_VFS_PIVOT_ROOT) { return arg || bytes ? UOS_ERROR : pivot_root(p,source); }
    if (op==UOS_VFS_OPEN_BENEATH) {
        if (process_root(p)) { return UOS_EACCES; }
        if (arg>1 || bytes || source[0]!='/') { return UOS_ERROR; }
        const char *root=arg ? "/data" : "/boot";
        size_t prefix=length(root);
        if (prefix+size>=sizeof(absolute)) { return UOS_ERROR; }
        char full[RAMFS_PATH_MAX];
        copy(full,root,prefix);copy(full+prefix,source,(size_t)size+1);
        bool directory;
        enum fs_result result=vfs_resolve("/",full,absolute,&directory);
        if (result!=FS_OK) { return numbered_error(result); }
        if (directory || !ancestor(root,absolute)) { return UOS_EACCES; }
        uint64_t handle;
        result=kfile_open(p->owner,"/",absolute,KFILE_READ,&handle);
        return result==FS_OK ? (int64_t)handle : numbered_error(result);
    }
    bool mutation=op==UOS_VFS_CHMOD || op==UOS_VFS_CHOWN || op==UOS_VFS_LINK || op==UOS_VFS_SYMLINK ||
                  op==UOS_VFS_REFLINK || op==UOS_VFS_SNAPSHOT;
    if (mutation && !(p->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    enum fs_result r;
    if (op==UOS_VFS_LINK || op==UOS_VFS_SYMLINK || op==UOS_VFS_REFLINK || op==UOS_VFS_SNAPSHOT) {
        if (!bytes || bytes>=RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!user_range(p,arg,(size_t)bytes,false)) { return UOS_EFAULT; }
        char target[RAMFS_PATH_MAX];
        user_copy(p,arg,target,(size_t)bytes,false);target[bytes]=0;
        for (size_t i=0;i<bytes;++i) { if (!target[i]) { return UOS_ERROR; } }
        const char *root=process_root(p);
        if (op==UOS_VFS_REFLINK) { r=vfs_clone_in(root,p->cwd,source,target); }
        else if (op==UOS_VFS_SNAPSHOT) { r=vfs_data_snapshot_in(root,p->cwd,source,target); }
        else { r=op==UOS_VFS_LINK ? vfs_link_in(root,p->cwd,source,target) : vfs_symlink_in(root,p->cwd,source,target); }
    } else {
        bool dir;
        r=vfs_resolve_in(process_root(p),p->cwd,source,absolute,&dir,
                         op==UOS_VFS_STAT || op==UOS_VFS_CHMOD || op==UOS_VFS_CHOWN);
        if (r!=FS_OK) { return r==FS_ACCESS ? UOS_EACCES : numbered_error(r); }
        if (op==UOS_VFS_CHMOD) {
            if (arg>0777) { return UOS_ERROR; }
            r=vfs_chmod(absolute,(unsigned)arg);
        } else if (op==UOS_VFS_CHOWN) {
            if (address_space(p)->uid) { return UOS_EACCES; }
            if (arg>UINT32_MAX || bytes>UINT32_MAX) { return UOS_ERROR; }
            r=vfs_chown(absolute,(unsigned)arg,(unsigned)bytes);
        } else if (op==UOS_VFS_READLINK) {
            if (!bytes || bytes>=RAMFS_PATH_MAX) { return UOS_ERROR; }
            if (!user_range(p,arg,(size_t)bytes,true)) { return UOS_EFAULT; }
            size_t actual;
            r=vfs_readlink(absolute,source,(size_t)bytes,&actual);
            if (r==FS_OK) { user_copy(p,arg,source,actual,true);return (int64_t)actual; }
        } else if (op==UOS_VFS_STAT || op==UOS_VFS_LSTAT) {
            struct fs_metadata info;
            size_t result_bytes=bytes>=sizeof(struct uos_file_metadata) ?
                sizeof(struct uos_file_metadata) : offsetof(struct uos_file_metadata,uid);
            if (!user_range(p,arg,result_bytes,true)) { return UOS_EFAULT; }
            r=vfs_metadata(absolute,&info);
            if (r==FS_OK) {
                struct uos_file_metadata result={info.inode,info.bytes,info.created,info.modified,
                    info.mode,info.links,info.uid,info.gid};
                user_copy(p,arg,&result,result_bytes,true);
            }
        } else { return UOS_ERROR; }
    }
    if (r==FS_ACCESS) { return UOS_EACCES; }
    if (r==FS_CROSS_DEVICE) { return UOS_EXDEV; }
    return r==FS_OK ? 0 : numbered_error(r);
}
static int64_t attest_call(struct process *p,uint64_t op,uint64_t argument,uint64_t output)
{
    if (p->namespaces.mount || pid_namespace(p)) { return UOS_EACCES; }
    if (op==UOS_ATTEST_QUOTE) {
        unsigned char nonce[32];
        struct uos_attestation reply;
        if (!user_range(p,argument,sizeof(nonce),false) || !user_range(p,output,sizeof(reply),true)) { return UOS_EFAULT; }
        user_copy(p,argument,nonce,sizeof(nonce),false);
        attest_quote(nonce,&reply);
        user_copy(p,output,&reply,sizeof(reply),true);return 0;
    }
    if (op==UOS_ATTEST_EVENT) {
        struct uos_measurement event;
        if (!user_range(p,output,sizeof(event),true)) { return UOS_EFAULT; }
        if (!attest_event(argument,&event)) { return UOS_ENOENT; }
        user_copy(p,output,&event,sizeof(event),true);return 0;
    }
    return UOS_ERROR;
}

static int64_t keyctl_call(struct process *p,const struct exception_frame *f)
{
    struct key_identity who={.owner=p->owner,.uid=p->uid,.private_only=
        p->permissions!=UOS_POLICY_ALL || p->namespaces.ipc || p->namespaces.mount};
    uint64_t op=f->x[0],id=f->x[1],input=f->x[2],output=f->x[3];
    if (op==UOS_KEY_IMPORT || op==UOS_KEY_GENERATE) {
        struct uos_key_spec spec;
        if (!user_range(p,id,sizeof(spec),false)) { return UOS_EFAULT; }
        user_copy(p,id,&spec,sizeof(spec),false);
        if (op==UOS_KEY_GENERATE && entropy_dtb) { (void)platform_rng_prepare(entropy_dtb); }
        int64_t result=keyring_add(who,&spec,op==UOS_KEY_GENERATE);
        crypto_wipe(&spec,sizeof(spec));return result;
    }
    if (op==UOS_KEY_FIND) {
        char name[UOS_KEY_NAME];
        if (!input || input>=sizeof(name)) { return UOS_ERROR; }
        if (!user_range(p,id,input,false)) { return UOS_EFAULT; }
        user_copy(p,id,name,input,false);
        for (unsigned i=0;i<input;++i) { if (!name[i]) { return UOS_ERROR; } }
        name[input]=0;return keyring_find(who,name);
    }
    if (op==UOS_KEY_REVOKE) { return keyring_revoke(who,id); }
    unsigned char reply[72];
    int64_t result;
    if (op==UOS_KEY_PUBLIC) {
        if (!user_range(p,input,64,true)) { return UOS_EFAULT; }
        result=keyring_public(who,id,reply);
        if (!result) { user_copy(p,input,reply,64,true); }
    } else if (op==UOS_KEY_SIGN) {
        unsigned char hash[32];
        if (!user_range(p,input,sizeof(hash),false) || !user_range(p,output,sizeof(reply),true)) { return UOS_EFAULT; }
        user_copy(p,input,hash,sizeof(hash),false);
        if (entropy_dtb) { (void)platform_rng_prepare(entropy_dtb); }
        result=keyring_sign(who,id,hash,reply);
        if (result>0) { user_copy(p,output,reply,(size_t)result,true); }
    } else if (op==UOS_KEY_MAC) {
        unsigned char message[UOS_KEY_MESSAGE_MAX];
        uint64_t length=f->x[4];
        if (length>sizeof(message)) { return UOS_ERROR; }
        if ((length && !user_range(p,input,length,false)) || !user_range(p,output,32,true)) { return UOS_EFAULT; }
        if (length) { user_copy(p,input,message,length,false); }
        result=keyring_mac(who,id,message,length,reply);
        crypto_wipe(message,length);
        if (!result) { user_copy(p,output,reply,32,true); }
    } else { return UOS_ERROR; }
    crypto_wipe(reply,sizeof(reply));return result;
}

static int64_t audit_call(struct process *p,uint64_t op,uint64_t argument,uint64_t output)
{
    if (p->uid || p->permissions!=UOS_POLICY_ALL || p->namespaces.mount || pid_namespace(p)) { return UOS_EACCES; }
    switch (op) {
    case UOS_AUDIT_STATUS: {
        struct uos_audit_status status;
        if (!user_range(p,argument,sizeof(status),true)) { return UOS_EFAULT; }
        audit_status(&status);user_copy(p,argument,&status,sizeof(status),true);return 0;
    }
    case UOS_AUDIT_VERIFY: {
        unsigned char expected[32];
        if (argument && !user_range(p,argument,sizeof(expected),false)) { return UOS_EFAULT; }
        if (argument) { user_copy(p,argument,expected,sizeof(expected),false); }
        return audit_verify(argument ? expected : NULL) ? 0 : UOS_ERROR;
    }
    case UOS_AUDIT_READ: {
        struct uos_audit_record record;
        if (!user_range(p,output,sizeof(record),true)) { return UOS_EFAULT; }
        if (!audit_read(argument,&record)) { return UOS_ENOENT; }
        user_copy(p,output,&record,sizeof(record),true);return 0;
    }
    case UOS_AUDIT_FLUSH:return audit_flush() ? 0 : UOS_ERROR;
    default:return UOS_ERROR;
    }
}

static enum fs_result resolve_user_path(const struct process *p,const char raw_path[256],
                                        char out[RAMFS_PATH_MAX],bool must_exist)
{
    char requested[RAMFS_PATH_MAX];
    size_t n=0;
    while (n<256 && raw_path[n]) { requested[n]=raw_path[n];++n; }
    if (!n || n==256) { return FS_INVALID_PATH; }
    requested[n]=0;
    bool dir=false;
    enum fs_result r=vfs_resolve_in(process_root(p),p->cwd,requested,out,&dir,must_exist);
    if (r==FS_OK && must_exist && dir) { return FS_IS_DIR; }
    return r;
}

static bool copy_bounded_str(const char *src,size_t cap,char *out)
{
    size_t n=0;
    while (n<cap && src[n]) { out[n]=src[n];++n; }
    if (n==cap) { return false; }
    out[n]=0;
    return true;
}

static int64_t release_error(enum fs_result r)
{ return r==FS_ACCESS ? UOS_EACCES : numbered_error(r); }

static int64_t release_call(struct process *p,uint64_t op,uint64_t req_addr,uint64_t out_addr,uint64_t out_bytes)
{
    struct process *space=address_space(p);
    if (space->uid || space->permissions!=UOS_POLICY_ALL || p->namespaces.mount || pid_namespace(p)) {
        audit_record(UOS_AUDIT_CAPABILITY,process_pid(space),space->uid,UOS_SYS_RELEASE);
        return UOS_EACCES;
    }
    if (op==UOS_REL_TRUST_LIST) {
        if (!out_addr || out_bytes!=sizeof(struct uos_trust_info) || !user_range(p,out_addr,out_bytes,true)) {
            return UOS_EFAULT;
        }
        struct uos_trust_info info={0};
        enum fs_result r=package_trust_info(info.pins,&info.count,&info.epoch);
        if (r!=FS_OK) { return release_error(r); }
        user_copy(p,out_addr,&info,sizeof(info),true);
        return 0;
    }
    if (op<UOS_REL_TRUST_CLEAR || op>UOS_REL_OS_RECOVER || !req_addr) { return UOS_ERROR; }
    struct uos_release_request req;
    if (!user_range(p,req_addr,sizeof(req),false)) { return UOS_EFAULT; }
    user_copy(p,req_addr,&req,sizeof(req),false);
    if (op==UOS_REL_OS_STATUS && !out_addr) { return UOS_EFAULT; }
    if (out_addr && (op<UOS_REL_OS_STATUS || out_bytes!=sizeof(struct uos_release_status) ||
                     !user_range(p,out_addr,out_bytes,true))) { return UOS_EFAULT; }
    enum fs_result r=FS_BAD_ARGUMENT;
    char p1[RAMFS_PATH_MAX],p2[RAMFS_PATH_MAX],target[32],version[32];
    if (op<=UOS_REL_TRUST_SAVE) {
        r=package_trust_update((unsigned)(op-UOS_REL_TRUST_LIST),req.pin);
        return r==FS_OK ? 0 : release_error(r);
    }
    if (op==UOS_REL_TRUST_ROTATE) {
        r=resolve_user_path(p,req.primary,p1,true);
        if (r==FS_OK) { r=package_rotate_file(p1); }
        return r==FS_OK ? 0 : release_error(r);
    }
    if (op==UOS_REL_PKG_REFRESH) {
        r=resolve_user_path(p,req.primary,p1,true);
        if (r==FS_OK && req.secondary[0]) { r=resolve_user_path(p,req.secondary,p2,true); }
        if (r==FS_OK) { r=package_refresh_file(p1,req.secondary[0] ? p2 : NULL); }
        return r==FS_OK ? 0 : release_error(r);
    }
    if (op==UOS_REL_PKG_INSTALL) {
        if (!copy_bounded_str(req.target,sizeof(req.target),target) ||
            !copy_bounded_str(req.version,sizeof(req.version),version)) { return UOS_ERROR; }
        r=resolve_user_path(p,req.primary,p1,true);
        if (r==FS_OK && req.secondary[0]) { r=resolve_user_path(p,req.secondary,p2,true); }
        if (r==FS_OK) {
            r=package_install_release(p1,req.secondary[0] ? p2 : NULL,
                                      target[0] ? target : NULL,version[0] ? version : NULL);
        }
        return r==FS_OK ? 0 : release_error(r);
    }
    if (!copy_bounded_str(req.target,sizeof(req.target),target) || !target[0]) { return UOS_ERROR; }
    const char *bundle=NULL;
    if (op==UOS_REL_OS_UPGRADE || (op==UOS_REL_OS_INSTALL && req.primary[0])) {
        r=resolve_user_path(p,req.primary,p1,true);
        if (r!=FS_OK) { return release_error(r); }
        bundle=p1;
    }
    struct installer_slot_state st={0};
    r=installer_syscall_run((unsigned)(op-UOS_REL_OS_STATUS+8u),target,bundle,req.flags,req.cut_step,&st);
    if (r!=FS_OK) { return release_error(r); }
    if (out_addr) {
        struct uos_release_status out={
            .version=st.version,.state=st.state,.generation=st.generation,
            .active_slot=st.active_slot,.staged_slot=st.staged_slot,.pending_slot=st.pending_slot,
            .attempts_left=st.attempts_left,.active_sequence=st.active_sequence,
            .staged_sequence=st.staged_sequence,.last_error=st.last_error
        };
        copy(out.active_digest,st.active_digest,32);
        copy(out.staged_digest,st.staged_digest,32);
        user_copy(p,out_addr,&out,sizeof(out),true);
    }
    return 0;
}

static int64_t capture_call(struct process *p,uint64_t op,uint64_t address,uint64_t bytes)
{
    if (p->uid || p->thread_stack || !(p->permissions&UOS_ALLOW_NETWORK)) { return UOS_EACCES; }
    if (op==UOS_CAPTURE_START) {
        unsigned char code[PROBE_INSNS*8];
        if (bytes>sizeof(code)) { return UOS_ERROR; }
        if (bytes && !user_range(p,address,(size_t)bytes,false)) { return UOS_EFAULT; }
        if (bytes) { user_copy(p,address,code,(size_t)bytes,false); }
        return packet_capture_start(p->owner,code,(size_t)bytes);
    }
    if (op==UOS_CAPTURE_STOP && !address && !bytes) { return packet_capture_stop(p->owner); }
    if (op!=UOS_CAPTURE_READ || bytes!=sizeof(struct uos_capture_record)) { return UOS_ERROR; }
    if (!user_range(p,address,(size_t)bytes,true)) { return UOS_EFAULT; }
    struct uos_capture_record record;
    int64_t result=packet_capture_read(p->owner,&record);
    if (!result) { user_copy(p,address,&record,sizeof(record),true); }
    return result;
}

struct sendfile_input { uint64_t owner,handle,offset; };

static int64_t sendfile_read(void *context,void *output,size_t capacity)
{
    const struct sendfile_input *file=context;
    size_t count=0;
    enum fs_result result=kfile_pread(file->owner,file->handle,output,capacity,file->offset,&count);
    return result==FS_OK ? (int64_t)count : file_error(result,true);
}

static int64_t sendfile_call(struct process *p,uint64_t socket,uint64_t file,uint64_t offset,uint64_t bytes)
{
    const uint8_t *rules=address_space(p)->syscall_filter.rule;
    if (!(p->permissions&UOS_ALLOW_NETWORK) || rules[UOS_SYS_PREAD] ||
        rules[UOS_SYS_READ] || rules[UOS_SYS_NUMBERED_FD]) { return UOS_EACCES; }
    if (socket>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd=p->numbered[socket];
    if (fd.kind!=FD_TCP || (fd.flags&NUMBERED_NO_WRITE) || !kfile_regular(p->owner,file)) { return UOS_EBADF; }
    struct sendfile_input input={p->owner,file,offset};
    return tcp_write_from(fd_owner(p,fd),fd.token,(size_t)bytes,sendfile_read,&input);
}

static int64_t splice_tcp_read(void *context,void *buffer,size_t bytes)
{
    const struct sendfile_input *source=context;
    return tcp_read(source->owner,source->handle,buffer,bytes);
}

static int64_t splice_tcp_fill(void *context,void *buffer,size_t bytes)
{
    memcpy(buffer,context,bytes);
    return (int64_t)bytes;
}

static int64_t ring_splice(struct process *p,const struct uos_io_submission *op)
{
    if (op->handle>=UOS_NUMBERED_FD_MAX || op->file>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd in=p->numbered[op->handle],out=p->numbered[op->file];
    bool from_pipe=(in.flags&NUMBERED_PIPE)!=0,to_pipe=(out.flags&NUMBERED_PIPE)!=0;
    if (from_pipe==to_pipe || (in.flags&NUMBERED_NO_READ) || (out.flags&NUMBERED_NO_WRITE)) {
        return UOS_EBADF;
    }
    struct numbered_fd other=from_pipe ? out : in;
    bool tcp=other.kind==FD_TCP;
    uint64_t owner=0,handle=0;
    if (tcp) {
        if (!(p->permissions&UOS_ALLOW_NETWORK) || op->offset) { return UOS_EACCES; }
        owner=fd_owner(p,other);handle=other.token;
    } else {
        if (other.kind!=FD_FILE || !(handle=descriptor_file(p,other,&owner)) || !kfile_regular(owner,handle)) {
            return UOS_EBADF;
        }
        if (from_pipe && (!(p->permissions&UOS_ALLOW_FILE_WRITE) || p->syscall_filter.rule[UOS_SYS_PWRITE])) {
            return UOS_EACCES;
        }
        if (!from_pipe && p->syscall_filter.rule[UOS_SYS_PREAD]) { return UOS_EACCES; }
    }
    size_t bytes=op->bytes<UOS_TCP_MAX_BYTES ? op->bytes : UOS_TCP_MAX_BYTES;
    if (!bytes) { return 0; }
    if (to_pipe) {
        struct sendfile_input source={owner,handle,op->offset};
        return local_pipe_write_from(out.token,bytes,tcp ? splice_tcp_read : sendfile_read,&source);
    }
    struct local_packet packet;
    int64_t ready=local_socket_peek(in.token,&packet);
    if (ready<=0) { return ready; }
    if (packet.control) { return UOS_EACCES; }
    if (bytes>packet.bytes) { bytes=packet.bytes; }
    int64_t result;
    if (tcp) { result=tcp_write_from(owner,handle,bytes,splice_tcp_fill,(void *)packet.data); }
    else {
        size_t count;
        enum fs_result status=kfile_pwrite(owner,handle,packet.data,bytes,op->offset,&count);
        result=status==FS_OK ? (int64_t)count : file_error(status,true);
    }
    if (result>0) { local_socket_consume(in.token,(unsigned)result); }
    return result;
}

static int64_t ring_operation(struct process *p,const struct uos_io_submission *op,uint64_t ring)
{
    unsigned call;
    switch (op->operation) {
    case UOS_IO_PREAD:call=UOS_SYS_PREAD;break;
    case UOS_IO_PWRITE:call=UOS_SYS_PWRITE;break;
    case UOS_IO_RECV:case UOS_IO_SEND:case UOS_IO_SPLICE:call=UOS_SYS_NUMBERED_FD;break;
    case UOS_IO_SENDFILE:call=UOS_SYS_SENDFILE;break;
    default:return UOS_ERROR;
    }
    struct process *space=address_space(p);
    unsigned rule=space->syscall_filter.rule[call];
    if (rule) { return rule==UOS_FILTER_KILL ? UOS_EACCES : -(int64_t)rule; }
    if (op->operation==UOS_IO_SPLICE) { return ring_splice(p,op); }
    if (call==UOS_SYS_SENDFILE) { return sendfile_call(p,op->handle,op->file,op->offset,op->bytes); }
    if (op->bytes>512) { return UOS_EMSGSIZE; }
    bool reading=call==UOS_SYS_PREAD || op->operation==UOS_IO_RECV;
    if (op->bytes && (op->address>UINT64_MAX-op->bytes ||
        (op->address<ring+sizeof(struct uos_ioring) && ring<op->address+op->bytes))) { return UOS_EFAULT; }
    if (!user_range(p,op->address,op->bytes,reading)) { return UOS_EFAULT; }
    if (call==UOS_SYS_NUMBERED_FD) {
        if (op->handle>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
        struct numbered_fd fd=p->numbered[op->handle];
        if ((fd.kind!=FD_TCP && fd.kind!=FD_UDP && !(fd.flags&NUMBERED_PIPE)) ||
            (fd.flags&(reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) { return UOS_EBADF; }
        if (fd.flags&NUMBERED_PIPE) { return local_fd_transfer(p,fd,op->address,op->bytes,reading,false); }
        return socket_fd_transfer(p,fd,op->address,op->bytes,reading,false);
    }
    if (!reading && !(p->permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    if (!kfile_regular(p->owner,op->handle)) { return UOS_EBADF; }
    unsigned char buffer[512];
    size_t count;
    if (!reading) { user_copy(p,op->address,buffer,op->bytes,false); }
    enum fs_result result=reading ? kfile_pread(p->owner,op->handle,buffer,op->bytes,op->offset,&count) :
        kfile_pwrite(p->owner,op->handle,buffer,op->bytes,op->offset,&count);
    if (result!=FS_OK) { return file_error(result,true); }
    if (reading) { user_copy(p,op->address,buffer,count,true); }
    return (int64_t)count;
}

static bool ring_ready(struct process *p,const struct uos_io_submission *op)
{
    unsigned mask=UOS_EVENT_HANGUP|UOS_EVENT_ERROR|UOS_EVENT_WRITE_CLOSED;
    if (op->operation==UOS_IO_SPLICE) {
        if (op->handle>=UOS_NUMBERED_FD_MAX || op->file>=UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
        struct numbered_fd in=p->numbered[op->handle],out=p->numbered[op->file];
        if ((in.flags&NUMBERED_NO_READ) || (out.flags&NUMBERED_NO_WRITE) ||
            (!!(in.flags&NUMBERED_PIPE)==!!(out.flags&NUMBERED_PIPE))) { return true; }
        unsigned read=numbered_ready(p,(unsigned)op->handle,0),write=numbered_ready(p,(unsigned)op->file,0);
        return ((read|write)&mask) || ((read&UOS_EVENT_READ) && (write&UOS_EVENT_WRITE));
    }
    if (op->operation!=UOS_IO_RECV && op->operation!=UOS_IO_SEND && op->operation!=UOS_IO_SENDFILE) { return true; }
    if (op->handle>=UOS_NUMBERED_FD_MAX || !op->bytes) { return true; }
    struct numbered_fd fd=p->numbered[op->handle];
    bool receive=op->operation==UOS_IO_RECV;
    if ((fd.kind!=FD_TCP && fd.kind!=FD_UDP && !(fd.flags&NUMBERED_PIPE)) ||
        (fd.flags&(receive ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) { return true; }
    return (numbered_ready(p,(unsigned)op->handle,0)&(mask|(receive ? UOS_EVENT_READ : UOS_EVENT_WRITE)))!=0;
}

static int64_t ring_submit(struct process *p,uint64_t address,unsigned minimum,bool *complete)
{
    struct uos_ioring ring;
    if (!user_range(p,address,sizeof(ring),true)) { return UOS_EFAULT; }
    user_copy(p,address,&ring,sizeof(ring),false);
    uint32_t pending=ring.sq_tail-ring.sq_head,ready=ring.cq_tail-ring.cq_head;
    if (pending>UOS_IORING_ENTRIES || ready>UOS_IORING_ENTRIES || pending+ready<minimum) { return UOS_ERROR; }
    unsigned count=pending<UOS_IORING_ENTRIES-ready ? pending : UOS_IORING_ENTRIES-ready;
    unsigned submitted=0;
    for (;submitted<count;++submitted) {
        const struct uos_io_submission *op=&ring.submission[ring.sq_head%UOS_IORING_ENTRIES];
        if (minimum && p->ring_minimum && !ring_ready(p,op)) { break; }
        struct uos_io_completion done={op->tag,ring_operation(p,op,address)};
        if (minimum && done.result==UOS_EAGAIN) { break; }
        ++ring.sq_head;
        unsigned index=ring.cq_tail++%UOS_IORING_ENTRIES;
        user_copy(p,address+offsetof(struct uos_ioring,completion)+index*sizeof(done),&done,sizeof(done),true);
    }
    user_copy(p,address+offsetof(struct uos_ioring,sq_head),&ring.sq_head,sizeof(ring.sq_head),true);
    user_copy(p,address+offsetof(struct uos_ioring,cq_tail),&ring.cq_tail,sizeof(ring.cq_tail),true);
    *complete=ready+submitted>=minimum;
    return submitted;
}

static int64_t ioring_call(struct process *p,uint64_t address,bool setup,uint64_t minimum,uint64_t timeout)
{
    if (setup) {
        struct uos_ioring ring={0};
        if (!user_range(p,address,sizeof(ring),true)) { return UOS_EFAULT; }
        user_copy(p,address,&ring,sizeof(ring),true);
        return UOS_IORING_ENTRIES;
    }
    if (minimum>UOS_IORING_ENTRIES || (minimum && timeout>UOS_WAIT_MAX_MS)) { return UOS_ERROR; }
    bool complete=false;
    int64_t result=ring_submit(p,address,(unsigned)minimum,&complete);
    if (result<0 || complete) { return result; }
    if (p->pending_signals) { return UOS_EINTR; }
    if (!timeout) { return UOS_EAGAIN; }
    if (!wait_arm(p,POLL_WAIT,wait_until(timeout))) { return UOS_ERROR; }
    p->wait_address=address;p->ring_minimum=(unsigned)minimum;p->ring_completed=(unsigned)result;
    ++p->sleeps;
    return 0;
}

static int64_t syscall(struct process *p,struct exception_frame *f)
{
    uint64_t a=f->x[0],b=f->x[1],c=f->x[2];unsigned char buffer[512];size_t count=0;enum fs_result r;
    switch (f->x[8]) {
    case UOS_SYS_STATFS: {
        if (!b || b>=RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!user_range(p,c,sizeof(struct uos_fs_info),true) || !user_range(p,a,(size_t)b,false)) { return UOS_EFAULT; }
        char path[RAMFS_PATH_MAX],absolute[RAMFS_PATH_MAX];user_copy(p,a,path,(size_t)b,false);
        for (size_t i=0;i<b;++i) { if (!path[i]) { return UOS_ERROR; } }path[b]=0;bool dir;
        r=vfs_resolve_in(process_root(p),p->cwd,path,absolute,&dir,true);
        if (r!=FS_OK) { return r==FS_NOT_FOUND ? UOS_ENOENT : UOS_ERROR; }
        struct vfs_volume_info info;r=vfs_volume_info(absolute,&info);if (r!=FS_OK) { return UOS_ERROR; }
        struct uos_fs_info out={info.max_write_bytes,info.type,info.version,info.nodes,info.used,info.flags};
        user_copy(p,c,&out,sizeof(out),true);return 0;
    }
    case UOS_SYS_PROCESSES:case UOS_SYS_CHILD_POLL:case UOS_SYS_CHILD_CANCEL:
    case UOS_SYS_CHILD_FAULT:return process_control(p,f);
    case UOS_SYS_SCHED_GET:case UOS_SYS_SCHED_SET:return scheduling_call(p,f);
    case UOS_SYS_SCHED_CONTROL:return cpu_sched_control(p,f);
    case UOS_SYS_POLICY_GET: {
        const struct process *target=owned_child(a);
        return target ? (int64_t)target->permissions : UOS_ECHILD;
    }
    case UOS_SYS_POLICY_RESTRICT:return a==UOS_POLICY_FILTER ? restrict_syscalls(p,b,c) : restrict_policy(p,a);
    case UOS_SYS_CGROUP:return group_call(p,a,b,c);
    case UOS_SYS_CREDENTIALS:return credential_call(p,a,b);
    case UOS_SYS_ATTEST:return attest_call(p,a,b,c);
    case UOS_SYS_KEYCTL:return keyctl_call(p,f);
    case UOS_SYS_AUDIT:return audit_call(p,a,b,c);
    case UOS_SYS_CAPTURE:return capture_call(p,a,b,c);
    case UOS_SYS_SENDFILE:return sendfile_call(p,a,b,c,f->x[3]);
    case UOS_SYS_IORING_SETUP:case UOS_SYS_IORING_ENTER:return ioring_call(p,a,f->x[8]==UOS_SYS_IORING_SETUP,b,c);
    case UOS_SYS_RELEASE:return release_call(p,a,b,c,f->x[3]);
    case UOS_SYS_IPV6_SOCKET: {
        struct uos_ipv6_peer peer;
        if (a>UOS_IPV6_UDP_OPEN) { return UOS_ERROR; }
        if (!user_range(p,b,sizeof(peer),false)) { return UOS_EFAULT; }
        user_copy(p,b,&peer,sizeof(peer),false);
        if (!peer.port) { return UOS_ERROR; }
#if defined(OUROS_PI5) || defined(OUROS_RPI_ZERO2W)
        return UOS_ENETDOWN;
#else
        return qemu_ipv6_socket(p->owner,(unsigned)a,&peer);
#endif
    }
    case UOS_SYS_ENV_PROFILE:return profile_call(p,f);
    case UOS_SYS_ENV_GET:case UOS_SYS_ENV_SET:case UOS_SYS_ENV_UNSET:case UOS_SYS_ENV_ENTRY:return environment_call(p,f);
    case UOS_SYS_RENAME:case UOS_SYS_PUBLISH: {
        uint64_t d=f->x[3];if (!b || b>=RAMFS_PATH_MAX || !d || d>=RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!user_range(p,a,(size_t)b,false) || !user_range(p,c,(size_t)d,false)) { return UOS_EFAULT; }
        char from[RAMFS_PATH_MAX],to[RAMFS_PATH_MAX];user_copy(p,a,from,(size_t)b,false);user_copy(p,c,to,(size_t)d,false);
        for (size_t i=0;i<b;++i) { if (!from[i]) { return UOS_ERROR; } }for (size_t i=0;i<d;++i) { if (!to[i]) { return UOS_ERROR; } }
        from[b]=0;to[d]=0;r=vfs_move_in(process_root(p),p->cwd,from,to,f->x[8]==UOS_SYS_PUBLISH);
        switch (r) {
        case FS_OK:return 0;case FS_NOT_FOUND:return UOS_ENOENT;case FS_EXISTS:return UOS_EEXIST;
        case FS_BUSY:return UOS_EBUSY;case FS_CROSS_DEVICE:return UOS_EXDEV;case FS_READ_ONLY:return UOS_EROFS;case FS_IS_DIR:return UOS_EISDIR;
        case FS_ACCESS:return UOS_EACCES;
        default:return UOS_ERROR;
        }
    }
    case UOS_SYS_COPY:case UOS_SYS_FILEHASH:return file_operation(p,f);
    case UOS_SYS_SYNC:return user_vm_sync_files(&p->vm) && vfs_data_sync()==FS_OK ? 0 : UOS_ERROR;
    case UOS_SYS_ARG:if (a>=p->args.count) { return UOS_ERROR; }return string_out(p,b,c,p->args.bytes+p->args.offset[a]);
    case UOS_SYS_GETCWD:return string_out(p,a,b,visible_cwd(p));
    case UOS_SYS_PACKAGE_PATH: {
        if (process_root(p)) { return UOS_EACCES; }
        char name[17],path[RAMFS_PATH_MAX];
        if (!b || b>=sizeof(name)) { return UOS_ERROR; }
        if (!user_range(p,a,(size_t)b,false)) { return UOS_EFAULT; }
        user_copy(p,a,name,(size_t)b,false);
        for (size_t i=0;i<b;++i) { if (!name[i]) { return UOS_ERROR; } }
        name[b]=0;
        r=package_path(name,path);
        return r==FS_OK ? string_out(p,c,f->x[3],path) : r==FS_NOT_FOUND ? UOS_ENOENT : UOS_ERROR;
    }
    case UOS_SYS_SYSTEM_STATS:return system_stats(p,a,b);
    case UOS_SYS_VFS_CONTROL:return vfs_control(p,f);
    case UOS_SYS_NET_STATS:return net_stats(p,a,b);
    case UOS_SYS_FIREWALL:return p->namespaces.network ? UOS_EACCES : firewall_call(p,a,b,f->x[2]);
    case UOS_SYS_SOCKET_INFO:return socket_info(p,a,b,c,f->x[3]);
    case UOS_SYS_PROCESS_EVENTS:return pid_namespace(p) ? UOS_EACCES : events_call(p,a,b,c);
    case UOS_SYS_TIMER:return timer_call(p,f);
    case UOS_SYS_STAT:case UOS_SYS_READDIR:case UOS_SYS_CHDIR:return path_call(p,f);
    case UOS_SYS_MKDIR:case UOS_SYS_REMOVE:case UOS_SYS_REPLACE: {
        if (!b || b>=RAMFS_PATH_MAX || (f->x[8]==UOS_SYS_REMOVE && c>1) ||
            (f->x[8]==UOS_SYS_REPLACE && f->x[3]>VFS_BOOT_FILE_MAX)) { return UOS_ERROR; }
        if (!user_range(p,a,(size_t)b,false) || (f->x[8]==UOS_SYS_REPLACE && !user_range(p,c,(size_t)f->x[3],false))) { return UOS_EFAULT; }
        char requested[RAMFS_PATH_MAX],absolute[RAMFS_PATH_MAX];bool dir;
        user_copy(p,a,requested,(size_t)b,false);for (size_t i=0;i<b;++i) { if (!requested[i]) { return UOS_ERROR; } }requested[b]=0;
        if (f->x[8]==UOS_SYS_REMOVE) {
            r=vfs_resolve_in(process_root(p),p->cwd,requested,absolute,&dir,false);
            if (r==FS_OK && c) {
                if (ancestor(absolute,filesystem_cwd())) { return UOS_ERROR; }
                for (unsigned i=0;i<scheduled_slots();++i) {
                    const struct process *peer=task_at(scheduled_slot(i));
                    if (live(peer) && ancestor(absolute,peer->cwd)) { return UOS_ERROR; }
                }
            }
            if (r==FS_OK) { r=vfs_remove(absolute,c!=0); }
            return r==FS_OK ? 0 : r==FS_ACCESS ? UOS_EACCES : UOS_ERROR;
        }
        r=vfs_prepare_in(process_root(p),p->cwd,requested,absolute);if (r!=FS_OK) { return UOS_ERROR; }
        if (f->x[8]==UOS_SYS_MKDIR) { return vfs_mkdir(absolute)==FS_OK ? 0 : UOS_ERROR; }
        size_t bytes=(size_t)f->x[3];
        if (bytes>vfs_write_limit(absolute)) { return UOS_ERROR; }
        void *content=bytes<=sizeof(process_io.file) ? process_io.file : kvmalloc(bytes);
        if (!content) { return UOS_ENOMEM; }
        user_copy(p,c,content,bytes,false);
        r=vfs_write(absolute,content,bytes);
        if (content==process_io.file) { zero(content,bytes); }
        else { (void)kfree(content); }
        return r==FS_OK ? (int64_t)bytes : UOS_ERROR;
    }
    case UOS_SYS_UTC_TIME: {
        if (!user_range(p,a,sizeof(struct uos_utc_time),true)) { return UOS_EFAULT; }
        struct utc_sample now;
        if (system_utc(&now)!=UTC_OK) { return UOS_ENOTIME; }
        struct uos_utc_time out={now.seconds,now.age,now.remaining};
        user_copy(p,a,&out,sizeof(out),true);return 0;
    }
    case UOS_SYS_TRUST_CHECK: {
        unsigned char digest[32];
        if (!user_range(p,a,sizeof(digest),false)) { return UOS_EFAULT; }
        user_copy(p,a,digest,sizeof(digest),false);
        switch (system_trust_check(digest,b,c)) {
        case TRUST_OK:return 0;
        case TRUST_NO_TIME:return UOS_ENOTIME;
        case TRUST_UNKNOWN:return UOS_ENOENT;
        case TRUST_CERT_TIME:return UOS_ECERTTIME;
        }
        return UOS_ERROR;
    }
    case UOS_SYS_RANDOM: {
        unsigned char sample[UOS_RANDOM_MAX];
        if (!b || b>sizeof(sample)) { return UOS_ERROR; }
        if (!user_range(p,a,(size_t)b,true)) { return UOS_EFAULT; }
        bool ok=platform_random_bytes(sample,(size_t)b)==BLOCK_OK;
        if (ok) { user_copy(p,a,sample,(size_t)b,true); }
        crypto_wipe(sample,sizeof(sample));
        return ok ? 0 : UOS_ENORANDOM;
    }
    case UOS_SYS_FD_DUP:case UOS_SYS_FD_SET:case UOS_SYS_FD_LIST:return descriptor_call(p,f);
    case UOS_SYS_OPEN:
        if (!b || b>=RAMFS_PATH_MAX || c>(UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC|UOS_EXCL|UOS_APPEND|UOS_CLOEXEC)) { return UOS_ERROR; }
        if (!user_range(p,a,(size_t)b,false)) { return UOS_EFAULT; }
        user_copy(p,a,buffer,(size_t)b,false);for (size_t i=0;i<b;++i) { if (!buffer[i]) { return UOS_ERROR; } }buffer[b]=0;
        { uint64_t handle;r=kfile_open_in(p->owner,process_root(p),p->cwd,(const char *)buffer,(unsigned)c,&handle);
          if (r==FS_ACCESS) { return UOS_EACCES; }
          if (r!=FS_OK) { return r==FS_EXISTS && (c&UOS_EXCL) ? UOS_EEXIST : UOS_ERROR; }
          if (handle>INT64_MAX) { (void)kfile_close(p->owner,handle);return UOS_ERROR; }return (int64_t)handle; }
    case UOS_SYS_FSTAT: {
        if (!user_range(p,b,sizeof(struct uos_file_info),true)) { return UOS_EFAULT; }
        struct kfile_status status;
        r=kfile_stat(p->owner,a,&status);if (r!=FS_OK) { return file_error(r,true); }
        struct uos_file_info out={.bytes=status.bytes,.offset=status.offset,.flags=status.flags};
        user_copy(p,b,&out,sizeof(out),true);return 0;
    }
    case UOS_SYS_READ:case UOS_SYS_PREAD: {
        bool positioned=f->x[8]==UOS_SYS_PREAD;
        if (c>sizeof(buffer)) { return UOS_ERROR; }if (!user_range(p,b,(size_t)c,true)) { return UOS_EFAULT; }
        r=positioned ? kfile_pread(p->owner,a,buffer,(size_t)c,f->x[3],&count) :
                      kfile_read(p->owner,a,buffer,(size_t)c,&count);
        if (r!=FS_OK) { return file_error(r,positioned); }
        user_copy(p,b,buffer,count,true);return (int64_t)count;
    }
    case UOS_SYS_WRITE_FILE:case UOS_SYS_PWRITE: {
        bool positioned=f->x[8]==UOS_SYS_PWRITE;
        if (c>sizeof(buffer)) { return UOS_ERROR; }if (!user_range(p,b,(size_t)c,false)) { return UOS_EFAULT; }
        user_copy(p,b,buffer,(size_t)c,false);
        r=positioned ? kfile_pwrite(p->owner,a,buffer,(size_t)c,f->x[3],&count) :
                      kfile_write(p->owner,a,buffer,(size_t)c,&count);
        return r==FS_OK ? (int64_t)count : file_error(r,positioned);
    }
    case UOS_SYS_FTRUNCATE:
        r=kfile_truncate(p->owner,a,b);return r==FS_OK ? 0 : file_error(r,true);
    case UOS_SYS_SEEK: {
        uint32_t offset;if (c>2) { return UOS_ERROR; }r=kfile_seek(p->owner,a,(int64_t)b,(enum kfile_whence)c,&offset);return r==FS_OK ? (int64_t)offset : UOS_ERROR;
    }
    case UOS_SYS_CLOSE:return kfile_close(p->owner,a)==FS_OK ? 0 : UOS_ERROR;
    default:return UOS_ERROR;
    }
}
static bool heap_allocate_page(void *context,uint64_t *physical)
{ return allocate_backing(context,physical); }
static bool heap_release_page(void *context,uint64_t physical)
{ (void)context;return page_release_user(physical); }
static bool heap_publish(void *context,const struct user_mapping *maps,unsigned count)
{
    struct process *p=context;
    struct user_tables next={0};
    enum user_mmu_result result=user_mmu_build(&next,(const uint64_t *)(uintptr_t)kernel_root,
        maps,count,p->tables.writeback,&table_ops);
    if (result==USER_MMU_RELEASE) { child_cleanup_failed=true; }
    if (result!=USER_MMU_OK) { return false; }
    if (!user_vm_install(&p->vm,next.root.entries)) {
        if (!user_mmu_release(&next,&table_ops)) { child_cleanup_failed=true; }
        return false;
    }
    if (!charge_image(p,count,&next)) {
        ++p->pressure.quota_failures;
        if (!user_mmu_release(&next,&table_ops)) { child_cleanup_failed=true; }
        return false;
    }
    /* No CPU is executing this ASID while the boot CPU publishes changes.
     * Flush all references to the old tree, including walk-cache entries. */
    mmu_invalidate_asid(p->asid);++asid_updates;
    struct user_tables old=p->tables;
    p->tables=next;
    if (!user_mmu_release(&old,&table_ops)) { child_cleanup_failed=true; }
    return true;
}
static bool legacy_elf_fault(struct process *p,uint64_t address,bool write)
{
    const struct legacy_elf *backing=legacy_elf_at(p,address);
    if (!backing || (write && !(backing->segment.flags&APP_PF_W))) { return false; }
    const struct app_segment *s=&backing->segment;
    enum user_page_kind kind=s->flags&APP_PF_X ? USER_PAGE_RX : s->flags&APP_PF_W ? USER_PAGE_RW : USER_PAGE_RO;
    uint64_t offset=address-s->vaddr;
    unsigned bytes=offset<s->filesz ? (unsigned)(s->filesz-offset) : 0;
    if (bytes>PAGE_SIZE) { bytes=PAGE_SIZE; }
    if (!load_elf_page(p,address,kind,backing->data+(bytes ? offset : 0),bytes,backing->share && !write)) {
        return false;
    }
    if (!heap_publish(p,p->maps,p->map_count)) {
        if (!release_mapping(&p->maps[--p->map_count])) { child_cleanup_failed=true; }
        return false;
    }
    if (kind==USER_PAGE_RX) { mmu_publish_user_code(); }
    return true;
}
static bool cow_write(struct process *p,uint64_t first,uint64_t last)
{
    /* Other CPUs are out of EL0. Stage every changed mapping before
     * publishing the leaf so a failed cross-page write commits none. */
    struct { struct user_mapping old;unsigned index,slot;bool copied; } changes[USER_MAPPING_LIMIT];
    unsigned count=0;
    bool private=false;
    for (unsigned i=0;i<p->map_count;++i) {
        struct user_mapping *map=&p->maps[i];
        if (map->virtual_address<first || map->virtual_address>last) { continue; }
        unsigned slot=shared_elf_slot(map);
        bool fork=map->kind==USER_PAGE_COW;
        if (!fork && (slot==ELF_SHARED_LIMIT || !shared_elf[slot].cow)) { continue; }
        private|=fork;
        unsigned refs=fork ? page_references(map->physical) : shared_elf[slot].refs;
        bool copied=refs>1;
        uint64_t physical=map->physical;
        if (!refs || (copied && !allocate_backing(p,&physical))) { goto fail; }
        if (copied) { copy((void *)(uintptr_t)physical,(const void *)(uintptr_t)map->physical,PAGE_SIZE); }
        changes[count].old=*map;changes[count].index=i;changes[count].slot=slot;changes[count++].copied=copied;
        map->kind=USER_PAGE_RW;map->physical=physical;
    }
    if (!count || !heap_publish(p,p->maps,p->map_count)) { goto fail; }
    for (unsigned i=0;i<count;++i) {
        if (changes[i].slot<ELF_SHARED_LIMIT) {
            --shared_elf[changes[i].slot].refs;
            if (changes[i].copied) { ++cow_copies; } else { ++cow_promotions; }
        } else if (changes[i].copied) {
            if (!page_release_user(changes[i].old.physical)) { child_cleanup_failed=true; }
            ++fork_copies;
        } else { ++fork_promotions; }
    }
    return true;
fail:
    while (count) {
        --count;
        struct user_mapping *map=&p->maps[changes[count].index];
        if (changes[count].copied && !heap_release_page(p,map->physical)) { child_cleanup_failed=true; }
        *map=changes[count].old;
    }
    if (private) { ++fork_cow_failures; } else { ++cow_failures; }
    return false;
}
static bool stack_grow(struct process *p,uint64_t first)
{
    unsigned count=p->map_count;
    for (uint64_t va=first;va<p->stack_low;va+=PAGE_SIZE) {
        uint64_t physical;
        if (count==USER_MAPPING_LIMIT || !allocate_backing(p,&physical)) { goto fail; }
        p->maps[count++]=(struct user_mapping){va,physical,USER_PAGE_RW};
    }
    if (!heap_publish(p,p->maps,count)) { goto fail; }
    p->stack_low=first;p->map_count=count;return true;
fail:
    while (count>p->map_count) {
        if (!heap_release_page(p,p->maps[--count].physical)) { child_cleanup_failed=true; }
    }
    return false;
}
static uint64_t region_address(const struct vm_region *region)
{ return USER_VM_BASE+(uint64_t)(region-regions)*USER_VM_REGION_PAGES*4096; }
static unsigned thread_count(const struct process *owner)
{
    unsigned count=0;
    for (unsigned i=0;i<total;++i) {
        const struct process *thread=task_at(i);
        count+=thread && thread->thread_stack && thread->parent==owner->slot;
    }
    return count;
}
static bool shared_word_at(struct process *p,uint64_t address,bool write,struct shared_word *word)
{
    if (address%sizeof(uint32_t)) { return false; }
    struct process *space=address_space(p);
    if (user_mmap_address(address)) {
        if (user_vm_shared_word(&space->vm,address,write,word)) { return true; }
        if (!(p->thread_stack || thread_count(space)) || !user_vm_private_word(&space->vm,address,write)) {
            return false;
        }
        *word=(struct shared_word){space,address};
        return true;
    }
    if (!user_vm_address(address)) {
        struct user_translation mapping;
        if (!(p->thread_stack || thread_count(space)) || !process_translation(p,address,&mapping) ||
            mapping.kind==USER_PAGE_RX) { return false; }
        mapping.physical&=~(PAGE_SIZE-1);
        if (write && mapping.kind!=USER_PAGE_RW &&
            !cow_present(space,address&~(PAGE_SIZE-1),&mapping)) { return false; }
        *word=(struct shared_word){space,address};
        return true;
    }
    const struct vm_region *region=&regions[(address-USER_VM_BASE)/(USER_VM_REGION_PAGES*PAGE_SIZE)];
    uint64_t offset=address-region_address(region);
    if (!region->token || region->file_backed || region->demand ||
        offset>=region->bytes || sizeof(uint32_t)>region->bytes-offset ||
        (region->creator!=space->owner && !(region->peer==space->owner && region->peer_mapped))) { return false; }
    struct user_translation mapping;
    if (!user_mmu_lookup(&space->tables,address,&mapping) || (write && mapping.kind!=USER_PAGE_RW)) { return false; }
    *word=(struct shared_word){region,offset};
    return true;
}
static int64_t word_wake(const struct shared_word *word,unsigned count)
{
    unsigned woken=0;
    uint64_t now=timer_ticks();
    /* Publish stores preceding this syscall before making the waiters ready. */
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    struct futex_link *link=futex_first(&futex_waits,*word);
    while (link && woken<count) {
        struct process *peer=(struct process *)((char *)link - offsetof(struct process,futex_link));
        link=futex_next(link,*word);
        if (!live(peer)) { continue; }
        if (peer->wake.at<=now) { wait_complete(peer,UOS_ETIMEDOUT);continue; }
        wait_complete(peer,0);
        ++woken;
    }
    return woken;
}
static struct process *futex_waiter(struct futex_link *link)
{ return (struct process *)((char *)link - offsetof(struct process,futex_link)); }

static void pi_priorities(void)
{
    for (struct process *p=tasks;p;p=p->next) { p->inherited=0; }
    /* Cycle checks at lock acquisition bound the dependency graph. */
    for (unsigned pass=0;pass<PI_MUTEX_LIMIT;++pass) {
        bool changed=false;
        for (struct process *p=tasks;p;p=p->next) {
            if (!p->pi_wait) { continue; }
            struct process *owner=p->pi_wait->owner;
            unsigned priority=p->inherited>p->quantum_ticks ? p->inherited : p->quantum_ticks;
            if (owner && owner->inherited<priority) { owner->inherited=priority;changed=true; }
        }
        if (!changed) { break; }
    }
    for (struct process *p=tasks;p;p=p->next) {
        if (p->boost==p->inherited) { continue; }
        p->boost=p->inherited;
        p->slice_left=0;
        refresh_ready(p);
    }
}

static void pi_handoff(struct process_pi_mutex *lock,bool died)
{
    uint64_t now=timer_ticks();
    struct process *best=NULL;
    for (struct futex_link *link=futex_first(&pi_waits,lock->word);link;) {
        struct process *p=futex_waiter(link);
        link=futex_next(link,lock->word);
        if (p->wake.at<=now) { wait_complete(p,UOS_ETIMEDOUT); }
        else if (!best || effective_quantum(p)>effective_quantum(best)) { best=p; }
    }
    lock->owner=best;
    if (best) { wait_complete(best,died ? UOS_EOWNERDEAD : 0); }
    else { lock->word=(struct shared_word){0};pi_priorities(); }
}

static void pi_revoke(const struct process *space,uint64_t start,uint64_t bytes)
{
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        struct process_pi_mutex *lock=&pi_mutexes[i];
        if (lock->word.object!=space || lock->word.offset<start || lock->word.offset-start>=bytes) { continue; }
        lock->owner=NULL;
        struct futex_link *link;
        while ((link=futex_first(&pi_waits,lock->word))) { wait_complete(futex_waiter(link),UOS_EFAULT); }
        lock->word=(struct shared_word){0};
    }
}

static void pi_cleanup(struct process *p)
{
    if (p->pi_wait) {
        futex_remove(&pi_waits,&p->futex_link);p->pi_wait=NULL;
        pi_priorities();
    }
    if (!p->thread_stack) { pi_revoke(p,0,UINT64_MAX);return; }
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        if (pi_mutexes[i].owner==p) { pi_handoff(&pi_mutexes[i],true); }
    }
}

static int64_t pi_call(struct process *p,uint64_t address,uint64_t timeout,bool unlock)
{
    if (address%sizeof(uint32_t) || !user_range(p,address,sizeof(uint32_t),true)) { return UOS_EFAULT; }
    const struct process *space=address_space(p);
    if (user_mmap_address(address) && !user_vm_private_word(&space->vm,address,true)) { return UOS_EFAULT; }
    struct shared_word word={space,address};
    struct process_pi_mutex *lock=NULL,*free=NULL;
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        struct process_pi_mutex *entry=&pi_mutexes[i];
        if (entry->word.object==space && entry->word.offset==address) { lock=entry;break; }
        if (!entry->owner && !free) { free=entry; }
    }
    if (unlock) {
        if (!lock || lock->owner!=p) { return UOS_EACCES; }
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        pi_handoff(lock,false);
        return 0;
    }
    if (timeout>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    if (!lock) {
        if (!free) { return UOS_ENOSPC; }
        *free=(struct process_pi_mutex){word,p};
        return 0;
    }
    if (p->slot>=SERVICE_SLOT_BASE) { return UOS_EBUSY; }
    for (const struct process *owner=lock->owner;owner;owner=owner->pi_wait ? owner->pi_wait->owner : NULL) {
        if (owner==p) { return UOS_EDEADLK; }
    }
    if (p->pending_signals) { return UOS_EINTR; }
    if (!timeout) { return UOS_ETIMEDOUT; }
    if (!wait_arm(p,WORD_WAIT,wait_until(timeout))) { return UOS_ERROR; }
    p->pi_wait=lock;p->wait_address=address;
    futex_enqueue(&pi_waits,&p->futex_link,word);
    ++p->sleeps;
    pi_priorities();
    return 0;
}

static int64_t word_call(struct process *p,const struct exception_frame *f)
{
    uint64_t address=f->x[0],value=f->x[1],timeout=f->x[2];
    bool wake=f->x[8]==UOS_SYS_WORD_WAKE;
    if (value==UOS_FUTEX_PI) { return pi_call(p,address,timeout,wake); }
    if (value>UINT32_MAX || (!wake && timeout>UOS_WAIT_MAX_MS)) { return UOS_ERROR; }
    struct shared_word word;
    if (!shared_word_at(p,address,wake,&word)) { return UOS_EFAULT; }
    if (wake) { return word_wake(&word,(unsigned)value); }

    struct user_translation mapping;
    if (!user_range(p,address,sizeof(uint32_t),false) || !process_translation(p,address,&mapping)) { return UOS_EFAULT; }
    /* The boot CPU serializes compare/enqueue with every wake and revoke,
     * including the syscalls brokered by secondary CPUs. */
    const uint32_t *backing=(const uint32_t *)(uintptr_t)mapping.physical;
    uint32_t observed;
    /* Handoff runs on Armv8.0 as well as CPUs with RCpc acquire loads. */
    __asm__ volatile("ldar %w0, %1" : "=r"(observed) : "Q"(*backing) : "memory");
    if (observed!=(uint32_t)value) { return UOS_EAGAIN; }
    if (p->pending_signals) { return UOS_EINTR; }
    if (!timeout) { return UOS_ETIMEDOUT; }
    if (!wait_arm(p,WORD_WAIT,wait_until(timeout))) { return UOS_ERROR; }
    futex_enqueue(&futex_waits,&p->futex_link,word);
    p->wait_address=address;
    ++p->sleeps;
    return 0;
}
static void word_unmapped(const struct process *space,uint64_t start,uint64_t bytes)
{
    pi_revoke(space,start,bytes);
    for (unsigned i=0;i<scheduled_slots();++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (live(p) && p->status==WORD_WAIT && address_space(p)==space &&
            p->wait_address>=start && p->wait_address-start<bytes) { wait_complete(p,UOS_EFAULT); }
    }
}
static void word_heap_trimmed(struct process *space)
{
    for (unsigned i=0;i<PI_MUTEX_LIMIT;++i) {
        struct process_pi_mutex *lock=&pi_mutexes[i];
        struct user_translation translation;
        if (lock->word.object==space && !process_translation(space,lock->word.offset,&translation)) {
            pi_revoke(space,lock->word.offset,sizeof(uint32_t));
        }
    }
    for (struct process *p=tasks;p;p=p->next) {
        if (p->status!=WORD_WAIT || p->futex_link.word.object!=space) { continue; }
        struct user_translation translation;
        if (!process_translation(p,p->wait_address,&translation)) { wait_complete(p,UOS_EFAULT); }
    }
}
static const struct vm_region *vm_demand_at(const struct process *p,uint64_t address)
{
    if (address<USER_VM_BASE) { return NULL; }
    uint64_t index=(address-USER_VM_BASE)/(USER_VM_REGION_PAGES*4096);
    if (index>=USER_VM_REGIONS) { return NULL; }
    const struct vm_region *r=&regions[index];
    return r->demand && r->creator==p->owner && address-region_address(r)<(uint64_t)r->pages*PAGE_SIZE ? r : NULL;
}
static unsigned vm_resident(const struct vm_region *r)
{
    unsigned count=0;
    for (unsigned i=0;i<r->pages;++i) { count+=r->physical[i]!=0; }
    return count;
}
static bool vm_fits(const struct process *p,unsigned pages)
{
    unsigned mapped=0;
    for (unsigned i=0;i<p->map_count;++i) { mapped+=user_vm_address(p->maps[i].virtual_address); }
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        const struct vm_region *r=&regions[i];
        if (r->demand && r->creator==p->owner) { mapped+=r->pages-vm_resident(r); }
    }
    return mapped<=USER_VM_MAPPED_PAGES && pages<=USER_VM_MAPPED_PAGES-mapped;
}
static int64_t vm_attach(struct process *p,struct vm_region *region,enum user_page_kind kind)
{
    if (!vm_fits(p,region->pages)) { return UOS_ENOSPC; }
    uint64_t address=region_address(region);
    for (unsigned i=0;i<region->pages;++i) {
        p->maps[p->map_count+i]=(struct user_mapping){address+(uint64_t)i*4096,region->physical[i],kind};
    }
    uint64_t refused=p->pressure.quota_failures;
    if (!heap_publish(p,p->maps,p->map_count+region->pages)) {
        return p->pressure.quota_failures!=refused ? UOS_ENOMEM : UOS_ERROR;
    }
    p->map_count+=region->pages;
    return (int64_t)address;
}
static bool vm_rights_valid(uint64_t rights)
{ return rights==UOS_READ || rights==(UOS_READ|UOS_WRITE); }

static enum user_page_kind vm_page_kind(unsigned rights)
{ return rights&UOS_WRITE ? USER_PAGE_RW : USER_PAGE_RO; }

static bool vm_fault_in(struct process *p,uint64_t first,uint64_t last)
{
    unsigned count=p->map_count;
    for (uint64_t va=first;va<=last;va+=4096) {
        struct user_translation t;
        if (user_mmu_lookup(&p->tables,va,&t)) { continue; }
        const struct vm_region *r=vm_demand_at(p,va);
        uint64_t physical;
        if (!r || r->physical[(va-region_address(r))/4096] || count==USER_MAPPING_LIMIT || !heap_allocate_page(p,&physical)) { goto fail; }
        p->maps[count++]=(struct user_mapping){va,physical,vm_page_kind(r->live_rights)};
        size_t offset=(size_t)(va-region_address(r));
        if (r->boot_handle && offset<r->boot_bytes) {
            size_t want=r->boot_bytes-offset,got=0;
            if (want>PAGE_SIZE) { want=PAGE_SIZE; }
            if (kfile_pread(vm_file_owner(p->owner),r->boot_handle,(void *)(uintptr_t)physical,
                           want,r->file_offset+offset,&got)!=FS_OK || got!=want) { goto fail; }
        }
    }
    if (!heap_publish(p,p->maps,count)) { goto fail; }
    for (;p->map_count<count;++p->map_count) {
        const struct user_mapping *m=&p->maps[p->map_count];
        struct vm_region *r=&regions[(m->virtual_address-USER_VM_BASE)/(USER_VM_REGION_PAGES*4096)];
        r->physical[(m->virtual_address-region_address(r))/4096]=m->physical;
    }
    return true;
fail:
    while (count>p->map_count) {
        if (!heap_release_page(p,p->maps[--count].physical)) { child_cleanup_failed=true; }
    }
    return false;
}

static struct vm_region *vm_reserve(struct process *p,unsigned pages,unsigned bytes,unsigned rights)
{
    if (!vm_fits(p,pages) || region_sequence==UINT64_MAX) { return NULL; }
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        struct vm_region *region=&regions[i];
        if (region->token) { continue; }
        region->token=++region_sequence;
        region->creator=p->owner;
        region->bytes=bytes;
        region->owner_rights=rights;
        return region;
    }
    return NULL;
}

static int64_t vm_back_pages(struct process *p,struct vm_region *region,unsigned pages)
{
    for (;region->pages<pages;++region->pages) {
        if (!heap_allocate_page(p,&region->physical[region->pages])) { return UOS_ENOMEM; }
    }
    return 0;
}

static int64_t vm_finish(struct process *p,struct vm_region *region,uint64_t out,int64_t result)
{
    if (!result) { result=vm_attach(p,region,vm_page_kind(region->owner_rights)); }
    if (result<0) {
        if (!vm_release(region,p->owner)) { child_cleanup_failed=true; }
        return result;
    }
    user_copy(p,out,&region->token,sizeof(region->token),true);
    return result;
}

static int64_t vm_create(struct process *p,const struct exception_frame *f)
{
    uint64_t peer_pid=f->x[0],pages=f->x[1],rights=f->x[2],out=f->x[3];
    if (!pages || pages>USER_VM_REGION_PAGES || (peer_pid ? !vm_rights_valid(rights) : rights!=0)) { return UOS_ERROR; }
    if (!user_range(p,out,sizeof(uint64_t),true)) { return UOS_EFAULT; }
    struct process *peer=peer_pid ? owned_child(peer_pid) : NULL;
    if (peer_pid && (!peer || !live(peer))) { return UOS_ECHILD; }
    if (peer && peer->namespaces.ipc!=p->namespaces.ipc) { return UOS_EACCES; }
    struct vm_region *region=vm_reserve(p,(unsigned)pages,(unsigned)pages*4096,UOS_READ|UOS_WRITE);
    if (!region) { return UOS_ENOSPC; }
    region->peer=peer ? peer->owner : 0;
    region->peer_rights=(unsigned)rights;
    return vm_finish(p,region,out,vm_back_pages(p,region,(unsigned)pages));
}

static int64_t vm_create_demand(struct process *p,const struct exception_frame *f)
{
    uint64_t pages=f->x[0],rights=f->x[1],out=f->x[2];
    if (!pages || pages>USER_VM_REGION_PAGES || !vm_rights_valid(rights)) { return UOS_ERROR; }
    if (!user_range(p,out,sizeof(uint64_t),true)) { return UOS_EFAULT; }
    struct vm_region *region=vm_reserve(p,(unsigned)pages,(unsigned)pages*4096,(unsigned)rights);
    if (!region) { return UOS_ENOSPC; }
    region->demand=true;
    region->pages=(unsigned)pages;
    region->live_rights=(unsigned)rights;
    user_copy(p,out,&region->token,sizeof(region->token),true);
    return (int64_t)region_address(region);
}

static int64_t vm_boot_file(struct process *p,const struct exception_frame *f)
{
    uint64_t handle=f->x[0],offset=f->x[1],bytes=f->x[2],out=f->x[3];
    if (!bytes || bytes>USER_VM_REGION_PAGES*4096ULL) { return UOS_ERROR; }
    if (!user_range(p,out,sizeof(uint64_t),true)) { return UOS_EFAULT; }
    struct kfile_status file;
    enum fs_result result=kfile_stat(p->owner,handle,&file);
    if (result!=FS_OK) { return file_error(result,true); }
    if (offset>file.bytes) { return UOS_ERROR; }
    unsigned pages=(unsigned)((bytes+4095)/4096);
    struct vm_region *region=vm_reserve(p,pages,(unsigned)bytes,UOS_READ);
    if (!region) { return UOS_ENOSPC; }
    result=kfile_pin_boot(p->owner,handle,vm_file_owner(p->owner),&region->boot_handle);
    if (result!=FS_OK) {
        (void)vm_release(region,p->owner);
        if (result==FS_NO_HANDLES) { return UOS_ENOSPC; }
        if (result==FS_ACCESS) { return UOS_EACCES; }
        return file_error(result,true);
    }
    uint64_t available=file.bytes-offset;
    region->boot_bytes=(unsigned)(bytes<available ? bytes : available);
    region->file_backed=true;region->file_offset=offset;
    region->demand=true;region->pages=pages;region->live_rights=UOS_READ;
    user_copy(p,out,&region->token,sizeof(region->token),true);
    return (int64_t)region_address(region);
}

static int64_t vm_file(struct process *p,const struct exception_frame *f)
{
    uint64_t handle=f->x[0],offset=f->x[1],bytes=f->x[2],rights=f->x[3],out=f->x[4];
    if (!bytes || bytes>USER_VM_REGION_PAGES*4096ULL || !vm_rights_valid(rights)) { return UOS_ERROR; }
    if (!user_range(p,out,sizeof(uint64_t),true)) { return UOS_EFAULT; }
    struct kfile_status file;
    enum fs_result status=kfile_stat(p->owner,handle,&file);
    if (status!=FS_OK) { return file_error(status,true); }
    if (!(file.flags&KFILE_READ)) { return UOS_EACCES; }
    if (offset>file.bytes) { return UOS_ERROR; }
    unsigned pages=(unsigned)((bytes+4095)/4096);
    struct vm_region *region=vm_reserve(p,pages,(unsigned)bytes,(unsigned)rights);
    if (!region) { return UOS_ENOSPC; }
    region->file_backed=true;region->file_offset=offset;
    int64_t result=vm_back_pages(p,region,pages);
    size_t remaining=(size_t)(file.bytes-offset);
    if (remaining>bytes) { remaining=(size_t)bytes; }
    for (unsigned i=0;!result && remaining;++i) {
        size_t want=remaining>4096 ? 4096 : remaining,got=0;
        status=kfile_pread(p->owner,handle,(void *)(uintptr_t)region->physical[i],want,offset+(uint64_t)i*4096,&got);
        if (status!=FS_OK || got!=want) { result=UOS_ERROR; }
        remaining-=want;
    }
    return vm_finish(p,region,out,result);
}

static bool vm_change(struct process *p,const struct vm_region *region,bool remove,enum user_page_kind kind)
{
    uint64_t address=region_address(region);
    struct user_mapping next[USER_MAPPING_LIMIT];
    unsigned count=0,changed=0;
    for (unsigned i=0;i<p->map_count;++i) {
        struct user_mapping row=p->maps[i];
        if (row.virtual_address>=address && row.virtual_address-address<region->pages*4096ULL) {
            ++changed;
            if (remove) { continue; }
            row.kind=kind;
        }
        next[count++]=row;
    }
    unsigned resident=region->demand ? vm_resident(region) : region->pages;
    if (changed!=resident || (changed && !heap_publish(p,next,count))) { return false; }
    copy(p->maps,next,count*sizeof(next[0]));p->map_count=count;
    if (remove) { word_unmapped(p,address,region->pages*PAGE_SIZE); }
    return true;
}

static int64_t vm_info(struct process *p,uint64_t pid,uint64_t out)
{
    const struct process *target=pid ? owned_child(pid) : p;
    if (!target) { return UOS_ECHILD; }
    if (!user_range(p,out,sizeof(struct uos_vm_info),true)) { return UOS_EFAULT; }
    struct uos_vm_info info={.pid=visible_pid(p,target),.page_limit=USER_VM_MAPPED_PAGES};
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        const struct vm_region *r=&regions[i];
        bool owner=r->creator==target->owner;
        if (!owner && !(r->peer==target->owner && r->peer_mapped)) { continue; }
        uint64_t address=region_address(r);
        struct user_translation map;
        if (!r->demand && !user_mmu_lookup(&target->tables,address,&map)) { return UOS_ERROR; }
        struct uos_vm_entry *e=&info.entries[info.count++];
        if (target==p) { e->address=address;e->token=r->token;e->file_offset=r->file_offset; }
        e->bytes=r->bytes;e->pages=r->pages;
        e->rights=r->demand ? r->live_rights : UOS_READ|(map.kind==USER_PAGE_RW ? UOS_WRITE : 0);
        e->ceiling=owner ? r->owner_rights : r->peer_rights;
        e->flags=(r->file_backed ? UOS_VM_FILE_BACKED : 0) | (r->peer ? UOS_VM_SHARED : 0) | (owner ? 0 : UOS_VM_PEER);
        if (r->demand) { e->flags|=UOS_VM_DEMAND;e->resident_pages=vm_resident(r); }
        info.pages+=e->pages;
    }
    user_copy(p,out,&info,sizeof(info),true);
    return 0;
}
static int64_t vm_call(struct process *p,struct exception_frame *f)
{
    if (f->x[8]==UOS_SYS_VM_CREATE) { return vm_create(p,f); }
    if (f->x[8]==UOS_SYS_VM_RESERVE) { return vm_create_demand(p,f); }
    if (f->x[8]==UOS_SYS_VM_BOOT_FILE) { return vm_boot_file(p,f); }
    if (f->x[8]==UOS_SYS_VM_FILE) { return vm_file(p,f); }
    if (f->x[8]==UOS_SYS_VM_INFO) { return vm_info(p,f->x[0],f->x[1]); }
    struct vm_region *region=NULL;
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        if (f->x[0] && regions[i].token==f->x[0]) { region=&regions[i];break; }
    }
    if (!region) { return UOS_ENOENT; }
    bool creator=region->creator==p->owner,peer=region->peer==p->owner;
    if (f->x[8]==UOS_SYS_VM_MAP) {
        if (!peer || region->peer_mapped || !ipc_peer(p,visible_pid(p,ipc_owner(region->creator)))) { return UOS_ENOENT; }
        int64_t address=vm_attach(p,region,vm_page_kind(region->peer_rights));
        if (address>0) { region->peer_mapped=true; }
        return address;
    }
    if (f->x[8]==UOS_SYS_VM_REVOKE) {
        if (!creator || !region->peer) { return UOS_ENOENT; }
        if (region->peer_mapped) {
            struct process *mapped=owned_child((region->peer&~(1ULL<<63))+1);
            if (!mapped || !vm_change(mapped,region,true,USER_PAGE_RO)) { return UOS_ERROR; }
        }
        (void)vm_release(region,region->peer);
        return 0;
    }
    if (!creator && !(peer && region->peer_mapped)) { return UOS_ENOENT; }
    if (f->x[8]==UOS_SYS_VM_PROTECT) {
        uint64_t rights=f->x[1];
        if (!vm_rights_valid(rights)) { return UOS_ERROR; }
        if (rights&~(uint64_t)(creator ? region->owner_rights : region->peer_rights)) { return UOS_EACCES; }
        if (!vm_change(p,region,false,vm_page_kind((unsigned)rights))) { return UOS_ERROR; }
        if (region->demand) { region->live_rights=(unsigned)rights; }
        return 0;
    }
    if (!vm_change(p,region,true,USER_PAGE_RO)) { return UOS_ERROR; }
    if (vm_release(region,p->owner)) { return 0; }
    child_cleanup_failed=true;stop_process(p,FAULTED,126,0);
    return UOS_ERROR;
}

static bool thread_stack_overlaps(const struct process *owner,uint64_t base,uint64_t length)
{
    for (unsigned i=0;i<total;++i) {
        const struct process *thread=task_at(i);
        if (!thread || !thread->thread_stack || thread->parent!=owner->slot) { continue; }
        if (base<thread->thread_stack+THREAD_STACK_BYTES && thread->thread_stack<base+length) { return true; }
    }
    return false;
}
static int64_t general_vm_call(struct process *p,const struct exception_frame *f)
{
    uint64_t address=f->x[0],bytes=f->x[1];
    uint64_t length=bytes<=USER_MMAP_SIZE ? (bytes+PAGE_SIZE-1)&~(PAGE_SIZE-1) : 0;
    if ((f->x[8]==UOS_SYS_MPROTECT || f->x[8]==UOS_SYS_MUNMAP) &&
        length && user_mmap_address(address) && thread_stack_overlaps(p,address,length)) { return UOS_EBUSY; }
    switch (f->x[8]) {
    case UOS_SYS_MMAP: {
        uint64_t flags=f->x[3],owner=p->owner,handle=f->x[4];
        if ((flags&UOS_MAP_JIT) && exec_signature_required()) { return UOS_EACCES; }
        if (flags&UOS_MAP_NUMBERED) {
            if (flags&UOS_MAP_ANON) { return UOS_ERROR; }
            if (handle>=UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
            handle=descriptor_file(p,p->numbered[handle],&owner);
            if (!handle) { return UOS_EBADF; }
            flags&=~(uint64_t)UOS_MAP_NUMBERED;
        }
        return user_vm_map(&p->vm,p->tables.root.entries,address,bytes,f->x[2],flags,owner,handle,f->x[5],
                           (p->permissions&UOS_ALLOW_FILE_WRITE)!=0);
    }
    case UOS_SYS_MPROTECT: {
        if ((f->x[2]&UOS_PROT_EXEC) && exec_signature_required()) { return UOS_EACCES; }
        int64_t result=user_vm_protect(&p->vm,p->asid,address,bytes,f->x[2]);
        if (!result && !f->x[2]) { word_unmapped(p,address,length); }
        else if (!result && !(f->x[2]&UOS_WRITE)) { pi_revoke(p,address,length); }
        return result;
    }
    case UOS_SYS_MSYNC:return user_vm_sync(&p->vm,address,bytes);
    default: {
        int64_t result=user_vm_unmap(&p->vm,p->tables.root.entries,p->asid,address,bytes);
        if (!result) { word_unmapped(p,address,length); }
        if (!charge_image(p,p->map_count,&p->tables)) { child_cleanup_failed=true; }
        return result;
    }
    }
}
static struct uos_memory_info memory_snapshot(const struct process *p)
{
    return (struct uos_memory_info){PAGE_SIZE,USER_HEAP_PAGES,p->heap.live,p->heap.peak,p->heap.allocations,p->heap.free_calls};
}
static struct uos_memory_pressure pressure_snapshot(const struct process *p)
{
    struct uos_memory_pressure info=p->pressure;
    info.free_pages=USER_HEAP_PAGES-p->heap.live;
    info.largest_run=user_heap_largest_free_run(&p->heap);
    return info;
}
static int64_t memory_call(struct process *p,struct exception_frame *f)
{
    if (f->x[8]==UOS_SYS_MEMORY_PRESSURE) {
        if (!user_range(p,f->x[0],sizeof(struct uos_memory_pressure),true)) { return UOS_EFAULT; }
        struct uos_memory_pressure info=pressure_snapshot(p);
        user_copy(p,f->x[0],&info,sizeof(info),true);return 0;
    }
    if (f->x[8]==UOS_SYS_MEMORY_INFO) {
        if (!user_range(p,f->x[0],sizeof(struct uos_memory_info),true)) { return UOS_EFAULT; }
        struct uos_memory_info info=memory_snapshot(p);
        user_copy(p,f->x[0],&info,sizeof(info),true);return 0;
    }
    struct user_heap_ops ops={heap_allocate_page,heap_release_page,heap_publish,p};enum user_heap_result r;uint64_t address=0;
    uint64_t refused=p->pressure.quota_failures;
    if (f->x[8]==UOS_SYS_ALLOC_PAGES) {
        if (!f->x[0] || f->x[0]>USER_HEAP_PAGES) { return UOS_ERROR; }
        r=user_heap_allocate(&p->heap,p->maps,&p->map_count,(unsigned)f->x[0],&ops,&address);
    } else if (f->x[8]==UOS_SYS_RESIZE_PAGES) {
        if (!f->x[1] || f->x[1]>USER_HEAP_PAGES) { return UOS_ERROR; }
        r=user_heap_resize(&p->heap,p->maps,&p->map_count,f->x[0],(unsigned)f->x[1],&ops);
    } else { r=user_heap_free(&p->heap,p->maps,&p->map_count,f->x[0],&ops); }
    if (r==USER_HEAP_CORRUPT) { child_cleanup_failed=true;stop_process(p,FAULTED,126,0); }
    switch (r) {
    case USER_HEAP_QUOTA:++p->pressure.quota_failures;return UOS_ENOMEM;
    case USER_HEAP_FRAGMENTED:++p->pressure.fragmentation_failures;return UOS_ENOMEM;
    case USER_HEAP_NO_MEMORY:++p->pressure.backing_failures;return UOS_ENOMEM;
    case USER_HEAP_MAP_FAILED:
        if (p->pressure.quota_failures!=refused) { return UOS_ENOMEM; }
        ++p->pressure.mapping_failures;break;
    default:break;
    }
    if (r==USER_HEAP_OK && f->x[8]!=UOS_SYS_ALLOC_PAGES) { word_heap_trimmed(p); }
    return r==USER_HEAP_OK ? (int64_t)address : UOS_ERROR;
}
static int64_t replace_image(struct process *p,uint64_t address,uint64_t path_address,uint64_t env_address,
                             struct exception_frame *f)
{
    if (has_children()) { return UOS_EBUSY; }
    if (!user_range(p,address,sizeof(struct app_args),false)) { return UOS_EFAULT; }
    struct app_args args;user_copy(p,address,&args,sizeof(args),false);
    if (!app_args_valid(&args) || p->execs==UINT64_MAX) { return UOS_ERROR; }
    const char *path=args.bytes;
    const struct app_environment *environment=&p->environment;
    char requested[RAMFS_PATH_MAX];
    struct app_environment updated;
    if (path_address) {
        if (!user_range(p,path_address,sizeof(requested),false)) { return UOS_EFAULT; }
        user_copy(p,path_address,requested,sizeof(requested),false);
        size_t count=0;
        while (count<sizeof(requested) && requested[count]) { ++count; }
        if (!count || count==sizeof(requested)) { return UOS_ERROR; }
        char canonical[RAMFS_PATH_MAX];bool directory;
        enum fs_result access=vfs_resolve_in(process_root(p),p->cwd,requested,canonical,&directory,true);
        if (access!=FS_OK) { return numbered_error(access); }
        struct fs_metadata mode;
        if (directory || vfs_metadata(canonical,&mode)!=FS_OK || !(mode.mode&0100)) { return UOS_EACCES; }
        path=requested;
        struct app_environment input={0};
        if (env_address) {
            if (!user_range(p,env_address,sizeof(input),false)) { return UOS_EFAULT; }
            user_copy(p,env_address,&input,sizeof(input),false);
        }
        if (input.count>APP_ENV_LIMIT) { return UOS_ERROR; }
        app_env_init(&updated);
        for (unsigned i=0;i<input.count;++i) {
            const struct app_env_entry *e=&input.entries[i];
            if (app_env_set(&updated,e->name,e->value)!=APP_ENV_OK) { return UOS_ERROR; }
        }
        environment=&updated;
    }
    struct process *staged=&process_staging;
    zero(staged,sizeof(*staged));
    staged->namespaces=p->namespaces;
    staged->syscall_filter=p->syscall_filter;
    staged->next_namespace_pid=p->next_namespace_pid;
    /* The kernel root is active. Old pages, handles and frame remain intact
     * until every ELF byte, allocation and new table has been prepared. */
    bool loaded=load_at(staged,path,p->cwd,&args,environment,p->owner);
    zero(process_io.elf,sizeof(process_io.elf));
    unsigned old_charge=p->page_charge;
    if (!loaded || !resize_charge(p,image_charge(staged->map_count,&staged->tables,&staged->vm))) {
        if (!release_memory(staged)) { child_cleanup_failed=true; }
        zero(staged,sizeof(*staged));return loaded ? UOS_ENOMEM : UOS_ERROR;
    }
    staged->page_charge=p->page_charge;
    staged->group=p->group;
    staged->parent=p->parent;staged->deadline=p->deadline;staged->permissions=p->permissions;staged->file_mask=p->file_mask;
    staged->vt=p->vt;staged->tty_flags_xor=p->tty_flags_xor;staged->uid=p->uid;staged->gid=p->gid;
    staged->slot=p->slot;staged->last_cpu=p->last_cpu;
    staged->next=p->next;
    staged->ready_link=p->ready_link;
    staged->terminal_idle=p->terminal_idle;
    if (!budget_seconds && p==task_at(0) && !p->execs) {
        staged->deadline=timer_ticks()+timer_frequency()*30;
    }
    staged->io_failed=p->io_failed;
    staged->pipe_stage=p->pipe_stage;
    staged->calls=p->calls;staged->dispatches=p->dispatches;
    staged->quantum_ticks=p->quantum_ticks;staged->slice_left=p->slice_left;
    inherit_cpu_policy(staged,p);staged->edf=p->edf;staged->edf_rejoin=p->edf_rejoin;staged->visited=p->visited;
    staged->user_ticks=p->user_ticks;staged->ready_ticks=p->ready_ticks;
    staged->user_tick_remainder=p->user_tick_remainder;staged->ready_tick_remainder=p->ready_tick_remainder;
    staged->sleeps=p->sleeps;staged->wakes=p->wakes;staged->lines=p->lines;staged->execs=p->execs+1;
    staged->heap.peak=p->heap.peak;staged->heap.allocations=p->heap.allocations;staged->heap.free_calls=p->heap.free_calls;
    staged->pressure=p->pressure;
    /* No fallible load operation remains. An allocator corruption during
     * teardown is contained as a process fault, never a return to freed code. */
    pi_revoke(p,0,UINT64_MAX);
    if (!release_memory(p)) {
        (void)resize_charge(p,old_charge);
        child_cleanup_failed=true;stop_process(p,FAULTED,126,0);
        (void)release_memory(staged);zero(staged,sizeof(*staged));return UOS_ERROR;
    }
    deadline_remove(&p->wake);
    poll_close(p);
    (void)kfree(p->signals);
    p->signals=NULL;
    close_sockets(p->owner);
    ipc_discard(p);
    if (!release_vm(p)) { child_cleanup_failed=true; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if ((fd.flags&UOS_CLOEXEC) || numbered_ipc(fd.kind) ||
            (!(fd.flags&(NUMBERED_PIPE|NUMBERED_INHERIT|NUMBERED_PTY)) &&
             (numbered_socket(fd.kind) || fd.kind==FD_TIMER || fd.kind==FD_LOCAL))) {
            numbered_close(p,i);
        }
    }
    copy(staged->numbered,p->numbered,sizeof(p->numbered));
    staged->stdin_handle=p->stdin_handle;staged->stdout_handle=p->stdout_handle;
    (void)kfile_close_on_exec(p->owner);
    fuse_cancel(numbered_owner(p->owner));
    fb_desktop_canvas_release(p->owner);
    fb_desktop_canvas_release(numbered_owner(p->owner));
    user_timers_close_owner(p->owner);
    keyring_drop(p->owner);
    fp_forget(p);
    copy(p,staged,sizeof(*p));zero(staged,sizeof(*staged));
    if (p->asid) { asid_owners[p->asid]=p; }
    record_event(p,UOS_PROCESS_EVENT_EXEC,0);
    mmu_publish_user_code();
    restore_user_registers(p->sp,p->thread_pointer);*f=p->context;return 0;
}
static int64_t fork_process(struct process *p,const struct exception_frame *f,unsigned ns_flags,const char *root)
{
    if (current>=SERVICE_SLOT_BASE || !(p->permissions&UOS_ALLOW_SPAWN)) { return UOS_EACCES; }
    if (p->pipe_stage || p->heap.failed || thread_count(p) || (ns_flags && user_vm_external(&p->vm))) { return UOS_EBUSY; }
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        const struct vm_region *r=&regions[i];
        if (r->creator==p->owner || (r->peer==p->owner && r->peer_mapped)) { return UOS_EBUSY; }
    }
    unsigned children=0;
    for (unsigned i=0;i<total;++i) { children+=is_child(current,task_at(i)); }
    unsigned slot=free_foreground_slot();
    if (children>=UOS_JOB_MAX || slot==NO_TASK || pid_sequence>=(1ULL<<60)-1) { return UOS_ENOSPC; }
    struct process *child=allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->owner=(1ULL<<63)|++pid_sequence;
    child->lazy_elf=p->lazy_elf;
    for (struct legacy_elf *s=child->lazy_elf;s;s=s->next) { ++s->refs; }
    inherit_group(child,p);
    child->namespaces=p->namespaces;
    child->syscall_filter=p->syscall_filter;
    enum fs_result fs=FS_OK;
    if (!ns_flags) {
        fs=kfile_clone_owner(p->owner,child->owner);
        if (fs==FS_OK) { fs=kfile_clone_owner(numbered_owner(p->owner),numbered_owner(child->owner)); }
    }
    int64_t error=fs==FS_OK ? UOS_ENOMEM : numbered_error(fs);
    if (fs!=FS_OK) { goto fail; }
    if (p->signals) {
        child->signals=kmalloc(sizeof(*child->signals));
        if (!child->signals) { goto fail; }
        *child->signals=*p->signals;
    }
    bool protect_parent=false;
    for (unsigned i=0;i<p->map_count;++i) {
        struct user_mapping map=p->maps[i];
        if (!retain_mapping(&map)) { goto fail; }
        if (map.kind==USER_PAGE_RW) { protect_parent=true;map.kind=USER_PAGE_COW; }
        child->maps[child->map_count++]=map;
    }
    allocate_asid(child);
    enum user_mmu_result built=user_mmu_build(&child->tables,(const uint64_t *)(uintptr_t)kernel_root,
        child->maps,child->map_count,p->tables.writeback,&table_ops);
    if (built==USER_MMU_RELEASE) { child_cleanup_failed=true; }
    if (built!=USER_MMU_OK) { goto fail; }
    unsigned charge=image_charge(child->map_count,&child->tables,&p->vm);
    if (!resize_charge(child,charge) ||
        !user_vm_clone(&child->vm,child->tables.root.entries,&p->vm)) { goto fail; }
    /* Only the parent owns its pending events, ports and network objects. */
    for (unsigned i=0;!ns_flags && i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (fd.kind==FD_LOCAL) {
            if (!local_socket_retain(fd.token)) { goto fail; }
            child->numbered[i]=fd;
        } else if (fd.object) {
            if (!fd_reference_get(fd.object)) { goto fail; }
            child->numbered[i]=fd;
        } else if (fd.kind==FD_FILE || fd.kind==FD_INPUT || fd.kind==FD_OUTPUT || fd.kind==FD_CONSOLE) {
            child->numbered[i]=fd;
        }
    }
    /* All child references are retained before write-protecting the parent. */
    if (protect_parent) {
        if (!heap_publish(p,child->maps,child->map_count)) { goto fail; }
        copy(p->maps,child->maps,child->map_count*sizeof(child->maps[0]));
    }
    child->heap=p->heap;child->permissions=p->permissions;child->quantum_ticks=p->quantum_ticks;child->file_mask=p->file_mask;
    inherit_cpu_policy(child,p);
    child->uid=p->uid;child->gid=p->gid;
    child->args=p->args;child->environment=p->environment;
    copy(child->cwd,p->cwd,length(p->cwd)+1);copy(child->path,p->path,length(p->path)+1);
    if (!ns_flags) {
        child->stdin_handle=p->stdin_handle;child->stdout_handle=p->stdout_handle;
    } else {
        child->numbered[0].kind=FD_INPUT;child->numbered[1].kind=FD_OUTPUT;child->numbered[2].kind=FD_CONSOLE;
        child->namespaces.ipc=child->owner;
        if (ns_flags&UOS_CLONE_NEWNS) {
            child->namespaces.mount=child->owner;
            copy(child->namespaces.root,root,length(root)+1);copy(child->cwd,root,length(root)+1);
        }
        if (ns_flags&UOS_CLONE_NEWNET) {
            child->namespaces.network=child->owner;
            child->permissions&=~UOS_ALLOW_NETWORK;
        }
    }
    child->symbol_bias=p->symbol_bias;
    child->parent=current;child->wait_child=SERVICE_SLOT_BASE;child->vt=p->vt;child->tty_flags_xor=p->tty_flags_xor;
    child->deadline=p->deadline ? p->deadline : wait_until(30000);
    child->sp=p->sp;child->stack_low=p->stack_low;child->stack_top=p->stack_top;child->thread_pointer=p->thread_pointer;
    child->context=*f;child->context.x[0]=0;
    if (fp_hw==p) { fp_save(&p->fp);++fp_saves; }
    child->fp_used=p->fp_used;
    if (p->fp_used) { child->fp=p->fp; }
    user_vm_cow_parent(&p->vm,p->asid);
    assign_namespace_pids(child,(ns_flags&UOS_CLONE_NEWPID)!=0);
    set_status(child,READY);
    if (slot>=total) { total=slot+1; }
    ++children_spawned;++forks;
    record_event(child,UOS_PROCESS_EVENT_START,0);
    return (int64_t)visible_pid(p,child);
fail:
    if (!user_vm_destroy(&child->vm,false)) { child_cleanup_failed=true; }
    if (!release(child)) { child_cleanup_failed=true; }
    if (!free_task(slot)) { child_cleanup_failed=true; }
    return error;
}
static int64_t clone_namespaces(struct process *p,const struct exception_frame *f)
{
    const unsigned supported=UOS_CLONE_NEWPID|UOS_CLONE_NEWNS|UOS_CLONE_NEWNET;
    uint64_t flags=f->x[4],bytes=f->x[1];
    if (!flags || (flags&~(uint64_t)supported) || f->x[2] || f->x[3] || f->x[5]) { return UOS_ERROR; }
    if ((flags&UOS_CLONE_NEWPID) && p->namespaces.depth==PID_NAMESPACE_DEPTH) { return UOS_ENOSPC; }
    char root[RAMFS_PATH_MAX];
    if (flags&UOS_CLONE_NEWNS) {
        if (!bytes || bytes>=RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!user_range(p,f->x[0],(size_t)bytes,false)) { return UOS_EFAULT; }
        char requested[RAMFS_PATH_MAX];
        user_copy(p,f->x[0],requested,(size_t)bytes,false);requested[bytes]=0;
        if (length(requested)!=bytes) { return UOS_ERROR; }
        enum fs_result result=namespace_root(p,requested,root);
        if (result!=FS_OK) { return numbered_error(result); }
    } else if (bytes || f->x[0]) { return UOS_ERROR; }
    return fork_process(p,f,(unsigned)flags,root);
}
static int64_t streams_copy(struct process *p,uint64_t address,struct uos_stdio *io,char *output,bool append,unsigned permissions)
{
    if (!user_range(p,address,sizeof(*io),false)) { return UOS_EFAULT; }
    user_copy(p,address,io,sizeof(*io),false);
    unsigned in=0,out=0;while (in<sizeof(io->input) && io->input[in]) { ++in; }while (out<sizeof(io->output) && io->output[out]) { ++out; }
    if (in==sizeof(io->input) || out==sizeof(io->output) || (append && !out)) { return UOS_ERROR; }
    if (out && !(permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    bool dir;
    const char *root=process_root(p);
    if (out && (io->output[out-1]=='/' ||
        (!append && vfs_resolve_in(root,p->cwd,io->output,output,&dir,true)!=FS_NOT_FOUND) ||
        vfs_prepare_in(root,p->cwd,io->output,output)!=FS_OK)) { return UOS_ERROR; }
    return 0;
}
static bool inherit_stream(struct process *from,struct process *to,bool input)
{
    unsigned slot=input ? 0 : 1;
    uint64_t handle=input ? from->stdin_handle : from->stdout_handle;
    uint64_t *target=input ? &to->stdin_handle : &to->stdout_handle;
    struct numbered_fd fd=from->numbered[slot];
    if (!*target && fd.kind==FD_LOCAL) {
        if (!local_socket_retain(fd.token)) { return false; }
        to->numbered[slot]=fd;return true;
    }
    return !handle || *target || kfile_dup_to(from->owner,handle,to->owner,input ? KFILE_READ : KFILE_WRITE,0,target)==FS_OK;
}
static int64_t spawn(struct process *p,const struct exception_frame *f)
{
    uint64_t call=f->x[8],address=f->x[0],seconds=f->x[1],streams=f->x[2];
    bool limited=call==UOS_SYS_SPAWN_LIMITED;
    bool extended=limited || call==UOS_SYS_SPAWN_EX;
    uint64_t permissions=limited ? f->x[4] : p->permissions;
    if (permissions>UOS_POLICY_ALL) { return UOS_ERROR; }
    if (permissions&~(uint64_t)p->permissions) { return UOS_EACCES; }
    uint64_t flags_arg=extended ? f->x[3] : 0;
    bool inherit=(flags_arg&UOS_SPAWN_INHERIT_STREAMS)!=0;
    bool debug=(flags_arg&UOS_SPAWN_DEBUG)!=0;
    if (debug && (!extended || limited || remote_dispatch || service_slice || p->debug_child ||
        p->thread_stack || p->permissions!=UOS_POLICY_ALL || streams)) { return UOS_EACCES; }
    flags_arg&=~(uint64_t)(UOS_SPAWN_INHERIT_STREAMS|UOS_SPAWN_DEBUG);
    bool terminal_idle=flags_arg==UOS_SPAWN_TERMINAL_IDLE;
    if (terminal_idle) {
        if (limited || streams || !terminal_can_read(p) || current!=terminal_owner_on(p->vt)) { return UOS_ENOTTY; }
    } else if (flags_arg>UOS_SPAWN_STDOUT_APPEND || (flags_arg && !streams)) { return UOS_ERROR; }
    bool redirected=extended ? streams!=0 : call!=UOS_SYS_SPAWN;
    bool append=call==UOS_SYS_SPAWN_APPEND || (extended && flags_arg==UOS_SPAWN_STDOUT_APPEND);
    unsigned limit=call==UOS_SYS_SPAWN_EX && !redirected ? UOS_SPAWN_TIMEOUT_MAX : 30;
    if (current>=SERVICE_SLOT_BASE || p->pipe_stage || !seconds || seconds>limit) { return UOS_ERROR; }
    unsigned children=0;
    for (unsigned i=0;i<total;++i) {
        const struct process *child=task_at(i);
        children+=is_child(current,child) && !child->thread_stack;
    }
    if (children>=(extended ? UOS_JOB_MAX : 2)) { return UOS_ERROR; }
    unsigned slot=free_foreground_slot();
    if (slot==NO_TASK) { return UOS_ERROR; }
    if (!user_range(p,address,sizeof(struct app_args),false)) { return UOS_EFAULT; }
    struct app_args args;user_copy(p,address,&args,sizeof(args),false);if (!app_args_valid(&args)) { return UOS_ERROR; }
    struct uos_stdio io={0};char output[RAMFS_PATH_MAX];
    if (redirected) {
        int64_t result=streams_copy(p,streams,&io,output,append,(unsigned)permissions);if (result) { return result; }
    }
    unsigned flags=KFILE_WRITE|KFILE_CREATE|(append ? KFILE_APPEND : KFILE_EXCL);
    struct process *child=allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->namespaces=p->namespaces;
    child->debug_child=debug;
    child->syscall_filter=p->syscall_filter;
    inherit_group(child,p);
    int64_t result=load(child,args.bytes,p->cwd,&args,&p->environment);
    if (result ||
        (io.input[0] && kfile_open_in(child->owner,process_root(p),p->cwd,io.input,KFILE_READ,&child->stdin_handle)!=FS_OK) ||
        (io.output[0] && kfile_open(child->owner,"/",output,flags,&child->stdout_handle)!=FS_OK) ||
        (inherit && (!inherit_stream(p,child,true) || !inherit_stream(p,child,false)))) {
        if (!release(child)) { child_cleanup_failed=true; }
        if (!free_task(slot)) { child_cleanup_failed=true; }
        zero(process_io.elf,sizeof(process_io.elf));return result ? result : UOS_ERROR;
    }
    zero(process_io.elf,sizeof(process_io.elf));child->parent=current;child->deadline=timer_ticks()+timer_frequency()*seconds;
    child->vt=p->vt;child->tty_flags_xor=p->tty_flags_xor;
    child->uid=p->uid;child->gid=p->gid;
    child->terminal_idle=terminal_idle;
    child->quantum_ticks=p->quantum_ticks;child->permissions=(unsigned)permissions;child->file_mask=p->file_mask;
    if (debug) {
        child->permissions&=~(unsigned)UOS_ALLOW_SPAWN;
        child->suspended_at=timer_ticks();child->debug_stop=UOS_DEBUG_ENTRY;
    }
    inherit_cpu_policy(child,p);
    assign_namespace_pids(child,false);
    set_status(child,READY);
    if (slot>=total) { total=slot+1; }++children_spawned;
    record_event(child,UOS_PROCESS_EVENT_START,0);
    mmu_publish_user_code();
    return (int64_t)visible_pid(p,child);
}
static int64_t pipeline_start(struct process *p,struct exception_frame *f)
{
    bool chain=f->x[8]==UOS_SYS_PIPE_CHAIN;
    bool inherit=chain && (f->x[4]&UOS_PIPE_INHERIT_STREAMS);
    uint64_t count=chain ? f->x[1] : 2;
    if (count<2 || count>UOS_PIPE_STAGES || (chain && f->x[4]>(UOS_PIPE_APPEND|UOS_PIPE_INHERIT_STREAMS)) ||
        channel.active || current>=SERVICE_SLOT_BASE || p->pipe_stage || (!inherit && p->parent!=SERVICE_SLOT_BASE) ||
        has_children() || !f->x[2] || f->x[2]>30) { return UOS_ERROR; }
    bool append=chain ? (f->x[4]&UOS_PIPE_APPEND)!=0 : f->x[8]==UOS_SYS_PIPE_APPEND;
    if (append && !f->x[3]) { return UOS_ERROR; }
    struct app_args args[UOS_PIPE_STAGES];
    if (chain) {
        size_t bytes=(size_t)count*sizeof(args[0]);
        if (!user_range(p,f->x[0],bytes,false)) { return UOS_EFAULT; }
        user_copy(p,f->x[0],args,bytes,false);
    } else {
        for (unsigned i=0;i<2;++i) {
            if (!user_range(p,f->x[i],sizeof(args[i]),false)) { return UOS_EFAULT; }
            user_copy(p,f->x[i],&args[i],sizeof(args[i]),false);
        }
    }
    for (unsigned i=0;i<count;++i) { if (!app_args_valid(&args[i])) { return UOS_ERROR; } }
    struct uos_stdio io={0};char output[RAMFS_PATH_MAX];
    if (f->x[3]) {
        int64_t result=streams_copy(p,f->x[3],&io,output,append,p->permissions);if (result) { return result; }
    }
    unsigned flags=KFILE_WRITE|KFILE_CREATE|(append ? KFILE_APPEND : KFILE_EXCL);
    unsigned slots[UOS_PIPE_STAGES],found=0;
    for (unsigned i=0;i<SERVICE_SLOT_BASE && (!foreground_limit || i<foreground_limit) && found<count;++i) {
        if (!task_at(i)) { slots[found++]=i; }
    }
    if (found!=count) { return UOS_ERROR; }
    unsigned prepared=0;
    int64_t error=UOS_ERROR;
    for (unsigned i=0;i<count;++i) {
        struct process *stage=allocate_task(slots[i]);
        if (!stage) { error=UOS_ENOMEM;goto fail; }
        stage->namespaces=p->namespaces;
        stage->syscall_filter=p->syscall_filter;
        inherit_group(stage,p);
        ++prepared;
        int64_t result=load(stage,args[i].bytes,p->cwd,&args[i],&p->environment);
        if (result) { error=result;goto fail; }
    }
    struct process *first=task_at(slots[0]),*last=task_at(slots[count-1]);
    if ((io.input[0] && kfile_open_in(first->owner,process_root(p),p->cwd,io.input,KFILE_READ,&first->stdin_handle)!=FS_OK) ||
        (io.output[0] && kfile_open(last->owner,"/",output,flags,&last->stdout_handle)!=FS_OK) ||
        (inherit && (!inherit_stream(p,first,true) || !inherit_stream(p,last,false)))) { goto fail; }
    uint64_t deadline=timer_ticks()+timer_frequency()*f->x[2];
    for (unsigned i=0;i<count;++i) {
        struct process *stage=task_at(slots[i]);
        stage->parent=current;stage->deadline=deadline;stage->pipe_stage=i+1;stage->vt=p->vt;channel.slots[i]=slots[i];
        stage->quantum_ticks=p->quantum_ticks;stage->permissions=p->permissions;stage->file_mask=p->file_mask;
        inherit_cpu_policy(stage,p);
        stage->uid=p->uid;stage->gid=p->gid;
        assign_namespace_pids(stage,false);
        set_status(stage,READY);
        record_event(stage,UOS_PROCESS_EVENT_START,0);
        if (i+1<count) { byte_pipe_init(&channel.rings[i]); }
    }
    zero(process_io.elf,sizeof(process_io.elf));channel.active=true;channel.attached=true;
    channel.parent=current;channel.count=(unsigned)count;set_status(p,CHILD_WAIT);
    if (slots[count-1]>=total) { total=slots[count-1]+1; }
    children_spawned+=count;++pipe_runs;input_clear_on(p->vt);
    mmu_publish_user_code();return 0;
fail:
    for (unsigned i=0;i<prepared;++i) {
        struct process *stage=task_at(slots[i]);
        if (!release(stage)) { child_cleanup_failed=true; }
        if (!free_task(slots[i])) { child_cleanup_failed=true; }
    }
    zero(process_io.elf,sizeof(process_io.elf));return error;
}
static bool thread_pc(const struct process *p,uint64_t address)
{
    struct user_translation translation;
    return !(address&3) && (image_executable(p,address) ||
        (process_translation(p,address,&translation) && translation.kind==USER_PAGE_RX));
}
static int64_t thread_create(struct process *p,const struct exception_frame *f)
{
    if (p->slot>=SERVICE_SLOT_BASE || p->pipe_stage) { return UOS_EACCES; }
    if (f->x[8]==UOS_SYS_CLONE && (f->x[4]!=(UOS_CLONE_VM|UOS_CLONE_FILES|UOS_CLONE_THREAD) || f->x[5])) {
        return UOS_ERROR;
    }
    uint64_t entry=f->x[0],return_pc=f->x[3];
    if (!thread_pc(p,entry) || !thread_pc(p,return_pc)) { return UOS_EFAULT; }
    unsigned slot=free_foreground_slot();
    if (slot==NO_TASK || thread_count(p)>=UOS_THREADS_MAX || pid_sequence>=(1ULL<<60)-1) {
        return UOS_ENOSPC;
    }
    struct process *thread=allocate_task(slot);
    if (!thread) { return UOS_ENOMEM; }
    inherit_group(thread,p);
    int64_t result=UOS_ENOMEM;
    if (!resize_charge(thread,PROCESS_CONTEXT_PAGES)) { goto fail; }
    result=user_vm_map(&p->vm,p->tables.root.entries,0,THREAD_STACK_BYTES,0,
                       UOS_MAP_ANON|UOS_MAP_PRIVATE,p->owner,0,0,false);
    if (result<0) { goto fail; }
    uint64_t base=(uint64_t)result;
    result=user_vm_protect(&p->vm,p->asid,base+PAGE_SIZE,THREAD_STACK_BYTES-PAGE_SIZE,UOS_READ|UOS_WRITE);
    if (result) {
        if (user_vm_unmap(&p->vm,p->tables.root.entries,p->asid,base,THREAD_STACK_BYTES)) {
            child_cleanup_failed=true;
        }
        goto fail;
    }
    thread->thread_stack=base;thread->parent=p->slot;thread->vt=p->vt;
    thread->owner=(1ULL<<63)|++pid_sequence;
    thread->namespaces=p->namespaces;
    assign_namespace_pids(thread,false);
    thread->sp=base+THREAD_STACK_BYTES-16;thread->thread_pointer=f->x[2];
    thread->deadline=p->deadline;
    thread->quantum_ticks=p->quantum_ticks;
    inherit_cpu_policy(thread,p);
    thread->context=(struct exception_frame){.elr=entry,.spsr=0x340};
    thread->context.x[0]=f->x[1];thread->context.x[30]=return_pc;
    copy(thread->path,p->path,sizeof(thread->path));
    if (slot>=total) { total=slot+1; }
    set_status(thread,READY);
    ++children_spawned;
    record_event(thread,UOS_PROCESS_EVENT_START,0);
    return (int64_t)visible_pid(p,thread);
fail:
    if (!resize_charge(thread,0)) { child_cleanup_failed=true; }
    if (!free_task(slot)) { child_cleanup_failed=true; }
    return result;
}
static int64_t thread_join(struct process *p,uint64_t tid)
{
    for (unsigned i=0;i<total;++i) {
        struct process *thread=task_at(i);
        if (!thread || !thread->thread_stack || thread->parent!=p->slot || visible_pid(p,thread)!=tid) { continue; }
        if (!live(thread)) { return collect_child(thread); }
        p->wait_child=i;
        set_status(p,THREAD_JOIN);
        return 0;
    }
    return UOS_ECHILD;
}
/* Retry only operations that have not committed a result when the provider
 * queues a request. A sleep lets the provider run on the same core. */
static bool fuse_file_call(uint64_t syscall)
{
    return syscall==UOS_SYS_OPEN || syscall==UOS_SYS_READ || syscall==UOS_SYS_WRITE_FILE ||
        syscall==UOS_SYS_PREAD || syscall==UOS_SYS_PWRITE || syscall==UOS_SYS_STAT ||
        syscall==UOS_SYS_READDIR || syscall==UOS_SYS_CHDIR;
}
static void fuse_syscall_result(struct process *p,struct exception_frame *f,uint64_t original)
{
    if (!fuse_end()) { return; }
    if (!wait_arm(p,SLEEPING,wait_until(2))) { f->x[0]=(uint64_t)UOS_ERROR;return; }
    f->x[0]=original;f->elr-=4;
}

static bool thread_syscall(uint64_t call)
{
    /* Scalar reads are handled separately. Process-wide configuration
     * remains with the leader. Numbered descriptors are group-owned. */
    return call==UOS_SYS_EXIT || call==UOS_SYS_YIELD || call==UOS_SYS_SLEEP_MS || call==UOS_SYS_SLEEP_US ||
           call==UOS_SYS_WORD_WAIT || call==UOS_SYS_WORD_WAKE ||
           call==UOS_SYS_NUMBERED_FD || call==UOS_SYS_EVENT_WAIT || call==UOS_SYS_SCHED_CONTROL ||
           call==UOS_SYS_ALLOC_PAGES || call==UOS_SYS_FREE_PAGES || call==UOS_SYS_RESIZE_PAGES ||
           call==UOS_SYS_WRITE;
}
static unsigned syscall_permission(const struct process *p,const struct exception_frame *f)
{
    uint64_t call=f->x[8];
    if ((call>=UOS_SYS_UDP_OPEN && call<=UOS_SYS_TCP_CLOSE) || call==UOS_SYS_TCP_SHUTDOWN ||
        call==UOS_SYS_TCP_LISTEN || call==UOS_SYS_TCP_ACCEPT) {
        return UOS_ALLOW_NETWORK;
    }
    switch (call) {
    case UOS_SYS_NET_STATS:case UOS_SYS_SOCKET_INFO:case UOS_SYS_IPV6_SOCKET:return UOS_ALLOW_NETWORK;
    case UOS_SYS_SPAWN:case UOS_SYS_SPAWN_IO:case UOS_SYS_SPAWN_APPEND:
    case UOS_SYS_SPAWN_EX:case UOS_SYS_SPAWN_LIMITED:case UOS_SYS_THREAD_CREATE:case UOS_SYS_CLONE:
    case UOS_SYS_PIPE_RUN:case UOS_SYS_PIPE_APPEND:case UOS_SYS_PIPE_CHAIN:
        return UOS_ALLOW_SPAWN;
    case UOS_SYS_MKDIR:case UOS_SYS_REMOVE:case UOS_SYS_REPLACE:case UOS_SYS_COPY:
    case UOS_SYS_RENAME:case UOS_SYS_PUBLISH:case UOS_SYS_SYNC:
    case UOS_SYS_WRITE_FILE:case UOS_SYS_PWRITE:case UOS_SYS_FTRUNCATE:case UOS_SYS_RELEASE:
        return UOS_ALLOW_FILE_WRITE;
    case UOS_SYS_WRITE: {
        uint64_t owner;
        return descriptor_file(p,p->numbered[1],&owner) ? UOS_ALLOW_FILE_WRITE : 0;
    }
    case UOS_SYS_OPEN:return f->x[2]&UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
    case UOS_SYS_ENV_PROFILE:return f->x[0]==UOS_PROFILE_SAVE ? UOS_ALLOW_FILE_WRITE : 0;
    case UOS_SYS_FD_DUP:return f->x[1]&UOS_WRITE ? UOS_ALLOW_FILE_WRITE : 0;
    case UOS_SYS_FD_SET:return f->x[1]==UOS_APPEND ? UOS_ALLOW_FILE_WRITE : 0;
    default:return 0;
    }
}
static bool crash_read_user(void *context,uint64_t address,void *out,size_t bytes)
{
    const struct process *space=context;
    struct user_translation translation;
    if (bytes>PAGE_SIZE-(address&(PAGE_SIZE-1)) ||
        !user_mmu_lookup(&space->tables,address,&translation)) { return false; }
    copy(out,(const void *)(uintptr_t)translation.physical,bytes);
    return true;
}

enum { STEP_PSTATE=1u<<21,DEBUG_MASK=1u<<9 };
static bool stepping;
static uint64_t step_debug_control,active_watch;

static bool watch_available(void)
{
    uint64_t features;
    __asm__ volatile("mrs %0,id_aa64dfr0_el1" : "=r"(features));
    unsigned version=(unsigned)features&15u;
    return version>=6 && version!=15;
}
static void debug_hw(bool step,uint64_t watch)
{
    if (step==stepping && watch==active_watch) { return; }
    if (!stepping && !active_watch) {
        __asm__ volatile("mrs %0,mdscr_el1" : "=r"(step_debug_control));
    }
    if (watch!=active_watch) {
        __asm__ volatile("msr dbgwcr0_el1,xzr; isb" ::: "memory");
        if (watch) {
            /* Match all bytes of one aligned word, store only, from EL0. */
            uint64_t control=(0xffu<<5)|(2u<<3)|(2u<<1)|1u;
            __asm__ volatile("msr dbgwvr0_el1,%0; msr dbgwcr0_el1,%1" :: "r"(watch),"r"(control) : "memory");
        }
    }
    uint64_t control=step || watch ? (step_debug_control&~((1ULL<<13)|1u))|(1ULL<<15)|step :
        step_debug_control;
    __asm__ volatile("msr mdscr_el1,%0; isb" :: "r"(control) : "memory");
    stepping=step;active_watch=watch;
}

static void debug_prepare(struct process *p,struct exception_frame *frame)
{
    debug_hw(p->debug_step,p->debug_watch);
    if (!p->debug_child) { return; }
    frame->spsr&=~(uint64_t)STEP_PSTATE;
    if (p->debug_step || p->debug_watch) {
        frame->spsr&=~(uint64_t)DEBUG_MASK;
        if (p->debug_step && !p->debug_pending) { frame->spsr|=STEP_PSTATE; }
    } else { frame->spsr|=DEBUG_MASK; }
}
static bool debug_text(struct process *p,uint64_t address,struct user_translation *row)
{
    if (address&3) { return false; }
    if (!process_translation(p,address,row)) {
        if (!user_vm_executable(&p->vm,address) || general_fault(p,address,false,false)!=USER_VM_FAULT_OK ||
            !process_translation(p,address,row)) { return false; }
    }
    return row->kind==USER_PAGE_RX;
}

static int64_t ptrace_call(struct process *p,const struct exception_frame *frame)
{
    unsigned op=(unsigned)frame->x[0];
    uint64_t arg=frame->x[2],value=frame->x[3];
    if (frame->x[0]>UOS_PTRACE_PEEKDATA || remote_dispatch || service_slice || p->thread_stack ||
        p->permissions!=UOS_POLICY_ALL) { return UOS_EACCES; }
    struct process *child=child_of(p,frame->x[1]);
    if (!child || !child->debug_child || child->uid!=p->uid) { return UOS_ECHILD; }
    if (op==UOS_PTRACE_STATUS) { return live(child) ? child->debug_stop : UOS_EOF; }
    if (!live(child) || !child->debug_stop || !child->suspended_at) { return UOS_EBUSY; }
    if (op==UOS_PTRACE_GETREGS) {
        if (!user_range(p,arg,sizeof(struct uos_debug_regs),true)) { return UOS_EFAULT; }
        struct uos_debug_regs out={.pc=child->context.elr,.sp=child->sp,.pstate=child->context.spsr,.reason=child->debug_stop};
        copy(out.x,child->context.x,sizeof(out.x));user_copy(p,arg,&out,sizeof(out),true);
        return 0;
    }
    if (op==UOS_PTRACE_WATCH || op==UOS_PTRACE_PEEKDATA) {
        struct user_translation row;
        if (op==UOS_PTRACE_WATCH && !watch_available()) { return UOS_ERROR; }
        if (op==UOS_PTRACE_WATCH && !arg && !value) { child->debug_watch=0;return 0; }
        if ((arg&7) || !process_translation(child,arg,&row)) { return UOS_EFAULT; }
        if (op==UOS_PTRACE_WATCH) {
            if (value || row.kind!=USER_PAGE_RW) { return UOS_EFAULT; }
            child->debug_watch=arg;return 0;
        }
        if (!user_range(p,value,8,true)) { return UOS_EFAULT; }
        uint64_t word;
        copy(&word,(const void *)(uintptr_t)row.physical,sizeof(word));
        user_copy(p,value,&word,sizeof(word),true);
        return 0;
    }
    if (op==UOS_PTRACE_EVENT) {
        if (child->debug_stop!=UOS_DEBUG_SYSCALL_IN && child->debug_stop!=UOS_DEBUG_SYSCALL_OUT) { return UOS_EBUSY; }
        if (value || !user_range(p,arg,sizeof(child->trace_event),true)) { return UOS_EFAULT; }
        user_copy(p,arg,&child->trace_event,sizeof(child->trace_event),true);
        return 0;
    }
    if (op==UOS_PTRACE_CONT || op==UOS_PTRACE_STEP || op==UOS_PTRACE_SYSCALL) {
        if (arg || value) { return UOS_ERROR; }
        bool entry=child->debug_stop==UOS_DEBUG_SYSCALL_IN;
        child->syscall_trace=op!=UOS_PTRACE_SYSCALL ? TRACE_OFF : entry ? TRACE_RESUME : TRACE_ARMED;
        /* The entry stop saved the architectural return PC before the call ran. */
        if (entry) { child->context.elr-=4; }
        if (child->deadline) { child->deadline+=timer_ticks()-child->suspended_at; }
        child->suspended_at=0;child->debug_stop=0;child->debug_pending=false;
        child->debug_step=op==UOS_PTRACE_STEP;
        enqueue_ready(child);
        return 0;
    }
    struct user_translation row;
    if (!debug_text(child,arg,&row)) { return UOS_EFAULT; }
    if (op==UOS_PTRACE_SETPC) { child->context.elr=arg;return 0; }
    if (op==UOS_PTRACE_PEEKTEXT) {
        uint32_t word;
        copy(&word,(const void *)(uintptr_t)row.physical,sizeof(word));
        return word;
    }
    if (op!=UOS_PTRACE_POKETEXT || value>UINT32_MAX) { return UOS_ERROR; }
    if (exec_signature_required()) { return UOS_EACCES; }
    uint32_t word=(uint32_t)value;
    copy((void *)(uintptr_t)row.physical,&word,sizeof(word));
    mmu_clean_user_code(row.physical&~(PAGE_SIZE-1));mmu_publish_user_code();
    return 0;
}

static bool dispatch_user_exception(struct exception_frame *f,unsigned events,bool irq_ok)
{
    struct process *p=task_at(current);
    unsigned ec=(unsigned)(f->esr>>26)&63;
    if (p->debug_child && f->vector==8 && ec==0x34 && p->debug_watch) {
        p->debug_watch=0;
        debug_hw(false,0);
        debug_suspend(p,UOS_DEBUG_WATCH);
        return schedule(f,false);
    }
    if (p->debug_child && f->vector==8 && (ec==0x3c || (ec==0x32 && p->debug_step))) {
        debug_suspend(p,ec==0x3c ? UOS_DEBUG_BREAK : UOS_DEBUG_STEP);
        return schedule(f,false);
    }
    if (f->vector==9) {
        if (!irq_ok) {
            for (unsigned i=0;i<scheduled_slots();++i) {
                struct process *peer=task_at(scheduled_slot(i));
                if (live(peer)) { stop_process(peer,FAULTED,126,0); }
            }
            return schedule(f,false);
        }
        if (!events) { return true; }
        if (events&IRQ_PERIODIC_TICK) { account_tick(p); }
        return reschedule(f,true,(events&IRQ_PROCESS_DEADLINE)!=0);
    }
    if (((f->esr>>26)&63)==0x07) {
        /* Trapped EL0 FP/SIMD access (CPACR_EL1.FPEN). Directly running
         * processes get zeroed live registers now and retry. A brokered
         * slice frame only records first use; its next slice loads it. */
        if (remote_dispatch) {
            if (!p->fp_used) { p->fp_used=true;zero(&p->fp,sizeof(p->fp)); }
        } else { fp_first_use(p); }
        return true;
    }
    if (p->syscall_trace && ec==0x15 && !(f->esr&0xffff)) {
        if (p->syscall_trace==TRACE_ARMED) {
            p->trace_event=(struct uos_trace_event){.call=f->x[8]};
            copy(p->trace_event.args,f->x,sizeof(p->trace_event.args));
            debug_suspend(p,UOS_DEBUG_SYSCALL_IN);
            return schedule(f,false);
        }
        if (p->syscall_trace==TRACE_RESUME) {
            p->trace_begin=timer_ticks();
            p->syscall_trace=TRACE_RUNNING;
        }
    }
    ++p->calls;
    struct process *space=address_space(p);
    unsigned rule=syscall_rule(space->syscall_filter.rule,f);
    if (rule) { audit_record(UOS_AUDIT_FILTER,process_pid(space),space->uid,f->x[8] | (uint64_t)rule<<32); }
    if (rule==UOS_FILTER_KILL) {
        stop_process(space,CANCELLED,128+UOS_SIGSYS,UOS_SIGSYS);
        for (struct process *thread=tasks;thread;thread=thread->next) {
            if (live(thread) && thread->thread_stack && thread->parent==space->slot) {
                stop_process(thread,CANCELLED,128+UOS_SIGSYS,UOS_SIGSYS);
            }
        }
        return schedule(f,false);
    }
    if (rule) { f->x[0]=(uint64_t)-(int64_t)rule;return true; }
    if (scalar_syscall(f,visible_pid(space,space),visible_pid(space,p),space->args.count,space->permissions,0)) { return true; }
    save_user_registers(p);
    if ((f->esr>>26)==0x15 && !(f->esr&0xffff)) {
        if (f->x[8]==UOS_SYS_GETTID && f->x[0]==UOS_TID_ERRNO_SLOT) {
            uint64_t top=p->thread_stack ? p->thread_stack+THREAD_STACK_BYTES : p->stack_top;
            f->x[0]=top-16;
            return true;
        }
        if (p->debug_child && (f->x[8]==UOS_SYS_EXEC || f->x[8]==UOS_SYS_EXECVE ||
            f->x[8]==UOS_SYS_CREDENTIALS)) { f->x[0]=(uint64_t)UOS_EACCES;return true; }
        if (f->x[8]==UOS_SYS_PTRACE) { f->x[0]=ptrace_call(p,f);return true; }
        if (p->thread_stack && !thread_syscall(f->x[8])) {
            f->x[0]=(uint64_t)UOS_EACCES;return true;
        }
        unsigned denied=syscall_permission(space,f)&~space->permissions;
        if (denied) {
            audit_record(UOS_AUDIT_CAPABILITY,process_pid(space),space->uid,f->x[8] | (uint64_t)denied<<32);
            f->x[0]=(uint64_t)UOS_EACCES;
            return true;
        }
        if (f->x[8]==UOS_SYS_ALLOC_PAGES || f->x[8]==UOS_SYS_FREE_PAGES || f->x[8]==UOS_SYS_MEMORY_INFO ||
            f->x[8]==UOS_SYS_RESIZE_PAGES || f->x[8]==UOS_SYS_MEMORY_PRESSURE) {
            f->x[0]=(uint64_t)memory_call(space,f);if (!live(space)) { return schedule(f,false); }return true;
        }
        if ((f->x[8]>=UOS_SYS_VM_CREATE && f->x[8]<=UOS_SYS_VM_UNMAP) ||
            (f->x[8]>=UOS_SYS_VM_FILE && f->x[8]<=UOS_SYS_VM_INFO) || f->x[8]==UOS_SYS_VM_RESERVE || f->x[8]==UOS_SYS_VM_BOOT_FILE) {
            f->x[0]=(uint64_t)vm_call(p,f);return live(p) || schedule(f,false);
        }
        if (f->x[8]>=UOS_SYS_MMAP && f->x[8]<=UOS_SYS_MSYNC) {
            f->x[0]=(uint64_t)general_vm_call(p,f);return true;
        }
        if (f->x[8]==UOS_SYS_WORD_WAIT || f->x[8]==UOS_SYS_WORD_WAKE) {
            f->x[0]=(uint64_t)word_call(p,f);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_THREAD_CREATE || f->x[8]==UOS_SYS_THREAD_JOIN || f->x[8]==UOS_SYS_CLONE) {
            if (f->x[8]==UOS_SYS_CLONE && f->x[4]!=(UOS_CLONE_VM|UOS_CLONE_FILES|UOS_CLONE_THREAD)) {
                f->x[0]=(uint64_t)clone_namespaces(p,f);
            } else {
                f->x[0]=(uint64_t)(f->x[8]==UOS_SYS_THREAD_JOIN ? thread_join(p,f->x[0]) : thread_create(p,f));
            }
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_SCHED_CONTROL && p->thread_stack) {
            f->x[0]=(uint64_t)cpu_sched_control(p,f);return true;
        }
        if (f->x[8]==UOS_SYS_EXEC || f->x[8]==UOS_SYS_EXECVE) {
            bool posix=f->x[8]==UOS_SYS_EXECVE;
            if (posix && !f->x[1]) { f->x[0]=(uint64_t)UOS_EFAULT;return true; }
            int64_t result=replace_image(p,f->x[0],posix ? f->x[1] : 0,posix ? f->x[2] : 0,f);
            if (!live(p)) { return schedule(f,false); }
            if (result) { f->x[0]=(uint64_t)result; }return true;
        }
        if (f->x[8]==UOS_SYS_FORK) {
            int64_t result=fork_process(p,f,0,NULL);
            if (result<0) { ++fork_failures; }
            f->x[0]=(uint64_t)result;
            return true;
        }
        if (f->x[8]>=UOS_SYS_UDP_OPEN && f->x[8]<=UOS_SYS_UDP_CLOSE) {
            f->x[0]=(uint64_t)udp_call(p,f);return p->status!=UDP_WAIT || schedule(f,false);
        }
        if ((f->x[8]>=UOS_SYS_TCP_OPEN && f->x[8]<=UOS_SYS_TCP_CLOSE) || f->x[8]==UOS_SYS_TCP_SHUTDOWN ||
            f->x[8]==UOS_SYS_TCP_LISTEN || f->x[8]==UOS_SYS_TCP_ACCEPT) {
            f->x[0]=(uint64_t)tcp_call(p,f);return true;
        }
        if (f->x[8]==UOS_SYS_IPC_SEND || f->x[8]==UOS_SYS_IPC_RECV ||
            f->x[8]==UOS_SYS_CHANNEL_SEND || f->x[8]==UOS_SYS_CHANNEL_RECV) {
            f->x[0]=(uint64_t)ipc_call(p,f);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]>=UOS_SYS_PORT_LISTEN && f->x[8]<=UOS_SYS_PORT_LIST) {
            f->x[0]=(uint64_t)port_call(p,f);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_EVENT_WAIT) {
            user_timers_expire(ticks_us(timer_ticks(),timer_frequency()),timer_signal);
            f->x[0]=(uint64_t)event_call(p,f);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_SIGNAL_SEND || f->x[8]==UOS_SYS_SIGNAL_WAIT) {
            user_timers_expire(ticks_us(timer_ticks(),timer_frequency()),timer_signal);
            f->x[0]=(uint64_t)signal_call(p,f);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_SIGACTION) { f->x[0]=(uint64_t)configure_signal(p,f);return true; }
        if (f->x[8]==UOS_SYS_SIGRETURN) {
            if (!restore_signal(p,f)) { f->x[0]=(uint64_t)UOS_EFAULT; }
            return true;
        }
        if (f->x[8]==UOS_SYS_PIPE_RUN || f->x[8]==UOS_SYS_PIPE_APPEND || f->x[8]==UOS_SYS_PIPE_CHAIN) {
            int64_t result=pipeline_start(p,f);
            f->x[0]=(uint64_t)result;return result ? true : schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_WRITE || f->x[8]==UOS_SYS_STDIN) {
            bool reading=f->x[8]==UOS_SYS_STDIN;
            if (!reading) { file_defaults(space->file_mask); }
            unsigned slot=reading ? 0 : 1;
            int64_t result=descriptor_transfer(space,slot,f->x[0],f->x[1],reading,true);
            if (!reading) { file_defaults(0); }
            if (result==UOS_EAGAIN && !p->thread_stack && p->numbered[slot].kind==FD_LOCAL &&
                wait_arm(p,POLL_WAIT,wait_until(UOS_WAIT_MAX_MS))) {
                remember_wait_fds(p);
                p->local_stdio_bytes=(size_t)f->x[1];p->local_stdio_read=reading;p->wait_address=f->x[0];++p->sleeps;
                result=0;
            }
            f->x[0]=(uint64_t)result;
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_NUMBERED_FD) {
            uint64_t operation=f->x[0];
            if (p->thread_stack && operation==UOS_NFD_LOCK) { f->x[0]=(uint64_t)UOS_EACCES;return true; }
            if (p->thread_stack && (operation==UOS_NFD_CHANNEL_SEND || operation==UOS_NFD_CHANNEL_RECV) && f->x[3]) {
                /* A worker blocks with its own FD wait, independent of the
                 * leader's legacy channel wait and inbox. */
                f->x[0]=(uint64_t)UOS_EACCES;return true;
            }
            unsigned mask=space->file_mask;
            if (operation==UOS_NFD_OPEN_MODE) {
                if (f->x[4]>0777 || !(f->x[3]&UOS_CREATE)) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
                mask|=0777&~(unsigned)f->x[4];
            }
            file_defaults(mask);
            bool use_fuse=!p->thread_stack && vfs_mounted_aux(VFS_FUSE) &&
                (operation==UOS_NFD_OPEN || operation==UOS_NFD_READ || operation==UOS_NFD_WRITE);
            if (use_fuse) { fuse_begin(numbered_owner(p->owner),f->elr); }
            f->x[0]=(uint64_t)(operation==UOS_NFD_READ || operation==UOS_NFD_WRITE ?
                descriptor_transfer(space,f->x[1],f->x[2],f->x[3],operation==UOS_NFD_READ,false) : numbered_control(space,f));
            if (use_fuse) { fuse_syscall_result(p,f,operation); }
            file_defaults(0);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_SPAWN || f->x[8]==UOS_SYS_SPAWN_IO || f->x[8]==UOS_SYS_SPAWN_APPEND ||
            f->x[8]==UOS_SYS_SPAWN_EX || f->x[8]==UOS_SYS_SPAWN_LIMITED) {
            f->x[0]=(uint64_t)spawn(p,f);
            return true;
        }
        if (f->x[8]==UOS_SYS_WAIT) {
            struct process *child=owned_child(f->x[0]);
            if (!child) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            if (pipeline_job(child)) {
                if (channel.stopped && !channel.cancelled) { f->x[0]=(uint64_t)UOS_ESTOPPED;return true; }
                channel.attached=true;p->wait_child=child->slot;set_status(p,CHILD_WAIT);f->x[0]=0;
                return schedule(f,false);
            }
            if (!live(child)) { f->x[0]=(uint64_t)collect_child(child);return true; }
            if (child->suspended_at) { f->x[0]=(uint64_t)UOS_ESTOPPED;return true; }
            bool handoff=current==terminal_owner_on(p->vt) && p->numbered[0].kind==FD_INPUT && !p->stdin_handle;
            p->wait_child=foreground_slot(child);set_status(p,CHILD_WAIT);f->x[0]=0;
            if (handoff) {
                input_clear_on(p->vt);
                unsigned owner=terminal_owner_on(p->vt);
                if (owner<total && task_at(owner) && task_at(owner)->status==INPUT_WAIT) {
                    (void)terminal_begin(&vt_inputs[p->vt].line,task_at(owner)->input_capacity);
                }
            }
            return schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_WAITPID) {
            f->x[0]=(uint64_t)posix_wait(p,f->x[0],f->x[1],f->x[2]);
            return p->status==READY || schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_EXIT) {
            int code=(int)(f->x[0]&255);
            if (!code && p->io_failed) { code=74; }
            stop_process(p,EXITED,code,0);
            close_process_files(p->owner);
            return schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_YIELD) { ++yields;f->x[0]=0;return schedule(f,false); }
        if (f->x[8]==UOS_SYS_TERMINAL) {
            f->x[0]=(uint64_t)terminal_control(p,f->x[0],f->x[1]);return true;
        }
        if (f->x[8]==UOS_SYS_READKEY) {
            uint64_t timeout=f->x[0];
            bool pty=p->numbered[0].kind==FD_LOCAL && local_socket_pty_slave(p->numbered[0].token);
            if (!pty && !terminal_can_read(p)) { f->x[0]=(uint64_t)UOS_ENOTTY;return true; }
            if (timeout>UOS_KEY_TIMEOUT_MAX_MS) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            if (pty) {
                int64_t key=pty_read_key(p);
                if (key!=UOS_EAGAIN || !timeout) { f->x[0]=(uint64_t)key;return true; }
            }
            f->x[0]=(uint64_t)(timeout ? UOS_ETIMEDOUT : UOS_EAGAIN);
            if (!timeout && current!=terminal_owner()) { return true; }
            if (!wait_arm(p,INPUT_WAIT,wait_until(timeout))) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            p->tty_stream=false;
            p->input_address=0;p->input_capacity=0;
            return schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_READLINE || f->x[8]==UOS_SYS_READLINE_EDIT) {
            uint64_t address=f->x[0],capacity=f->x[1];
            bool edit=f->x[8]==UOS_SYS_READLINE_EDIT;
            if (process_pty(p)) {
                if (capacity<2 || capacity>TERMINAL_BYTES) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
                int64_t result=pty_read_line(p,address,(unsigned)capacity);
                if (result!=UOS_EAGAIN) { f->x[0]=(uint64_t)result;return true; }
                p->input_address=address;p->input_capacity=(unsigned)capacity;
                set_status(p,INPUT_WAIT);f->x[0]=0;return schedule(f,false);
            }
            /* A child may run between spawn and wait. Validate and block its
             * read now, but do not consume input until its parent hands over
             * the terminal. Each waiter retains its own buffer/capacity. */
            if (!terminal_can_read(p) || !(tty_mode(p)&UOS_TTY_ICANON)) { f->x[0]=(uint64_t)UOS_ENOTTY;return true; }
            if (capacity<2 || capacity>TERMINAL_BYTES) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            if (!user_range(p,address,(size_t)capacity,true)) { f->x[0]=(uint64_t)UOS_EFAULT;return true; }
            struct vt_input *input=&vt_inputs[p->vt];
            if (edit) {
                if (current!=terminal_owner_on(p->vt)) { f->x[0]=(uint64_t)UOS_ENOTTY;return true; }
                struct uos_line_options options;
                if (!user_range(p,f->x[2],sizeof(options),false)) { f->x[0]=(uint64_t)UOS_EFAULT;return true; }
                user_copy(p,f->x[2],&options,sizeof(options),false);
                if (options.reserved || options.count>UOS_LINE_HISTORY_MAX || options.next>=UOS_LINE_HISTORY_MAX ||
                    options.command_bytes>UOS_LINE_COMMAND_MAX) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
                if ((options.count && !user_range(p,options.history,UOS_LINE_HISTORY_MAX*TERMINAL_BYTES,false)) ||
                    (options.command_bytes && !user_range(p,options.commands,options.command_bytes,false))) {
                    f->x[0]=(uint64_t)UOS_EFAULT;return true;
                }
                input->editor.options=options;
                input->editor.enabled=true;
            }
            if (current==terminal_owner_on(p->vt)) {
                (void)terminal_begin(&input->line,(unsigned)capacity);
                input->keys=(struct terminal_keys){0};
            }
            p->input_address=address;p->input_capacity=(unsigned)capacity;
            p->tty_stream=false;
            set_status(p,INPUT_WAIT);f->x[0]=0;return schedule(f,false);
        }
        if (f->x[8]==UOS_SYS_SLEEP_MS || f->x[8]==UOS_SYS_SLEEP_US) {
            uint64_t duration=f->x[0],hz=timer_frequency(),units=f->x[8]==UOS_SYS_SLEEP_US ? 1000000 : 1000;
            if (duration>units || !hz || hz>UINT32_MAX) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            f->x[0]=0;if (!duration) { ++yields;return schedule(f,false); }
            if (!wait_arm(p,SLEEPING,timer_ticks()+(hz*duration+units-1)/units)) { f->x[0]=(uint64_t)UOS_ERROR;return true; }
            ++p->sleeps;return schedule(f,false);
        }
        bool use_fuse=!p->thread_stack && vfs_mounted_aux(VFS_FUSE) && fuse_file_call(f->x[8]);
        uint64_t original=f->x[0];
        if (use_fuse) { fuse_begin(numbered_owner(p->owner),f->elr); }
        file_defaults(address_space(p)->file_mask);
        uint64_t call=f->x[8];
        f->x[0]=(uint64_t)syscall(p,f);
        if ((int64_t)f->x[0]==UOS_EACCES && space->uid && call!=UOS_SYS_CREDENTIALS &&
            call!=UOS_SYS_RELEASE) {
            audit_record(UOS_AUDIT_CAPABILITY,process_pid(space),space->uid,call);
        }
        if (use_fuse) { fuse_syscall_result(p,f,original); }
        file_defaults(0);return (p->status!=HASH_WAIT && p->status!=SLEEPING && p->status!=POLL_WAIT) || schedule(f,false);
    }
    /* A lower-EL data store with a valid FAR and a level-3 permission fault
     * can retry only if it targets a copy-on-write mapping. */
    bool data_abort=((f->esr>>26)&63)==0x24;
    struct user_translation existing;
    uint64_t page=f->far&~(PAGE_SIZE-1);
    if (data_abort && (f->esr&0x7ff)==0x4f && user_mmu_lookup(&space->tables,page,&existing) &&
        cow_present(space,page,&existing) && cow_write(space,page,page)) { return true; }
    /* Lazy file pages, demand-zero and stack growth handle translation faults. */
    unsigned translation=f->esr&0x5bf;
    bool translation_fault=!(f->esr&(1u<<10)) && (f->esr&63)>=5 && (f->esr&63)<=7;
    if (translation_fault && (data_abort || (ec==0x20 && image_executable(space,f->far))) &&
        legacy_elf_at(space,page) && !user_mmu_lookup(&space->tables,page,&existing) &&
        legacy_elf_fault(space,page,data_abort && (f->esr&0x40))) { return true; }
    bool missing_code=ec==0x20 && translation_fault && user_vm_executable(&space->vm,f->far);
    if (missing_code || (data_abort && user_mmap_address(f->far) &&
        ((translation>=5 && translation<=7) || translation==11 ||
         (f->esr&0x7ff)==0x4e || (f->esr&0x7ff)==0x4f))) {
        enum user_vm_fault_result result=general_fault(p,page,data_abort && (f->esr&0x40)!=0,true);
        if (result==USER_VM_FAULT_OK) { return true; }
        if (result==USER_VM_FAULT_NO_PAGES) {
            if (p->thread_stack) { stop_process(p,OOM_KILLED,137,0); }
            else { (void)stop_for_oom(p); }
            return schedule(f,false);
        }
    }
    if (data_abort && (translation==6 || translation==7) &&
        !user_mmu_lookup(&space->tables,f->far,&existing)) {
        /* A pre-indexed push can fault before SP writeback. Allow its
         * bounded displacement only for writes. The guard is unconditional. */
        unsigned allowance=(f->esr&0x40) ? 1024 : 0;
        if (stack_pending(p,f->far,allowance) && stack_grow(p,f->far&~(PAGE_SIZE-1))) { return true; }
        if (vm_demand_at(space,f->far) && user_range(p,f->far,1,(f->esr&0x40)!=0)) { return true; }
    }
    p->has_exception=true;p->esr=f->esr;p->far=f->far;p->pc=f->elr;
    if (crash_enabled()) {
        save_user_registers(p);
        uint64_t low=p->thread_stack ? p->thread_stack+PAGE_SIZE : p->stack_low;
        uint64_t top=p->thread_stack ? p->thread_stack+THREAD_STACK_BYTES : p->stack_top;
        crash_user(f,p->sp,low,top,space->path,space->symbol_bias,process_pid(p),crash_read_user,space);
    }
    stop_process(p,FAULTED,125,0);
    close_process_files(p->owner);return schedule(f,false);
}
static bool dispatch_exception(struct exception_frame *f,unsigned events,bool irq_ok)
{
    const struct process *space=address_space(task_at(current));
    proc_view_owner=space->owner;
    vfs_identity(space->uid,space->gid);
    bool handled=dispatch_user_exception(f,events,irq_ok);
    vfs_identity(0,0);
    proc_view_owner=0;
    return handled;
}
bool process_exception(struct exception_frame *f,unsigned events,bool irq_ok)
{
    if (!running || !task_at(current) || (f->spsr&15)!=0 ||
        (f->vector!=8 && f->vector!=9)) { return false; }
    if (boot_slice) {
        if (process_slice_syscall(boot_slice,f)) { return true; }
        if (f->vector==9 && irq_ok) {
            if (!events) { return true; }
            smp_user_kick();
            if (!(events&IRQ_PROCESS_DEADLINE) && timer_ticks()-boot_slice->begin<boot_slice->quantum) { return true; }
            boot_slice->deadline_hit=(events&IRQ_PROCESS_DEADLINE) && boot_slice->deadline<boot_slice->begin+boot_slice->quantum;
        }
        *boot_slice->frame=*f;
        boot_slice->end=timer_ticks();
        boot_slice->irq_ok=irq_ok;
        __asm__ volatile("mrs %0, sp_el0; mrs %1, tpidr_el0" : "=r"(boot_slice->stack),"=r"(boot_slice->thread_pointer));
        mmu_switch_context(kernel_root);f->elr=(uintptr_t)process_arch_return;
        f->spsr=mmu_kernel_return_pstate();
        return true;
    }
    struct process *incoming=task_at(current);
    if (incoming->debug_step) { incoming->debug_pending=!(f->spsr&STEP_PSTATE); }
    debug_hw(false,0);
    /* All lower-EL kernel work uses the verified identity root. This also
     * makes allocator/DMA policy checks valid and keeps active user tables
     * out of the child teardown path. User copies walk explicit private maps. */
    if (group_entered) {
        group_account(task_at(current)->group,group_entered,timer_ticks());
        group_entered=0;
    }
    mmu_switch_context(kernel_root);bool handled=dispatch_exception(f,events,irq_ok);
    if (poll_tables) { poll_observe_all(timer_ticks()); }
    while (handled && !(f->spsr&15)) {
        struct process *p=task_at(current);
        if (trace_return(p,f)) { handled=schedule(f,false);continue; }
        if (p->group && !group_remaining(p->group,timer_ticks())) { handled=schedule(f,false);continue; }
        save_user_registers(p);
        if (deliver_signal(p,f)) { restore_user_registers(p->sp,p->thread_pointer);break; }
        stop_process(p,FAULTED,125,0);
        handled=schedule(f,false);
    }
    /* Resuming EL0 hands the FP/SIMD file to the scheduled process; a return
     * to the kernel loop saves the live owner and traps EL0 access again. */
    if (handled && !(f->spsr&15)) {
        debug_prepare(task_at(current),f);
        mmu_switch_context(process_ttbr0(task_at(current)));
        fp_switch_to(task_at(current));
        if (!service_slice) { group_enter(task_at(current)); }
    } else if (handled) { irq_process_deadline(0);fp_release(); }
    return handled;
}
static bool service_lock(uint64_t *flags)
{
    if (running || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running()) { return false; }
    *flags=irq_save();
    if (*flags&0x80) { irq_restore(*flags);return false; }
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(kernel_root));
    return true;
}
bool process_service_start(const struct app_args *args,const char *name,const char *dependency,unsigned permissions)
{
    if (!name) { name="default"; }
    size_t bytes=length(name);
    if (!app_args_valid(args) || !bytes || bytes>SERVICE_NAME_MAX || permissions>UOS_POLICY_ALL ||
        !service_dependency_live(dependency)) { return false; }
    for (size_t i=0;i<bytes;++i) {
        char c=name[i];
        if (!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='-' || c=='_' || c=='.')) { return false; }
    }
    struct supervised_service *s=service_find(name);
    if (s && (s->enabled || s->cleanup_failed)) { return false; }
    bool existing=s!=NULL;
    unsigned vacant=0;
    if (!s) {
        for (struct supervised_service *slot=services;slot && slot->slot==vacant;slot=slot->next) {
            if (!s && !slot->enabled && !slot->cleanup_failed && !slot->task) { s=slot; }
            ++vacant;
        }
    }
    bool create=!existing && vacant<SERVICE_SLOT_BASE-1 && (!service_limit || vacant<service_limit);
    uint64_t flags;
    if ((!s && !create) || !service_lock(&flags)) { return false; }
    if (create) {
        unsigned charge=0;
        if (!page_budget_resize(&service_budget,&charge,SERVICE_RECORD_PAGES)) {
            console_write("Service configuration refused: page budget exhausted.\n");
            irq_restore(flags);return false;
        }
        s=kmalloc(sizeof(*s));
        if (!s) {
            (void)page_budget_resize(&service_budget,&charge,0);
            irq_restore(flags);return false;
        }
        struct supervised_service **link=service_link(vacant);
        s->next=*link;
        s->slot=vacant;
        *link=s;
        if (vacant>=service_extent) { service_extent=vacant+1; }
    }
    struct supervised_service *next=s->next;
    unsigned slot=s->slot;
    zero(s,sizeof(*s));
    s->next=next;s->slot=slot;
    s->args=*args;
    const char *cwd=filesystem_cwd();
    copy(s->cwd,cwd,length(cwd)+1);
    copy(s->name,name,bytes+1);
    if (dependency) { copy(s->dependency,dependency,length(dependency)+1); }
    s->retries_left=2;
    s->permissions=permissions;
    service_tick=UINT64_MAX;
    s->enabled=service_load(s);
    irq_restore(flags);
    return s->enabled;
}
bool process_service_restart(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    uint64_t flags;
    if (!s || s->cleanup_failed || !service_dependency_live(s->dependency) || !service_lock(&flags)) { return false; }
    service_disable(s);
    if (!s->cleanup_failed) {
        s->retries_left=2;
        ++s->restarts;
        service_tick=UINT64_MAX;
        s->enabled=service_load(s);
    }
    irq_restore(flags);
    return s->enabled;
}
void process_service_stop(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    if (s) {
        uint64_t flags=irq_save();
        service_disable(s);
        irq_restore(flags);
    }
}
bool process_service_forget(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    if (running || !s || s->enabled || s->task || s->cleanup_failed) { return false; }
    uint64_t flags=irq_save();
    *service_link(s->slot)=s->next;
    if (s->slot+1==service_extent) {
        service_extent=0;
        for (const struct supervised_service *row=services;row;row=row->next) { service_extent=row->slot+1; }
    }
    bool clean=kfree(s);
    unsigned charge=SERVICE_RECORD_PAGES;
    if (clean) { clean=page_budget_resize(&service_budget,&charge,0); }
    irq_restore(flags);
    return clean;
}
static void service_print(const struct supervised_service *s,bool named)
{
    console_write("Service");
    if (named) {
        console_write(" name=");console_write(s->name);
        console_write(" depends=");console_write(s->dependency[0] ? s->dependency : "-");
    }
    const struct process *p=s->task;
    console_write(" enabled=");console_write(s->enabled ? "yes" : "no");
    console_write(" active=");console_write(live(p) ? "yes" : "no");
    console_write(" launches=");console_u64(s->launches);
    console_write(" restarts=");console_u64(s->restarts);
    console_write(" last_reason=");console_u64(s->last.reason);
    console_write(" last_code=");console_u64(s->last.code);
    console_write(" cleanup=");console_write(s->cleanup_failed ? "failed" : "ok");
    if (live(p)) {
        console_write(" pid=");console_u64(process_pid(p));
        console_write(" path=");console_write(p->path);
    }
    if (s->last.reason==UOS_STOP_FAULT) {
        console_write(" ESR=");console_hex(s->last.esr);
        console_write(" PC=");console_hex(s->last.pc);
        if (s->last.flags&UOS_FAULT_FAR_VALID) { console_write(" FAR=");console_hex(s->last.far); }
    }
    if (named || s->permissions!=UOS_POLICY_ALL) {
        console_write(" permissions=");console_u64(s->permissions);
    }
    console_write("\n");
}
void process_service_info(const char *name)
{
    const struct supervised_service *s=service_find(name ? name : "default");
    if (s) { service_print(s,name!=NULL); }
    else if (name) { console_write("No such service.\n"); }
    else { console_write("Service enabled=no active=no launches=0 restarts=0 last_reason=0 last_code=0 cleanup=ok\n"); }
}
void process_service_list(void)
{
    for (const struct supervised_service *s=services;s;s=s->next) { service_print(s,true); }
    if (!services) { console_write("No configured services.\n"); }
}
void process_service_step(void)
{
    bool enabled=false;
    for (const struct supervised_service *s=services;s;s=s->next) { enabled|=s->enabled; }
    if (!enabled) { return; }
    uint64_t now=timer_ticks();
    if (now==service_tick && irq_timer_running()) { return; }
    service_tick=now;
    uint64_t flags=irq_save();
    service_slice=true;
    refresh();
    unsigned next=next_ready(service_cursor,total,service_extent);
    if (!(flags&0x80) && next!=NO_TASK) {
        struct process *p=task_at(next);
        unsigned foreground=current;
        current=next;running=true;
        service_cursor=(next-SERVICE_SLOT_BASE+1)%service_extent;
        p->last_cpu=0;
        p->slice_left=p->quantum_ticks;
        ++p->dispatches;
        mmu_switch_context(process_ttbr0(p));
        fp_switch_to(p);
        process_arch_enter(&p->context,p->sp,p->thread_pointer);
        current=foreground;running=false;
    }
    service_slice=false;
    irq_restore(flags);
}
struct background_resources { unsigned pages,handles;bool cleanup_failed; };
static struct background_resources background_usage(void)
{
    struct background_resources usage={.pages=network_worker_dma_pages()+vfs_data_owned_pages()};
    uint32_t shared=0;
    for (const struct supervised_service *s=services;s;s=s->next) {
        const struct process *p=s->task;
        usage.cleanup_failed|=s->cleanup_failed;
        if (!p) { continue; }
        usage.pages+=user_vm_mark_owned(&p->vm,true);
        usage.pages+=PROCESS_CONTEXT_PAGES+2+p->tables.count;
        for (unsigned j=0;j<p->map_count;++j) {
            unsigned slot=shared_elf_slot(&p->maps[j]);
            uint32_t bit=slot<ELF_SHARED_LIMIT ? 1u<<slot : 0;
            usage.pages+=!(shared&bit);
            shared|=bit;
        }
        usage.handles+=kfile_owner_count(p->owner)+kfile_owner_count(numbered_owner(p->owner))+
            local_socket_pending_files(p->owner)+
            kfile_owner_count(ipc_escrow(p))+kfile_owner_count(vm_file_owner(p->owner))+
            kfile_owner_count(vm_file_owner(numbered_owner(p->owner)));
    }
    for (const struct supervised_service *s=services;s;s=s->next) {
        if (s->task) { (void)user_vm_mark_owned(&s->task->vm,false); }
    }
    return usage;
}
static void save_report(unsigned slot,const struct process *p)
{
    if (slot>=PROCESS_LIMIT && !full_reports) { return; }
    struct process_report *report=full_reports ? &full_reports[slot] : &reports[slot];
    *report=(struct process_report){.status=p->status,.code=p->code,.calls=p->calls,
        .dispatches=p->dispatches,.sleeps=p->sleeps,.wakes=p->wakes,.lines=p->lines,.execs=p->execs,
        .heap_live=p->heap.live,.heap_peak=p->heap.peak,.heap_allocations=p->heap.allocations,
        .heap_frees=p->heap.free_calls,.has_exception=p->has_exception,.fault=stop_info(p)};
    copy(report->path,p->path,length(p->path)+1);
    if (full_reports && slot<PROCESS_LIMIT) { reports[slot]=*report; }
}
void process_info(void)
{
    console_write("EL0 processes: limit=");console_u64(foreground_limit);
    console_write("; private writable pages; timer preempts users only; runs=");console_u64(epoch);
    console_write(" switches=");console_u64(switches);console_write(" preemptions=");console_u64(preemptions);console_write(" yields=");console_u64(yields);
    console_write(" idle_waits=");console_u64(idles);
    console_write(" terminal=");console_write(interactive ? "yes" : "no");console_write(" budget_seconds=");
    if (interactive && !budget_seconds) { console_write("unlimited"); }else { console_u64(budget_seconds); }
    console_write(" children_started=");console_u64(children_spawned);console_write(" children_reaped=");console_u64(children_reaped);
    console_write(" last_child_code=");console_u64((unsigned)child_last_code);
    console_write(" cleanup=");console_write(last_clean ? "restored" : "not-run/failed");console_write("\n");
    console_write("Pipelines: started=");console_u64(pipe_runs);console_write(" completed=");console_u64(pipe_completions);
    console_write(" written=");console_u64(pipe_written);console_write(" read=");console_u64(pipe_read);
    console_write(" reader_waits=");console_u64(pipe_read_waits);console_write(" writer_waits=");console_u64(pipe_write_waits);
    console_write(" left_exit=");console_u64((unsigned)pipe_left_code);console_write(" right_exit=");console_u64((unsigned)pipe_right_code);console_write("\n");
    console_write("FP/SIMD: boot_cpu_first_use=");console_u64(fp_traps);console_write(" saves=");console_u64(fp_saves);
    console_write(" loads=");console_u64(fp_loads);console_write(" (worker slices save per slice)\n");
    unsigned rows=full_reports || total<PROCESS_LIMIT ? total : PROCESS_LIMIT;
    for (unsigned i=0;i<rows;++i) {
        const struct process_report *p=full_reports ? &full_reports[i] : &reports[i];if (p->status==UNUSED) { continue; }console_write("process=");console_u64(i);console_write(" path=");console_write(p->path);
        console_write(" state=");console_write(p->status==EXITED ? "exited" : p->status==FAULTED ? "faulted" : p->status==TIMED_OUT ? "timeout" : p->status==CANCELLED ? "cancelled" : p->status==OOM_KILLED ? "oom" : "not-run");
        console_write(" code=");console_u64((unsigned)p->code);console_write(" syscalls=");console_u64(p->calls);console_write(" dispatches=");console_u64(p->dispatches);
        console_write(" sleeps=");console_u64(p->sleeps);console_write(" wakes=");console_u64(p->wakes);
        console_write(" input_lines=");console_u64(p->lines);
        console_write(" execs=");console_u64(p->execs);
        console_write(" heap_live_pages=");console_u64(p->heap_live);console_write(" heap_peak_pages=");console_u64(p->heap_peak);
        console_write(" heap_allocations=");console_u64(p->heap_allocations);console_write(" heap_free_calls=");console_u64(p->heap_frees);
        if (p->has_exception) {
            struct uos_fault_info fault=p->fault;
            console_write(" ESR=");console_hex(fault.esr);console_write(" PC=");console_hex(fault.pc);
            if (fault.flags&UOS_FAULT_FAR_VALID) { console_write(" FAR=");console_hex(fault.far); }
        }
        console_write("\n");
    }
}
static void run_boot_slice(void *context)
{
    struct smp_user_slice *slice=context;
    uint64_t flags=irq_save();
    boot_slice=slice;
    mmu_switch_context(slice->ttbr0);
    slice->begin=timer_ticks();
    if (flight_active()) { flight_record(FLIGHT_SWITCH,slice->begin,0,slice->pid,0); }
    irq_process_deadline(slice->precise ? smp_slice_deadline(slice,slice->begin) : slice->deadline);
    process_slice_fp_enter(slice);
    process_arch_enter(slice->frame,slice->stack,slice->thread_pointer);
    process_slice_fp_exit(slice);
    irq_process_deadline(0);
    boot_slice=NULL;
    irq_restore(flags);
}

static void run_remote(unsigned worker_mask,unsigned workers,uint64_t flags)
{
    const unsigned online=(worker_mask<<1)|1;
    runnable=(struct run_queue){.online=online};
    for (unsigned i=0,limit=scheduled_slots();i<limit;++i) {
        struct process *p=task_at(scheduled_slot(i));
        if (live(p) && p->status==READY && !p->suspended_at) { enqueue_ready(p); }
    }
    unsigned peak=0,overlaps=0,measured_peak=0,worker_kinds=0,local_mask=0;
    uint64_t rounds=0,worker_syscalls=0,local_calls=0,local_brokered=0,hz=timer_frequency();
    uint64_t worker_pipe_read=0,worker_pipe_written=0;
    uint64_t deadline_preemptions=0,worker_deadline_preemptions=0;
    uint64_t steals=0,migrations=0,worker_only=0,lane_dispatches[RUN_QUEUE_CPUS]={0};
    while (foreground_live()) {
        balloon_service();
        platform_health_service(false);
        network_worker_service();
        refresh();
        if (!foreground_live()) { break; }
        service_file_hashes(flags);
        publish_proc_inventory();
        namespace_publish_mounts();
        uint64_t now=timer_ticks();
        for (struct process *p=tasks;p;p=p->next) {
            if (!live(p)) { continue; }
            if (p->group && p->status==READY && !p->suspended_at) {
                bool eligible=group_remaining(p->group,now)!=0 && runnable_edf(p);
                if (eligible!=p->ready_link.queued) { refresh_ready(p); }
            }
            if (!p->edf.period) { continue; }
            uint64_t release=p->edf.release;
            bool eligible=runnable_edf(p);
            edf_refresh(&p->edf,now,p->status==READY && !p->suspended_at);
            if (release!=p->edf.release || eligible!=runnable_edf(p)) { refresh_ready(p); }
        }
        struct exception_frame frames[RUN_QUEUE_CPUS];
        struct smp_user_slice slices[RUN_QUEUE_CPUS];
        struct uos_memory_info memory[RUN_QUEUE_CPUS];
        struct uos_memory_pressure pressure[RUN_QUEUE_CPUS];
        uint64_t reserved[RUN_QUEUE_CPUS]={0};
        unsigned picks[RUN_QUEUE_CPUS],slots[RUN_QUEUE_CPUS],count=0,stolen;
        unsigned lanes=run_queue_select(&runnable,picks,&stolen);
        struct utc_sample file_time;
        uint64_t file_timestamp=lanes && system_utc(&file_time)==UTC_OK ? file_time.seconds : 0;
        steals+=stolen;
        unsigned boot_count=lanes&1;
        uint64_t deadline=lanes ? next_process_deadline() : 0;
        uint64_t quota_deadline=0;
        now=timer_ticks();
        for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
            if (!(lanes&(1u<<cpu))) { continue; }
            unsigned slot=picks[cpu];
            struct process *p=task_at(slot);
            uint64_t quantum=p->edf.period ? p->edf.remaining : (hz*effective_quantum(p)+99)/100;
            if (p->group) {
                uint64_t available=group_remaining(p->group,now);
                if (available<quantum) { quantum=available; }
                if (!quantum) {
                    lanes&=~(1u<<cpu);
                    if (!cpu) { boot_count=0; }
                    continue;
                }
            }
            if (p->last_cpu<RUN_QUEUE_CPUS && p->last_cpu!=cpu) { ++migrations; }
            p->last_cpu=cpu;
            ++lane_dispatches[cpu];
            dispatch(slot,false);
            frames[count]=p->context;
            if (!deliver_signal(p,&frames[count])) {
                stop_process(p,FAULTED,125,0);
                lanes&=~(1u<<cpu);
                if (!cpu) { boot_count=0; }
                continue;
            }
            memory[count]=memory_snapshot(p);
            pressure[count]=pressure_snapshot(p);
            struct process *space=address_space(p);
            uint64_t ttbr0=process_ttbr0(p);
            asid_pinned[space->asid]=true;
            for (struct resource_group *g=p->group;g;g=g->parent) { g->reserved+=quantum; }
            if (p->group) { quota_deadline=earlier_deadline(quota_deadline,now+quantum); }
            reserved[count]=quantum;
            slices[count]=(struct smp_user_slice){.frame=&frames[count],.ttbr0=ttbr0,.stack=p->sp,
                .thread_pointer=p->thread_pointer,.quantum=quantum,
                .deadline=deadline,.precise=p->edf.period!=0 || p->group!=NULL,
                .budgeted=p->group!=NULL,
                .pid=process_pid(p),.caller_pid=visible_pid(space,space),.tid=visible_pid(space,p),.counter_hz=hz,
                .file_timestamp=file_timestamp,
                .argc=space->args.count,.permissions=space->permissions,
                .fp=&p->fp,.fp_used=p->fp_used,.args=&p->args,.cwd=visible_cwd(space),.environment=&p->environment,
                .isolated=space->namespaces.ipc!=0,
                .syscall_filter=space->syscall_filter.rule,
                .memory=&memory[count],.pressure=&pressure[count],.process=p->thread_stack ? NULL : p,.descriptor_process=space};
            slots[count++]=slot;
        }
        for (unsigned i=0;i<count;++i) { slices[i].deadline=earlier_deadline(slices[i].deadline,quota_deadline); }
        zero(asid_pinned,sizeof(asid_pinned));
        if (count) {
            if (boot_count) { current=slots[0]; }
            else { ++worker_only; }
            uint64_t round_start=timer_ticks();
            irq_restore(flags);
            smp_user_round(slices+boot_count,lanes>>1,kernel_root,boot_count ? run_boot_slice : NULL,slices);
            (void)irq_save();
            ++rounds;
            if (count>peak) { peak=count; }
            uint64_t longest=0,cpu_busy[RUN_QUEUE_CPUS]={0};
            for (unsigned i=0;i<count;++i) {
                uint64_t elapsed=slices[i].end-slices[i].begin;
                if (elapsed>longest) { longest=elapsed; }
                struct process *p=task_at(slots[i]);
                for (struct resource_group *g=p->group;g;g=g->parent) { g->reserved-=reserved[i]; }
                group_account(p->group,slices[i].begin,slices[i].end);
                edf_charge(&p->edf,elapsed);
                cpu_user_time[p->last_cpu]+=elapsed;cpu_busy[p->last_cpu]=elapsed;
                p->calls+=slices[i].scalar_calls;
                pipe_read+=slices[i].pipe_bytes_read;
                pipe_written+=slices[i].pipe_bytes_written;
                deadline_preemptions+=slices[i].deadline_hit;
                if (slices[i].fp_used) { p->fp_used=true; }
                if (i>=boot_count) {
                    worker_syscalls+=slices[i].scalar_calls;
                    worker_kinds|=slices[i].scalar_kinds;
                    local_mask|=slices[i].local_mask;
                    local_calls+=slices[i].local_calls;
                    local_brokered+=slices[i].local_brokered;
                    worker_pipe_read+=slices[i].pipe_bytes_read;
                    worker_pipe_written+=slices[i].pipe_bytes_written;
                    worker_deadline_preemptions+=slices[i].deadline_hit;
                }
                uint64_t ticks=elapsed*100+p->user_tick_remainder;
                p->user_ticks+=ticks/hz;
                p->user_tick_remainder=ticks%hz;
                unsigned concurrent=0;
                for (unsigned j=0;j<count;++j) {
                    if (slices[j].begin<=slices[i].begin && slices[j].end>slices[i].begin &&
                        slices[j].end-slices[i].begin>=hz/1000) { ++concurrent; }
                }
                if (concurrent>measured_peak) { measured_peak=concurrent; }
                for (unsigned j=0;j<i;++j) {
                    uint64_t first=slices[i].begin>slices[j].begin ? slices[i].begin : slices[j].begin;
                    uint64_t last=slices[i].end<slices[j].end ? slices[i].end : slices[j].end;
                    if (last>first && last-first>=hz/1000) { ++overlaps; }
                }
            }
            uint64_t duration=timer_ticks()-round_start;
            for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
                run_queue_sample(&runnable,cpu,cpu_busy[cpu],duration);
                for (const struct run_link *link=runnable.cpu[cpu].head;link;link=link->next) {
                    struct process *p=task_at(link->slot);
                    uint64_t ticks=longest*100+p->ready_tick_remainder;
                    p->ready_ticks+=ticks/hz;
                    p->ready_tick_remainder=ticks%hz;
                }
            }
            remote_dispatch=true;
            for (unsigned i=0;i<count;++i) {
                struct process *p=task_at(slots[i]);
                if (!live(p) || p->status!=READY || process_pid(p)!=slices[i].pid) { continue; }
                current=slots[i];
                if (!slices[i].irq_ok) {
                    stop_process(p,FAULTED,126,0);
                    continue;
                }
                if (frames[i].vector==9) { ++preemptions;flight_preempt(false); }
                restore_user_registers(slices[i].stack,slices[i].thread_pointer);
                (void)dispatch_exception(&frames[i],false,true);
                if (poll_tables) { poll_observe_all(timer_ticks()); }
                if (live(p)) {
                    p->context=frames[i];save_user_registers(p);
                    p->context.spsr=(p->context.spsr&0xf0000000ULL)|0x340;
                    if (p->status==READY && !p->suspended_at) { enqueue_ready(p); }
                }
            }
            remote_dispatch=false;
        } else {
            idle_wait(flags);
        }
    }
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
        while (runnable.cpu[cpu].head) {
            struct run_link *link=runnable.cpu[cpu].head;
            if (link->slot<SERVICE_SLOT_BASE) { child_cleanup_failed=true; }
            run_queue_remove(&runnable,link);
        }
    }
    unsigned balances=runnable.balanced;
    runnable=(struct run_queue){0};
    clear_proc_inventory();
    console_write("Multicore EL0 workers=");console_u64(workers);
    console_write(" peak=");console_u64(peak);console_write(" rounds=");console_u64(rounds);
    console_write(" overlapping_pairs=");console_u64(overlaps);
    console_write(" measured_peak=");console_u64(measured_peak);
    console_write(" worker_syscalls=");console_u64(worker_syscalls);
    console_write(" worker_svc_mask=");console_hex(worker_kinds);
    console_write(" worker_local_mask=");console_hex(local_mask);
    console_write(" worker_local_calls=");console_u64(local_calls);
    console_write(" worker_local_brokered=");console_u64(local_brokered);
    console_write(" worker_pipe_read=");console_u64(worker_pipe_read);
    console_write(" worker_pipe_written=");console_u64(worker_pipe_written);
    console_write(" deadline_preemptions=");console_u64(deadline_preemptions);
    console_write(" worker_deadline_preemptions=");console_u64(worker_deadline_preemptions);console_write("\n");
    console_write("Run queues lanes=");console_hex(online);
    console_write(" steals=");console_u64(steals);
    console_write(" migrations=");console_u64(migrations);
    console_write(" worker_only_rounds=");console_u64(worker_only);
    console_write(" weighted_moves=");console_u64(balances);
    console_write(" dispatches=");
    for (unsigned cpu=0;cpu<RUN_QUEUE_CPUS;++cpu) {
        console_u64(lane_dispatches[cpu]);console_write(cpu+1==RUN_QUEUE_CPUS ? "\n" : "/");
    }
}

static int run(const char *const *paths,unsigned count,unsigned repeat,const struct app_args *args,bool terminal,unsigned seconds,bool multicore)
{
    uint64_t requested=(uint64_t)count+repeat-1;
    if (!paths || !count || !repeat || requested>=SERVICE_SLOT_BASE || (foreground_limit && requested>foreground_limit) ||
        (terminal && requested!=1 && requested!=VT_COUNT) || running || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running() || epoch>=(1ULL<<60)-2) {
        console_write("App run refused: require mmuinit, irqinit, timerstart and 1..");
        console_u64(foreground_limit);console_write(" valid paths.\n");return 2;
    }
    unsigned worker_mask,workers=smp_user_workers(&worker_mask);
    if (multicore && workers<2) {
        console_write("Multicore EL0 requires two routed workers. Use smpstart and smpirq on.\n");return 2;
    }
    uint64_t flags=irq_save();if (flags&0x80) { irq_restore(flags);console_write("App run refused: CPU IRQs must be unmasked.\n");return 2; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    (void)platform_rng_prepare(entropy_dtb);
#endif
    struct page_stats before=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    struct background_resources original_background=background_usage();
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(kernel_root));
    zero(reports,sizeof(reports));++epoch;total=0;current=0;switches=preemptions=yields=idles=0;last_clean=false;bool loaded=true,clean=true;
    children_spawned=children_reaped=0;child_last_code=0;child_cleanup_failed=false;
    zero(&channel,sizeof(channel));pipe_runs=pipe_completions=pipe_written=pipe_read=pipe_read_waits=pipe_write_waits=0;pipe_left_code=pipe_right_code=0;
    interactive=terminal;budget_seconds=seconds;cpu_online=1|(worker_mask<<1);
    virtual_focus=0;virtual_count=terminal ? (unsigned)requested : 0;vt_prefix=false;
    zero(vt_inputs,sizeof(vt_inputs));
    for (unsigned i=0;i<requested;++i) {
        const char *path=paths[i<repeat ? 0 : i-repeat+1];
        if (!path) { loaded=false;break; }
        struct process *p=allocate_task(i);
        if (!p) { console_write("App load failed: process allocation exhausted.\n");loaded=false;break; }
        total=i+1;
        if (load(p,path,filesystem_cwd(),args,NULL)) { loaded=false;break; }
        p->vt=terminal ? i : 0;
        if (desktop_session) {
            uint64_t pair[2];
            if (local_socket_pty(p->owner,pair)) { loaded=false;break; }
            desktop_masters[i]=pair[0];
            (void)local_socket_pty_mode(pair[0],0,true);
            for (unsigned fd=0;fd<3;++fd) {
                if (fd && !local_socket_retain(pair[1])) { loaded=false;break; }
                p->numbered[fd]=(struct numbered_fd){.token=pair[1],.kind=FD_LOCAL,.flags=NUMBERED_PTY};
            }
            unsigned columns=80,rows=24;
            (void)framebuffer_console_size(&columns,&rows);
            process_desktop_size(i,columns,rows);
            if (!loaded) { break; }
        }
    }
    zero(process_io.elf,sizeof(process_io.elf));
    if (loaded) {
        for (struct process *p=tasks;p;p=p->next) { record_event(p,UOS_PROCESS_EVENT_START,0); }
        if (interactive && !budget_seconds) {
            console_write("Terminal assigned to EL0; shell stays open until exit.\n");
        } else if (interactive) {
            console_write("Terminal assigned to EL0; Ctrl+C cancels; session_seconds=");console_u64(budget_seconds);console_write("\n");
        }
        started=timer_ticks();running=true;network_checkpoint=false;
        mmu_publish_user_code();
        bool first=true;
        if (workers) { fp_release();run_remote(worker_mask,workers,flags); }
        else for (;;) {
            balloon_service();
            platform_health_service(false);
            network_worker_service();
            refresh();
            if (!foreground_live()) { break; }
            service_file_hashes(flags);
            bool checkpoint=network_checkpoint;
            network_checkpoint=false;
            unsigned slots=scheduled_slots();
            const struct process *old=task_at(current);
            bool resume=checkpoint && live(old) && old->status==READY && old->slice_left &&
                (!old->group || group_remaining(old->group,timer_ticks()));
            unsigned next=resume ? current : next_ready(first ? 0 : scheduled_ordinal(current)+1,0,slots);
            if (next==NO_TASK) {
                idle_wait(flags);continue;
            }
            if (!resume) { dispatch(next,checkpoint); }
            first=false;
            struct process *p=task_at(next);
            mmu_switch_context(process_ttbr0(p));fp_switch_to(p);group_enter(p);
            if (p->debug_child) { debug_prepare(p,&p->context); }
            process_arch_enter(&p->context,p->sp,p->thread_pointer);
        }
        fp_release();
        running=false;
    }
    zero(vt_inputs,sizeof(vt_inputs));
    bool success=loaded;
    if (total>PROCESS_LIMIT) { full_reports=kcalloc(total,sizeof(*full_reports)); }
    while (tasks) {
        struct process *p=tasks;
        unsigned i=p->slot;
        if (p->status!=UNUSED && (p->status!=EXITED || p->code)) { success=false; }
        if (!(loaded && p->status!=UNUSED ? reap_process(p) : release(p))) { clean=false; }
        if (p->status!=UNUSED) { save_report(i,p); }
        if (!free_task(i)) { clean=false; }
    }
    for (unsigned i=0;i<VT_COUNT;++i) {
        if (desktop_masters[i]) { local_socket_close(desktop_masters[i]);desktop_masters[i]=0; }
    }
    if (desktop_session) { (void)desktop_clip_set(NULL,0); }
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    /* Charge heap, service, network and storage pages to their own lifetimes. All
     * foreground process pages and private descriptors must be released. */
    struct background_resources final_background=background_usage();
    unsigned before_heap=heap.pages+heap.metadata_pages+heap.virtual_table_pages;
    unsigned after_heap=final.pages+final.metadata_pages+final.virtual_table_pages;
    last_clean=clean && !foreground_waits.count && !foreground_budget.used && !child_cleanup_failed && !final_background.cleanup_failed &&
        before.allocated_pages+after_heap+final_background.pages==after.allocated_pages+before_heap+original_background.pages &&
        before.free_pages+before_heap+original_background.pages==after.free_pages+after_heap+final_background.pages &&
        handles+final_background.handles==kfile_count()+original_background.handles && heap_check() && mmu_dma_compatible();
    irq_restore(flags);process_info();
    if (!kfree(full_reports)) { last_clean=false; }
    full_reports=NULL;
    console_write(last_clean ? "App resources restored; monitor ready.\n" : "FAIL: application resource restoration.\n");
    if (vfs_data_failed()) { vfs_data_info();platform_storage_info(); }
    return !loaded ? 2 : success && last_clean ? 0 : 1;
}
int process_run(const char *const *paths,unsigned count) { return run(paths,count,1,NULL,false,PROCESS_BATCH_SECONDS,false); }
int process_run_multi(const char *const *paths,unsigned count,unsigned seconds)
{ return process_run_repeated(paths,count,1,seconds,true); }
int process_run_repeated(const char *const *paths,unsigned count,unsigned repeat,unsigned seconds,bool multicore)
{
    if (multicore && (!seconds || seconds>PROCESS_MULTI_MAX_SECONDS ||
        ((uint64_t)count+repeat<=2))) { return 2; }
    return run(paths,count,repeat,NULL,false,seconds,multicore);
}
static int exec_args(const struct app_args *args,bool terminal,unsigned seconds)
{
    if (!app_args_valid(args)) { return 2; }const char *paths[]={args->bytes};return run(paths,1,1,args,terminal,seconds,false);
}
int process_exec(const struct app_args *args) { return exec_args(args,false,2); }
int process_exec_timed(const struct app_args *args,unsigned seconds)
{ return exec_args(args,false,seconds); }
int process_terminal(const struct app_args *args,unsigned seconds) { return seconds && seconds<=300 ? exec_args(args,true,seconds) : 2; }
static int shell(bool multicore)
{
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF",&args)) { return 2; }
    const char *paths[]={args.bytes};
    return run(paths,1,1,&args,true,0,multicore);
}
int process_shell(void) { return shell(false); }
int process_shell_multi(void) { return shell(true); }
int process_shell_vts(void)
{
    const char *paths[VT_COUNT]={"/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF"};
    if (!framebuffer_console_vts_start()) { return 2; }
    console_write("Virtual consoles: Alt+F1..F4 on USB keyboard, Ctrl+^ then 1..4 over serial.\n");
    int result=run(paths,VT_COUNT,1,NULL,true,0,false);
    framebuffer_console_vts_stop();return result;
}
int process_shell_desktop(void)
{
    const char *paths[VT_COUNT]={"/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF"};
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF --stream",&args)) { return 2; }
    (void)desktop_clip_set(NULL,0);
    desktop_session=true;
    int result=run(paths,VT_COUNT,1,&args,true,0,false);
    desktop_session=false;return result;
}
bool process_test(void)
{
    struct page_stats pages=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    char path[RAMFS_PATH_MAX];bool dir;
    if (vfs_resolve("/","/tmp/user-note.txt",path,&dir)!=FS_NOT_FOUND) { console_write("App test refused: /tmp/user-note.txt already exists.\n");return false; }
    const char *normal[]={"/boot/HELLO.ELF","/boot/COUNTER.ELF","/boot/FILES.ELF"};
    int r=process_run(normal,3);bool good=r==0;
    /* FILES deliberately creates a RAM file; remove it before judging the
     * global baseline. process_run reports the app's live file separately. */
    if (vfs_remove("/tmp/user-note.txt",false)!=FS_OK) { good=false; }
    const char *guarded[]={"/boot/BADPTR.ELF","/boot/LEAK.ELF","/boot/FAULT.ELF"};
    r=process_run(guarded,3);good=r==1 && last_clean && reports[0].status==EXITED && !reports[0].code && reports[1].status==EXITED && !reports[1].code && reports[2].status==FAULTED && good;
    const char *permissions[]={"/boot/KERN.ELF","/boot/TEXT.ELF","/boot/XSTACK.ELF"};
    r=process_run(permissions,3);good=r==1 && last_clean && good;
    for (unsigned i=0;i<3;++i) {
        unsigned ec=(unsigned)(reports[i].fault.esr>>26),fsc=(unsigned)reports[i].fault.esr&63;
        if (reports[i].status!=FAULTED || ec!=(i==2 ? 0x20u : 0x24u) || fsc<13 || fsc>15) { good=false; }
    }
    const char *preempt[]={"/boot/BUSY.ELF","/boot/SPIN.ELF"};
    r=process_run(preempt,2);good=r==1 && last_clean && preemptions>0 && reports[0].status==EXITED && !reports[0].code && reports[1].status==TIMED_OUT && good;
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    return good && heap_check() && heap.objects==final.objects && heap.pages==final.pages && heap.capacity_bytes==final.capacity_bytes &&
        pages.allocated_pages==after.allocated_pages && pages.free_pages==after.free_pages && handles==kfile_count();
}
bool process_tools_test(void)
{
    struct page_stats before=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    char cwd[RAMFS_PATH_MAX];copy(cwd,filesystem_cwd(),length(filesystem_cwd())+1);
    struct app_args args;bool good=app_args_parse("/boot/TOOLCHK.ELF \"hello world\" \"Jack's\" \"\"",&args);
    if (!good) { return false; }good=process_exec(&args)==0;
    const char *sleepers[]={"/boot/SLEEPER.ELF","/boot/SLEEPER.ELF","/boot/SLEEPER.ELF"};
    good=process_run(sleepers,3)==0 && idles>0 && good;
    for (unsigned i=0;i<3;++i) { if (reports[i].sleeps!=3 || reports[i].wakes!=3) { good=false; } }
    const char *mixed[]={"/boot/SLEEPER.ELF","/boot/BUSY.ELF"};
    good=process_run(mixed,2)==0 && reports[0].sleeps==3 && reports[0].wakes==3 && good;
    const char *timeout[]={"/boot/DOZER.ELF"};
    good=process_run(timeout,1)==1 && last_clean && reports[0].status==TIMED_OUT && idles>0 && good;
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    for (unsigned i=0;cwd[i] || filesystem_cwd()[i];++i) { if (cwd[i]!=filesystem_cwd()[i]) { good=false;break; } }
    return good && heap_check() && handles==kfile_count() && heap.pages==final.pages && heap.objects==final.objects && heap.capacity_bytes==final.capacity_bytes &&
        before.allocated_pages==after.allocated_pages && before.free_pages==after.free_pages;
}
