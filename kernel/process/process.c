#include "process_internal.h"

union process_io_state process_io __attribute__((section(".bss.cpu_only")));

unsigned char proc_profile_bytes[APP_PROFILE_BYTES];

struct poll_table *proc_poll_tables;

struct process *proc_tasks;

static uint64_t proc_view_owner;

static struct rcu_domain proc_inventory_rcu;
_Static_assert((unsigned)RCU_CPUS >= (unsigned)SMP_LOCK_SLOTS, "worker snapshots read with CPU index slot + 1");

static struct proc_inventory *proc_inventory[RCU_SLOTS];

bool proc_inventory_dirty = true;

/* A nonzero thread_stack denotes a joinable thread record. Its parent slot
 * keeps the shared root and all mappings until its threads are collected. */
struct process *proc_address_space(struct process *p) { return p->thread_stack ? proc_task_at(p->parent) : p; }

const char *process_root(const struct process *p) { return p->namespaces.root[0] ? p->namespaces.root : NULL; }

const char *proc_visible_path(const struct process *p, const char *path)
{
    const char *root = process_root(p);
    if (!root) { return path; }
    while (*root && *root == *path) {
        ++root;
        ++path;
    }
    return !*root && *path == '/' ? path : !*root && !*path ? "/" : "";
}

const char *proc_visible_cwd(const struct process *p)
{
    return net_equal((const uint8_t *)p->cwd, (const uint8_t *)"/proc", 5) && (!p->cwd[5] || p->cwd[5] == '/')
        ? p->cwd
        : proc_visible_path(p, p->cwd);
}

void proc_set_cwd(struct process *p, const char *path)
{
    struct vfs_mount_ref *mount = vfs_mount_hold(path);
    vfs_mount_drop(p->cwd_mount);
    p->cwd_mount = mount;
    proc_copy(p->cwd, path, proc_length(path) + 1);
}

unsigned proc_foreground_limit = PROCESS_LIMIT, proc_service_limit = SERVICE_LIMIT;

struct process_report proc_reports[PROCESS_LIMIT], *proc_full_reports;

struct supervised_service *proc_services;

unsigned proc_service_extent;

uint64_t proc_service_tick = UINT64_MAX;

unsigned proc_service_cursor;

bool proc_service_slice;

_Static_assert(RUN_QUEUE_CPUS == SMP_WORKER_LIMIT + 1, "run queue lanes must match SMP lanes");

struct futex_queue proc_futex_waits;

struct futex_queue proc_pi_waits;

struct process_pi_mutex proc_pi_mutexes[PI_MUTEX_LIMIT];

struct page_budget proc_foreground_budget, proc_service_budget;

unsigned proc_hashes_pending;

struct file_hash_job *proc_hash_computing;

void proc_clear_file_hash(struct process *p)
{
    struct file_hash_job *job = p->file_hash;
    if (!job) { return; }
    if (job == proc_hash_computing) {
        task_compute_cancel(job);
        proc_hash_computing = NULL;
    }
    p->file_hash = NULL;
    --proc_hashes_pending;
    (void)kfile_close(p->owner, job->handle);
    (void)kfree(job);
}

/* Tag 0 belongs to the kernel. One extra tag permits transactional exec. */
struct process *proc_asid_owners[ASID_LIMIT + 1];

bool proc_asid_used[ASID_LIMIT + 1], proc_asid_pinned[ASID_LIMIT + 1];

unsigned proc_asid_victim, proc_asid_evictions;

uint64_t proc_asid_assignments, proc_asid_reuses, proc_asid_updates, proc_asid_retirements;

struct shared_elf_page proc_shared_elf[ELF_SHARED_LIMIT];

uint64_t proc_elf_reuses, proc_elf_private_fallbacks;

unsigned proc_elf_saved, proc_elf_peak_saved;

uint64_t proc_cow_copies, proc_cow_promotions, proc_cow_failures;

uint64_t proc_forks, proc_fork_failures, proc_fork_copies, proc_fork_promotions, proc_fork_cow_failures;

struct process process_staging __attribute__((section(".bss.cpu_only")));

struct vm_region proc_regions[USER_VM_REGIONS];

uint64_t proc_region_sequence;

bool proc_running, proc_last_clean, proc_child_cleanup_failed;

uintptr_t proc_entropy_dtb;

void process_setup(uintptr_t dtb) { proc_entropy_dtb = dtb; }

struct oom_state proc_oom;

bool proc_remote_dispatch;

struct smp_user_slice *proc_boot_slice;
uint64_t proc_call_ticks;

unsigned proc_current, proc_total;

uint64_t proc_cpu_user_time[RUN_QUEUE_CPUS];

unsigned proc_cpu_online = 1;

unsigned proc_virtual_count, proc_virtual_focus;

uint64_t proc_epoch, proc_kernel_root, proc_started, proc_switches, proc_preemptions, proc_yields, proc_idles;

uint64_t proc_pid_sequence, proc_children_spawned, proc_children_reaped;

int proc_child_last_code;

uint64_t proc_desktop_masters[VT_COUNT];

bool proc_desktop_session;

bool proc_interactive, proc_vt_prefix;

unsigned proc_budget_seconds;

struct channel_state proc_channel;

uint64_t proc_pipe_runs, proc_pipe_completions, proc_pipe_written, proc_pipe_read, proc_pipe_read_waits,
    proc_pipe_write_waits;

int proc_pipe_left_code, proc_pipe_right_code;

void proc_zero(void *p, size_t n)
{
    volatile unsigned char *d = p;
    while (n--) { *d++ = 0; }
}

void proc_copy(void *d, const void *s, size_t n)
{
    unsigned char *a = d;
    const unsigned char *b = s;
    while (n--) { *a++ = *b++; }
}

uint64_t proc_ticks_ms(uint64_t ticks, uint64_t hz) { return hz ? (ticks / hz) * 1000 + (ticks % hz) * 1000 / hz : 0; }

uint64_t proc_ticks_us(uint64_t ticks, uint64_t hz)
{ return hz ? (ticks / hz) * 1000000 + (ticks % hz) * 1000000 / hz : 0; }

size_t proc_length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

bool proc_ancestor(const char *parent, const char *path)
{
    size_t n = proc_length(parent);
    for (size_t i = 0; i < n; ++i) {
        if (parent[i] != path[i]) { return false; }
    }
    return n == 1 || !path[n] || path[n] == '/';
}

void proc_save_user_registers(struct process *p) { arch_user_registers_save(&p->sp, &p->thread_pointer); }

void proc_restore_user_registers(uint64_t sp, uint64_t thread_pointer)
{ arch_user_registers_restore(sp, thread_pointer); }

bool proc_active(const struct process *p) { return p && p->status >= READY && p->status < EXITED; }

bool proc_live(const struct process *p)
{
    if (!proc_active(p)) { return false; }
    const struct process *space = p->thread_stack ? proc_task_at(p->parent) : p;
    return proc_active(space) && space->tables.ready;
}

/* Boot-CPU FP/SIMD ownership outside multicore slices. fp_hw names the
 * process whose registers are live in hardware with EL0 access enabled;
 * fp_hw_owner guards against a reused slot. Workers and the boot lane of a
 * multicore round save and restore per slice instead. */
struct process *proc_fp_hw;

static uint64_t fp_hw_owner;

uint64_t proc_fp_traps, proc_fp_saves, proc_fp_loads;

void proc_fp_release(void)
{
    if (proc_fp_hw && proc_fp_hw->owner == fp_hw_owner && proc_live(proc_fp_hw)) {
        fp_save(&proc_fp_hw->fp);
        ++proc_fp_saves;
    }
    if (proc_fp_hw) {
        proc_fp_hw = NULL;
        fp_hw_owner = 0;
        fp_access(false);
    }
}

void proc_fp_switch_to(struct process *next)
{
    if (next && proc_fp_hw == next && fp_hw_owner == next->owner) { return; }
    proc_fp_release();
    if (next && proc_live(next) && next->fp_used) {
        fp_access(true);
        fp_load(&next->fp);
        ++proc_fp_loads;
        proc_fp_hw = next;
        fp_hw_owner = next->owner;
    } else {
        fp_access(false);
    }
}

