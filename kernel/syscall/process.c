#include "../process/process_internal.h"
#include "sdk_caps.h"

static int64_t environment_call(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2),
             d = ARCH_SYSCALL_ARG(f, 3);
    unsigned call = (unsigned)ARCH_SYSCALL_NUMBER(f);
    if (call == UOS_SYS_ENV_ENTRY) {
        if (a >= APP_ENV_LIMIT) { return UOS_ERROR; }
        if (!proc_user_range(p, b, sizeof(struct app_env_entry), true)) { return UOS_EFAULT; }
        if (a >= p->environment.count) { return 0; }
        proc_user_copy(p, b, &p->environment.entries[a], sizeof(struct app_env_entry), true);
        return 1;
    }
    if (!b || b >= APP_ENV_NAME_BYTES || (call == UOS_SYS_ENV_SET && d >= APP_ENV_VALUE_BYTES) ||
        (call == UOS_SYS_ENV_GET && (!d || d > APP_ENV_VALUE_BYTES))) {
        return UOS_ERROR;
    }
    if (!proc_user_range(p, a, (size_t)b, false) ||
        ((call == UOS_SYS_ENV_GET || call == UOS_SYS_ENV_SET) &&
         !proc_user_range(p, c, (size_t)d, call == UOS_SYS_ENV_GET))) {
        return UOS_EFAULT;
    }
    char name[APP_ENV_NAME_BYTES], value[APP_ENV_VALUE_BYTES];
    proc_user_copy(p, a, name, (size_t)b, false);
    for (size_t i = 0; i < b; ++i) {
        if (!name[i]) { return UOS_ERROR; }
    }
    name[b] = 0;
    enum app_env_result result;
    size_t bytes = 0;
    if (call == UOS_SYS_ENV_SET) {
        proc_user_copy(p, c, value, (size_t)d, false);
        for (size_t i = 0; i < d; ++i) {
            if (!value[i]) {
                proc_zero(value, sizeof(value));
                return UOS_ERROR;
            }
        }
        value[d] = 0;
        result = app_env_set(&p->environment, name, value);
    } else if (call == UOS_SYS_ENV_UNSET) {
        result = app_env_unset(&p->environment, name);
    } else {
        result = app_env_get(&p->environment, name, value, (size_t)d, &bytes);
        if (result == APP_ENV_OK) { proc_user_copy(p, c, value, bytes + 1, true); }
    }
    proc_zero(value, sizeof(value));
    if (result == APP_ENV_MISSING) { return UOS_ENOENT; }
    if (result == APP_ENV_FULL) { return UOS_ENOSPC; }
    return result == APP_ENV_OK ? (int64_t)bytes : UOS_ERROR;
}

