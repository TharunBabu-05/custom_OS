#include "process_internal.h"
#include "maintenance.h"

/* Services also run from the monitor and keep their waits across sessions. */
struct deadline_queue proc_foreground_waits, service_waits;

enum { STORAGE_WRITE_LIMIT = 16 };
static const uint64_t storage_owner = UINT64_MAX - 10;
struct storage_write {
    struct storage_write *next;
    uint64_t caller, handle, offset;
    size_t size, written;
    uint64_t begin, end;
    enum fs_result result;
    enum proc_storage_write_kind kind;
    unsigned uid, gid, mask, groups[UOS_GROUPS_MAX], group_count;
    unsigned char data[];
};
static struct storage_write *storage_writes;
static unsigned storage_depth;
static uint64_t storage_submitted, storage_completed, storage_cancelled, storage_overlap, storage_max_dispatch_us;

void process_wait_info(void)
{
    console_write("Timed waits: foreground=");
    console_u64(proc_foreground_waits.count);
    console_write(" services=");
    console_u64(service_waits.count);
    console_write("\n");
    console_write("Storage writes queued=");
    console_u64(storage_submitted);
    console_write(" completed=");
    console_u64(storage_completed);
    console_write(" cancelled=");
    console_u64(storage_cancelled);
    console_write(" overlap=");
    console_u64(storage_overlap);
    console_write(" pending=");
    console_u64(storage_depth);
    console_write(" max_dispatch_us=");
    console_u64(storage_max_dispatch_us);
    console_write("\n");
}

struct run_queue proc_runnable;

bool proc_queue_storage_write(
    uint64_t owner, uint64_t handle, const void *data, size_t bytes, uint64_t offset, enum proc_storage_write_kind kind)
{
    if (!proc_remote_dispatch || !bytes || storage_depth == STORAGE_WRITE_LIMIT ||
        !kfile_v7_queued_write(owner, handle)) {
        return false;
    }
    struct process *caller = proc_task_at(proc_current);
    if (caller->slot >= SERVICE_SLOT_BASE) { return false; }
    uint64_t started = timer_ticks();
    struct storage_write *job = kmalloc(sizeof(*job) + bytes);
    if (!job) { return false; }
    uint64_t pin;
    if (kfile_dup_to(owner, handle, storage_owner, KFILE_WRITE, 0, &pin) != FS_OK) {
        (void)kfree(job);
        return false;
    }
    const struct process *space = proc_address_space(caller);
    *job = (struct storage_write){
        .caller = caller->owner,
        .handle = pin,
        .size = bytes,
        .offset = offset,
        .kind = kind,
        .uid = space->uid,
        .gid = space->gid,
        .mask = space->file_mask,
        .group_count = space->cred.group_count};
    proc_copy(job->groups, space->cred.groups, sizeof(job->groups));
    proc_copy(job->data, data, bytes);
    struct storage_write **tail = &storage_writes;
    while (*tail) { tail = &(*tail)->next; }
    *tail = job;
    ++storage_depth;
    ++storage_submitted;
    proc_set_status(caller, STORAGE_WRITE_WAIT);
    uint64_t spent = proc_ticks_us(timer_ticks() - started, timer_frequency());
    if (spent > storage_max_dispatch_us) { storage_max_dispatch_us = spent; }
    return true;
}

static void drop_storage_write(struct storage_write **link)
{
    struct storage_write *job = *link;
    *link = job->next;
    --storage_depth;
    if (kfile_close(storage_owner, job->handle) != FS_OK) { proc_child_cleanup_failed = true; }
    proc_zero(job->data, job->size);
    (void)kfree(job);
}

static struct storage_write **storage_write_for(uint64_t owner)
{
    struct storage_write **link = &storage_writes;
    while (*link && (*link)->caller != owner) { link = &(*link)->next; }
    return link;
}

static struct storage_write **next_storage_write(void)
{
    struct storage_write **link = &storage_writes;
    while (*link && proc_task((*link)->caller, true)->suspended_at) { link = &(*link)->next; }
    return link;
}

/* The boot lane keeps exclusive filesystem ownership for the full v7
 * transaction. Workers run user code and their non-filesystem fast paths. */
static void run_storage_write(void *context)
{
    struct storage_write *job = context;
    vfs_identity(job->uid, job->gid);
    vfs_identity_groups(job->groups, job->group_count);
    proc_file_defaults(job->mask);
    job->begin = timer_ticks();
    job->result = job->kind == STORAGE_WRITE_POSITIONED
        ? kfile_pwrite(storage_owner, job->handle, job->data, job->size, job->offset, &job->written)
        : kfile_write(storage_owner, job->handle, job->data, job->size, &job->written);
    job->end = timer_ticks();
    proc_file_defaults(0);
    vfs_identity(0, 0);
    vfs_identity_groups(NULL, 0);
}

static void complete_storage_write(struct storage_write **link)
{
    struct storage_write *job = *link;
    struct process *p = proc_task(job->caller, true);
    int64_t result = (int64_t)job->written;
    bool descriptor = job->kind == STORAGE_WRITE_NUMBERED || job->kind == STORAGE_WRITE_STDOUT;
    if (job->result != FS_OK || (descriptor && job->written != job->size)) {
        switch (job->kind) {
            case STORAGE_WRITE_STDOUT:
                proc_address_space(p)->io_failed = true;
                result = UOS_ERROR;
                break;
            case STORAGE_WRITE_NUMBERED: result = proc_numbered_error(job->result); break;
            default: result = proc_file_error(job->result, job->kind == STORAGE_WRITE_POSITIONED); break;
        }
    }
    p->system_ticks += job->end - job->begin;
    if (result == UOS_EACCES && !descriptor && job->uid) {
        unsigned call = job->kind == STORAGE_WRITE_POSITIONED ? UOS_SYS_PWRITE : UOS_SYS_WRITE_FILE;
        audit_record(UOS_AUDIT_CAPABILITY, process_pid(proc_address_space(p)), job->uid, call);
    }
    ++storage_completed;
    drop_storage_write(link);
    proc_wait_complete(p, result);
}

enum { WRITEBACK_LIMIT = 16 };
static struct uos_cgroup_writeback_info ungrouped_writeback;
static uint64_t writeback_ticket, writeback_turn, ungrouped_turn, ungrouped_active;
static unsigned writeback_depth;

static struct uos_cgroup_writeback_info *writeback_info(const struct process *p)
{ return p->group ? &p->group->writeback : &ungrouped_writeback; }

static uint64_t *writeback_last_turn(const struct process *p)
{ return p->group ? &p->group->writeback_turn : &ungrouped_turn; }
/* When the group last queued or completed a writeback (task 583). */
static uint64_t *writeback_active(const struct process *p)
{ return p->group ? &p->group->io_active : &ungrouped_active; }
static unsigned writeback_weight(const struct process *p)
{ return p->group && p->group->io_weight ? p->group->io_weight : 100; }

void proc_group_writeback_info(const struct resource_group *group, struct uos_cgroup_writeback_info *info)
{
    *info = group->writeback;
    info->queue_depth = writeback_depth;
    info->queue_limit = WRITEBACK_LIMIT;
}

int64_t proc_queue_writeback(struct process *p, uint64_t owner, uint64_t handle)
{
    if (writeback_depth == WRITEBACK_LIMIT) { return UOS_EAGAIN; }
    struct uos_cgroup_writeback_info *info = writeback_info(p);
    /* A group that starts queueing joins at the current virtual time: idle
     * groups bank no credit (task 583 io.weight). */
    if (!info->queued && *writeback_last_turn(p) < writeback_turn) { *writeback_last_turn(p) = writeback_turn; }
    ++info->queued;
    ++writeback_depth;
    if (info->peak < info->queued) { info->peak = info->queued; }
    p->writeback_owner = owner;
    p->writeback_handle = handle;
    p->writeback_queued = timer_ticks();
    *writeback_active(p) = p->writeback_queued;
    p->writeback_ticket = ++writeback_ticket;
    proc_set_status(p, WRITEBACK_WAIT);
    return 0;
}

static void drop_writeback(struct process *p, bool cancelled)
{
    struct uos_cgroup_writeback_info *info = writeback_info(p);
    --info->queued;
    --writeback_depth;
    if (cancelled) { ++info->cancelled; }
    p->writeback_ticket = p->writeback_handle = p->writeback_owner = 0;
}

static void service_writeback(unsigned first, unsigned slots)
{
    if (!writeback_depth) { return; }
    /* One completion per broker pass. Choose a group before choosing its oldest waiter. */
    struct process *next = NULL;
    for (unsigned i = first; i < slots; ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (!p || p->status != WRITEBACK_WAIT || p->suspended_at) { continue; }
        if (!next || *writeback_last_turn(p) < *writeback_last_turn(next) ||
            (*writeback_last_turn(p) == *writeback_last_turn(next) && p->writeback_ticket < next->writeback_ticket)) {
            next = p;
        }
    }
    if (!next) { return; }
    /* io.weight (task 583): a completion costs 10000 / io.weight of virtual
     * time. Each writer usually has one request out, so a group ahead in
     * virtual time also waits while another group that wrote in the last
     * 50 ms is behind it: weight 400 then completes four times as often as
     * weight 100. An idle group stops counting after 50 ms. */
    uint64_t now = timer_ticks(), window = timer_frequency() / 20 + 1, mine = *writeback_last_turn(next);
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (!p || !proc_live(p) || p->group == next->group || now - *writeback_active(p) > window) { continue; }
        if (*writeback_last_turn(p) + 10000 / writeback_weight(p) <= mine) { return; }
    }
    writeback_turn = mine;
    *writeback_last_turn(next) += 10000 / writeback_weight(next);
    *writeback_active(next) = now;
    if (next->group) { ++next->group->io_completed; }
    uint64_t start = timer_ticks(), hz = timer_frequency();
    unsigned uid, gid;
    fs_get_identity(&uid, &gid);
    vfs_identity(next->uid, next->gid);
    enum fs_result outcome = kfile_sync(next->writeback_owner, next->writeback_handle);
    vfs_identity(uid, gid);
    struct uos_cgroup_writeback_info *info = writeback_info(next);
    uint64_t wait = proc_ticks_us(start - next->writeback_queued, hz), sync = proc_ticks_us(timer_ticks() - start, hz);
    if (wait > info->max_wait_us) { info->max_wait_us = wait; }
    if (sync > info->max_sync_us) { info->max_sync_us = sync; }
    if (outcome == FS_OK) {
        ++info->completed;
    } else {
        ++info->failed;
    }
    drop_writeback(next, false);
    proc_wait_complete(next, outcome == FS_OK ? 0 : proc_numbered_error(outcome));
}

static unsigned process_cpuset(const struct process *p) { return p->cpuset ? p->cpuset : ALL_CPUS; }

static unsigned process_affinity(const struct process *p) { return p->affinity ? p->affinity : process_cpuset(p); }

unsigned proc_effective_quantum(const struct process *p)
{ return p->boost > p->quantum_ticks ? p->boost : p->quantum_ticks; }

/* The fair clock follows the virtual runtime of dispatched tasks. A task
 * that slept or was just created starts at most two NORMAL quanta behind
 * it, so it cannot monopolize the CPU to catch up. */
static uint64_t proc_fair_clock;

static uint64_t fair_slack(void) { return 2 * UOS_SCHED_NORMAL * (timer_frequency() / 100); }

static void fair_normalize(struct process *p)
{
    uint64_t slack = fair_slack();
    if (proc_fair_clock > slack && p->vruntime < proc_fair_clock - slack) { p->vruntime = proc_fair_clock - slack; }
}

unsigned proc_effective_rt(const struct process *p)
{ return p->rt_boost > p->rt_priority ? p->rt_boost : p->rt_priority; }

void proc_fair_charge(struct process *p, uint64_t elapsed)
{
    uint64_t weight = p->quantum_ticks ? p->quantum_ticks : UOS_SCHED_NORMAL;
    /* cpu.weight (task 583) scales the share at every level of the group tree. */
    for (const struct resource_group *g = p->group; g; g = g->parent) {
        weight = weight * (g->cpu_weight ? g->cpu_weight : 100) / 100;
    }
    if (!weight) { weight = 1; }
    if (proc_fair_clock < p->vruntime) { proc_fair_clock = p->vruntime; }
    p->vruntime += elapsed * UOS_SCHED_NORMAL / weight;
}

static bool runnable_edf(const struct process *p) { return !p->edf.period || (!p->edf.closed && p->edf.remaining); }

void proc_group_advance(struct resource_group *group, uint64_t now)
{
    if (now < group->start || now - group->start < group->period) { return; }
    uint64_t periods = (now - group->start) / group->period;
    group->start += periods * group->period;
    /* A late timer or a descheduled QEMU vCPU must not mint CPU budget. */
    group->used = periods > group->used / group->quota ? 0 : group->used - periods * group->quota;
    group->exhausted = group->used >= group->quota;
    if (group->exhausted) { ++group->throttled; }
}

uint64_t proc_group_remaining(struct resource_group *group, uint64_t now)
{
    uint64_t limit = UINT64_MAX;
    for (; group; group = group->parent) {
        proc_group_advance(group, now);
        uint64_t spent = group->used + group->reserved;
        uint64_t quota = spent < group->quota ? group->quota - spent : 0;
        uint64_t time = group->start + group->period - now;
        if (quota < limit) { limit = quota; }
        if (time < limit) { limit = time; }
    }
    return limit;
}