/* First EL0 FP access: start from zeroed registers and retry the instruction. */
static void fp_first_use(struct process *p)
{
    ++proc_fp_traps;
    p->fp_used = true;
    proc_zero(&p->fp, sizeof(p->fp));
    proc_fp_release();
    fp_access(true);
    fp_zero();
    proc_fp_hw = p;
    fp_hw_owner = p->owner;
}

/* An image replacement drops FP state that belonged to the old image. */
void proc_fp_forget(struct process *p)
{
    if (proc_fp_hw == p) {
        proc_fp_hw = NULL;
        fp_hw_owner = 0;
        fp_access(false);
    }
    p->fp_used = false;
    proc_zero(&p->fp, sizeof(p->fp));
}

struct supervised_service **proc_service_link(unsigned slot)
{
    struct supervised_service **link = &proc_services;
    while (*link && (*link)->slot < slot) { link = &(*link)->next; }
    return link;
}

/* The scheduler looks up every slot on each pass, so the first slots have a
 * direct entry; only slots above the table walk the sorted list. */
enum { DIRECT_SLOTS = 512 };
static struct process *direct_tasks[DIRECT_SLOTS];

static struct process **task_link(unsigned slot)
{
    struct process **link = &proc_tasks;
    while (*link && (*link)->slot < slot) { link = &(*link)->next; }
    return link;
}

struct process *proc_task_at(unsigned slot)
{
    if (slot < DIRECT_SLOTS) { return direct_tasks[slot]; }
    if (slot < SERVICE_SLOT_BASE) {
        struct process *p = *task_link(slot);
        return p && p->slot == slot ? p : NULL;
    }
    unsigned index = slot - SERVICE_SLOT_BASE;
    const struct supervised_service *s = *proc_service_link(index);
    return s && s->slot == index ? s->task : NULL;
}

struct process *proc_allocate_task(unsigned slot)
{
    if (slot >= SERVICE_SLOT_BASE || (proc_foreground_limit && slot >= proc_foreground_limit)) { return NULL; }
    struct process **link = task_link(slot);
    if (*link && (*link)->slot == slot) { return NULL; }
    struct process *p = kmalloc(sizeof(*p));
    if (p) {
        p->slot = slot;
        p->last_cpu = RUN_QUEUE_CPUS;
        p->next = *link;
        *link = p;
        if (slot < DIRECT_SLOTS) { direct_tasks[slot] = p; }
    }
    return p;
}

bool proc_free_task(unsigned slot)
{
    struct process **link = task_link(slot);
    struct process *p = *link;
    if (!p || p->slot != slot) { return false; }
    if (proc_fp_hw == p) { proc_fp_release(); }
    *link = p->next;
    if (slot < DIRECT_SLOTS) { direct_tasks[slot] = NULL; }
    proc_group_leave(p->group);
    proc_unveil_release(p);
    arch_kernel_stack_free(p->kstack_top);
    proc_inventory_dirty = true;
    return kfree(p);
}

bool proc_kernel_wait(struct process *p, struct exception_frame *f)
{
    /* A service outlives the session it waits in, and the monitor's service
     * step enters it at EL0. Its next system call would then overwrite the
     * parked frames, so a service always waits through its saved context. */
    if (proc_remote_dispatch || proc_boot_slice || proc_service_slice || p->slot >= SERVICE_SLOT_BASE ||
        !p->kstack_top || proc_task_at(proc_current) != p || !smp_lock_may_block(smp_current_slot())) {
        return false;
    }
    p->context = *f;
    proc_save_user_registers(p);
    /* Leave as a return to the kernel loop does (see process_exception). */
    irq_process_deadline(0);
    proc_fp_release();
    exception_dispatch_handoff(false);
    p->kparked = true;
    uint64_t begin = timer_ticks();
    arch_kernel_park(&p->kctx);
    /* Resumed by the kernel loop once the wait completed. */
    if (p->parked_sink) { *p->parked_sink += timer_ticks() - begin; }
    exception_dispatch_handoff(true);
    const struct process *space = proc_address_space(p);
    proc_view_owner = space->owner;
    vfs_identity(space->uid, space->gid);
    vfs_identity_groups(space->cred.groups, space->cred.group_count);
    *f = p->context;
    proc_restore_user_registers(p->sp, p->thread_pointer);
    return true;
}

bool proc_wait_or_schedule(struct process *p, struct exception_frame *f)
{
    bool waiting = p->status > READY && p->status < EXITED;
    return (waiting && proc_kernel_wait(p, f)) || proc_schedule(f, false);
}

uint64_t proc_kernel_stack(struct process *p)
{
    if (p && !p->kstack_top) { (void)arch_kernel_stack_alloc(&p->kstack_top); }
    return p ? p->kstack_top : 0;
}

void process_report_kernel_stack(uint64_t top)
{
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        const struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (p && p->kstack_top == top) {
            console_write("Kernel stack owner: pid=");
            console_u64(process_pid(p));
            console_write(p->thread_stack ? " thread of " : " process ");
            console_write(proc_address_space((struct process *)p)->path);
            console_write("\n");
            return;
        }
    }
    console_write("Kernel stack owner: no process (kernel self-test or released thread).\n");
}

unsigned proc_foreground_slot(const struct process *p)
{ return p && p->slot < SERVICE_SLOT_BASE ? p->slot : SERVICE_SLOT_BASE; }

unsigned proc_free_foreground_slot(void)
{
    unsigned slot = 0;
    for (const struct process *p = proc_tasks; p && p->slot == slot; p = p->next) { ++slot; }
    return slot < SERVICE_SLOT_BASE && (!proc_foreground_limit || slot < proc_foreground_limit) ? slot : NO_TASK;
}

unsigned proc_scheduled_slots(void) { return proc_total + proc_service_extent; }

unsigned proc_scheduled_slot(unsigned ordinal)
{ return ordinal < proc_total ? ordinal : SERVICE_SLOT_BASE + (ordinal - proc_total); }

unsigned proc_scheduled_ordinal(unsigned slot)
{
    if (slot == NO_TASK) { return 0; }
    return slot < SERVICE_SLOT_BASE ? slot : proc_total + (slot - SERVICE_SLOT_BASE);
}

void process_capacity(unsigned *foreground, unsigned *service_slots)
{
    *foreground = proc_foreground_limit;
    *service_slots = proc_service_limit;
}

bool process_set_capacity(unsigned foreground, unsigned service_slots)
{
    if (proc_running || foreground >= SERVICE_SLOT_BASE || service_slots >= SERVICE_SLOT_BASE ||
        (service_slots && service_slots < proc_service_extent)) {
        return false;
    }
    proc_foreground_limit = foreground;
    proc_service_limit = service_slots;
    proc_service_cursor = 0;
    return true;
}

bool process_set_page_budgets(unsigned foreground, unsigned services_limit)
{
    if (proc_running || (foreground && foreground < proc_foreground_budget.used) ||
        (services_limit && services_limit < proc_service_budget.used)) {
        return false;
    }
    proc_foreground_budget.limit = foreground;
    proc_service_budget.limit = services_limit;
    return true;
}

static void print_budget(const char *name, const struct page_budget *budget)
{
    console_write(name);
    console_write(" pages used=");
    console_u64(budget->used);
    console_write(" limit=");
    console_u64(budget->limit);
    console_write(" peak=");
    console_u64(budget->peak);
    console_write(" refused=");
    console_u64(budget->refused);
    console_write("\n");
}

void process_page_budget_info(void)
{
    print_budget("Foreground", &proc_foreground_budget);
    print_budget("Services", &proc_service_budget);
}