static int64_t profile_call(struct process *p, struct exception_frame *f)
{
    uint64_t action = ARCH_SYSCALL_ARG(f, 0), address = ARCH_SYSCALL_ARG(f, 1), bytes = ARCH_SYSCALL_ARG(f, 2);
    if ((action != UOS_PROFILE_SAVE && action != UOS_PROFILE_LOAD) || !bytes || bytes >= RAMFS_PATH_MAX) {
        return UOS_ERROR;
    }
    if (!proc_user_range(p, address, (size_t)bytes, false)) { return UOS_EFAULT; }
    char requested[RAMFS_PATH_MAX], path[RAMFS_PATH_MAX];
    proc_user_copy(p, address, requested, (size_t)bytes, false);
    for (size_t i = 0; i < bytes; ++i) {
        if (!requested[i]) { return UOS_ERROR; }
    }
    requested[bytes] = 0;
    if (requested[bytes - 1] == '/') { return UOS_ERROR; }
    bool directory;
    uint32_t size = 0;
    uint64_t handle = 0;
    size_t actual = 0;
    struct app_environment next = {0};
    enum fs_result r;
    int64_t result = UOS_ERROR;
    proc_zero(proc_profile_bytes, sizeof(proc_profile_bytes));
    if (action == UOS_PROFILE_LOAD) {
        r = vfs_resolve_in(process_root(p), p->cwd, requested, path, &directory, true);
        if (r != FS_OK) { goto done; }
        if (!proc_unveil_allows(p, path, UOS_UNVEIL_READ)) { /* task 577 */
            result = UOS_EACCES;
            goto done;
        }
        if (directory) {
            r = FS_IS_DIR;
            goto done;
        }
        r = vfs_file_size(path, &size);
        if (r != FS_OK) { goto done; }
        if (!size || size > sizeof(proc_profile_bytes)) {
            r = FS_CORRUPT;
            goto done;
        }
        r = kfile_open(p->owner, "/", path, KFILE_READ, &handle);
        if (r != FS_OK) { goto done; }
        r = kfile_read(p->owner, handle, proc_profile_bytes, size, &actual);
        enum fs_result closed = kfile_close(p->owner, handle);
        handle = 0;
        if (r == FS_OK) { r = closed; }
        if (r != FS_OK) { goto done; }
        if (actual != size || !app_profile_decode(proc_profile_bytes, size, &next)) {
            r = FS_CORRUPT;
            goto done;
        }
        p->environment = next;
        result = 0;
        goto done;
    }
    r = vfs_prepare_in(process_root(p), p->cwd, requested, path);
    if (r != FS_OK) { goto done; }
    if (!proc_unveil_allows(p, path, UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE)) { /* task 577 */
        result = UOS_EACCES;
        goto done;
    }
    const char *prefix = "/data/";
    unsigned i = 0;
    while (prefix[i] && prefix[i] == path[i]) { ++i; }
    if (prefix[i] || !path[i]) {
        r = FS_CROSS_DEVICE;
        goto done;
    }
    if (!app_profile_encode(&p->environment, proc_profile_bytes, sizeof(proc_profile_bytes), &actual)) {
        r = FS_CORRUPT;
        goto done;
    }
    r = vfs_write(path, proc_profile_bytes, actual);
    if (r == FS_OK) { r = vfs_data_sync(); }
    if (r != FS_OK) { goto done; }
    /* The existing data snapshot publishes all profile bytes in one commit.
     * Verify the whole readback; kernel filesystem work never yields. */
    r = vfs_file_size(path, &size);
    if (r != FS_OK) { goto done; }
    if (size != actual) {
        r = FS_IO;
        goto done;
    }
    for (uint32_t at = 0; at < size;) {
        unsigned char block[512];
        size_t count = 0, wanted = size - at;
        if (wanted > sizeof(block)) { wanted = sizeof(block); }
        r = vfs_read(path, at, block, wanted, &count);
        bool equal = r == FS_OK && count == wanted;
        for (size_t j = 0; equal && j < count; ++j) {
            if (block[j] != proc_profile_bytes[at + j]) { equal = false; }
        }
        proc_zero(block, sizeof(block));
        if (!equal) {
            if (r == FS_OK) { r = FS_IO; }
            goto done;
        }
        at += (uint32_t)count;
    }
    result = 0;
done:
    if (handle) { (void)kfile_close(p->owner, handle); }
    proc_zero(proc_profile_bytes, sizeof(proc_profile_bytes));
    proc_zero(&next, sizeof(next));
    if (!result) { return 0; }
    switch (r) {
        case FS_NOT_FOUND: return UOS_ENOENT;
        case FS_BUSY: return UOS_EBUSY;
        case FS_READ_ONLY: return UOS_EROFS;
        case FS_CROSS_DEVICE: return UOS_EXDEV;
        case FS_IS_DIR: return UOS_EISDIR;
        default: return UOS_ERROR;
    }
}

/* Resource limits and CPU times (task 551). */
static int64_t limit_call(struct process *p, uint64_t action, uint64_t address, uint64_t bytes)
{
    struct process *space = proc_address_space(p);
    if (action == UOS_CGROUP_TIMES) {
        /* Ticks sample the whole time the process was current, its system
         * calls included, so user time is the ticks minus system time. */
        uint64_t hz = timer_frequency(), total = p->user_ticks * 10000;
        uint64_t system = hz ? proc_ticks_us(p->system_ticks, hz) : 0;
        if (system > total) { total = system; }
        struct uos_cpu_times times = {total - system, system};
        if (bytes != sizeof(times) || !proc_user_range(p, address, sizeof(times), true)) { return UOS_EFAULT; }
        proc_user_copy(p, address, &times, sizeof(times), true);
        return 0;
    }
    struct uos_rlimit limit;
    if (bytes != sizeof(limit) || !proc_user_range(p, address, sizeof(limit), action == UOS_CGROUP_RLIMIT_GET)) {
        return UOS_EFAULT;
    }
    proc_user_copy(p, address, &limit, sizeof(limit), false);
    if (limit.resource >= UOS_RLIMIT_COUNT) { return UOS_ERROR; }
    uint64_t *current = &space->limits[nospec_index(limit.resource, UOS_RLIMIT_COUNT)];
    if (action == UOS_CGROUP_RLIMIT_GET) {
        limit.value = *current;
        proc_user_copy(p, address, &limit, sizeof(limit), true);
        return 0;
    }
    bool lowering = limit.value && (!*current || limit.value <= *current);
    if (!lowering && space->uid) { return UOS_EACCES; }
    if (limit.resource == UOS_RLIMIT_NOFILE && limit.value > UOS_NUMBERED_FD_MAX) { return UOS_ERROR; }
    *current = limit.value;
    return 0;
}