void proc_group_account(struct resource_group *group, uint64_t begin, uint64_t end)
{
    if (end <= begin) { return; }
    for (; group; group = group->parent) {
        group->proc_total += end - begin;
        uint64_t at = begin;
        while (at < end) {
            proc_group_advance(group, at);
            uint64_t stop = group->start + group->period;
            if (stop > end) { stop = end; }
            group->used += stop - at;
            if (group->used >= group->quota && !group->exhausted) {
                group->exhausted = true;
                ++group->throttled;
            }
            at = stop;
        }
    }
}

void proc_inherit_group(struct process *child, const struct process *parent)
{
    child->group = parent->group;
    if (child->group) { ++child->group->refs; }
    for (struct resource_group *g = child->group; g; g = g->parent) { ++g->pids; }
}

bool proc_group_admit(const struct process *parent)
{
    for (struct resource_group *g = parent->group; g; g = g->parent) {
        if (g->pids_max && g->pids >= g->pids_max) {
            for (struct resource_group *h = parent->group; h; h = h->parent) { ++h->pids_refused; }
            return false;
        }
    }
    return true;
}

void proc_group_leave(struct resource_group *group)
{
    for (struct resource_group *g = group; g; g = g->parent) {
        if (g->pids) { --g->pids; }
    }
    proc_drop_group(group);
}

void proc_drop_group(struct resource_group *group)
{
    while (group && !--group->refs) {
        struct resource_group *parent = group->parent;
        (void)kfree(group);
        group = parent;
    }
}

void proc_enqueue_ready(struct process *p)
{
    if (!runnable_edf(p) || (p->group && !proc_group_remaining(p->group, timer_ticks()))) { return; }
    if (proc_runnable.online && !p->ready_since) { p->ready_since = timer_ticks(); }
    unsigned affinity = p->edf.period ? 1u << p->edf.cpu : process_affinity(p);
    fair_normalize(p);
    run_queue_push_policy(
        &proc_runnable, &p->ready_link, p->slot, p->last_cpu, affinity, proc_effective_quantum(p),
        p->boost > p->quantum_ticks, p->edf.period ? p->edf.deadline : 0);
    if (p->ready_link.queued) {
        p->ready_link.vruntime = p->vruntime;
        p->ready_link.rt = proc_effective_rt(p);
    }
}

void proc_refresh_ready(struct process *p)
{
    run_queue_remove(&proc_runnable, &p->ready_link);
    if (p->status == READY && !p->suspended_at) { proc_enqueue_ready(p); }
}

void proc_inherit_cpu_policy(struct process *child, const struct process *parent)
{
    child->cpuset = parent->cpuset;
    child->affinity = parent->affinity;
}

void proc_set_status(struct process *p, enum status status)
{
    if (status == READY && p->status != READY) { p->wake_dispatch = true; }
    if (status != READY) {
        p->ready_since = 0;
        p->wake_dispatch = false;
    }
    if (status != PIPE_READ_WAIT && status != PIPE_WRITE_WAIT && p->worker_pipe_wait) {
        p->worker_pipe_wait = false;
        p->pipe_bytes = 0;
    }
    if (p->status == HASH_WAIT && status != HASH_WAIT) { proc_clear_file_hash(p); }
    if (p->status == FILE_LOCK_WAIT && status != FILE_LOCK_WAIT) { kfile_lock_cancel(proc_numbered_owner(p->owner)); }
    if (p->status == WRITEBACK_WAIT && status != WRITEBACK_WAIT && p->writeback_ticket) { drop_writeback(p, true); }
    if (p->status == STORAGE_WRITE_WAIT && status != STORAGE_WRITE_WAIT) {
        struct storage_write **link = storage_write_for(p->owner);
        if (*link) {
            ++storage_cancelled;
            drop_storage_write(link);
        }
    }
    bool withdrew = false;
    if (p->status == WORD_WAIT && status != WORD_WAIT) {
        withdrew = p->pi_wait != NULL;
        futex_remove(withdrew ? &proc_pi_waits : &proc_futex_waits, &p->futex_link);
        p->pi_wait = NULL;
    }
    if (p->status == POLL_WAIT && status != POLL_WAIT) {
        (void)kfree(p->poll_items);
        p->poll_items = NULL;
        p->local_stdio_bytes = 0;
        p->worker_stream_wait = false;
        proc_ring_drop(p);
        p->ring_minimum = p->ring_completed = 0;
    }
    p->status = status;
    if (status == READY && !p->suspended_at) {
        proc_enqueue_ready(p);
    } else {
        run_queue_remove(&proc_runnable, &p->ready_link);
    }
    if (withdrew) { proc_pi_priorities(); }
}

int64_t proc_scheduling_call(struct process *p, struct exception_frame *f)
{
    uint64_t pid = ARCH_SYSCALL_ARG(f, 0), arg = ARCH_SYSCALL_ARG(f, 1);
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SCHED_SET) {
        struct process *child = proc_owned_child(pid);
        if (!child || !proc_live(child)) { return UOS_ECHILD; }
        if (arg != UOS_SCHED_LOW && arg != UOS_SCHED_NORMAL && arg != UOS_SCHED_HIGH) { return UOS_ERROR; }
        child->quantum_ticks = (unsigned)arg;
        child->slice_left = 0;
        proc_pi_priorities();
        proc_refresh_ready(child);
        return 0;
    }
    const struct process *target = pid ? proc_owned_child(pid) : p;
    if (!target) { return UOS_ECHILD; }
    if (!proc_user_range(p, arg, sizeof(struct uos_sched_info), true)) { return UOS_EFAULT; }
    struct uos_sched_info info = {
        .pid = proc_visible_pid(p, target),
        .user_ticks = target->user_ticks,
        .ready_ticks = target->ready_ticks,
        .quantum_ticks = target->quantum_ticks};
    proc_user_copy(p, arg, &info, sizeof(info), true);
    return 0;
}

static bool within_cpu_subtree(const struct process *task, const struct process *root)
{
    for (; task; task = task->parent < SERVICE_SLOT_BASE ? proc_task_at(task->parent) : NULL) {
        if (task == root) { return true; }
    }
    return false;
}

static struct process *cpu_schedule_target(struct process *p, uint64_t pid)
{
    if (!pid || pid == proc_visible_pid(p, p)) { return p; }
    for (struct process *child = proc_tasks; child; child = child->next) {
        if (child->parent == p->slot && proc_visible_pid(p, child) == pid && proc_live(child)) { return child; }
    }
    return NULL;
}

int64_t proc_cpu_sched_control(struct process *p, const struct exception_frame *f)
{
    uint64_t action = ARCH_SYSCALL_ARG(f, 0), argument = ARCH_SYSCALL_ARG(f, 2);
    if (action > UOS_SCHED_REALTIME) { return UOS_ERROR; }
    if (action == UOS_SCHED_SNAPSHOT) {
        if (p->namespaces.ipc) { return UOS_EACCES; }
        namespace_publish_mounts();
        return (int64_t)proc_cpu_snapshot(process_pid(p), 0, false);
    }
    struct process *target = cpu_schedule_target(p, ARCH_SYSCALL_ARG(f, 1));
    if (!target) { return UOS_ECHILD; }
    unsigned online = proc_runnable.online ? proc_runnable.online : 1;
    if (action == UOS_SCHED_CPU_GET) {
        struct uos_cpu_schedule info = {
            .affinity = process_affinity(target),
            .cpuset = process_cpuset(target),
            .online = online,
            .cpu = target->last_cpu,
            .base_priority = target->quantum_ticks,
            .effective_priority = proc_effective_quantum(target),
            .deadline_cpu = target->edf.period ? target->edf.cpu : RUN_QUEUE_CPUS,
            .releases = target->edf.releases,
            .throttles = target->edf.throttles,
            .misses = target->edf.misses,
            .visited = target->visited};
        if (!proc_user_range(p, argument, sizeof(info), true)) { return UOS_EFAULT; }
        proc_user_copy(p, argument, &info, sizeof(info), true);
        return 0;
    }
    if (target->slot >= SERVICE_SLOT_BASE) { return UOS_EACCES; }
    if (action == UOS_SCHED_REALTIME) {
        if (argument > UOS_SCHED_RT_MAX) { return UOS_ERROR; }
        if (argument && target->edf.period) { return UOS_EBUSY; }
        target->rt_priority = (unsigned)argument;
        target->slice_left = 0;
        proc_pi_priorities();
        proc_refresh_ready(target);
        return 0;
    }
    if (action == UOS_SCHED_WEIGHTED) {
        if (argument && argument != UOS_SCHED_LOW && argument != UOS_SCHED_NORMAL && argument != UOS_SCHED_HIGH) {
            return UOS_ERROR;
        }
        if (target->edf.period) { target->edf_rejoin = target->edf.release; }
        target->edf = (struct edf_task){0};
        if (argument) {
            target->quantum_ticks = (unsigned)argument;
            target->slice_left = 0;
        }
        proc_pi_priorities();
        proc_refresh_ready(target);
        return 0;
    }
    if (action == UOS_SCHED_DEADLINE) {
        if (!proc_runnable.online) { return UOS_EACCES; }
        uint64_t now = timer_ticks();
        if (target->edf.period || now < target->edf_rejoin) { return UOS_EBUSY; }
        struct uos_deadline_schedule request;
        if (!proc_user_range(p, argument, sizeof(request), false)) { return UOS_EFAULT; }
        proc_user_copy(p, argument, &request, sizeof(request), false);
        struct edf_task candidate;
        if (request.reserved ||
            !edf_prepare(
                &candidate, now, timer_frequency(), request.runtime_us, request.deadline_us, request.period_us)) {
            return UOS_ERROR;
        }
        uint64_t used[RUN_QUEUE_CPUS] = {0};
        for (const struct process *peer = proc_tasks; peer; peer = peer->next) {
            if (peer != target && proc_live(peer) && peer->edf.period) { used[peer->edf.cpu] += peer->edf.density; }
        }
        unsigned mask = online & process_affinity(target), cpu = RUN_QUEUE_CPUS;
        for (unsigned i = 0; i < RUN_QUEUE_CPUS; ++i) {
            if ((mask & (1u << i)) && used[i] + candidate.density <= EDF_BANDWIDTH_LIMIT &&
                (cpu == RUN_QUEUE_CPUS || used[i] < used[cpu])) {
                cpu = i;
            }
        }
        if (cpu == RUN_QUEUE_CPUS) { return UOS_EBUSY; }
        candidate.cpu = cpu;
        target->edf = candidate;
        proc_refresh_ready(target);
        return 0;
    }
    if (!argument || argument > ALL_CPUS || !(argument & online)) { return UOS_ERROR; }
    unsigned mask = (unsigned)argument, allowed = process_cpuset(target);
    if (mask & ~allowed) { return UOS_EACCES; }
    if (action == UOS_SCHED_AFFINITY) {
        if (target->edf.period && !(mask & (1u << target->edf.cpu))) { return UOS_EBUSY; }
        target->affinity = mask;
        target->visited = 0;
        proc_refresh_ready(target);
        return 0;
    }
    /* Validate the whole subtree before publishing the narrower cpuset. */
    for (struct process *peer = proc_tasks; peer; peer = peer->next) {
        if (!proc_live(peer) || !within_cpu_subtree(peer, target)) { continue; }
        if (!(process_affinity(peer) & mask & online) || (peer->edf.period && !(mask & (1u << peer->edf.cpu)))) {
            return UOS_EBUSY;
        }
    }
    for (struct process *peer = proc_tasks; peer; peer = peer->next) {
        if (!proc_live(peer) || !within_cpu_subtree(peer, target)) { continue; }
        peer->affinity = process_affinity(peer) & mask;
        peer->cpuset = process_cpuset(peer) & mask;
        peer->visited = 0;
        proc_refresh_ready(peer);
    }
    return 0;
}

uint64_t proc_wait_until(uint64_t ms) { return timer_ticks() + (timer_frequency() * ms + 999) / 1000; }

bool proc_wait_arm(struct process *p, enum status status, uint64_t when)
{
    if (!smp_lock_may_block(smp_current_slot())) { return false; }
    struct deadline_queue *queue = p->slot < SERVICE_SLOT_BASE ? &proc_foreground_waits : &service_waits;
    if (!deadline_insert(queue, &p->wake, when, p->owner)) { return false; }
    proc_set_status(p, status);
    return true;
}

void proc_wait_complete(struct process *p, int64_t result)
{
    ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)result;
    proc_set_status(p, READY);
    deadline_remove(&p->wake);
    p->proc_ipc_peer = p->wait_address = p->ipc_image = p->ipc_wait_link = 0;
    p->event_count = 0;
    proc_zero(&p->wait_data, sizeof(p->wait_data));
    p->udp_handle = p->udp_address = p->udp_capacity = 0;
    ++p->wakes;
}

static void hash_compute(void *argument)
{
    struct file_hash_job *job = argument;
    for (size_t at = 0; at < job->buffered;) {
        size_t bytes = job->buffered - at;
        if (bytes > 512) { bytes = 512; }
        /* Publish a complete hash-state update before honoring a deferred timer. */
        task_preempt_disable();
        sha256_update(&job->hash, job->chunk + at, bytes);
        at += bytes;
        task_preempt_enable();
    }
}