int64_t proc_system_stats(struct process *caller, uint64_t output, uint64_t bytes)
{
    struct uos_system_stats snapshot = {0};
    if (bytes != sizeof(snapshot)) { return UOS_ERROR; }
    if (!proc_user_range(caller, output, sizeof(snapshot), true)) { return UOS_EFAULT; }

    snapshot.version = UOS_SYSTEM_STATS_VERSION;
    snapshot.uptime_ms = proc_ticks_ms(cpu_uptime_ticks(), timer_frequency());
    struct irq_counters irqs = irq_read_counters();
    snapshot.timer_delivered = irqs.delivered;
    snapshot.timer_skipped = irqs.skipped;
    snapshot.unexpected_irqs = irqs.unexpected;
    if (irqs.timer_running) { snapshot.flags |= UOS_SYSTEM_TIMER; }

    struct page_stats pages = pages_stats();
    snapshot.ram_bytes = pages.ram_bytes;
    snapshot.managed_pages = pages.managed_pages;
    snapshot.free_pages = pages.free_pages;
    snapshot.allocated_pages = pages.allocated_pages;
    snapshot.peak_pages = pages.peak_allocated_pages;
    snapshot.allocation_failures = pages.exhausted_allocations;
    if (pages.ready) { snapshot.flags |= UOS_SYSTEM_PMM; }
    struct heap_stats heap = heap_get_stats();
    snapshot.heap_pages = heap.pages;
    snapshot.heap_objects = heap.objects;
    snapshot.heap_bytes = heap.capacity_bytes;
    snapshot.heap_failures = heap.failures;
    if (heap.ready) { snapshot.flags |= UOS_SYSTEM_HEAP; }
    if (heap.poisoned) { snapshot.flags |= UOS_SYSTEM_HEAP_FAILED; }

    struct smp_worker_counts workers = smp_count_workers();
    snapshot.workers_ready = workers.ready;
    snapshot.workers_parked = workers.parked;
    snapshot.workers_faulted = workers.faulted;
    snapshot.workers_transitioning = workers.transitioning;
    snapshot.foreground_limit = proc_foreground_limit;
    snapshot.service_limit = proc_service_limit;
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        const struct process *task = proc_task_at(proc_scheduled_slot(i));
        if (!proc_live(task)) { continue; }
        if (task->slot < SERVICE_SLOT_BASE) {
            ++snapshot.foreground;
        } else {
            ++snapshot.services;
        }
        switch (task->status) {
            case READY: ++snapshot.runnable; break;
            case SLEEPING: ++snapshot.sleeping; break;
            default: ++snapshot.blocked; break;
        }
    }

    snapshot.files = kfile_count();
    snapshot.file_limit = KFILE_LIMIT;
    snapshot.claim_limit = RESOURCE_SLOTS;
    struct resource_claim claim;
    for (unsigned i = 0; i < RESOURCE_SLOTS; ++i) {
        if (resource_get(i, &claim)) { ++snapshot.claims; }
    }
    if (vfs_boot_mounted()) { snapshot.flags |= UOS_SYSTEM_BOOT; }
    if (vfs_data_mounted()) { snapshot.flags |= UOS_SYSTEM_DATA; }
    if (vfs_data_failed()) { snapshot.flags |= UOS_SYSTEM_DATA_FAILED; }
    snapshot.flags |= crypto_ce_features();
    proc_user_copy(caller, output, &snapshot, sizeof(snapshot), true);
    return 0;
}

_Static_assert(PROCESS_LIMIT + 1 == UOS_PROCESS_MAX_V3, "v3 snapshot default capacity");

_Static_assert(PROCESS_LIMIT + SERVICE_LIMIT == UOS_PROCESS_MAX_V4, "v4 snapshot default capacity");

_Static_assert(PROCESS_LIMIT == UOS_PIPE_STAGES + 1, "default pipeline and parent capacity");

uint64_t process_pid(const struct process *p) { return p && p->owner ? (p->owner & ~(1ULL << 63)) + 1 : 0; }

uint64_t proc_pid_namespace(const struct process *p)
{
    unsigned depth = p ? p->namespaces.depth : 0;
    return depth ? p->namespaces.pids[depth - 1].namespace_id : 0;
}

uint64_t proc_visible_pid(const struct process *viewer, const struct process *target)
{
    uint64_t id = proc_pid_namespace(viewer);
    if (!id) { return process_pid(target); }
    for (unsigned i = 0; target && i < target->namespaces.depth; ++i) {
        if (target->namespaces.pids[i].namespace_id == id) { return target->namespaces.pids[i].pid; }
    }
    return 0;
}

void proc_assign_namespace_pids(struct process *child, bool new_namespace)
{
    struct process_namespaces *ns = &child->namespaces;
    for (unsigned i = 0; i < ns->depth; ++i) {
        struct pid_binding *binding = &ns->pids[i];
        for (struct process *init = proc_tasks; init; init = init->next) {
            if (init->owner == binding->namespace_id) {
                binding->pid = ++init->next_namespace_pid;
                break;
            }
        }
    }
    if (new_namespace) {
        ns->pids[ns->depth++] = (struct pid_binding){child->owner, 1};
        child->next_namespace_pid = 1;
    }
}

static unsigned public_state(const struct process *p)
{
    if (p->suspended_at && proc_live(p)) { return UOS_PROCESS_STOPPED; }
    switch (p->status) {
        case READY: return p == proc_task_at(proc_current) ? UOS_PROCESS_RUNNING : UOS_PROCESS_READY;
        case SLEEPING:
        case HASH_WAIT:
        case WRITEBACK_WAIT:
        case STORAGE_WRITE_WAIT:
        case COMPUTE_WAIT: return UOS_PROCESS_SLEEPING;
        case INPUT_WAIT: return UOS_PROCESS_INPUT;
        case CHILD_WAIT: return UOS_PROCESS_WAIT_CHILD;
        case PIPE_READ_WAIT: return UOS_PROCESS_PIPE_READ;
        case PIPE_WRITE_WAIT: return UOS_PROCESS_PIPE_WRITE;
        case UDP_WAIT: return UOS_PROCESS_UDP_WAIT;
        case EXITED: return UOS_PROCESS_EXITED;
        case IPC_SEND_WAIT: return UOS_PROCESS_IPC_SEND;
        case IPC_RECV_WAIT:
        case IPC_ACCEPT_WAIT:
        case EVENT_WAIT:
        case POLL_WAIT: return UOS_PROCESS_IPC_RECV;
        case SIGNAL_WAIT: return UOS_PROCESS_SIGNAL_WAIT;
        case WORD_WAIT: return UOS_PROCESS_WORD_WAIT;
        case THREAD_JOIN: return UOS_PROCESS_THREAD_JOIN;
        case FILE_LOCK_WAIT: return UOS_PROCESS_FILE_LOCK_WAIT;
        case FAULTED: return UOS_PROCESS_FAULTED;
        case TIMED_OUT: return UOS_PROCESS_TIMEOUT;
        case CANCELLED:
        case OOM_KILLED: return UOS_PROCESS_CANCELLED;
        default: return 0;
    }
}

bool proc_is_child(unsigned parent, const struct process *child)
{ return parent < SERVICE_SLOT_BASE && child && child->status != UNUSED && child->parent == parent; }

bool proc_pipeline_job(const struct process *p)
{ return proc_channel.proc_active && proc_channel.managed && p && p->slot == proc_channel.slots[0]; }

struct process *proc_child_of(const struct process *p, uint64_t pid)
{
    unsigned parent = proc_foreground_slot(p);
    if (parent == SERVICE_SLOT_BASE) { return NULL; }
    for (unsigned i = 0; i < proc_total; ++i) {
        struct process *child = proc_task_at(i);
        if (proc_is_child(parent, child) && !child->thread_stack && (!child->pipe_stage || proc_pipeline_job(child)) &&
            proc_visible_pid(p, child) == pid) {
            return child;
        }
    }
    return NULL;
}

struct process *proc_owned_child(uint64_t pid) { return proc_child_of(proc_task_at(proc_current), pid); }

bool proc_has_children(void)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        if (proc_is_child(proc_current, proc_task_at(i))) { return true; }
    }
    return false;
}

int64_t proc_events_call(struct process *p, uint64_t output, uint64_t bytes, uint64_t after)
{
    struct uos_process_events events;
    if (bytes != sizeof(events)) { return UOS_ERROR; }
    if (!proc_user_range(p, output, sizeof(events), true)) { return UOS_EFAULT; }
    process_events_read(after, proc_current < SERVICE_SLOT_BASE ? proc_epoch : 0, process_pid(p), &events);
    if (after > events.latest) { return UOS_ERROR; }
    proc_user_copy(p, output, &events, sizeof(events), true);
    return 0;
}