/* Task 583: read or change one control of the caller's own group. */
static int64_t group_control(struct process *p, struct resource_group *g, bool set, uint64_t address, uint64_t bytes)
{
    struct uos_cgroup_control c;
    if (!g) { return UOS_ENOENT; }
    if (bytes != sizeof(c)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, sizeof(c), set ? false : true)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &c, sizeof(c), false);
    if (c.reserved || !c.control || c.control >= UOS_CG_CONTROLS) { return UOS_ERROR; }
    unsigned *field = c.control == UOS_CG_CPU_WEIGHT ? &g->cpu_weight
        : c.control == UOS_CG_MEMORY_MAX             ? &g->memory.limit
        : c.control == UOS_CG_MEMORY_HIGH            ? &g->memory_high
        : c.control == UOS_CG_PIDS_MAX               ? &g->pids_max
        : c.control == UOS_CG_IO_WEIGHT              ? &g->io_weight
                                                     : NULL;
    if (!set) {
        c.value = field                              ? *field
            : c.control == UOS_CG_PIDS_CURRENT       ? g->pids
            : c.control == UOS_CG_MEMORY_CURRENT     ? g->memory.used
            : c.control == UOS_CG_MEMORY_HIGH_EVENTS ? g->high_events
            : c.control == UOS_CG_PIDS_REFUSALS      ? g->pids_refused
                                                     : g->io_completed;
        if (!proc_user_range(p, address, sizeof(c), true)) { return UOS_EFAULT; }
        proc_user_copy(p, address, &c, sizeof(c), true);
        return 0;
    }
    if (!field) { return UOS_EACCES; }
    bool weight = c.control == UOS_CG_CPU_WEIGHT || c.control == UOS_CG_IO_WEIGHT;
    if (weight ? !c.value || c.value > 10000 : c.value > UINT32_MAX) { return UOS_ERROR; }
    if (c.control == UOS_CG_MEMORY_MAX && (!c.value || c.value < g->memory.used)) { return UOS_EBUSY; }
    /* Raising needs EUID 0; zero means none for memory.high and pids.max. */
    bool raises =
        weight || c.control == UOS_CG_MEMORY_MAX ? c.value > *field : !c.value || (*field && c.value > *field);
    if (raises && p->uid) { return UOS_EACCES; }
    *field = (unsigned)c.value;
    if (c.control == UOS_CG_MEMORY_MAX) { g->limits.pages = (uint32_t)c.value; }
    return 0;
}