void proc_service_file_hashes(uint64_t flags)
{
    if (!proc_hashes_pending) { return; }
    for (struct process *p = proc_tasks; p; p = p->next) {
        struct file_hash_job *job = p->file_hash;
        if (!job || (proc_hash_computing && job != proc_hash_computing) || (p->suspended_at && !job->buffered)) {
            continue;
        }
        uint64_t tick = irq_timer_delivered();
        for (unsigned blocks = 0; blocks < 8 && job->remaining; ++blocks) {
            if (!job->buffered) {
                if (p->suspended_at) { break; }
                size_t want = job->remaining < sizeof(job->chunk) ? job->remaining : sizeof(job->chunk);
                vfs_identity(p->uid, p->gid);
                enum fs_result read = kfile_read(p->owner, job->handle, job->chunk, want, &job->buffered);
                vfs_identity(0, 0);
                if (read != FS_OK || job->buffered != want) {
                    proc_wait_complete(p, UOS_ERROR);
                    break;
                }
            }
            if (!task_compute_step(hash_compute, job, flags)) {
                proc_hash_computing = job;
                return;
            }
            proc_hash_computing = NULL;
            job->remaining -= (uint32_t)job->buffered;
            job->buffered = 0;
            if (irq_timer_delivered() != tick) { break; }
        }
        if (!p->file_hash || job->remaining || p->suspended_at) { continue; }
        unsigned char digest[32];
        uint64_t output = job->output;
        sha256_final(&job->hash, digest);
        vfs_identity(p->uid, p->gid);
        bool valid = proc_user_range(p, output, sizeof(digest), true);
        vfs_identity(0, 0);
        if (!p->file_hash) { continue; }
        if (valid) { proc_user_copy(p, output, digest, sizeof(digest), true); }
        proc_wait_complete(p, valid ? 0 : UOS_EFAULT);
    }
}

static void expire_waits(struct deadline_queue *queue, uint64_t now)
{
    struct deadline_entry *entry;
    while ((entry = deadline_first(queue)) && entry->at <= now) {
        struct process *p = (struct process *)((char *)entry - offsetof(struct process, wake));
        deadline_remove(entry);
        switch (p->status) {
            case SLEEPING:
                proc_set_status(p, READY);
                ++p->wakes;
                break;
            case INPUT_WAIT:
                if (ARCH_SYSCALL_ARG(&p->context, 0) == (uint64_t)UOS_ETIMEDOUT &&
                    proc_foreground_slot(p) == proc_terminal_owner_on(p->vt)) {
                    proc_vt_inputs[p->vt].keys = (struct terminal_keys){0};
                }
                proc_set_status(p, READY);
                break;
            case UDP_WAIT: proc_udp_complete(p, UOS_ETIMEDOUT); break;
            case EVENT_WAIT: proc_event_refresh(p, now, true); break;
            case POLL_WAIT: proc_poll_refresh(p, now, true); break;
            case IPC_SEND_WAIT:
            case IPC_RECV_WAIT:
            case IPC_ACCEPT_WAIT:
            case SIGNAL_WAIT:
            case WORD_WAIT:
            case FILE_LOCK_WAIT: proc_wait_complete(p, UOS_ETIMEDOUT); break;
            default: proc_child_cleanup_failed = true; break;
        }
    }
}

void proc_refresh(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    qemu_audio_service();
#endif
    uint64_t now = timer_ticks();
    bool expired = proc_budget_seconds && now - proc_started >= timer_frequency() * proc_budget_seconds;
    user_timers_expire(proc_ticks_us(now, timer_frequency()), proc_timer_signal);
    if (!proc_service_slice) { proc_terminal_deadlines(now); }
    unsigned first = proc_service_slice ? proc_total : 0, slots = proc_scheduled_slots();
    for (unsigned i = first; i < slots; ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (!proc_live(p)) { continue; }
        if (!irq_timer_running()) {
            proc_stop_process(p, FAULTED, 126, 0);
        } else if ((p->slot < SERVICE_SLOT_BASE && expired) ||
                   (p->deadline && !p->suspended_at && !p->terminal_idle_since && (int64_t)(now - p->deadline) >= 0)) {
            proc_stop_process(p, TIMED_OUT, 124, 0);
        } else if (p->status == UDP_WAIT) {
            proc_udp_wait_ready(p);
        } else if (p->status == INPUT_WAIT && process_pty(p)) {
            int64_t result =
                p->input_capacity ? proc_pty_read_line(p, p->input_address, p->input_capacity) : proc_pty_read_key(p);
            if (result != UOS_EAGAIN) { proc_wait_complete(p, result); }
        }
    }
    if (!proc_service_slice) {
        proc_terminal_poll();
        proc_pipeline_refresh();
        proc_children_refresh();
    }
    service_writeback(first, slots);
    if (proc_poll_tables) { proc_poll_observe_all(now); }
    for (unsigned i = first; i < slots; ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (proc_live(p)) {
            proc_ipc_refresh(p, now);
        } else if (p && p->status != UNUSED) {
            proc_close_shared_descriptors(p);
            proc_close_sockets(p->owner);
            proc_ipc_discard(p);
        }
    }
    if (!proc_service_slice) { expire_waits(&proc_foreground_waits, now); }
    expire_waits(&service_waits, now);
    proc_service_refresh(now);
    maintenance_poll(now);
    if (!proc_service_slice) { proc_terminal_deadlines(timer_ticks()); }
}

bool proc_network_checkpoint;

uint64_t proc_group_entered;

static uint64_t earlier_deadline(uint64_t current_deadline, uint64_t candidate)
{ return candidate && (!current_deadline || candidate < current_deadline) ? candidate : current_deadline; }

uint64_t proc_timer_deadline_ticks(uint64_t us, uint64_t hz)
{
    if (!us || !hz || hz > (UINT64_MAX - 999999) / 1000000) { return 0; }
    uint64_t fraction = ((us % 1000000) * hz + 999999) / 1000000;
    return us / 1000000 > (UINT64_MAX - fraction) / hz ? 0 : (us / 1000000) * hz + fraction;
}

static uint64_t next_process_deadline(void)
{
    /* Merge the queue heads with execution budgets and service restart times. */
    uint64_t hz = timer_frequency();
    uint64_t deadline =
        proc_total && !proc_service_slice && proc_budget_seconds ? proc_started + hz * proc_budget_seconds : 0;
    deadline = earlier_deadline(deadline, proc_timer_deadline_ticks(user_timers_next_deadline(), hz));
    deadline = earlier_deadline(deadline, network_worker_deadline());
    const struct deadline_entry *foreground = deadline_first(&proc_foreground_waits),
                                *service = deadline_first(&service_waits);
    if (foreground) { deadline = earlier_deadline(deadline, foreground->at); }
    if (service) { deadline = earlier_deadline(deadline, service->at); }
    unsigned slots = proc_scheduled_slots();
    for (unsigned i = 0; i < slots; ++i) {
        const struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (!proc_live(p)) { continue; }
        if (!p->terminal_idle_since && !p->suspended_at) { deadline = earlier_deadline(deadline, p->deadline); }
        for (struct resource_group *g = p->group; g; g = g->parent) {
            proc_group_advance(g, timer_ticks());
            deadline = earlier_deadline(deadline, g->start + g->period);
        }
        if (p->edf.period && !p->suspended_at) {
            deadline = earlier_deadline(deadline, p->edf.release);
            if (!p->edf.closed && p->edf.remaining) { deadline = earlier_deadline(deadline, p->edf.deadline); }
        }
    }
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        if (s->enabled && !s->task) { deadline = earlier_deadline(deadline, s->retry_at); }
    }
    return deadline;
}

/* Idle-time collapse of populated 4 KiB slots into 2 MiB blocks (task 567):
 * at most one slot per idle wait, and only while no user slice runs, so
 * every address space is quiesced as reclaim requires. */
void proc_thp_collapse_step(void)
{
    if (proc_remote_dispatch || proc_boot_slice || proc_service_slice) { return; }
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (p->asid && !p->thread_stack && proc_live(p) && user_vm_collapse(&p->vm, p->asid, 1)) { return; }
    }
}

void proc_idle_wait(uint64_t flags)
{
    if (proc_compute_pending() && !proc_service_slice) { return; }
    if (proc_hashes_pending && !proc_service_slice) {
        if (proc_hash_computing) { return; }
        for (const struct process *p = proc_tasks; p; p = p->next) {
            if (p->file_hash && !p->suspended_at) { return; }
        }
    }
    /* A synchronous USB checkpoint can outlast a child's shell budget.
     * Commit automatically between commands, when only root shells remain. */
    if (proc_interactive && !proc_budget_seconds) {
        bool shell_idle = true;
        for (const struct process *p = proc_tasks; p; p = p->next) {
            if (proc_live(p) && (p->parent != SERVICE_SLOT_BASE || p->deadline)) {
                shell_idle = false;
                break;
            }
        }
        if (shell_idle) {
            audit_service();
            platform_health_service(true);
        }
    }
    ++proc_idles;
    proc_thp_collapse_step();
    bool console_poll = proc_interactive;
#ifdef OUROS_TICKLESS
    console_poll &= !irq_console_interrupts();
#endif
    irq_idle_wait(flags, next_process_deadline(), console_poll || network_worker_polling() || balloon_poll_needed());
}

/* The monitor polls console input unless UART receive interrupts are on, so
 * it keeps the periodic tick in that case: a far process deadline must not
 * suppress the ticks that read its input. */
void proc_monitor_wait(uint64_t flags)
{
    ++proc_idles;
    proc_thp_collapse_step();
    irq_idle_wait(
        flags, next_process_deadline(), !irq_console_interrupts() || network_worker_polling() || balloon_poll_needed());
}

bool proc_foreground_live(void)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        if (proc_live(proc_task_at(i))) { return true; }
    }
    return false;
}

void proc_debug_suspend(struct process *p, unsigned reason)
{
    p->debug_stop = reason;
    p->debug_step = p->debug_pending = false;
    /* A watchpoint stays armed across breakpoint and step stops; it is
     * cleared when it fires or by `unwatch` (task 605). */
    p->suspended_at = timer_ticks();
    run_queue_remove(&proc_runnable, &p->ready_link);
}

bool proc_trace_return(struct process *p, const struct exception_frame *frame)
{
    if (p->syscall_trace != TRACE_RUNNING || p->status != READY || p->suspended_at) { return false; }
    p->trace_event.result = (int64_t)ARCH_SYSCALL_ARG(frame, 0);
    p->trace_event.elapsed_us = proc_ticks_us(timer_ticks() - p->trace_begin, timer_frequency());
    p->syscall_trace = TRACE_ARMED;
    proc_debug_suspend(p, UOS_DEBUG_SYSCALL_OUT);
    return true;
}

/* Real-time tasks first (highest priority, round robin among equals), then
 * the inherited-priority order while a boost is active, then the fair task
 * with the lowest virtual runtime, round robin among equals. */
unsigned proc_next_ready(unsigned first, unsigned base, unsigned count)
{
    if (!count) { return NO_TASK; }
    unsigned ordinal = first % count, best = NO_TASK, fair = NO_TASK, realtime = NO_TASK, priority = 0, rt = 0;
    uint64_t lowest = 0;
    bool inherited = false;
    for (unsigned step = 0; step < count; ++step) {
        unsigned slot = proc_scheduled_slot(base + ordinal);
        struct process *p = proc_task_at(slot);
        if (proc_live(p) && p->status == READY && !p->suspended_at && !proc_trace_return(p, &p->context) &&
            (!p->group || proc_group_remaining(p->group, timer_ticks()))) {
            fair_normalize(p);
            if (fair == NO_TASK || p->vruntime < lowest) {
                fair = slot;
                lowest = p->vruntime;
            }
            if (proc_effective_rt(p) > rt) {
                realtime = slot;
                rt = proc_effective_rt(p);
            }
            unsigned effective = proc_effective_quantum(p);
            if (best == NO_TASK || effective > priority) {
                best = slot;
                priority = effective;
            }
            inherited |= p->boost > p->quantum_ticks;
        }
        if (++ordinal == count) { ordinal = 0; }
    }
    if (realtime != NO_TASK) { return realtime; }
    return inherited ? best : fair;
}

void proc_dispatch(unsigned next, bool timer)
{
    if (next != proc_current) {
        if (flight_active()) {
            flight_record(
                FLIGHT_SWITCH, timer_ticks(), process_pid(proc_task_at(proc_current)), process_pid(proc_task_at(next)),
                0);
        }
        ++proc_switches;
        if (timer) {
            ++proc_preemptions;
            flight_preempt(false);
        }
    }
    proc_current = next;
    struct process *p = proc_task_at(next);
    if (!proc_runnable.online) { p->last_cpu = 0; }
    p->visited |= 1u << p->last_cpu;
    p->slice_left = proc_effective_quantum(p);
    ++p->dispatches;
}

/* RLIMIT_CPU (task 551): user ticks plus system time against the limit. */
static void cpu_limit_check(struct process *p)
{
    uint64_t limit = proc_address_space(p)->limits[UOS_RLIMIT_CPU], hz = timer_frequency();
    if (!limit || !hz || !proc_live(p)) { return; }
    uint64_t used_us = p->user_ticks * 10000, system_us = proc_ticks_us(p->system_ticks, hz);
    if (system_us > used_us) { used_us = system_us; } /* ticks include system time */
    if (used_us >= limit) { proc_stop_process(p, CANCELLED, UOS_CPU_LIMIT_CODE, 0); }
}

void proc_account_tick(struct process *p)
{
    proc_cpu_user_time[0] += timer_frequency() / 100;
    ++p->user_ticks;
    proc_fair_charge(p, timer_frequency() / 100);
    cpu_limit_check(p);
    if (p->slice_left) { --p->slice_left; }
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *peer = proc_task_at(proc_scheduled_slot(i));
        if (peer != p && proc_live(peer) && peer->status == READY) { ++peer->ready_ticks; }
    }
}