static void process_snapshot_row(
    const struct process *viewer, unsigned slot, const struct process *source, struct uos_process_entry *entry,
    bool extended)
{
    entry->pid = proc_visible_pid(viewer, source);
    if (source->parent < proc_total) { entry->parent_pid = proc_visible_pid(viewer, proc_task_at(source->parent)); }
    entry->state = public_state(source);
    entry->syscalls = source->calls;
    entry->dispatches = source->dispatches;
    entry->heap_pages = source->heap.live;
    if (!proc_live(source)) { entry->exit_code = source->code; }
    entry->flags = (slot == proc_current ? UOS_PROCESS_SELF : 0) |
        (source == proc_owned_child(entry->pid) ? UOS_PROCESS_CHILD : 0) |
        (extended && slot >= SERVICE_SLOT_BASE ? UOS_PROCESS_SERVICE : 0) |
        (extended && source->thread_stack ? UOS_PROCESS_THREAD : 0);
    const char *path = proc_visible_path(viewer, source->path);
    size_t n = 0;
    while (n + 1 < sizeof(entry->path) && path[n]) {
        entry->path[n] = path[n];
        ++n;
    }
}

static void process_snapshot_extended(
    const struct process *viewer, unsigned slot, const struct process *source, struct uos_process_entry_v3 *row)
{
    row->quantum_ticks = source->quantum_ticks;
    row->user_ticks = source->user_ticks;
    row->ready_ticks = source->ready_ticks;
    process_snapshot_row(viewer, slot, source, &row->process, true);
}

static int64_t process_snapshot_page(struct process *p, uint64_t address, uint64_t cursor)
{
    if (cursor > UINT32_MAX) { return UOS_ERROR; }
    struct uos_process_page page = {.version = UOS_PROCESS_VERSION_PAGE, .caller_pid = proc_visible_pid(p, p)};
    if (!proc_user_range(p, address, sizeof(page), true)) { return UOS_EFAULT; }
    bool service = proc_current >= SERVICE_SLOT_BASE;
    unsigned first = service ? proc_scheduled_ordinal(proc_current) : 0,
             end = service ? first + 1 : proc_scheduled_slots();
    if (cursor > first) { first = (unsigned)cursor; }
    for (unsigned i = first; i < end; ++i) {
        unsigned slot = proc_scheduled_slot(i);
        const struct process *source = proc_task_at(slot);
        if (!source || source->status == UNUSED || !proc_visible_pid(p, source)) { continue; }
        if (page.count == UOS_PROCESS_PAGE_MAX) {
            page.next_cursor = i;
            break;
        }
        process_snapshot_extended(p, slot, source, &page.entries[page.count++]);
    }
    proc_user_copy(p, address, &page, sizeof(page), true);
    return 0;
}

static int64_t process_snapshot(struct process *p, uint64_t address, uint64_t bytes)
{
    bool legacy = bytes == sizeof(struct uos_process_table), all = bytes == sizeof(struct uos_process_table_v4);
    bool extended = all || bytes == sizeof(struct uos_process_table_v3);
    if (!legacy && !extended && bytes != sizeof(struct uos_process_table_v2)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)bytes, true)) { return UOS_EFAULT; }
    unsigned limit = all ? UOS_PROCESS_MAX_V4
        : extended       ? UOS_PROCESS_MAX_V3
        : legacy         ? UOS_PROCESS_MAX
                         : UOS_PROCESS_MAX_V2;
    union {
        struct uos_process_table_v2 v2;
        struct uos_process_table_v4 v4;
    } table = {.v4 = {0}};
    unsigned first = proc_current >= SERVICE_SLOT_BASE ? proc_scheduled_ordinal(proc_current) : 0;
    unsigned end = proc_current >= SERVICE_SLOT_BASE ? first + 1 : extended ? proc_scheduled_slots() : proc_total;
    unsigned count = 0;
    for (unsigned i = first; i < end && count < limit; ++i) {
        unsigned slot = proc_scheduled_slot(i);
        const struct process *source = proc_task_at(slot);
        if (!source || source->status == UNUSED || !proc_visible_pid(p, source)) { continue; }
        /* The caller must fit even when an older table truncates the batch. */
        if (slot < proc_current && count == limit - 1) { continue; }
        if (extended) {
            process_snapshot_extended(p, slot, source, &table.v4.entries[count]);
        } else {
            process_snapshot_row(p, slot, source, &table.v2.entries[count], false);
        }
        ++count;
    }
    if (extended) {
        table.v4.version = all ? UOS_PROCESS_VERSION_V4 : UOS_PROCESS_VERSION_V3;
        table.v4.count = count;
        table.v4.caller_pid = proc_visible_pid(p, p);
    } else {
        table.v2.version = legacy ? UOS_PROCESS_VERSION : UOS_PROCESS_VERSION_V2;
        table.v2.count = count;
        table.v2.caller_pid = proc_visible_pid(p, p);
    }
    proc_user_copy(p, address, &table, (size_t)bytes, true);
    return 0;
}

int64_t process_control(struct process *p, struct exception_frame *f)
{
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PROCESSES) {
        return ARCH_SYSCALL_ARG(f, 1) == sizeof(struct uos_process_page)
            ? process_snapshot_page(p, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 2))
            : process_snapshot(p, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 1));
    }
    struct process *child = proc_owned_child(ARCH_SYSCALL_ARG(f, 0));
    if (!child) { return UOS_ECHILD; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHILD_CORE && ARCH_SYSCALL_ARG(f, 3) == UOS_CHILD_CHECKPOINT) {
        return proc_checkpoint_save(p, child, ARCH_SYSCALL_ARG(f, 1), ARCH_SYSCALL_ARG(f, 2), ARCH_SYSCALL_ARG(f, 4));
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHILD_CORE) {
        if (ARCH_SYSCALL_ARG(f, 2) != sizeof(struct uos_child_core) || ARCH_SYSCALL_ARG(f, 3)) { return UOS_ERROR; }
        if (proc_live(child) || proc_pipeline_job(child)) { return UOS_EAGAIN; }
        if (!child->has_exception || child->status != FAULTED) { return UOS_ENOENT; }
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 1), sizeof(struct uos_child_core), true)) { return UOS_EFAULT; }
        struct uos_child_core core = {
            .version = UOS_CORE_VERSION,
            .architecture = ARCH_CORE_ID,
            .register_count = ARCH_FRAME_REGISTERS,
            .fault = proc_stop_info(child),
            .stack_pointer = child->sp,
            .status = arch_frame_status(&child->context)};
        core.fault.pid = proc_visible_pid(p, child);
        arch_frame_copy_registers(&child->context, core.registers, sizeof(core.registers) / sizeof(core.registers[0]));
        proc_copy(core.image_sha256, child->image_sha256, sizeof(core.image_sha256));
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 1), &core, sizeof(core), true);
        return 0;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHILD_FAULT) {
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 1), sizeof(struct uos_fault_info), true)) { return UOS_EFAULT; }
        if (proc_live(child) || proc_pipeline_job(child)) { return UOS_EAGAIN; }
        struct uos_fault_info out = proc_stop_info(child);
        out.pid = proc_visible_pid(p, child);
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 1), &out, sizeof(out), true);
        return 0;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CHILD_CANCEL) {
        /* Preserve completed outcomes. Reaping remains explicit: retaining the
         * slot keeps poll idempotent and old PIDs cannot name a reused slot. */
        if (proc_pipeline_job(child)) {
            proc_channel.cancelled = true;
            proc_pipeline_cancel();
        } else if (proc_live(child)) {
            proc_stop_process(child, CANCELLED, 130, UOS_SIGINT);
            proc_close_sockets(child->owner);
        }
        return 0;
    }
    if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 1), sizeof(struct uos_child_info), true)) { return UOS_EFAULT; }
    struct uos_child_info result = {0};
    result.pid = proc_visible_pid(p, child);
    result.state = public_state(child);
    result.finished = !proc_live(child);
    if (proc_pipeline_job(child)) {
        result.finished = 0;
        result.state = proc_channel.stopped ? UOS_PROCESS_STOPPED : UOS_PROCESS_READY;
    }
    if (result.finished) { result.exit_code = child->code; }
    proc_user_copy(p, ARCH_SYSCALL_ARG(f, 1), &result, sizeof(result), true);
    return 0;
}