static int64_t group_call(struct process *p, uint64_t action, uint64_t address, uint64_t bytes)
{
    if (action >= UOS_CGROUP_RLIMIT_GET && action <= UOS_CGROUP_TIMES) { return limit_call(p, action, address, bytes); }
    struct resource_group *group = p->group;
    if (action == UOS_CGROUP_SET || action == UOS_CGROUP_GET) {
        return group_control(p, group, action == UOS_CGROUP_SET, address, bytes);
    }
    if (action == UOS_CGROUP_PRESSURE_INFO || action == UOS_CGROUP_WRITEBACK_INFO) {
        if (!group) { return UOS_ENOENT; }
        struct uos_cgroup_writeback_info writeback;
        bool pressure = action == UOS_CGROUP_PRESSURE_INFO;
        size_t size = pressure ? sizeof(group->pressure) : sizeof(writeback);
        if (bytes != size) { return UOS_ERROR; }
        if (!proc_user_range(p, address, size, true)) { return UOS_EFAULT; }
        if (pressure) {
            proc_user_copy(p, address, &group->pressure, size, true);
        } else {
            proc_group_writeback_info(group, &writeback);
            proc_user_copy(p, address, &writeback, size, true);
        }
        return 0;
    }
    if (action == UOS_CGROUP_VM_INFO) {
        struct uos_cgroup_vm_info info;
        if (!group) { return UOS_ENOENT; }
        if (bytes != sizeof(info)) { return UOS_ERROR; }
        if (!proc_user_range(p, address, sizeof(info), true)) { return UOS_EFAULT; }
        proc_group_vm_info(group, &info);
        proc_user_copy(p, address, &info, sizeof(info), true);
        return 0;
    }
    if (action == UOS_CGROUP_CANCEL_IO) {
        if (!group) { return UOS_ENOENT; }
        return proc_cancel_group_io(group);
    }
    if (action == UOS_CGROUP_IO_INFO) {
        if (!group) { return UOS_ENOENT; }
        if (bytes != sizeof(group->io)) { return UOS_ERROR; }
        if (!proc_user_range(p, address, sizeof(group->io), true)) { return UOS_EFAULT; }
        proc_user_copy(p, address, &group->io, sizeof(group->io), true);
        return 0;
    }
    if (action == UOS_CGROUP_INFO) {
        if (!group) { return UOS_ENOENT; }
        struct uos_cgroup_info info;
        if (bytes != sizeof(info)) { return UOS_ERROR; }
        if (!proc_user_range(p, address, sizeof(info), true)) { return UOS_EFAULT; }
        proc_group_advance(group, timer_ticks());
        uint64_t hz = timer_frequency();
        info = (struct uos_cgroup_info){
            .limits = group->limits,
            .pages = group->memory.used,
            .peak_pages = group->memory.peak,
            .depth = group->depth,
            .cpu_us = proc_ticks_us(group->proc_total, hz),
            .period_cpu_us = proc_ticks_us(group->used, hz),
            .throttled_periods = group->throttled,
            .memory_refusals = group->memory.refused};
        proc_user_copy(p, address, &info, sizeof(info), true);
        return 0;
    }
    struct uos_cgroup_limits limits;
    if (action != UOS_CGROUP_CREATE || bytes != sizeof(limits)) { return UOS_ERROR; }
    if (p->slot >= SERVICE_SLOT_BASE || proc_has_children() || (group && group->depth == 8)) { return UOS_EBUSY; }
    if (!proc_user_range(p, address, sizeof(limits), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &limits, sizeof(limits), false);
    if (limits.reserved || !limits.pages || limits.pages < p->page_charge || limits.period_us > 1000000 ||
        limits.quota_us < 1000 || limits.quota_us > (uint64_t)limits.period_us * RUN_QUEUE_CPUS) {
        return UOS_ERROR;
    }
    uint64_t hz = timer_frequency();
    uint64_t quota = proc_timer_deadline_ticks(limits.quota_us, hz),
             period = proc_timer_deadline_ticks(limits.period_us, hz);
    if (!quota || !period) { return UOS_ERROR; }
    struct resource_group *child = kmalloc(sizeof(*child));
    if (!child) { return UOS_ENOMEM; }
    *child = (struct resource_group){
        .parent = group,
        .memory = {limits.pages, p->page_charge, p->page_charge, 0},
        .limits = limits,
        .period = period,
        .quota = quota,
        .start = timer_ticks(),
        .refs = 1,
        .depth = group ? group->depth + 1 : 1,
        .cpu_weight = 100,
        .io_weight = 100,
        .pids = 1};
    p->group = child;
    return 0;
}

int64_t syscall_process(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_PROCESSES:
        case UOS_SYS_CHILD_POLL:
        case UOS_SYS_CHILD_CANCEL:
        case UOS_SYS_CHILD_FAULT:
        case UOS_SYS_CHILD_CORE: return process_control(p, f);
        case UOS_SYS_SCHED_GET:
        case UOS_SYS_SCHED_SET: return proc_scheduling_call(p, f);
        case UOS_SYS_SCHED_CONTROL: return proc_cpu_sched_control(p, f);
        case UOS_SYS_CGROUP: return group_call(p, a, b, c);
        case UOS_SYS_ENV_PROFILE: return profile_call(p, f);
        case UOS_SYS_ENV_GET:
        case UOS_SYS_ENV_SET:
        case UOS_SYS_ENV_UNSET:
        case UOS_SYS_ENV_ENTRY: return environment_call(p, f);
        case UOS_SYS_ARG:
            if (a >= p->args.count) { return UOS_ERROR; }
            return proc_string_out(p, b, c, p->args.bytes + p->args.offset[a]);
        case UOS_SYS_GETCWD: return proc_string_out(p, a, b, proc_visible_cwd(p));
        case UOS_SYS_SYSTEM_STATS: {
            if (c != UOS_STATS_ABI_CAPS) { return proc_system_stats(p, a, b); }
            char text[SDK_CAPS_TEXT_MAX];
            size_t bytes = sdk_abi_report(text, vfs_data_v7());
            if (b <= bytes) { return UOS_ENOSPC; }
            if (!proc_user_range(p, a, bytes + 1, true)) { return UOS_EFAULT; }
            proc_user_copy(p, a, text, bytes + 1, true);
            return (int64_t)bytes;
        }
        case UOS_SYS_PROCESS_EVENTS: return proc_pid_namespace(p) ? UOS_EACCES : proc_events_call(p, a, b, c);
        default: return UOS_ERROR;
    }
}