bool proc_reschedule(struct exception_frame *frame, bool timer, bool deadline)
{
    if (proc_remote_dispatch) { return true; }
    vfs_identity(0, 0);
    struct process *old = proc_task_at(proc_current);
    uint64_t owner = old->owner;
    old->context = *frame;
    arch_frame_keep_user_status(&old->context, frame);
    proc_save_user_registers(old);
    proc_refresh();
    if (proc_service_slice || !proc_foreground_live()) { goto kernel; }
    if ((proc_hashes_pending || proc_compute_pending()) && timer) { goto kernel; }
    /* A NIC interrupt kicks the network worker; serve it now rather than at
     * the next timer tick. */
    if ((timer || network_worker_kicked()) && network_worker_due()) {
        proc_network_checkpoint = true;
        goto kernel;
    }
    /* Background reclaim runs in the kernel loop: return there at a tick
     * that finds free memory below the low watermark. */
    if (timer && page_reclaim_wanted()) { goto kernel; }
    /* Refresh can release a process context, including the one that trapped. */
    struct process *resume = proc_task_at(proc_current);
    unsigned slots = proc_scheduled_slots();
    bool keep = timer && proc_live(resume) && !resume->suspended_at && resume->owner == owner &&
        resume->status == READY && resume->slice_left &&
        (!resume->group || proc_group_remaining(resume->group, timer_ticks()));
    if (keep && !deadline) { return true; }
    unsigned next = proc_next_ready(proc_scheduled_ordinal(proc_current) + 1, 0, slots);
    if (keep && next == proc_current) { return true; }
    /* A thread parked in a kernel wait continues only from the kernel loop. */
    if (next != NO_TASK && proc_task_at(next)->kparked) { goto kernel; }
    if (next != NO_TASK) {
        proc_dispatch(next, timer);
        struct process *p = proc_task_at(next);
        proc_restore_user_registers(p->sp, p->thread_pointer);
        *frame = p->context;
        return true;
    }
kernel:
    arch_frame_return_to_kernel(frame, (uintptr_t)process_arch_return);
    return true;
}

bool proc_schedule(struct exception_frame *frame, bool timer) { return proc_reschedule(frame, timer, false); }

static uint64_t user_slice_entered;

static bool tickless_eligible(struct process *p)
{
#ifdef OUROS_TICKLESS
    return irq_console_interrupts() && !proc_desktop_session && !proc_service_slice && !p->profile && !p->debug_child &&
        !p->group && !p->edf.period && !proc_effective_rt(p) && !proc_address_space(p)->limits[UOS_RLIMIT_CPU] &&
        !network_worker_active() && !balloon_poll_needed() && !proc_hashes_pending && !proc_compute_pending();
#else
    (void)p;
    return false;
#endif
}

static bool only_runnable(const struct process *p)
{
    for (const struct process *peer = proc_tasks; peer; peer = peer->next) {
        if (peer != p && proc_live(peer) && !peer->suspended_at && peer->status == READY) { return false; }
    }
    return true;
}

static void charge_user_time(struct process *p, uint64_t elapsed, uint64_t hz)
{
    proc_fair_charge(p, elapsed);
    proc_cpu_user_time[p->last_cpu] += elapsed;
    uint64_t ticks = elapsed * 100 + p->user_tick_remainder;
    p->user_ticks += ticks / hz;
    p->user_tick_remainder = ticks % hz;
}

void proc_account_tickless(struct process *p)
{
    if (!user_slice_entered) { return; }
    charge_user_time(p, timer_ticks() - user_slice_entered, timer_frequency());
    user_slice_entered = 0;
    irq_process_deadline(0);
}

void proc_group_enter(struct process *p)
{
    uint64_t deadline = next_process_deadline();
    if (tickless_eligible(p) && only_runnable(p)) {
        user_slice_entered = timer_ticks();
        irq_process_tickless(earlier_deadline(deadline, user_slice_entered + timer_frequency()));
        return;
    }
    proc_group_entered = p->group ? timer_ticks() : 0;
    if (proc_group_entered) {
        deadline = earlier_deadline(deadline, proc_group_entered + proc_group_remaining(p->group, proc_group_entered));
    }
    irq_process_deadline(deadline);
}

/* Only unconditional scalar reads belong here. Process mutations, user
 * pointers and child lookups go through the boot CPU after quiescence. */
unsigned proc_scalar_syscall(
    struct exception_frame *f, uint64_t pid, uint64_t tid, unsigned argc, unsigned permissions, uint64_t hz)
{
    if (arch_frame_trap(f) != ARCH_TRAP_SYSCALL) { return 0; }
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_TIME_MS:
            ARCH_SYSCALL_RESULT(f) = proc_ticks_ms(timer_ticks(), hz ? hz : timer_frequency());
            return SCALAR_TIME;
        case UOS_SYS_TIME_US: {
            uint64_t count = timer_ticks(), frequency = hz ? hz : timer_frequency();
            if (!frequency || frequency > UINT32_MAX || count / frequency >= (uint64_t)INT64_MAX / 1000000) {
                ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            } else {
                ARCH_SYSCALL_RESULT(f) = proc_ticks_us(count, frequency);
            }
            return SCALAR_TIME;
        }
        case UOS_SYS_CRYPTO_FEATURES: ARCH_SYSCALL_RESULT(f) = crypto_ce_features(); return SCALAR_POLICY;
        case UOS_SYS_GETPID: ARCH_SYSCALL_RESULT(f) = pid; return SCALAR_PID;
        case UOS_SYS_GETTID:
            if (ARCH_SYSCALL_ARG(f, 0)) { return 0; }
            ARCH_SYSCALL_RESULT(f) = tid;
            return SCALAR_PID;
        case UOS_SYS_ARGC: ARCH_SYSCALL_RESULT(f) = argc; return SCALAR_ARGC;
        case UOS_SYS_POLICY_GET:
            if (ARCH_SYSCALL_ARG(f, 0)) { return 0; }
            ARCH_SYSCALL_RESULT(f) = permissions;
            return SCALAR_POLICY;
        default: return 0;
    }
}

/* Per-slice FP/SIMD handling on the CPU that runs the slice. State moves
 * through memory at slice boundaries, so a process may run its next slice
 * on any CPU. The kernel never uses FP/SIMD between enter and exit. */
void process_slice_fp_enter(struct smp_user_slice *slice)
{
    slice->fp_live = slice->fp && slice->fp_used;
    fp_access(slice->fp_live);
    if (slice->fp_live) { fp_load(slice->fp); }
}

void process_slice_fp_exit(struct smp_user_slice *slice)
{
    if (slice->fp_live) {
        fp_save(slice->fp);
        slice->fp_live = false;
    }
    fp_access(false);
}

/* Check EL0 permissions in the active translation regime. Demand paging,
 * stack growth, copy-on-write and bad pointers go to the broker. */
static bool slice_user_access(uint64_t address, size_t bytes, bool write)
{
    if (!bytes) { return true; }
    if (address >= ARCH_USER_ADDRESS_LIMIT || bytes > ARCH_USER_ADDRESS_LIMIT - address) { return false; }
    for (uint64_t page = address & ~4095ULL; page <= ((address + bytes - 1) & ~4095ULL); page += 4096) {
        if (!arch_user_page_accessible(page, write)) { return false; }
    }
    return true;
}

/* The translation checks above precede these copies. Unprivileged accesses
 * keep user permissions even when the kernel runs with PAN set. */
static void slice_usercopy(uint64_t address, void *buffer, size_t bytes, bool write)
{
    unsigned char *p = buffer;
    while (bytes >= 8 && !(address & 7)) {
        uint64_t word;
        if (write) {
            proc_copy(&word, p, 8);
            arch_user_store64(address, word);
        } else {
            word = arch_user_load64(address);
            proc_copy(p, &word, 8);
        }
        address += 8;
        p += 8;
        bytes -= 8;
    }
    while (bytes--) {
        if (write) {
            arch_user_store8(address, *p);
        } else {
            *p = arch_user_load8(address);
        }
        ++p;
        ++address;
    }
}

/* Same contract as string_out on the boot CPU; false means "broker it". */
static bool slice_string_out(struct exception_frame *f, uint64_t address, uint64_t capacity, const char *text)
{
    size_t n = proc_length(text);
    if (capacity > 512 || capacity <= n) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
        return true;
    }
    if (!slice_user_access(address, n + 1, true)) { return false; }
    slice_usercopy(address, (void *)text, n + 1, true);
    ARCH_SYSCALL_RESULT(f) = n;
    return true;
}

static bool slice_env_get(const struct app_environment *env, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), n = ARCH_SYSCALL_ARG(f, 1), out = ARCH_SYSCALL_ARG(f, 2),
             capacity = ARCH_SYSCALL_ARG(f, 3);
    if (!n || n >= APP_ENV_NAME_BYTES || !capacity || capacity > APP_ENV_VALUE_BYTES) {
        ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
        return true;
    }
    if (!slice_user_access(a, (size_t)n, false) || !slice_user_access(out, (size_t)capacity, true)) { return false; }
    char name[APP_ENV_NAME_BYTES], value[APP_ENV_VALUE_BYTES];
    size_t bytes = 0;
    slice_usercopy(a, name, (size_t)n, false);
    for (unsigned i = 0; i < n; ++i) {
        if (!name[i]) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return true;
        }
    }
    name[n] = 0;
    enum app_env_result result = app_env_get(env, name, value, (size_t)capacity, &bytes);
    if (result == APP_ENV_OK) { slice_usercopy(out, value, bytes + 1, true); }
    proc_zero(value, sizeof(value));
    ARCH_SYSCALL_RESULT(f) = result == APP_ENV_OK ? bytes
        : result == APP_ENV_MISSING               ? (uint64_t)UOS_ENOENT
                                                  : (uint64_t)UOS_ERROR;
    return true;
}

static unsigned slice_local_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    if (arch_frame_trap(f) != ARCH_TRAP_SYSCALL) { return 0; }
    const void *snapshot;
    size_t bytes;
    unsigned kind;
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_ENV_GET:
            if (slice->environment && slice_env_get(slice->environment, f)) { return LOCAL_ENV_GET; }
            ++slice->local_brokered;
            return 0;
        case UOS_SYS_MEMORY_INFO:
            snapshot = slice->memory;
            bytes = sizeof(*slice->memory);
            kind = LOCAL_MEMORY;
            break;
        case UOS_SYS_MEMORY_PRESSURE:
            snapshot = slice->pressure;
            bytes = sizeof(*slice->pressure);
            kind = LOCAL_PRESSURE;
            break;
        default: return 0;
    }
    if (!snapshot || !slice_user_access(ARCH_SYSCALL_ARG(f, 0), bytes, true)) {
        ++slice->local_brokered;
        return 0;
    }
    slice_usercopy(ARCH_SYSCALL_ARG(f, 0), (void *)snapshot, bytes, true);
    ARCH_SYSCALL_RESULT(f) = 0;
    return kind;
}

/* Threads of one process on several CPUs change its descriptor table
 * under fd_lock inside a round (fd_table.h); everyone else in the round
 * copies an entry under the same lock. */
static bool fd_table_enter(const struct process *space)
{
    return smp_lock_acquire_class(
        (struct smp_lock *)&space->fd_lock, smp_current_slot(), timer_ticks(), timer_frequency() / 1000 + 1,
        LOCK_DESCRIPTOR);
}

static void fd_table_leave(const struct process *space)
{ smp_lock_release((struct smp_lock *)&space->fd_lock, smp_current_slot()); }

static bool slice_fd_copy(const struct process *space, uint64_t slot, struct numbered_fd *fd)
{
    if (slot >= UOS_NUMBERED_FD_MAX || !fd_table_enter(space)) { return false; }
    *fd = space->numbered[nospec_index(slot, UOS_NUMBERED_FD_MAX)];
    fd_table_leave(space);
    return true;
}

static uint64_t fd_local_closes, fd_local_dups;

/* close and dup2 of plain file descriptors (task 529). The detached file
 * is released by proc_fd_drain() at the round boundary. */
static unsigned slice_descriptor_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    uint64_t operation = ARCH_SYSCALL_ARG(f, 0), from = ARCH_SYSCALL_ARG(f, 1), to = ARCH_SYSCALL_ARG(f, 2),
             flags = ARCH_SYSCALL_ARG(f, 3);
    struct process *space = (struct process *)slice->descriptor_process;
    if (ARCH_SYSCALL_NUMBER(f) != UOS_SYS_NUMBERED_FD || (operation != UOS_NFD_CLOSE && operation != UOS_NFD_DUP2)) {
        return 0;
    }
    if (!space || proc_poll_tables || from >= UOS_NUMBERED_FD_MAX ||
        (operation == UOS_NFD_DUP2 && (to >= UOS_NUMBERED_FD_MAX || (flags && flags != UOS_CLOEXEC)))) {
        goto brokered;
    }
    from = nospec_index(from, UOS_NUMBERED_FD_MAX);
    if (!fd_table_enter(space)) { goto brokered; }
    bool done;
    if (operation == UOS_NFD_CLOSE) {
        done =
            fd_table_close_deferred(space->numbered, UOS_NUMBERED_FD_MAX, (unsigned)from, FD_FILE, &space->fd_deferred);
        if (done) { ++space->fd_generation[from]; }
    } else {
        to = nospec_index(to, UOS_NUMBERED_FD_MAX);
        done = (space->numbered[to].kind || proc_descriptor_room(space)) &&
            fd_table_dup_deferred(
                   space->numbered, UOS_NUMBERED_FD_MAX, (unsigned)from, (unsigned)to, (uint8_t)flags, UOS_CLOEXEC,
                   FD_FILE, &space->fd_deferred);
        if (done && from != to) { ++space->fd_generation[to]; }
    }
    fd_table_leave(space);
    if (!done) { goto brokered; }
    __atomic_fetch_add(operation == UOS_NFD_CLOSE ? &fd_local_closes : &fd_local_dups, 1, __ATOMIC_RELAXED);
    ARCH_SYSCALL_RESULT(f) = operation == UOS_NFD_CLOSE ? 0 : to;
    return LOCAL_DESCRIPTOR;