struct process *proc_task(uint64_t id, bool by_owner)
{
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (p->status == UNUSED) { continue; }
        if (by_owner ? (p->owner == id || proc_numbered_owner(p->owner) == id) : process_pid(p) == id) { return p; }
    }
    return NULL;
}

bool process_proc_access(uint64_t owner, unsigned permission)
{
    struct process *p = proc_task(owner, true);
    return !owner || (p && (p->permissions & permission) == permission);
}

bool process_hv_access(uint64_t owner)
{
    struct process *p = proc_task(owner, true);
    return p && !p->uid && p->permissions == UOS_POLICY_ALL && !p->namespaces.mount && !p->namespaces.network &&
        !proc_pid_namespace(p) && !p->thread_stack && !proc_service_slice;
}

unsigned process_merge_anonymous(uint64_t first, uint64_t second)
{
    struct process *a = proc_task(first, false), *b = proc_task(second, false);
    if (!a || !b || a == b || !proc_live(a) || !proc_live(b) || a->thread_stack || b->thread_stack ||
        a->uid != b->uid || proc_service_slice || a->namespaces.mount != b->namespaces.mount ||
        proc_pid_namespace(a) != proc_pid_namespace(b)) {
        return 0;
    }
    return user_vm_merge(&a->vm, a->asid, &b->vm, b->asid);
}

static const struct process *proc_viewer(void) { return proc_view_owner ? proc_task(proc_view_owner, true) : NULL; }

static struct process *proc_visible_task(uint64_t pid)
{
    const struct process *viewer = proc_viewer();
    if (!proc_pid_namespace(viewer)) {
        struct process *task = proc_task(pid, false);
        /* Supervised service tasks are not on proc_tasks (task 560). */
        for (const struct supervised_service *s = proc_services; !task && s; s = s->next) {
            if (s->task && s->task->status != UNUSED && process_pid(s->task) == pid) { task = s->task; }
        }
        return task;
    }
    for (struct process *task = proc_tasks; task; task = task->next) {
        if (task->status != UNUSED && proc_visible_pid(viewer, task) == pid) { return task; }
    }
    return NULL;
}

bool process_proc_restricted(void)
{
    const struct process *viewer = proc_viewer();
    return viewer && (viewer->namespaces.mount || viewer->namespaces.network || proc_pid_namespace(viewer));
}

bool process_proc_pid(uint64_t pid) { return proc_visible_task(pid) != NULL; }

bool process_proc_maps_access(uint64_t owner, uint64_t pid)
{
    const struct process *caller = proc_task(owner, true), *target = proc_visible_task(pid);
    return !owner || (caller && target && (caller == target || proc_task_at(target->parent) == caller));
}

void proc_publish_proc_inventory(void)
{
    if (!proc_inventory_dirty) { return; }
    unsigned slot;
    if (!rcu_write_slot(&proc_inventory_rcu, &slot)) { return; }
    size_t count = 0;
    for (const struct process *p = proc_tasks; p; p = p->next) { count += p->status != UNUSED; }
    if (count > (SIZE_MAX - sizeof(struct proc_inventory)) / sizeof(uint64_t)) { return; }
    struct proc_inventory *list = kmalloc(sizeof(*list) + count * sizeof(uint64_t));
    if (!list) { return; }
    list->count = 0;
    for (const struct process *p = proc_tasks; p; p = p->next) {
        if (p->status != UNUSED) { list->pids[list->count++] = process_pid(p); }
    }
    (void)kfree(proc_inventory[slot]);
    proc_inventory[slot] = list;
    rcu_publish(&proc_inventory_rcu);
    proc_inventory_dirty = false;
}

void proc_clear_proc_inventory(void)
{
    /* All worker slices are quiescent when the session returns. */
    for (unsigned i = 0; i < RCU_SLOTS; ++i) {
        (void)kfree(proc_inventory[i]);
        proc_inventory[i] = NULL;
    }
    proc_inventory_dirty = true;
}

uint64_t proc_cpu_snapshot(uint64_t pid, unsigned cpu, bool published)
{
    uint64_t status = (uint64_t)cpu << UOS_SNAPSHOT_CPU_SHIFT;
    status |= (uint64_t)namespace_mount_mask(cpu) << 1;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (qemu_loopback_route(cpu)) { status |= UOS_SNAPSHOT_LOOPBACK; }
#endif
    if (published) {
        unsigned slot = rcu_read_lock(&proc_inventory_rcu, cpu);
        const struct proc_inventory *list = proc_inventory[slot];
        for (size_t i = 0; list && i < list->count; ++i) {
            if (list->pids[i] == pid) {
                status |= UOS_SNAPSHOT_PROCESS;
                break;
            }
        }
        rcu_read_unlock(&proc_inventory_rcu, cpu);
    } else if (proc_task(pid, false)) {
        status |= UOS_SNAPSHOT_PROCESS;
    }
    return status;
}

static void emit_pid(ramfs_emit emit, void *context, uint64_t pid)
{
    char digits[24] = {0};
    struct proc_output out = {.data = digits, .capacity = sizeof(digits) - 1};
    proc_number(&out, pid, 10, 0);
    emit(digits, true, 0, context);
}

void process_proc_list(ramfs_emit emit, void *context)
{
    const struct process *viewer = proc_viewer();
    if (proc_runnable.online && !proc_pid_namespace(viewer)) {
        proc_publish_proc_inventory();
        unsigned slot = rcu_read_lock(&proc_inventory_rcu, 0);
        const struct proc_inventory *list = proc_inventory[slot];
        if (!proc_inventory_dirty && list) {
            for (size_t i = 0; i < list->count; ++i) { emit_pid(emit, context, list->pids[i]); }
            rcu_read_unlock(&proc_inventory_rcu, 0);
            return;
        }
        rcu_read_unlock(&proc_inventory_rcu, 0);
    }
    for (struct process *p = proc_tasks; p; p = p->next) {
        uint64_t pid = proc_visible_pid(viewer, p);
        if (p->status != UNUSED && pid) { emit_pid(emit, context, pid); }
    }
}

static const char *proc_state(unsigned state)
{
    static const char *const names[] = {"invalid",     "running",   "ready",       "sleeping", "input",
                                        "wait-child",  "pipe-read", "pipe-write",  "exited",   "faulted",
                                        "timeout",     "cancelled", "udp-wait",    "ipc-send", "ipc-recv",
                                        "signal-wait", "word-wait", "join-thread", "stopped",  "file-lock"};
    return state < sizeof(names) / sizeof(*names) ? names[state] : names[0];
}

static void proc_path_text(struct proc_output *out, const char *path)
{
    for (; *path; ++path) {
        char text[2] = {*path, 0};
        if ((unsigned char)*path < 32 || (unsigned char)*path >= 127) { text[0] = '?'; }
        proc_text(out, text);
    }
}

static uint64_t proc_parent(const struct process *viewer, const struct process *p)
{ return p->parent < proc_total ? proc_visible_pid(viewer, proc_task_at(p->parent)) : 0; }

void process_proc_table(bool detailed, struct proc_output *out)
{
    const struct process *viewer = proc_viewer();
    proc_text(
        out,
        detailed ? "PID PPID STATE PAGES QUANTUM USER_TICKS READY_TICKS ROLE PATH\n" : "PID PPID STATE PAGES PATH\n");
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        unsigned slot = proc_scheduled_slot(i);
        const struct process *p = proc_task_at(slot);
        uint64_t pid = proc_visible_pid(viewer, p);
        if (!p || p->status == UNUSED || !pid) { continue; }
        proc_number(out, pid, 10, 0);
        proc_text(out, " ");
        proc_number(out, proc_parent(viewer, p), 10, 0);
        proc_text(out, " ");
        proc_text(out, proc_state(public_state(p)));
        proc_text(out, " ");
        proc_number(out, p->heap.live, 10, 0);
        proc_text(out, " ");
        if (detailed) {
            proc_number(out, p->quantum_ticks, 10, 0);
            proc_text(out, " ");
            proc_number(out, p->user_ticks, 10, 0);
            proc_text(out, " ");
            proc_number(out, p->ready_ticks, 10, 0);
            proc_text(out, slot >= SERVICE_SLOT_BASE ? " service " : p->thread_stack ? " thread " : " app ");
        }
        proc_path_text(out, viewer ? proc_visible_path(viewer, p->path) : p->path);
        proc_text(out, "\n");
    }
}

static void proc_map(uint64_t first, uint64_t end, unsigned protection, bool shared, void *context)
{
    struct proc_output *out = context;
    char mode[] = {
        protection & 1 ? 'r' : '-', protection & 2 ? 'w' : '-', protection & 4 ? 'x' : '-', shared ? 's' : 'p', 0};
    proc_number(out, first, 16, 12);
    proc_text(out, "-");
    proc_number(out, end, 16, 12);
    proc_text(out, " ");
    proc_text(out, mode);
    proc_text(out, " 00000000 00:00 0\n");
}

bool process_proc_write(uint64_t pid, bool maps, struct proc_output *out)
{
    struct process *p = proc_visible_task(pid);
    if (!p) { return false; }
    if (!maps) {
        const struct process *viewer = proc_viewer();
        proc_text(out, "Name:\t");
        proc_path_text(out, viewer ? proc_visible_path(viewer, p->path) : p->path);
        proc_text(out, "\nState:\t");
        proc_text(out, proc_state(public_state(p)));
        proc_text(out, "\nPid:\t");
        proc_number(out, pid, 10, 0);
        proc_text(out, "\nPPid:\t");
        proc_number(out, proc_parent(viewer, p), 10, 0);
        proc_text(out, "\nVmRSS:\t");
        proc_number(out, (uint64_t)p->page_charge * 4, 10, 0);
        proc_text(out, " kB\n");
        if (!proc_live(p)) {
            proc_text(out, "Exit: ");
            proc_number(out, (unsigned)p->code, 10, 0);
            proc_text(out, "\n");
        }
    } else if (proc_live(p)) {
        struct process *space = proc_address_space(p);
        for (unsigned i = 0; i < space->map_count; ++i) {
            const struct user_mapping *map = &space->maps[i];
            unsigned rights = map->kind == USER_PAGE_RX ? 5 : map->kind == USER_PAGE_RO ? 1 : 3;
            proc_map(map->virtual_address, map->virtual_address + PAGE_SIZE, rights, false, out);
        }
        user_vm_ranges(&space->vm, proc_map, out);
    }
    return true;
}

bool process_random(void *buffer, size_t bytes)
{
    unsigned char *out = buffer;
    while (bytes) {
        uint64_t entropy;
        if (!proc_image_entropy(&entropy)) {
            proc_zero(buffer, (size_t)(out - (unsigned char *)buffer));
            return false;
        }
        size_t n = bytes < sizeof(entropy) ? bytes : sizeof(entropy);
        proc_copy(out, &entropy, n);
        out += n;
        bytes -= n;
    }
    return true;
}

static bool crash_read_user(void *context, uint64_t address, void *out, size_t bytes)
{
    const struct process *space = context;
    struct user_translation translation;
    if (bytes > PAGE_SIZE - (address & (PAGE_SIZE - 1)) || !user_mmu_lookup(&space->tables, address, &translation)) {
        return false;
    }
    proc_copy(out, (const void *)(uintptr_t)translation.physical, bytes);
    return true;
}

void proc_debug_prepare(struct process *p, struct exception_frame *frame)
{
    arch_debug_program(p->debug_step, p->debug_watch);
    if (!p->debug_child) { return; }
    arch_frame_set_debug(frame, p->debug_step || p->debug_watch, p->debug_step && !p->debug_pending);
}

static bool debug_text(struct process *p, uint64_t address, struct user_translation *row)
{
    if (address & 3) { return false; }
    if (!process_translation(p, address, row)) {
        if (!user_vm_executable(&p->vm, address) || proc_general_fault_whole(p, address, false) != USER_VM_FAULT_OK ||
            !process_translation(p, address, row)) {
            return false;
        }
    }
    return row->kind == USER_PAGE_RX;
}

int64_t proc_ptrace_call(struct process *p, const struct exception_frame *frame)
{
    unsigned op = (unsigned)ARCH_SYSCALL_ARG(frame, 0);
    uint64_t arg = ARCH_SYSCALL_ARG(frame, 2), value = ARCH_SYSCALL_ARG(frame, 3);
    if (ARCH_SYSCALL_ARG(frame, 0) > UOS_PTRACE_SAMPLES || proc_remote_dispatch || proc_service_slice ||
        p->thread_stack || p->permissions != UOS_POLICY_ALL) {
        return UOS_EACCES;
    }
    struct process *child = proc_child_of(p, ARCH_SYSCALL_ARG(frame, 1));
    if (!child || !child->debug_child || child->uid != p->uid) {
        proc_secmon(p, SECMON_DEBUG, SECMON_REFUSED, 0, ARCH_SYSCALL_ARG(frame, 1), NULL); /* task 597 */
        return UOS_ECHILD;
    }
    if (op == UOS_PTRACE_STATUS) { return proc_live(child) ? child->debug_stop : UOS_EOF; }
    /* Samples stay readable after the child exits, until it is reaped. */
    if (op == UOS_PTRACE_SAMPLES) { return proc_profile_copy(p, child, arg, value); }
    if (!proc_live(child) || !child->debug_stop || !child->suspended_at) { return UOS_EBUSY; }
    if (op == UOS_PTRACE_GETREGS) {
        if (!proc_user_range(p, arg, sizeof(struct uos_debug_regs), true)) { return UOS_EFAULT; }
        struct uos_debug_regs out = {
            .pc = arch_frame_pc(&child->context),
            .sp = child->sp,
            .pstate = arch_frame_status(&child->context),
            .reason = child->debug_stop};
        arch_frame_copy_registers(&child->context, out.x, sizeof(out.x) / sizeof(out.x[0]));
        proc_user_copy(p, arg, &out, sizeof(out), true);
        return 0;
    }
    if (op == UOS_PTRACE_WATCH || op == UOS_PTRACE_PEEKDATA) {
        struct user_translation row;
        if (op == UOS_PTRACE_WATCH && !arch_debug_watch_available()) { return UOS_ERROR; }
        if (op == UOS_PTRACE_WATCH && !arg && !value) {
            child->debug_watch = 0;
            return 0;
        }
        if ((arg & 7) || !process_translation(child, arg, &row)) { return UOS_EFAULT; }
        if (op == UOS_PTRACE_WATCH) {
            if (value || row.kind != USER_PAGE_RW) { return UOS_EFAULT; }
            child->debug_watch = arg;
            return 0;
        }
        if (!proc_user_range(p, value, 8, true)) { return UOS_EFAULT; }
        uint64_t word;
        proc_copy(&word, (const void *)(uintptr_t)row.physical, sizeof(word));
        proc_user_copy(p, value, &word, sizeof(word), true);
        return 0;
    }
    if (op == UOS_PTRACE_PROFILE) {
        if (arg || value) { return UOS_ERROR; }
        return proc_profile_start(child) ? 0 : UOS_ENOMEM;
    }
    if (op == UOS_PTRACE_EVENT) {
        if (child->debug_stop != UOS_DEBUG_SYSCALL_IN && child->debug_stop != UOS_DEBUG_SYSCALL_OUT) {
            return UOS_EBUSY;
        }
        if (value || !proc_user_range(p, arg, sizeof(child->trace_event), true)) { return UOS_EFAULT; }
        proc_user_copy(p, arg, &child->trace_event, sizeof(child->trace_event), true);
        return 0;
    }
    if (op == UOS_PTRACE_CONT || op == UOS_PTRACE_STEP || op == UOS_PTRACE_SYSCALL) {
        if (arg || value) { return UOS_ERROR; }
        bool entry = child->debug_stop == UOS_DEBUG_SYSCALL_IN;
        child->syscall_trace = op != UOS_PTRACE_SYSCALL ? TRACE_OFF : entry ? TRACE_RESUME : TRACE_ARMED;
        /* The entry stop saved the architectural return PC before the call ran. */
        if (entry) { arch_frame_restart_syscall(&child->context); }
        if (child->deadline) { child->deadline += timer_ticks() - child->suspended_at; }
        child->suspended_at = 0;
        child->debug_stop = 0;
        child->debug_pending = false;
        child->debug_step = op == UOS_PTRACE_STEP;
        proc_enqueue_ready(child);
        return 0;
    }
    struct user_translation row;
    if (!debug_text(child, arg, &row)) { return UOS_EFAULT; }
    if (op == UOS_PTRACE_SETPC) {
        arch_frame_set_pc(&child->context, arg);
        return 0;
    }
    if (op == UOS_PTRACE_PEEKTEXT) {
        uint32_t word;
        proc_copy(&word, (const void *)(uintptr_t)row.physical, sizeof(word));
        return word;
    }
    if (op != UOS_PTRACE_POKETEXT || value > UINT32_MAX) { return UOS_ERROR; }
    if (exec_signature_required()) { return UOS_EACCES; }
    uint32_t word = (uint32_t)value;
    proc_copy((void *)(uintptr_t)row.physical, &word, sizeof(word));
    mmu_clean_user_code(row.physical & ~(PAGE_SIZE - 1));
    mmu_publish_user_code();
    return 0;
}