brokered:
    ++slice->local_brokered;
    return 0;
}

static unsigned slice_pipe_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    const struct process *p = slice->process;
    uint64_t slot, address, bytes;
    unsigned kind;
    bool reading;
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_STDIN:
        case UOS_SYS_WRITE:
            reading = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STDIN;
            slot = reading ? 0 : 1;
            address = ARCH_SYSCALL_ARG(f, 0);
            bytes = ARCH_SYSCALL_ARG(f, 1);
            kind = reading ? LOCAL_PIPE_STDIN : LOCAL_PIPE_STDOUT;
            break;
        case UOS_SYS_NUMBERED_FD:
            if (ARCH_SYSCALL_ARG(f, 0) != UOS_NFD_READ && ARCH_SYSCALL_ARG(f, 0) != UOS_NFD_WRITE) { return 0; }
            reading = ARCH_SYSCALL_ARG(f, 0) == UOS_NFD_READ;
            slot = ARCH_SYSCALL_ARG(f, 1);
            address = ARCH_SYSCALL_ARG(f, 2);
            bytes = ARCH_SYSCALL_ARG(f, 3);
            kind = reading ? LOCAL_PIPE_READ : LOCAL_PIPE_WRITE;
            break;
        default: return 0;
    }
    if (!p->pipe_stage || slot >= UOS_NUMBERED_FD_MAX ||
        p->numbered[nospec_index(slot, UOS_NUMBERED_FD_MAX)].kind != (reading ? FD_INPUT : FD_OUTPUT)) {
        return 0;
    }
    struct byte_pipe *ring = proc_descriptor_pipe(p, p->numbered[nospec_index(slot, UOS_NUMBERED_FD_MAX)].kind);
    if (!ring) { return 0; }

    unsigned char buffer[512];
    if (bytes > sizeof(buffer) || !slice_user_access(address, (size_t)bytes, reading)) { goto brokered; }
    if (!reading) { slice_usercopy(address, buffer, (size_t)bytes, false); }
    /* Both lanes use the same per-ring bakery lock, usable on Normal-NC.
     * The scheduler touches rings only after every lane returns. Yield the
     * slice if the ring is busy or the operation needs to wait. */
    struct smp_lock *lock = &proc_channel.ring_locks[ring - proc_channel.rings];
    unsigned cpu = smp_current_slot();
    if (!smp_lock_acquire(lock, cpu, timer_ticks(), slice->counter_hz / 10000)) { goto brokered; }
    size_t actual = (size_t)bytes;
    enum byte_pipe_result result =
        reading ? byte_pipe_read(ring, buffer, actual, &actual) : byte_pipe_write(ring, buffer, actual);
    smp_lock_release(lock, cpu);
    if (result == BYTE_PIPE_AGAIN) {
        slice->io_wait_bytes = (size_t)bytes;
        slice->io_wait_slot = (unsigned)slot;
        slice->io_wait_read = reading;
        return 0;
    }
    if (result != BYTE_PIPE_OK) { goto brokered; }

    if (reading) {
        slice_usercopy(address, buffer, actual, true);
        slice->pipe_bytes_read += actual;
    } else {
        slice->pipe_bytes_written += actual;
    }
    ARCH_SYSCALL_RESULT(f) = actual;
    return kind;
brokered:
    ++slice->local_brokered;
    return 0;
}

/* Link service runs at the round boundary. A short admission lock protects
 * socket table identity across slices; independent data calls hold only
 * their token stripe. Lifecycle calls require every admitted data call to
 * have returned before they can allocate, recycle or detach a socket. */
struct slice_socket_table {
    struct smp_lock gate, stripe[16];
    bool active[SMP_LOCK_SLOTS];
};
static struct slice_socket_table slice_sockets[2];

static bool slice_socket_enter(bool udp, uint64_t token, bool lifecycle, uint64_t hz)
{
    struct slice_socket_table *table = &slice_sockets[udp];
    unsigned cpu = smp_current_slot();
    if (!smp_lock_acquire_class(&table->gate, cpu, timer_ticks(), hz / 1000 + 1, LOCK_SOCKET)) { return false; }
    if (lifecycle) {
        for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) {
            if (__atomic_load_n(&table->active[i], __ATOMIC_ACQUIRE)) {
                smp_lock_release(&table->gate, cpu);
                return false;
            }
        }
        return true;
    }
    __atomic_store_n(&table->active[cpu], true, __ATOMIC_RELEASE);
    smp_lock_release(&table->gate, cpu);
    if (smp_lock_acquire_class(&table->stripe[token % 16], cpu, timer_ticks(), hz / 1000 + 1, LOCK_SOCKET)) {
        return true;
    }
    __atomic_store_n(&table->active[cpu], false, __ATOMIC_RELEASE);
    return false;
}

static void slice_socket_leave(bool udp, uint64_t token, bool lifecycle)
{
    struct slice_socket_table *table = &slice_sockets[udp];
    unsigned cpu = smp_current_slot();
    if (lifecycle) {
        smp_lock_release(&table->gate, cpu);
    } else {
        smp_lock_release(&table->stripe[token % 16], cpu);
        __atomic_store_n(&table->active[cpu], false, __ATOMIC_RELEASE);
    }
}

static unsigned slice_raw_socket(struct smp_user_slice *slice, struct exception_frame *f)
{
    struct process *p = (struct process *)slice->process;
    uint64_t call = ARCH_SYSCALL_NUMBER(f), token = ARCH_SYSCALL_ARG(f, 0), address = ARCH_SYSCALL_ARG(f, 1),
             bytes = ARCH_SYSCALL_ARG(f, 2);
    bool udp = call >= UOS_SYS_UDP_OPEN && call <= UOS_SYS_UDP_CLOSE;
    if (!udp && !(call >= UOS_SYS_TCP_OPEN && call <= UOS_SYS_TCP_CLOSE) && call != UOS_SYS_TCP_ACCEPT &&
        call != UOS_SYS_TCP_SHUTDOWN) {
        return 0;
    }
    if (!p || !slice->raw_sockets || proc_poll_tables || !(slice->permissions & UOS_ALLOW_NETWORK)) { return 0; }
    bool opening = call == UOS_SYS_TCP_OPEN || call == UOS_SYS_UDP_OPEN;
    if (!opening && proc_numbered_socket_token(p, token, udp)) { return 0; }
    bool reading = call == UOS_SYS_TCP_READ || call == UOS_SYS_UDP_RECV;
    bool writing = call == UOS_SYS_TCP_WRITE || call == UOS_SYS_UDP_SEND;
    bool lifecycle = !reading && !writing && call != UOS_SYS_TCP_STATUS && call != UOS_SYS_TCP_SHUTDOWN;
    if (call == UOS_SYS_UDP_RECV && ARCH_SYSCALL_ARG(f, 3)) { return 0; }
    unsigned char buffer[UDP_IPV6_BYTES];
    struct uos_tcp_peer tcp_peer;
    struct uos_udp_peer udp_peer;
    if (reading || writing) {
        if (bytes > (udp ? sizeof(buffer) : UOS_TCP_MAX_BYTES) || !slice_user_access(address, (size_t)bytes, reading)) {
            return 0;
        }
        if (writing) { slice_usercopy(address, buffer, (size_t)bytes, false); }
    } else if (opening) {
        if (udp) {
            if (p->namespaces.signed_sandbox || !slice_user_access(token, sizeof(udp_peer), false)) { return 0; }
            slice_usercopy(token, &udp_peer, sizeof(udp_peer), false);
        } else {
            if (slice->connect_port || !slice_user_access(token, sizeof(tcp_peer), false)) { return 0; }
            slice_usercopy(token, &tcp_peer, sizeof(tcp_peer), false);
            if (!tcp_peer.port || !proc_sandbox_tcp(p, &tcp_peer)) { return 0; }
        }
    }
    if (!slice_socket_enter(udp, token, lifecycle, slice->counter_hz)) { return 0; }
    uint64_t now = proc_ticks_ms(timer_ticks(), slice->counter_hz), owner = p->owner;
    int64_t result;
    switch (call) {
        case UOS_SYS_TCP_OPEN:
            slice->connect_port = tcp_peer.port;
            result = tcp_open(owner, &tcp_peer, now);
            break;
        case UOS_SYS_TCP_ACCEPT:
            p->net_server = true;
            result = tcp_accept(owner, token);
            break;
        case UOS_SYS_TCP_STATUS: result = tcp_status(owner, token); break;
        case UOS_SYS_TCP_CLOSE:
            result = address == UOS_TCP_CLOSE_ABORT ? tcp_abort(owner, token, now) : tcp_close(owner, token, now);
            break;
        case UOS_SYS_TCP_SHUTDOWN: result = tcp_shutdown_write(owner, token); break;
        case UOS_SYS_TCP_WRITE: result = tcp_write(owner, token, buffer, (size_t)bytes); break;
        case UOS_SYS_TCP_READ: result = tcp_read(owner, token, buffer, (size_t)bytes); break;
        case UOS_SYS_UDP_OPEN:
            result = address == UOS_UDP_LARGE ? udp_open_large(owner, &udp_peer)
                : address == UOS_UDP_DNS      ? udp_open_dns(owner, &udp_peer)
                                              : udp_open(owner, &udp_peer);
            break;
        case UOS_SYS_UDP_CLOSE: result = udp_close(owner, token); break;
        case UOS_SYS_UDP_SEND:
        case UOS_SYS_UDP_RECV:
            if (bytes > udp_capacity(owner, token)) {
                result = UOS_EMSGSIZE;
            } else if (reading) {
                result = udp_recv(owner, token, buffer, (size_t)bytes);
            } else {
                result = udp_send(owner, token, buffer, (size_t)bytes, now);
            }
            break;
        default: result = UOS_ERROR; break;
    }
    slice_socket_leave(udp, token, lifecycle);
    if (reading && result > 0) { slice_usercopy(address, buffer, (size_t)result, true); }
    if ((writing && result > 0) || lifecycle || call == UOS_SYS_TCP_SHUTDOWN) { network_worker_kick_all(); }
    ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
    return udp ? LOCAL_UDP : LOCAL_TCP;
}

static unsigned slice_socket_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    const struct process *p = slice->descriptor_process;
    bool legacy = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STDIN || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_WRITE;
    bool reading = legacy ? ARCH_SYSCALL_NUMBER(f) == UOS_SYS_STDIN : ARCH_SYSCALL_ARG(f, 0) == UOS_NFD_READ;
    uint64_t slot = legacy ? (reading ? 0 : 1) : ARCH_SYSCALL_ARG(f, 1);
    uint64_t address = legacy ? ARCH_SYSCALL_ARG(f, 0) : ARCH_SYSCALL_ARG(f, 2),
             bytes = legacy ? ARCH_SYSCALL_ARG(f, 1) : ARCH_SYSCALL_ARG(f, 3);
    if (!p || proc_poll_tables ||
        (!legacy &&
         (ARCH_SYSCALL_NUMBER(f) != UOS_SYS_NUMBERED_FD || (!reading && ARCH_SYSCALL_ARG(f, 0) != UOS_NFD_WRITE))) ||
        slot >= UOS_NUMBERED_FD_MAX) {
        return 0;
    }
    struct numbered_fd fd;
    if (!slice_fd_copy(p, slot, &fd)) { return 0; }
    if (fd.kind == FD_LOCAL) {
        unsigned char data[UOS_LOCAL_MSG_MAX];
        if ((legacy && (!slice->process || (!reading && p->slot >= SERVICE_SLOT_BASE))) || network_worker_active() ||
            bytes > sizeof(data) || (fd.flags & (NUMBERED_PTY | (reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE))) ||
            !slice_user_access(address, (size_t)bytes, reading)) {
            return 0;
        }
        if (!reading) { slice_usercopy(address, data, (size_t)bytes, false); }
        int64_t result;
        if (!local_socket_slice_io(fd.token, data, (size_t)bytes, reading, &result)) { return 0; }
        if (legacy && result == UOS_EAGAIN) {
            slice->io_wait_bytes = (size_t)bytes;
            slice->io_wait_slot = (unsigned)slot;
            slice->io_wait_read = reading;
            slice->io_wait_stream = true;
            return 0;
        }
        if (reading && result > 0) { slice_usercopy(address, data, (size_t)result, true); }
        ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
        return LOCAL_STREAM;
    }
    if (legacy || !(slice->permissions & UOS_ALLOW_NETWORK)) { return 0; }
    bool udp = fd.kind == FD_UDP;
    if ((!udp && fd.kind != FD_TCP) || bytes > (udp ? UOS_UDP_MAX_BYTES : UOS_TCP_MAX_BYTES) ||
        (fd.flags & (reading ? NUMBERED_NO_READ : NUMBERED_NO_WRITE)) ||
        !slice_user_access(address, (size_t)bytes, reading)) {
        return 0;
    }
    unsigned char
        buffer[(unsigned)UOS_TCP_MAX_BYTES > (unsigned)UOS_UDP_MAX_BYTES ? UOS_TCP_MAX_BYTES : UOS_UDP_MAX_BYTES];
    if (!reading) { slice_usercopy(address, buffer, (size_t)bytes, false); }
    if (!slice_socket_enter(udp, fd.token, false, slice->counter_hz)) { return 0; }
    uint64_t owner = proc_fd_owner(p, fd);
    int64_t result;
    if (udp) {
        result = reading
            ? udp_recv(owner, fd.token, buffer, (size_t)bytes)
            : udp_send(owner, fd.token, buffer, (size_t)bytes, proc_ticks_ms(timer_ticks(), slice->counter_hz));
    } else {
        result = reading ? tcp_read(owner, fd.token, buffer, (size_t)bytes)
                         : tcp_write(owner, fd.token, buffer, (size_t)bytes);
    }
    slice_socket_leave(udp, fd.token, false);
    if (!reading && result > 0) { network_worker_kick_all(); }
    if (reading && result > 0) { slice_usercopy(address, buffer, (size_t)result, true); }
    ARCH_SYSCALL_RESULT(f) = (uint64_t)result;
    return udp ? LOCAL_UDP : LOCAL_TCP;
}

static unsigned slice_namespace_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    const struct process *p = slice->descriptor_process;
    uint64_t call = ARCH_SYSCALL_NUMBER(f), size = ARCH_SYSCALL_ARG(f, 1);
    bool create = call == UOS_SYS_REPLACE;
    bool stat = call == UOS_SYS_STAT;
    if ((!stat && !create && call != UOS_SYS_MKDIR && (call != UOS_SYS_REMOVE || ARCH_SYSCALL_ARG(f, 2))) || !p ||
        !slice->process || slice->process->thread_stack || p->uid || process_root(p) ||
        (!stat && !(slice->permissions & UOS_ALLOW_FILE_WRITE)) || size < 6 || size >= RAMFS_PATH_MAX ||
        !slice_user_access(ARCH_SYSCALL_ARG(f, 0), (size_t)size, false)) {
        return 0;
    }
    /* A file this process closed in this round stays open until the round
     * boundary, so a remove or replace now would wrongly find it busy. */
    if (!stat && __atomic_load_n(&p->fd_deferred.count, __ATOMIC_ACQUIRE)) { return 0; }
    char path[RAMFS_PATH_MAX];
    slice_usercopy(ARCH_SYSCALL_ARG(f, 0), path, (size_t)size, false);
    for (size_t i = 0; i < size; ++i) {
        if (!path[i]) { return 0; }
    }
    path[size] = 0;
    if (!proc_ancestor("/tmp", path)) { return 0; }
    if (stat) {
        struct uos_entry entry;
        if (!slice_user_access(ARCH_SYSCALL_ARG(f, 2), sizeof(entry), true) || !kfile_slice_path_stat(path, &entry)) {
            ++slice->local_brokered;
            return 0;
        }
        slice_usercopy(ARCH_SYSCALL_ARG(f, 2), &entry, sizeof(entry), true);
        ARCH_SYSCALL_RESULT(f) = 0;
        return LOCAL_PATH_STAT;
    }
    size_t bytes = 0;
    char data[512];
    if (create) {
        if (ARCH_SYSCALL_ARG(f, 3) > sizeof(data) ||
            !slice_user_access(ARCH_SYSCALL_ARG(f, 2), (size_t)ARCH_SYSCALL_ARG(f, 3), false)) {
            return 0;
        }
        bytes = (size_t)ARCH_SYSCALL_ARG(f, 3);
        slice_usercopy(ARCH_SYSCALL_ARG(f, 2), data, bytes, false);
    }
    enum fs_result result;
    if (!kfile_slice_namespace(path, call, data, bytes, p->file_mask, slice->file_timestamp, &result)) { return 0; }
    ARCH_SYSCALL_RESULT(f) = result == FS_OK ? bytes : (uint64_t)UOS_ERROR;
    return LOCAL_NAMESPACE;
}

static unsigned slice_file_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    uint64_t call = ARCH_SYSCALL_NUMBER(f);
    const struct process *p = call == UOS_SYS_NUMBERED_FD ? slice->descriptor_process : slice->process;
    if (!p) { return 0; }
    uint64_t owner = p->owner, token = ARCH_SYSCALL_ARG(f, 0), address = ARCH_SYSCALL_ARG(f, 1),
             bytes = ARCH_SYSCALL_ARG(f, 2);
    bool ramfs_allowed = slice->descriptor_process && !slice->descriptor_process->uid;
    bool positioned = call == UOS_SYS_PREAD;
    unsigned kind = positioned ? LOCAL_PREAD : LOCAL_READ;
    if (call == UOS_SYS_SEEK) {
        uint32_t offset;
        enum fs_result result;
        if (bytes > 2 ||
            !kfile_slice_seek(owner, token, (int64_t)address, (enum kfile_whence)bytes, &offset, &result)) {
            goto brokered;
        }
        ARCH_SYSCALL_RESULT(f) = result == FS_OK ? offset : (uint64_t)UOS_ERROR;
        return LOCAL_FILE_SEEK;
    }
    bool numbered_write = call == UOS_SYS_NUMBERED_FD && ARCH_SYSCALL_ARG(f, 0) == UOS_NFD_WRITE;
    if (numbered_write) {
        struct numbered_fd fd;
        if (!slice_fd_copy(p, ARCH_SYSCALL_ARG(f, 1), &fd) || fd.kind != FD_FILE || (fd.flags & NUMBERED_NO_WRITE)) {
            return 0;
        }
        token = proc_descriptor_file(p, fd, &owner);
        address = ARCH_SYSCALL_ARG(f, 2);
        bytes = ARCH_SYSCALL_ARG(f, 3);
    }
    if (numbered_write || call == UOS_SYS_WRITE_FILE || call == UOS_SYS_PWRITE) {
        unsigned char buffer[512];
        if (!ramfs_allowed || !(slice->permissions & UOS_ALLOW_FILE_WRITE) || bytes > sizeof(buffer) ||
            !slice_user_access(address, (size_t)bytes, false)) {
            goto brokered;
        }
        slice_usercopy(address, buffer, (size_t)bytes, false);
        if (!kfile_slice_write(
                owner, token, buffer, (size_t)bytes, ARCH_SYSCALL_ARG(f, 3), call == UOS_SYS_PWRITE,
                slice->file_timestamp)) {
            goto brokered;
        }
        ARCH_SYSCALL_RESULT(f) = bytes;
        return LOCAL_FILE_WRITE;
    }
    bool numbered_stat = call == UOS_SYS_NUMBERED_FD && ARCH_SYSCALL_ARG(f, 0) == UOS_NFD_FSTAT;
    if (call == UOS_SYS_FSTAT || numbered_stat) {
        bool no_write = false;
        if (numbered_stat) {
            struct numbered_fd fd;
            if (!slice_fd_copy(p, ARCH_SYSCALL_ARG(f, 1), &fd) || fd.kind != FD_FILE || ARCH_SYSCALL_ARG(f, 3)) {
                goto brokered;
            }
            token = proc_descriptor_file(p, fd, &owner);
            address = ARCH_SYSCALL_ARG(f, 2);
            no_write = (fd.flags & NUMBERED_NO_WRITE) != 0;
        }
        struct kfile_status stat;
        struct uos_file_info out;
        if (!slice_user_access(address, sizeof(out), true) || !kfile_slice_stat(owner, token, &stat)) { goto brokered; }
        out = (struct uos_file_info){.bytes = stat.bytes, .offset = stat.offset, .flags = stat.flags};
        if (no_write) { out.flags &= ~UOS_WRITE; }
        slice_usercopy(address, &out, sizeof(out), true);
        ARCH_SYSCALL_RESULT(f) = 0;
        return LOCAL_FSTAT;
    }
    if (call == UOS_SYS_STDIN || call == UOS_SYS_NUMBERED_FD) {
        bool legacy = call == UOS_SYS_STDIN;
        if (!legacy && ARCH_SYSCALL_ARG(f, 0) != UOS_NFD_READ) { return 0; }
        uint64_t slot = legacy ? 0 : ARCH_SYSCALL_ARG(f, 1);
        struct numbered_fd fd;
        if (!slice_fd_copy(p, slot, &fd)) { goto brokered; }
        if (fd.kind != FD_FILE && fd.kind != FD_INPUT) { goto brokered; }
        if (proc_descriptor_pipe(p, fd.kind)) { return 0; }
        token = proc_descriptor_file(p, fd, &owner);
        address = legacy ? ARCH_SYSCALL_ARG(f, 0) : ARCH_SYSCALL_ARG(f, 2);
        bytes = legacy ? ARCH_SYSCALL_ARG(f, 1) : ARCH_SYSCALL_ARG(f, 3);
        kind = legacy ? LOCAL_STDIN : LOCAL_NUMBERED_READ;
    } else if (call != UOS_SYS_READ && !positioned) {
        return 0;
    }
    unsigned char buffer[512];
    size_t actual;
    if (bytes > sizeof(buffer) || !token || !slice_user_access(address, (size_t)bytes, true) ||
        !kfile_cached_read(
            owner, token, buffer, (size_t)bytes, ARCH_SYSCALL_ARG(f, 3), positioned, ramfs_allowed, &actual)) {
        goto brokered;
    }
    slice_usercopy(address, buffer, actual, true);
    ARCH_SYSCALL_RESULT(f) = actual;
    return kind;
brokered:
    ++slice->local_brokered;
    return 0;
}

static unsigned slice_string_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    if (arch_frame_trap(f) != ARCH_TRAP_SYSCALL || !slice->args || !slice->cwd) { return 0; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_ARG) {
        if (ARCH_SYSCALL_ARG(f, 0) >= slice->args->count) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return SCALAR_ARG;
        }
        return slice_string_out(
                   f, ARCH_SYSCALL_ARG(f, 1), ARCH_SYSCALL_ARG(f, 2),
                   slice->args->bytes + slice->args->offset[ARCH_SYSCALL_ARG(f, 0)])
            ? SCALAR_ARG
            : 0;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_GETCWD) {
        return slice_string_out(f, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 1), slice->cwd) ? SCALAR_CWD : 0;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_ENV_ENTRY && slice->environment) {
        uint64_t i = ARCH_SYSCALL_ARG(f, 0), address = ARCH_SYSCALL_ARG(f, 1);
        if (i >= APP_ENV_LIMIT) {
            ARCH_SYSCALL_RESULT(f) = (uint64_t)UOS_ERROR;
            return SCALAR_ENV_ENTRY;
        }
        if (!slice_user_access(address, sizeof(struct app_env_entry), true)) { return 0; }
        ARCH_SYSCALL_RESULT(f) = 0;
        if (i < slice->environment->count) {
            slice_usercopy(address, (void *)&slice->environment->entries[i], sizeof(struct app_env_entry), true);
            ARCH_SYSCALL_RESULT(f) = 1;
        }
        return SCALAR_ENV_ENTRY;
    }
    return 0;
}

static bool slice_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    if (slice->budgeted && slice->begin && timer_ticks() >= smp_slice_deadline(slice, slice->begin)) { return false; }
    /* Publish a connect event before the caller makes another system call
     * that could change the security monitor's view of the process. */
    if (slice->connect_port && arch_frame_trap(f) == ARCH_TRAP_SYSCALL) { return false; }
    if (proc_syscall_rule(slice->syscall_filter, f)) { return false; }
    if (arch_frame_trap(f) == ARCH_TRAP_FP && slice->fp && !slice->fp_live) {
        /* First FP access in this process: zeroed registers, then retry. */
        fp_access(true);
        fp_zero();
        slice->fp_used = slice->fp_live = true;
        return true;
    }
    unsigned kind =
        proc_scalar_syscall(f, slice->caller_pid, slice->tid, slice->argc, slice->permissions, slice->counter_hz);
    if (!kind && arch_frame_trap(f) == ARCH_TRAP_SYSCALL && ARCH_SYSCALL_NUMBER(f) == UOS_SYS_SCHED_CONTROL &&
        ARCH_SYSCALL_ARG(f, 0) == UOS_SCHED_SNAPSHOT && !slice->isolated && !proc_inventory_dirty) {
        unsigned cpu = smp_current_worker() ? smp_current_slot() + 1 : 0;
        ARCH_SYSCALL_RESULT(f) = proc_cpu_snapshot(slice->pid, cpu, true);
        kind = SCALAR_RCU;
    }
    if (!kind && slice->process) { kind = slice_string_syscall(slice, f); }
    if (!kind && slice->process && !slice->debug_child && arch_frame_trap(f) == ARCH_TRAP_SYSCALL &&
        ARCH_SYSCALL_NUMBER(f) == UOS_SYS_CREDENTIALS && ARCH_SYSCALL_ARG(f, 0) == UOS_CREDENTIAL_INFO) {
        struct uos_credentials info = {.uid = slice->uid, .gid = slice->gid, .capabilities = slice->permissions};
        if (slice_user_access(ARCH_SYSCALL_ARG(f, 1), sizeof(info), true)) {
            slice_usercopy(ARCH_SYSCALL_ARG(f, 1), &info, sizeof(info), true);
            ARCH_SYSCALL_RESULT(f) = 0;
            kind = SCALAR_CREDENTIALS;
        }
    }
    if (!kind) {
        unsigned local = slice->process ? slice_local_syscall(slice, f) : 0;
        if (!local && arch_frame_trap(f) == ARCH_TRAP_SYSCALL) {
            /* Keep both sides of a watched pipe visible to the observer. */
            if (slice->process && !proc_poll_tables) { local = slice_pipe_syscall(slice, f); }
            if (slice->io_wait_bytes) { return false; }
            if (!local) { local = slice_socket_syscall(slice, f); }
            if (!local) { local = slice_raw_socket(slice, f); }
            if (slice->io_wait_bytes) { return false; }
            if (!local && !slice->filesystem_busy) { local = slice_namespace_syscall(slice, f); }
            if (!local && !slice->filesystem_busy) { local = slice_descriptor_syscall(slice, f); }
            if (!local && !slice->filesystem_busy) { local = slice_file_syscall(slice, f); }
        }
        if (!local) { return false; }
        slice->local_mask |= local;
        ++slice->local_calls;
    }
    ++slice->scalar_calls;
    slice->scalar_kinds |= kind;
    return true;
}