static bool dispatch_user_exception(struct exception_frame *f, unsigned events, bool irq_ok)
{
    struct process *p = proc_task_at(proc_current);
    enum arch_trap trap = arch_frame_trap(f);
    if (p->debug_child && trap == ARCH_TRAP_WATCHPOINT && p->debug_watch) {
        p->debug_watch = 0;
        arch_debug_program(false, 0);
        proc_debug_suspend(p, UOS_DEBUG_WATCH);
        return proc_schedule(f, false);
    }
    if (p->debug_child && (trap == ARCH_TRAP_BREAKPOINT || (trap == ARCH_TRAP_STEP && p->debug_step))) {
        proc_debug_suspend(p, trap == ARCH_TRAP_BREAKPOINT ? UOS_DEBUG_BREAK : UOS_DEBUG_STEP);
        return proc_schedule(f, false);
    }
    if (trap == ARCH_TRAP_IRQ) {
        if (!irq_ok) {
            for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
                struct process *peer = proc_task_at(proc_scheduled_slot(i));
                if (proc_live(peer)) { proc_stop_process(peer, FAULTED, 126, 0); }
            }
            return proc_schedule(f, false);
        }
        /* A profiled process is sampled when a timer interrupt preempts it
         * (task 606); during a user round the round samples every lane. */
        if (p->profile && !proc_boot_slice && (events & (IRQ_PERIODIC_TICK | IRQ_PROCESS_DEADLINE))) {
            proc_profile_sample(p, f);
        }
        if (!events) { return true; }
        if (events & IRQ_PERIODIC_TICK) { proc_account_tick(p); }
        return proc_reschedule(f, true, (events & IRQ_PROCESS_DEADLINE) != 0);
    }
    if (trap == ARCH_TRAP_FP) {
        /* Trapped user FP/SIMD access. Directly running processes get
         * zeroed live registers now and retry. A brokered slice frame only
         * records first use; its next slice loads it. */
        if (proc_remote_dispatch) {
            if (!p->fp_used) {
                p->fp_used = true;
                proc_zero(&p->fp, sizeof(p->fp));
            }
        } else {
            fp_first_use(p);
        }
        return true;
    }
    if (p->syscall_trace && trap == ARCH_TRAP_SYSCALL) {
        if (p->syscall_trace == TRACE_ARMED) {
            p->trace_event = (struct uos_trace_event){.call = ARCH_SYSCALL_NUMBER(f)};
            proc_copy(p->trace_event.args, arch_syscall_args(f), sizeof(p->trace_event.args));
            proc_debug_suspend(p, UOS_DEBUG_SYSCALL_IN);
            return proc_schedule(f, false);
        }
        if (p->syscall_trace == TRACE_RESUME) {
            p->trace_begin = timer_ticks();
            p->syscall_trace = TRACE_RUNNING;
        }
    }
    ++p->calls;
    struct process *space = proc_address_space(p);
    if (trap == ARCH_TRAP_SYSCALL) {
        /* Handlers overwrite x0 with their armed result before a wait, so
         * keep the first argument for SA_RESTART (task 548). */
        p->restart_arg0 = ARCH_SYSCALL_ARG(f, 0);
        return syscall_dispatch(p, space, f);
    }
    proc_save_user_registers(p);
    bool data_abort = trap == ARCH_TRAP_DATA_ABORT, code_abort = trap == ARCH_TRAP_INSTRUCTION_ABORT;
    struct arch_fault fault = arch_frame_fault(f);
    /* The kernel resolves only faults that name their address and come from
     * neither a table walk nor a cache maintenance instruction. */
    bool resolvable = fault.address_valid && !fault.table_walk && !fault.cache_maintenance;
    bool store = resolvable && fault.write && !fault.external;
    bool missing = fault.kind == ARCH_FAULT_TRANSLATION && fault.level >= 1;
    struct user_translation existing;
    uint64_t page = fault.address & ~(PAGE_SIZE - 1);
    /* A user data store with a level-3 permission fault can retry only if it
     * targets a copy-on-write mapping. */
    if (data_abort && store && fault.kind == ARCH_FAULT_PERMISSION && fault.level == 3 &&
        user_mmu_lookup(&space->tables, page, &existing) && proc_cow_present(space, page, &existing) &&
        proc_cow_write(space, page, page)) {
        return true;
    }
    /* Lazy file pages, demand-zero and stack growth handle translation faults. */
    bool translation_fault = fault.address_valid && missing;
    if (translation_fault && (data_abort || (code_abort && proc_image_executable(space, fault.address))) &&
        proc_legacy_elf_at(space, page) && !user_mmu_lookup(&space->tables, page, &existing) &&
        proc_legacy_elf_fault(space, page, data_abort && fault.write)) {
        return true;
    }
    bool missing_code = code_abort && translation_fault && user_vm_executable(&space->vm, fault.address);
    if (missing_code ||
        (data_abort && user_mmap_address(fault.address) && resolvable &&
         (missing || (fault.kind == ARCH_FAULT_ACCESS_FLAG && fault.level == 3) ||
          (store && fault.kind == ARCH_FAULT_PERMISSION && fault.level >= 2)))) {
        enum user_vm_fault_result result = proc_general_fault(p, page, data_abort && fault.write, true);
        /* PARTIAL: a 2 MiB block is still being zeroed; the access retries. */
        if (result == USER_VM_FAULT_OK || result == USER_VM_FAULT_PARTIAL) { return true; }
        if (result == USER_VM_FAULT_NO_PAGES) {
            if (p->thread_stack) {
                proc_stop_process(p, OOM_KILLED, 137, 0);
            } else {
                (void)proc_stop_for_oom(p);
            }
            return proc_schedule(f, false);
        }
    }
    if (data_abort && resolvable && missing && fault.level >= 2 &&
        !user_mmu_lookup(&space->tables, fault.address, &existing)) {
        /* A pre-indexed push can fault before SP writeback. Allow its
         * bounded displacement only for writes. The guard is unconditional. */
        unsigned allowance = fault.write ? 1024 : 0;
        if (proc_stack_pending(p, fault.address, allowance) && proc_stack_grow(p, page)) { return true; }
        if (proc_vm_demand_at(space, fault.address) && proc_user_range(p, fault.address, 1, fault.write)) {
            return true;
        }
    }
    /* Two threads of one process can fault on the same page in one multicore
     * round. The broker maps the page, or breaks its copy-on-write, for the
     * first, and the second then finds a mapping that allows its access:
     * retry. Translation faults are never cached, so that retry walks the
     * tables again; a write permission fault first drops the ASID's TLB
     * entries, in case this CPU still holds the read-only one. */
    if ((data_abort || code_abort) && translation_fault && user_mmu_lookup(&space->tables, page, &existing) &&
        (code_abort ? existing.kind == USER_PAGE_RX
                    : !fault.write || existing.kind == USER_PAGE_RW || existing.kind == USER_PAGE_COW)) {
        return true;
    }
    if (data_abort && store && fault.kind == ARCH_FAULT_PERMISSION && fault.level == 3 &&
        user_mmu_lookup(&space->tables, page, &existing) && existing.kind == USER_PAGE_RW) {
        if (space->asid) { mmu_invalidate_asid(space->asid); }
        return true;
    }
    /* A SIGSEGV handler gets the fault before the process is stopped. */
    if ((data_abort || code_abort) && fault.address_valid && proc_fault_signal(p, f, fault.address)) { return true; }
    p->has_exception = true;
    p->esr = arch_frame_syndrome(f);
    p->far = arch_frame_fault_address(f);
    p->pc = arch_frame_pc(f);
    p->context = *f;
    proc_save_user_registers(p);
    if (crash_enabled()) {
        uint64_t low = p->thread_stack ? p->thread_stack + PAGE_SIZE : p->stack_low;
        uint64_t top = p->thread_stack ? p->thread_stack + THREAD_STACK_BYTES : p->stack_top;
        crash_user(f, p->sp, low, top, space->path, space->symbol_bias, process_pid(p), crash_read_user, space);
    }
    proc_stop_process(p, FAULTED, 125, 0);
    proc_close_process_files(p->owner);
    return proc_schedule(f, false);
}