/* Calls made inside multicore rounds: answered on the calling CPU, or ended
 * the slice so the boot CPU finishes them at the round boundary. */
static uint64_t slice_calls[2][UOS_SYS_LAST + 1], broker_violations, broker_violation_call;
static uint64_t socket_data_cpu[RUN_QUEUE_CPUS];

/* The calls the boot CPU broker still owns (task 531): every call not
 * listed here always ends the slice and is finished by the boot CPU. The
 * listed ones may run on the calling CPU when their slice path allows.
 * A call the table says the broker owns that nevertheless ran locally is
 * counted as a violation, so the table cannot silently drift. */
bool proc_broker_owns(uint64_t number)
{
    switch (number) {
        case UOS_SYS_ARGC:
        case UOS_SYS_CRYPTO_FEATURES:
        case UOS_SYS_GETPID:
        case UOS_SYS_GETTID:
        case UOS_SYS_POLICY_GET:
        case UOS_SYS_TIME_MS:
        case UOS_SYS_TIME_US:
        case UOS_SYS_SCHED_CONTROL:
        case UOS_SYS_ARG:
        case UOS_SYS_GETCWD:
        case UOS_SYS_ENV_ENTRY:
        case UOS_SYS_CREDENTIALS:
        case UOS_SYS_ENV_GET:
        case UOS_SYS_MEMORY_INFO:
        case UOS_SYS_MEMORY_PRESSURE:
        case UOS_SYS_STDIN:
        case UOS_SYS_WRITE:
        case UOS_SYS_NUMBERED_FD:
        case UOS_SYS_STAT:
        case UOS_SYS_REPLACE:
        case UOS_SYS_MKDIR:
        case UOS_SYS_REMOVE:
        case UOS_SYS_SEEK:
        case UOS_SYS_WRITE_FILE:
        case UOS_SYS_PWRITE:
        case UOS_SYS_FSTAT:
        case UOS_SYS_READ:
        case UOS_SYS_PREAD: return false;
        case UOS_SYS_TCP_OPEN:
        case UOS_SYS_TCP_ACCEPT:
        case UOS_SYS_TCP_STATUS:
        case UOS_SYS_TCP_READ:
        case UOS_SYS_TCP_WRITE:
        case UOS_SYS_TCP_CLOSE:
        case UOS_SYS_TCP_SHUTDOWN:
        case UOS_SYS_UDP_OPEN:
        case UOS_SYS_UDP_SEND:
        case UOS_SYS_UDP_RECV:
        case UOS_SYS_UDP_CLOSE: return false;
        default: return true;
    }
}

bool process_slice_syscall(struct smp_user_slice *slice, struct exception_frame *f)
{
    bool syscall = arch_frame_trap(f) == ARCH_TRAP_SYSCALL;
    uint64_t number = syscall ? ARCH_SYSCALL_NUMBER(f) : UOS_SYS_LAST + 1;
    bool handled = slice_syscall(slice, f);
    if (number <= UOS_SYS_LAST) {
        __atomic_fetch_add(&slice_calls[handled][number], 1, __ATOMIC_RELAXED);
        if (handled &&
            (number == UOS_SYS_TCP_READ || number == UOS_SYS_TCP_WRITE || number == UOS_SYS_UDP_RECV ||
             number == UOS_SYS_UDP_SEND)) {
            unsigned cpu = smp_current_worker() ? smp_current_slot() + 1 : 0;
            if (cpu < RUN_QUEUE_CPUS) { __atomic_fetch_add(&socket_data_cpu[cpu], 1, __ATOMIC_RELAXED); }
        }
        if (handled && proc_broker_owns(number)) {
            __atomic_store_n(&broker_violation_call, number, __ATOMIC_RELAXED);
            __atomic_fetch_add(&broker_violations, 1, __ATOMIC_RELAXED);
        }
    }
    return handled;
}

uint64_t proc_broker_violations(uint64_t *last_call)
{
    *last_call = __atomic_load_n(&broker_violation_call, __ATOMIC_RELAXED);
    return __atomic_load_n(&broker_violations, __ATOMIC_RELAXED);
}

void proc_slice_call_counts(uint64_t number, uint64_t *local, uint64_t *brokered)
{
    *local = number <= UOS_SYS_LAST ? __atomic_load_n(&slice_calls[1][number], __ATOMIC_RELAXED) : 0;
    *brokered = number <= UOS_SYS_LAST ? __atomic_load_n(&slice_calls[0][number], __ATOMIC_RELAXED) : 0;
}

uint64_t proc_slice_socket_cpu(unsigned cpu)
{ return cpu < RUN_QUEUE_CPUS ? __atomic_load_n(&socket_data_cpu[cpu], __ATOMIC_RELAXED) : 0; }

void proc_slice_calls_reset(void)
{
    __atomic_store_n(&broker_violations, 0, __ATOMIC_RELAXED);
    for (unsigned i = 0; i <= UOS_SYS_LAST; ++i) {
        __atomic_store_n(&slice_calls[0][i], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&slice_calls[1][i], 0, __ATOMIC_RELAXED);
    }
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
        __atomic_store_n(&socket_data_cpu[cpu], 0, __ATOMIC_RELAXED);
    }
}

static void run_boot_slice(void *context)
{
    struct smp_user_slice *slice = context;
    uint64_t flags = irq_save();
    proc_boot_slice = slice;
    mmu_switch_context(slice->ttbr0);
    slice->begin = timer_ticks();
    if (flight_active()) { flight_record(FLIGHT_SWITCH, slice->begin, 0, slice->pid, 0); }
    if (slice->tickless) {
        irq_process_tickless(smp_slice_deadline(slice, slice->begin));
    } else {
        irq_process_deadline(slice->precise ? smp_slice_deadline(slice, slice->begin) : slice->deadline);
    }
    process_slice_fp_enter(slice);
    arch_enter_user(slice->frame, slice->stack, slice->thread_pointer, slice->kernel_stack);
    process_slice_fp_exit(slice);
    irq_process_deadline(0);
    proc_boot_slice = NULL;
    irq_restore(flags);
}

static unsigned io_park_remaining, io_park_completed, io_park_failed;

void process_io_park(unsigned cycles, bool reset)
{
    if (reset) {
        io_park_remaining = cycles;
        io_park_completed = io_park_failed = 0;
    }
    console_write("I/O park remaining=");
    console_u64(io_park_remaining);
    console_write(" completed=");
    console_u64(io_park_completed);
    console_write(" failed=");
    console_u64(io_park_failed);
    console_write("\n");
}

static void refresh_with_worker_park(unsigned worker_mask)
{
    if (io_park_remaining) {
        for (struct process *p = proc_tasks; p; p = p->next) {
            struct pending_io_ring *pending = p->ring_pending;
            if (!pending || pending->park_sampled) { continue; }
            pending->park_sampled = true;
            --io_park_remaining;
            unsigned slot = smp_park_io_worker(worker_mask, io_park_completed + io_park_failed);
            proc_refresh();
            if (smp_resume_io_worker(slot)) {
                ++io_park_completed;
            } else {
                ++io_park_failed;
                io_park_remaining = 0;
            }
            return;
        }
    }
    proc_refresh();
}

static unsigned cpu_session_request;

bool proc_cpu_session_request(unsigned cpu, bool enable)
{
#if defined(OUROS_PI5) || defined(OUROS_RPI_ZERO2W)
    (void)cpu;
    (void)enable;
    return false;
#else
    if (!proc_runnable.online || !cpu || cpu >= RUN_QUEUE_CPUS || cpu_session_request) { return false; }
    cpu_session_request = (cpu << 1) | enable;
    return true;
#endif
}

static void apply_cpu_session_request(void)
{
    unsigned request = cpu_session_request;
    cpu_session_request = 0;
    unsigned cpu = request >> 1, bit = 1u << cpu;
    bool enable = request & 1;
    if (!enable && (proc_runnable.online & bit)) {
        unsigned remaining = proc_runnable.online & ~bit;
        for (const struct process *p = proc_tasks; p; p = p->next) {
            if (proc_live(p) && (!(process_affinity(p) & remaining) || (p->edf.period && p->edf.cpu == cpu))) {
                console_write("\nCPU session offline refused: an active task requires that CPU.\n");
                return;
            }
        }
    }
    bool routed;
    bool changed = smp_set_cpu_online(cpu, enable, &routed);
    proc_runnable.online = routed ? proc_runnable.online | bit : proc_runnable.online & ~bit;
    proc_cpu_online = proc_runnable.online;
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (proc_live(p) && (!p->ready_link.queued || p->ready_link.cpu == cpu)) { proc_refresh_ready(p); }
    }
    console_write("\nCPU session logical=");
    console_u64(cpu);
    console_write(changed ? (routed ? " state=online mask=" : " state=offline mask=") : " state=failed mask=");
    console_hex(proc_cpu_online);
    console_write("\n");
}

void proc_run_remote(unsigned worker_mask, unsigned workers, uint64_t flags)
{
    cpu_session_request = 0;
    /* Task 582: fair tasks are picked across CPUs by virtual runtime; a
     * lane keeps its own task when that is within one NORMAL slice. */
    proc_runnable = (struct run_queue){
        .online = (worker_mask << 1) | 1,
        .wake_to_idle = true,
        .fair_global = true,
        .fair_locality = timer_frequency() * UOS_SCHED_NORMAL / 100};
    for (unsigned i = 0, limit = proc_scheduled_slots(); i < limit; ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (proc_live(p) && p->status == READY && !p->suspended_at) { proc_enqueue_ready(p); }
    }
    unsigned peak = 0, overlaps = 0, measured_peak = 0, worker_kinds = 0, local_mask = 0;
    uint64_t rounds = 0, worker_syscalls = 0, local_calls = 0, local_brokered = 0, hz = timer_frequency();
    uint64_t worker_pipe_read = 0, worker_pipe_written = 0;
    uint64_t deadline_preemptions = 0, worker_deadline_preemptions = 0;
    uint64_t steals = 0, migrations = 0, worker_only = 0, lane_dispatches[RUN_QUEUE_CPUS] = {0};
    struct {
        uint64_t samples, total, peak;
    } delay[2] = {0};
    uint64_t worker_traps = 0, pipe_parks = 0, stream_parks = 0;
    while (proc_service_slice || proc_foreground_live()) {
        if (!proc_service_slice) {
            balloon_service();
            platform_health_service(false);
            network_worker_service();
            page_reclaim_service();
            refresh_with_worker_park(proc_runnable.online >> 1);
            if (!proc_foreground_live()) { break; }
            if (cpu_session_request) { apply_cpu_session_request(); }
        }
        unsigned online = proc_runnable.online;
        proc_service_file_hashes(flags);
        proc_publish_proc_inventory();
        namespace_publish_mounts();
        uint64_t now = timer_ticks();
        for (struct process *p = proc_tasks; p; p = p->next) {
            if (!proc_live(p)) { continue; }
            if (p->group && p->status == READY && !p->suspended_at) {
                bool eligible = proc_group_remaining(p->group, now) != 0 && runnable_edf(p);
                if (eligible != p->ready_link.queued) { proc_refresh_ready(p); }
            }
            if (!p->edf.period) { continue; }
            uint64_t proc_release = p->edf.release;
            bool eligible = runnable_edf(p);
            edf_refresh(&p->edf, now, p->status == READY && !p->suspended_at);
            if (proc_release != p->edf.release || eligible != runnable_edf(p)) { proc_refresh_ready(p); }
        }
        struct exception_frame frames[RUN_QUEUE_CPUS];
        struct smp_user_slice slices[RUN_QUEUE_CPUS];
        struct uos_memory_info memory[RUN_QUEUE_CPUS];
        struct uos_memory_pressure pressure[RUN_QUEUE_CPUS];
        uint64_t reserved[RUN_QUEUE_CPUS] = {0};
        unsigned picks[RUN_QUEUE_CPUS], slots[RUN_QUEUE_CPUS], count = 0, stolen, pinned_count = 0;
        uint16_t pinned[RUN_QUEUE_CPUS];
        const struct storage_write *next = *next_storage_write();
        uint64_t storage_caller = next ? next->caller : 0;
        /* A syscall in the previous broker pass could have mapped the file
         * after admission. Keep those mappings quiescent for the write. */
        if (next) { proc_runnable.online = kfile_v7_queued_write(storage_owner, next->handle) ? online & ~1u : 0; }
        if (proc_service_slice) { proc_runnable.online &= ~1u; }
        unsigned lanes = run_queue_select(&proc_runnable, picks, &stolen);
        proc_runnable.online = online;
        struct utc_sample file_time;
        uint64_t file_timestamp = lanes && system_utc(&file_time) == UTC_OK ? file_time.seconds : 0;
        steals += stolen;
        unsigned boot_count = lanes & 1;
        uint64_t deadline = lanes ? next_process_deadline() : 0;
        uint64_t quota_deadline = 0;
        now = timer_ticks();
        for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
            if (!(lanes & (1u << cpu))) { continue; }
            unsigned slot = picks[cpu];
            struct process *p = proc_task_at(slot);
            /* A round ends when its longest slice does, so fair tasks get equal
             * NORMAL slices and their weights act through virtual runtime
             * (task 582); real-time and boosted tasks keep their quantum. */
            unsigned ticks =
                proc_effective_rt(p) || p->boost > p->quantum_ticks ? proc_effective_quantum(p) : UOS_SCHED_NORMAL;
            uint64_t quantum = p->edf.period ? p->edf.remaining : (hz * ticks + 99) / 100;
            bool tickless = lanes == (1u << cpu) && !proc_runnable.ready && !next && tickless_eligible(p);
            if (tickless) { quantum = cpu ? (hz + 1) / 2 : hz; }
            if (p->group) {
                uint64_t available = proc_group_remaining(p->group, now);
                if (available < quantum) { quantum = available; }
                if (!quantum) {
                    lanes &= ~(1u << cpu);
                    if (!cpu) { boot_count = 0; }
                    continue;
                }
            }
            if (p->last_cpu < RUN_QUEUE_CPUS && p->last_cpu != cpu) { ++migrations; }
            p->last_cpu = cpu;
            ++lane_dispatches[cpu];
            if (p->ready_since) {
                uint64_t elapsed = now >= p->ready_since ? now - p->ready_since : 0;
                unsigned type = p->wake_dispatch ? 1 : 0;
                ++delay[type].samples;
                delay[type].total += elapsed;
                if (elapsed > delay[type].peak) { delay[type].peak = elapsed; }
            }
            p->ready_since = 0;
            p->wake_dispatch = false;
            proc_dispatch(slot, false);
            frames[count] = p->context;
            if (!proc_deliver_signal(p, &frames[count])) {
                if (proc_live(p)) { proc_stop_process(p, FAULTED, 125, 0); }
                lanes &= ~(1u << cpu);
                if (!cpu) { boot_count = 0; }
                continue;
            }
            memory[count] = proc_memory_snapshot(p);
            pressure[count] = proc_pressure_snapshot(p);
            struct process *space = proc_address_space(p);
            uint64_t ttbr0 = process_ttbr0(p);
            proc_asid_pinned[space->asid] = true;
            pinned[pinned_count++] = space->asid;
            for (struct resource_group *g = p->group; g; g = g->parent) { g->reserved += quantum; }
            if (p->group) { quota_deadline = earlier_deadline(quota_deadline, now + quantum); }
            reserved[count] = quantum;
            slices[count] = (struct smp_user_slice){
                .frame = &frames[count],
                .ttbr0 = ttbr0,
                .kernel_stack = proc_kernel_stack(p),
                .stack = p->sp,
                .thread_pointer = p->thread_pointer,
                .quantum = quantum,
                .deadline = deadline,
                .precise = p->edf.period != 0 || p->group != NULL,
                .budgeted = p->group != NULL,
                .pid = process_pid(p),
                .caller_pid = proc_visible_pid(space, space),
                .tid = proc_visible_pid(space, p),
                .counter_hz = hz,
                .file_timestamp = file_timestamp,
                .argc = space->args.count,
                .permissions = space->permissions,
                .uid = space->uid,
                .gid = space->gid,
                .fp = &p->fp,
                .fp_used = p->fp_used,
                .args = &p->args,
                .cwd = proc_visible_cwd(space),
                .environment = &p->environment,
                .isolated = space->namespaces.ipc != 0,
                .debug_child = p->debug_child,
                .syscall_filter = space->syscall_filter.rule,
                .memory = &memory[count],
                .pressure = &pressure[count],
                .process = p->thread_stack ? NULL : p,
                .descriptor_process = space,
                .filesystem_busy = storage_caller != 0,
                .raw_sockets = !p->thread_stack && !proc_thread_count(p)};
            slices[count].tickless = tickless;
            slots[count++] = slot;
        }
        for (unsigned i = 0; i < count; ++i) {
            slices[i].deadline = earlier_deadline(slices[i].deadline, quota_deadline);
        }
        /* Unpin only what this round pinned: the array has ASID_LIMIT + 1
         * entries and rounds come thousands of times a second (task 582). */
        for (unsigned i = 0; i < pinned_count; ++i) { proc_asid_pinned[pinned[i]] = false; }
        /* Signal delivery while preparing the user slices can cancel a
         * writer. Pick the surviving job after that work has finished. */
        struct storage_write **storage = next_storage_write();
        struct storage_write *job = *storage && (*storage)->caller == storage_caller ? *storage : NULL;
        if (count || job) {
            if (boot_count) {
                proc_current = slots[0];
            } else {
                ++worker_only;
            }
            uint64_t round_start = timer_ticks();
            irq_restore(flags);
            smp_user_round(
                slices + boot_count, lanes >> 1, proc_kernel_root, boot_count ? slices : NULL,
                job ? run_storage_write
                    : boot_count ? run_boot_slice
                                 : NULL,
                job ? (void *)job : slices);
            (void)irq_save();
            if (job) {
                for (unsigned i = 0; i < count; ++i) {
                    if (slices[i].begin < job->end && slices[i].end > job->begin) {
                        ++storage_overlap;
                        break;
                    }
                }
                complete_storage_write(storage);
            }
            /* The round boundary is the grace period for descriptors that
             * worker CPUs closed: release them before any brokered call. */
            for (unsigned i = 0; i < count; ++i) {
                struct process *space = (struct process *)slices[i].descriptor_process;
                if (space && space->fd_deferred.count) { proc_fd_drain(space); }
            }
            ++rounds;
            if (count > peak) { peak = count; }
            uint64_t longest = 0, cpu_busy[RUN_QUEUE_CPUS] = {0};
            for (unsigned i = 0; i < count; ++i) {
                uint64_t elapsed = slices[i].end - slices[i].begin;
                if (elapsed > longest) { longest = elapsed; }
                struct process *p = proc_task_at(slots[i]);
                if (slices[i].connect_port) {
                    proc_secmon(p, SECMON_NET, 0, SECMON_CONNECT, slices[i].connect_port, NULL);
                }
                for (struct resource_group *g = p->group; g; g = g->parent) { g->reserved -= reserved[i]; }
                proc_group_account(p->group, slices[i].begin, slices[i].end);
                edf_charge(&p->edf, elapsed);
                charge_user_time(p, elapsed, hz);
                cpu_busy[p->last_cpu] = elapsed;
                p->calls += slices[i].scalar_calls;
                proc_pipe_read += slices[i].pipe_bytes_read;
                proc_pipe_written += slices[i].pipe_bytes_written;
                deadline_preemptions += slices[i].deadline_hit;
                if (slices[i].fp_used) { p->fp_used = true; }
                if (i >= boot_count) {
                    worker_syscalls += slices[i].scalar_calls;
                    worker_kinds |= slices[i].scalar_kinds;
                    local_mask |= slices[i].local_mask;
                    local_calls += slices[i].local_calls;
                    local_brokered += slices[i].local_brokered;
                    worker_pipe_read += slices[i].pipe_bytes_read;
                    worker_pipe_written += slices[i].pipe_bytes_written;
                    worker_deadline_preemptions += slices[i].deadline_hit;
                }
                unsigned concurrent = 0;
                for (unsigned j = 0; j < count; ++j) {
                    if (slices[j].begin <= slices[i].begin && slices[j].end > slices[i].begin &&
                        slices[j].end - slices[i].begin >= hz / 1000) {
                        ++concurrent;
                    }
                }
                if (concurrent > measured_peak) { measured_peak = concurrent; }
                for (unsigned j = 0; j < i; ++j) {
                    uint64_t first = slices[i].begin > slices[j].begin ? slices[i].begin : slices[j].begin;
                    uint64_t last = slices[i].end < slices[j].end ? slices[i].end : slices[j].end;
                    if (last > first && last - first >= hz / 1000) { ++overlaps; }
                }
            }
            uint64_t duration = timer_ticks() - round_start;
            for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
                run_queue_sample(&proc_runnable, cpu, cpu_busy[cpu], duration);
                for (const struct run_link *link = proc_runnable.cpu[cpu].head; link; link = link->next) {
                    struct process *p = proc_task_at(link->slot);
                    uint64_t ticks = longest * 100 + p->ready_tick_remainder;
                    p->ready_ticks += ticks / hz;
                    p->ready_tick_remainder = ticks % hz;
                }
            }
            proc_remote_dispatch = true;
            for (unsigned i = 0; i < count; ++i) {
                struct process *p = proc_task_at(slots[i]);
                if (!proc_live(p) || p->status != READY || process_pid(p) != slices[i].pid) { continue; }
                proc_current = slots[i];
                if (!slices[i].irq_ok) {
                    proc_stop_process(p, FAULTED, 126, 0);
                    continue;
                }
                if (arch_frame_trap(&frames[i]) == ARCH_TRAP_IRQ) {
                    ++proc_preemptions;
                    flight_preempt(false);
                    proc_profile_sample(p, &frames[i]);
                }
                proc_restore_user_registers(slices[i].stack, slices[i].thread_pointer);
                if (slices[i].io_wait_stream) {
                    if (proc_wait_arm(p, POLL_WAIT, proc_wait_until(UOS_WAIT_MAX_MS))) {
                        proc_remember_wait_fds(p);
                        p->worker_stream_wait = true;
                        p->local_stdio_bytes = slices[i].io_wait_bytes;
                        p->local_stdio_read = slices[i].io_wait_read;
                        ++stream_parks;
                        ++p->sleeps;
                    } else {
                        ARCH_SYSCALL_RESULT(&frames[i]) = (uint64_t)UOS_ERROR;
                    }
                    ++p->calls;
                } else if (slices[i].io_wait_bytes) {
                    unsigned slot = slices[i].io_wait_slot;
                    p->pipe_bytes = slices[i].io_wait_bytes;
                    p->worker_pipe_slot = slot;
                    p->worker_pipe_generation = p->fd_generation[slot];
                    p->worker_pipe_wait = true;
                    proc_set_status(p, slices[i].io_wait_read ? PIPE_READ_WAIT : PIPE_WRITE_WAIT);
                    if (slices[i].io_wait_read) {
                        ++proc_pipe_read_waits;
                    } else {
                        ++proc_pipe_write_waits;
                    }
                    ++pipe_parks;
                    ++p->calls;
                } else {
                    if (i >= boot_count && arch_frame_trap(&frames[i]) == ARCH_TRAP_SYSCALL) { ++worker_traps; }
                    proc_call_ticks = slices[i].end;
                    (void)proc_dispatch_exception(&frames[i], false, true);
                    proc_call_ticks = 0;
                }
                if (proc_poll_tables) { proc_poll_observe_all(timer_ticks()); }
                if (proc_live(p)) {
                    p->context = frames[i];
                    proc_save_user_registers(p);
                    arch_frame_keep_user_status(&p->context, &p->context);
                    if (p->status == READY && !p->suspended_at) { proc_enqueue_ready(p); }
                }
            }
            proc_remote_dispatch = false;
        } else if (!proc_service_slice) {
            proc_idle_wait(flags);
        }
        /* Return to the serial monitor after one service slice round. */
        if (proc_service_slice) { break; }
    }
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
        while (proc_runnable.cpu[cpu].head) {
            struct run_link *link = proc_runnable.cpu[cpu].head;
            if (link->slot < SERVICE_SLOT_BASE) { proc_child_cleanup_failed = true; }
            run_queue_remove(&proc_runnable, link);
        }
    }
    unsigned balances = proc_runnable.balanced, wake_idle = proc_runnable.wake_idle;
    proc_runnable = (struct run_queue){0};
    cpu_session_request = 0;
    if (proc_service_slice) { return; }
    proc_clear_proc_inventory();
    console_write("Multicore EL0 workers=");
    console_u64(workers);
    console_write(" peak=");
    console_u64(peak);
    console_write(" rounds=");
    console_u64(rounds);
    console_write(" overlapping_pairs=");
    console_u64(overlaps);
    console_write(" measured_peak=");
    console_u64(measured_peak);
    console_write(" worker_syscalls=");
    console_u64(worker_syscalls);
    console_write(" worker_svc_mask=");
    console_hex(worker_kinds);
    console_write(" worker_local_mask=");
    console_hex(local_mask);
    console_write(" worker_local_calls=");
    console_u64(local_calls);
    console_write(" worker_local_brokered=");
    console_u64(local_brokered);
    console_write(" fd_local_closes=");
    console_u64(__atomic_load_n(&fd_local_closes, __ATOMIC_RELAXED));
    console_write(" fd_local_dups=");
    console_u64(__atomic_load_n(&fd_local_dups, __ATOMIC_RELAXED));
    console_write(" fd_deferred_releases=");
    console_u64(proc_fd_drained());
    console_write(" worker_pipe_read=");
    console_u64(worker_pipe_read);
    console_write(" worker_pipe_written=");
    console_u64(worker_pipe_written);
    console_write(" deadline_preemptions=");
    console_u64(deadline_preemptions);
    console_write(" worker_deadline_preemptions=");
    console_u64(worker_deadline_preemptions);
    console_write("\n");
    console_write("Run queues lanes=");
    console_hex(proc_cpu_online);
    console_write(" steals=");
    console_u64(steals);
    console_write(" migrations=");
    console_u64(migrations);
    console_write(" worker_only_rounds=");
    console_u64(worker_only);
    console_write(" weighted_moves=");
    console_u64(balances);
    console_write(" wake_idle=");
    console_u64(wake_idle);
    console_write(" dispatches=");
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
        console_u64(lane_dispatches[cpu]);
        console_write(cpu + 1 == RUN_QUEUE_CPUS ? "\n" : "/");
    }
    console_write("Worker I/O scheduler broker_svc=");
    console_u64(worker_traps);
    console_write(" pipe_parks=");
    console_u64(pipe_parks);
    console_write(" stream_parks=");
    console_u64(stream_parks);
    for (unsigned i = 0; i < 2; ++i) {
        console_write(i ? " wake_samples=" : " dispatch_samples=");
        console_u64(delay[i].samples);
        console_write(" mean_us=");
        console_u64(delay[i].samples ? proc_ticks_us(delay[i].total / delay[i].samples, hz) : 0);
        console_write(" max_us=");
        console_u64(proc_ticks_us(delay[i].peak, hz));
    }
    console_write("\n");
}