bool proc_dispatch_exception(struct exception_frame *f, unsigned events, bool irq_ok)
{
    const struct process *space = proc_address_space(proc_task_at(proc_current));
    proc_view_owner = space->owner;
    vfs_identity(space->uid, space->gid);
    vfs_identity_groups(space->cred.groups, space->cred.group_count);
    /* Classify before dispatch: scheduling may replace the frame. */
    enum arch_trap trap = arch_frame_trap(f);
    uint64_t slot = trap == ARCH_TRAP_IRQ     ? PROC_LATENCY_IRQ
        : trap == ARCH_TRAP_SYSCALL           ? ARCH_SYSCALL_NUMBER(f)
        : trap == ARCH_TRAP_DATA_ABORT        ? PROC_LATENCY_DATA_ABORT
        : trap == ARCH_TRAP_INSTRUCTION_ABORT ? PROC_LATENCY_INSTRUCTION_ABORT
        : trap == ARCH_TRAP_FP                ? PROC_LATENCY_FP_TRAP
                                              : PROC_LATENCY_FAULT;
    struct process *faulting = proc_task_at(proc_current);
    unsigned charged_slot = proc_current;
    uint64_t charged_owner = faulting->owner;
    uint64_t started = timer_ticks(), parked = 0;
    faulting->parked_sink = &parked;
    bool handled = proc_settle_copy_fault(f, dispatch_user_exception(f, events, irq_ok));
    if ((slot == PROC_LATENCY_DATA_ABORT || slot == PROC_LATENCY_INSTRUCTION_ABORT) && !proc_live(faulting)) {
        slot = PROC_LATENCY_FATAL_FAULT;
    }
    /* Time parked in a kernel wait does not block anything. faulting is not
     * read here for a system call: exiting can free it. */
    uint64_t spent = timer_ticks() - started - parked;
    proc_latency_record(slot, spent);
    /* System time (task 551): look the slot up again, since exit can free
     * the faulting record, and charge it only to the same process. */
    struct process *still = proc_task_at(charged_slot);
    if (still && still->owner == charged_owner) { still->system_ticks += spent; }
    vfs_identity(0, 0);
    proc_view_owner = 0;
    return handled;
}

bool process_exception(struct exception_frame *f, unsigned events, bool irq_ok)
{
    if (!proc_running || !proc_task_at(proc_current) || !arch_frame_to_user(f) ||
        arch_frame_trap(f) == ARCH_TRAP_OTHER) {
        return false;
    }
    if (proc_boot_slice) {
        if (process_slice_syscall(proc_boot_slice, f)) { return true; }
        if (arch_frame_trap(f) == ARCH_TRAP_IRQ && irq_ok) {
            if (!events) { return true; }
            if (events & IRQ_ROUND_RETURN) {
                /* A worker handed a call to the broker: cut the round soon
                 * and end this slice at the cut (task 582). */
                const struct smp_user_slice *s = proc_boot_slice;
                uint64_t cut = timer_ticks() + timer_frequency() / SMP_CUT_DIVISOR + 1;
                uint64_t armed = s->precise ? smp_slice_deadline(s, s->begin) : s->deadline;
                smp_user_cut(cut);
                irq_process_deadline(armed && armed < cut ? armed : cut);
                if (!(events & ~(unsigned)IRQ_ROUND_RETURN)) { return true; }
            }
            smp_user_kick();
            if (!(events & (IRQ_PROCESS_DEADLINE | IRQ_USER_WAKE)) &&
                timer_ticks() - proc_boot_slice->begin < proc_boot_slice->quantum) {
                return true;
            }
            proc_boot_slice->deadline_hit = (events & IRQ_PROCESS_DEADLINE) &&
                proc_boot_slice->deadline < proc_boot_slice->begin + proc_boot_slice->quantum;
        }
        *proc_boot_slice->frame = *f;
        proc_boot_slice->end = timer_ticks();
        proc_boot_slice->irq_ok = irq_ok;
        arch_user_registers_save(&proc_boot_slice->stack, &proc_boot_slice->thread_pointer);
        mmu_switch_context(proc_kernel_root);
        arch_frame_return_to_kernel(f, (uintptr_t)process_arch_return);
        return true;
    }
    struct process *incoming = proc_task_at(proc_current);
    proc_account_tickless(incoming);
    if (incoming->debug_step) { incoming->debug_pending = !arch_frame_stepping(f); }
    arch_debug_program(false, 0);
    /* All lower-EL kernel work uses the verified identity root. This also
     * makes allocator/DMA policy checks valid and keeps active user tables
     * out of the child teardown path. User copies walk explicit private maps. */
    if (proc_group_entered) {
        proc_group_account(proc_task_at(proc_current)->group, proc_group_entered, timer_ticks());
        proc_group_entered = 0;
    }
    mmu_switch_context(proc_kernel_root);
    bool handled = proc_dispatch_exception(f, events, irq_ok);
    if (proc_poll_tables) { proc_poll_observe_all(timer_ticks()); }
    while (handled && arch_frame_to_user(f)) {
        struct process *p = proc_task_at(proc_current);
        if (proc_trace_return(p, f)) {
            handled = proc_schedule(f, false);
            continue;
        }
        if (p->group && !proc_group_remaining(p->group, timer_ticks())) {
            handled = proc_schedule(f, false);
            continue;
        }
        proc_save_user_registers(p);
        if (proc_deliver_signal(p, f)) {
            proc_restore_user_registers(p->sp, p->thread_pointer);
            break;
        }
        if (proc_live(p)) { proc_stop_process(p, FAULTED, 125, 0); }
        handled = proc_schedule(f, false);
    }
    /* Resuming EL0 hands the FP/SIMD file to the scheduled process; a return
     * to the kernel loop saves the live owner and traps EL0 access again. */
    if (handled && arch_frame_to_user(f)) {
        arch_kernel_stack_select(proc_kernel_stack(proc_task_at(proc_current)));
        proc_debug_prepare(proc_task_at(proc_current), f);
        mmu_switch_context(process_ttbr0(proc_task_at(proc_current)));
        proc_fp_switch_to(proc_task_at(proc_current));
        if (!proc_service_slice || proc_task_at(proc_current)->group) { proc_group_enter(proc_task_at(proc_current)); }
    } else if (handled) {
        irq_process_deadline(0);
        proc_fp_release();
    }
    return handled;
}

/* /proc/PID/fd (task 560): "slot kind" per open numbered descriptor. */
bool process_proc_fds(uint64_t pid, struct proc_output *out)
{
    static const char *const kinds[FD_KIND_COUNT] = {"closed",      "file",  "input",        "output",  "console",
                                                     "udp",         "tcp",   "tcp-listener", "timer",   "ipc-listener",
                                                     "ipc-channel", "local", "watch",        "pressure"};
    struct process *p = proc_visible_task(pid);
    if (!p) { return false; }
    const struct process *space = proc_address_space(p);
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        unsigned kind = space->numbered[i].kind;
        if (kind == FD_CLOSED || kind >= FD_KIND_COUNT) { continue; }
        proc_number(out, i, 10, 0);
        proc_text(out, " ");
        proc_text(out, kinds[kind]);
        proc_text(out, space->numbered[i].flags & NUMBERED_PIPE ? " pipe\n" : "\n");
    }
    return true;
}
