#include "process_internal.h"
#include "accounts.h"

static void service_disable(struct supervised_service *s);
static struct {
    char name[SERVICE_NAME_MAX + 1];
    bool pending, restart;
    const char *result;
} desktop_service;

static struct supervised_service *service_find(const char *name)
{
    for (struct supervised_service *s = proc_services; s; s = s->next) {
        const char *a = s->name, *b = name;
        while (*a && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == *b) { return s; }
    }
    return NULL;
}

bool process_service_uses_path(const char *path)
{
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        const char *program = s->task ? s->task->path : s->args.bytes;
        if (*program && proc_ancestor(path, program)) { return true; }
    }
    return false;
}

bool process_service_configured(const char *name) { return service_find(name) != NULL; }

static bool service_dependency_live(const char *name)
{
    if (!name || !*name) { return true; }
    const struct supervised_service *s = service_find(name);
    return s && s->enabled && proc_live(s->task);
}

static void service_return_pages(struct supervised_service *s, uint64_t physical)
{
    if (!page_free_run(physical, PROCESS_CONTEXT_PAGES)) { s->cleanup_failed = true; }
}

static void service_release(struct supervised_service *s, bool published)
{
    struct process *p = s->task;
    struct uos_process_event event = proc_describe_event(p, UOS_PROCESS_EVENT_REAP);
    bool clean = proc_release(p);
    proc_group_leave(p->group);
    proc_unveil_release(p);
    arch_kernel_stack_free(p->kstack_top);
    s->task = NULL;
    proc_zero(p, PROCESS_CONTEXT_PAGES * PAGE_SIZE);
    clean = page_free_run((uintptr_t)p, PROCESS_CONTEXT_PAGES) && clean;
    if (!clean) {
        s->cleanup_failed = true;
        event.flags = UOS_PROCESS_EVENT_CLEANUP_FAILED;
    }
    if (published) { process_event_append(0, event); }
}

static bool service_load(struct supervised_service *s)
{
    if (s->uid && !accounts_uid_enabled(s->uid)) { goto failed; }
    char sandbox[RAMFS_PATH_MAX];
    bool directory;
    if (s->sandbox_root[0] &&
        (vfs_resolve("/", s->sandbox_root, sandbox, &directory) != FS_OK || !directory ||
         proc_length(sandbox) != proc_length(s->sandbox_root) ||
         !net_equal((const uint8_t *)sandbox, (const uint8_t *)s->sandbox_root, proc_length(sandbox)))) {
        goto failed;
    }
    uint64_t physical;
    if (!page_alloc_run(PROCESS_CONTEXT_PAGES, &physical)) { goto failed; }
    if (!mmu_dma_buffer(physical, PROCESS_CONTEXT_PAGES * PAGE_SIZE)) {
        service_return_pages(s, physical);
        goto failed;
    }
    s->task = (struct process *)(uintptr_t)physical;
    proc_zero(s->task, PROCESS_CONTEXT_PAGES * PAGE_SIZE);
    s->task->slot = SERVICE_SLOT_BASE + s->slot;
    s->task->last_cpu = RUN_QUEUE_CPUS;
    s->task->page_limit = s->page_limit;
    s->task->descriptor_limit = s->descriptors;
    if (s->cpu_quota_ms) {
        uint64_t hz = timer_frequency();
        struct resource_group *group = kcalloc(1, sizeof(*group));
        if (!group) {
            service_release(s, false);
            goto failed;
        }
        *group = (struct resource_group){
            .limits = {s->page_limit, s->cpu_quota_ms * 1000, s->cpu_period_ms * 1000, 0},
            .memory = {.limit = s->page_limit},
            .period = proc_timer_deadline_ticks(s->cpu_period_ms * 1000, hz),
            .quota = proc_timer_deadline_ticks(s->cpu_quota_ms * 1000, hz),
            .start = timer_ticks(),
            .refs = 1,
            .depth = 1};
        s->task->group = group;
    }
    bool loaded = proc_load(s->task, s->args.bytes, s->cwd, &s->args, NULL) == 0;
    proc_zero(process_io.elf, sizeof(process_io.elf));
    if (loaded) {
        s->task->permissions = s->permissions;
        s->task->listen_binding = s->binding;
        s->task->uid = s->uid;
        s->task->gid = s->gid;
        if (s->uid) { s->task->file_mask = 077; }
        if (s->sandbox_root[0]) {
            struct process_namespaces *ns = &s->task->namespaces;
            ns->mount = ns->network = ns->ipc = s->task->owner;
            ns->signed_sandbox = true;
            proc_assign_namespace_pids(s->task, true);
            proc_copy(ns->root, sandbox, proc_length(sandbox) + 1);
            proc_copy(s->task->cwd, sandbox, proc_length(sandbox) + 1);
            proc_copy(ns->sandbox_peer, s->sandbox_peer, sizeof(ns->sandbox_peer));
            ns->sandbox_interface = s->sandbox_interface;
            ns->sandbox_port = s->sandbox_port;
        }
        if (s->budget) { s->task->deadline = timer_ticks() + s->budget; }
        proc_set_status(s->task, READY);
        ++s->launches;
        proc_record_event(s->task, UOS_PROCESS_EVENT_START, 0);
        mmu_publish_user_code();
        return true;
    }
    service_release(s, false);
failed:
    s->last = (struct uos_fault_info){.reason = UOS_STOP_KERNEL, .code = 126};
    return false;
}

static void service_collect(struct supervised_service *s)
{
    s->last = proc_stop_info(s->task);
    service_release(s, true);
}

static void service_stop_dependents(const struct supervised_service *s, bool wait)
{
    for (struct supervised_service *next = proc_services; next; next = next->next) {
        if (!next->enabled || next == s) { continue; }
        const struct supervised_service *parent = next;
        for (unsigned depth = 0; depth < proc_service_extent && parent && parent->dependency[0]; ++depth) {
            parent = service_find(parent->dependency);
            if (parent != s) { continue; }
            next->enabled = wait;
            next->dependency_wait = wait;
            if (proc_live(next->task)) { proc_stop_process(next->task, CANCELLED, 143, UOS_SIGTERM); }
            if (next->task) { service_collect(next); }
            break;
        }
    }
}

static void service_disable(struct supervised_service *s)
{
    s->enabled = false;
    s->dependency_wait = false;
    s->next_run = 0;
    service_stop_dependents(s, false);
    if (s->task) {
        if (proc_live(s->task)) { proc_stop_process(s->task, CANCELLED, 143, UOS_SIGTERM); }
        service_collect(s);
    }
}

static bool service_restart(struct supervised_service *s)
{
    service_disable(s);
    if (s->uid && !accounts_uid_enabled(s->uid)) { return false; }
    if (!s->cleanup_failed) {
        s->retries_left = s->retry_limit;
        ++s->restarts;
        proc_service_tick = UINT64_MAX;
        if (s->interval) {
            s->next_run = timer_ticks();
            s->enabled = true;
        } else {
            s->enabled = service_load(s);
        }
    }
    return s->enabled;
}

unsigned process_revoke_uid(unsigned uid)
{
    if (!uid) { return 0; }
    uint64_t flags = irq_save();
    proc_kernel_root = arch_address_space_current();
    unsigned revoked = 0;
    for (struct supervised_service *s = proc_services; s; s = s->next) {
        if (s->uid == uid) {
            revoked += proc_live(s->task);
            service_disable(s);
        }
    }
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (proc_live(p) && proc_address_space(p)->uid == uid) {
            proc_stop_process(p, CANCELLED, 143, UOS_SIGTERM);
            ++revoked;
        }
    }
    irq_restore(flags);
    return revoked;
}

static void scheduled_service(struct supervised_service *s, uint64_t now)
{
    if (proc_live(s->task)) { return; }
    if (s->task) { service_collect(s); }
    if (!irq_timer_running() || s->cleanup_failed) {
        service_disable(s);
        return;
    }
    if ((int64_t)(now - s->next_run) < 0) { return; }
    /* A missed interval does not generate a burst of overdue jobs. */
    s->next_run = now + s->interval;
    (void)service_load(s);
}

void proc_service_refresh(uint64_t now)
{
    if (desktop_service.pending) {
        struct supervised_service *s = service_find(desktop_service.name);
        desktop_service.result = "Service unavailable";
        if (s && desktop_service.restart) {
            bool ok = irq_timer_running() && !s->cleanup_failed && service_dependency_live(s->dependency) &&
                service_restart(s);
            desktop_service.result = ok ? "Service restarted" : "Restart refused";
        } else if (s) {
            service_disable(s);
            desktop_service.result = "Service stopped";
        }
        desktop_service.pending = false;
    }
    for (struct supervised_service *s = proc_services; s; s = s->next) {
        if (!s->enabled) { continue; }
        if (s->interval) {
            scheduled_service(s, now);
            continue;
        }
        if (s->roll_state == 1) {
            if (proc_live(s->task) &&
                tcp_publish_listener(
                    proc_numbered_owner(s->task->owner), s->roll_owner, (uint16_t)s->roll_port,
                    proc_ticks_ms(now, timer_frequency()))) {
                s->roll_state = 2;
            } else if (!proc_live(s->task) || (int64_t)(now - s->roll_deadline) >= 0) {
                s->roll_state = 3;
                service_disable(s);
                continue;
            }
        }
        if (!irq_timer_running()) {
            if (proc_live(s->task)) { proc_stop_process(s->task, FAULTED, 126, 0); }
            if (s->task) { service_collect(s); }
            s->enabled = false;
            continue;
        }
        if (!service_dependency_live(s->dependency)) {
            const struct supervised_service *parent = service_find(s->dependency);
            if (!parent || !parent->enabled) { service_disable(s); }
            continue;
        }
        if (s->dependency_wait) {
            s->dependency_wait = false;
            if (!s->cleanup_failed && service_load(s)) {
                ++s->restarts;
            } else {
                service_disable(s);
            }
            continue;
        }
        if (proc_live(s->task)) { continue; }
        if (s->task) {
            service_collect(s);
            service_stop_dependents(s, s->last.code && s->retries_left && !s->cleanup_failed);
            s->retry_at = proc_wait_until(250);
        }
        if (!s->last.code || !s->retries_left || s->cleanup_failed) {
            s->enabled = false;
            continue;
        }
        if ((int64_t)(now - s->retry_at) >= 0) {
            --s->retries_left;
            ++s->restarts;
            if (!service_load(s)) { service_disable(s); }
        }
    }
}

static bool service_lock(uint64_t *flags)
{
    if (proc_running || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running()) { return false; }
    *flags = irq_save();
    if (ARCH_IRQ_MASKED(*flags)) {
        irq_restore(*flags);
        return false;
    }
    proc_kernel_root = arch_address_space_current();
    return true;
}

bool process_service_start_limited(
    const struct app_args *args, const char *name, const char *dependency, const struct process_service_limits *limits)
{
    if (!name) { name = "default"; }
    size_t bytes = proc_length(name);
    if (!app_args_valid(args) || !bytes || bytes > SERVICE_NAME_MAX || !limits ||
        limits->permissions > UOS_POLICY_ALL || limits->bind_port > 65535 ||
        (limits->bind_port && !(limits->permissions & UOS_ALLOW_NETWORK)) ||
        limits->descriptors > UOS_NUMBERED_FD_MAX || limits->cpu_period_ms > 1000 ||
        (!!limits->cpu_quota_ms != !!limits->cpu_period_ms) || limits->cpu_quota_ms > limits->cpu_period_ms ||
        (limits->cpu_quota_ms && !timer_frequency()) ||
        (limits->interval_seconds &&
         (dependency || !limits->budget_seconds || limits->budget_seconds > limits->interval_seconds ||
          limits->interval_seconds > 86400)) ||
        !service_dependency_live(dependency)) {
        return false;
    }
    for (size_t i = 0; i < bytes; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) { return false; }
    }
    struct supervised_service *s = service_find(name);
    if (s && (s->enabled || s->cleanup_failed)) { return false; }
    bool existing = s != NULL;
    unsigned vacant = 0;
    if (!s) {
        for (struct supervised_service *slot = proc_services; slot && slot->slot == vacant; slot = slot->next) {
            if (!s && !slot->enabled && !slot->cleanup_failed && !slot->task) { s = slot; }
            ++vacant;
        }
    }
    bool create = !existing && vacant < SERVICE_SLOT_BASE - 1 && (!proc_service_limit || vacant < proc_service_limit);
    uint64_t flags;
    if ((!s && !create) || !service_lock(&flags)) { return false; }
    if (create) {
        unsigned charge = 0;
        if (!page_budget_resize(&proc_service_budget, &charge, SERVICE_RECORD_PAGES)) {
            console_write("Service configuration refused: page budget exhausted.\n");
            irq_restore(flags);
            return false;
        }
        s = kmalloc(sizeof(*s));
        if (!s) {
            (void)page_budget_resize(&proc_service_budget, &charge, 0);
            irq_restore(flags);
            return false;
        }
        struct supervised_service **link = proc_service_link(vacant);
        s->next = *link;
        s->slot = vacant;
        *link = s;
        if (vacant >= proc_service_extent) { proc_service_extent = vacant + 1; }
    }
    struct supervised_service *next = s->next;
    unsigned slot = s->slot;
    proc_zero(s, sizeof(*s));
    s->next = next;
    s->slot = slot;
    s->args = *args;
    const char *cwd = filesystem_cwd();
    proc_copy(s->cwd, cwd, proc_length(cwd) + 1);
    proc_copy(s->name, name, bytes + 1);
    if (dependency) { proc_copy(s->dependency, dependency, proc_length(dependency) + 1); }
    s->retry_limit = limits->custom_retries ? limits->retries : SERVICE_DEFAULT_RETRIES;
    s->retries_left = s->retry_limit;
    s->permissions = limits->permissions;
    s->binding = limits->binding;
    s->uid = limits->uid;
    s->gid = limits->gid;
    s->page_limit = limits->pages;
    s->critical = limits->critical;
    s->bind_port = limits->bind_port;
    s->cpu_quota_ms = limits->cpu_quota_ms;
    s->cpu_period_ms = limits->cpu_period_ms;
    s->descriptors = limits->descriptors;
    proc_copy(s->sandbox_root, limits->sandbox_root, sizeof(s->sandbox_root));
    proc_copy(s->sandbox_peer, limits->sandbox_peer, sizeof(s->sandbox_peer));
    s->sandbox_interface = limits->sandbox_interface;
    s->sandbox_port = limits->sandbox_port;
    proc_service_tick = UINT64_MAX;
    if (limits->interval_seconds) {
        uint64_t hz = timer_frequency();
        s->interval = hz * limits->interval_seconds;
        s->budget = hz * limits->budget_seconds;
        s->next_run = timer_ticks();
        s->enabled = true;
    } else {
        s->enabled = service_load(s);
    }
    irq_restore(flags);
    return s->enabled;
}

bool process_service_start(const struct app_args *args, const char *name, const char *dependency, unsigned permissions)
{
    const struct process_service_limits limits = {.permissions = permissions};
    return process_service_start_limited(args, name, dependency, &limits);
}

const struct tcp_binding *proc_service_binding(const struct process *p)
{ return p->listen_binding.family ? &p->listen_binding : NULL; }

bool proc_sandbox_tcp(const struct process *p, const struct uos_tcp_peer *peer)
{
    const struct process_namespaces *ns = &p->namespaces;
    if (!ns->signed_sandbox) { return true; }
    enum net_link_id interface;
    return ns->sandbox_port && peer->port == ns->sandbox_port && net_equal(peer->ipv4, ns->sandbox_peer, 4) &&
        tcp_route4(peer->ipv4, &interface, NULL, NULL) && interface == ns->sandbox_interface;
}

int64_t
proc_service_listen(struct process *p, uint64_t owner, unsigned port, bool v6, unsigned connections, unsigned bytes)
{
    proc_secmon(p, SECMON_NET, 0, SECMON_LISTEN, port, NULL); /* task 597 */
    if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
    proc_address_space(p)->net_server = true;
    uint64_t predecessor = 0;
    if (p->slot >= SERVICE_SLOT_BASE) {
        for (const struct supervised_service *s = proc_services; s; s = s->next) {
            if (s->task != p) { continue; }
            if (s->bind_port && port != s->bind_port) {
                audit_record(UOS_AUDIT_SERVICE, process_pid(p), p->uid, (UINT64_C(1) << 32) | port);
                return UOS_EACCES;
            }
            if (s->roll_state != 1) { break; }
            if (v6 || owner != proc_numbered_owner(p->owner) || port != s->roll_port) { return UOS_EACCES; }
            predecessor = s->roll_owner;
            break;
        }
    }
    return tcp_listen_bound(owner, (uint16_t)port, v6, connections, bytes, predecessor, proc_service_binding(p));
}

bool process_service_roll(const char *old, const char *candidate, unsigned port, const struct app_args *args)
{
    const struct supervised_service *s = service_find(old);
    if (!s || s->sandbox_root[0] || s->interval || !s->enabled || !proc_live(s->task) || !port || port > 65535) {
        return false;
    }
    const struct process_service_limits limits = {
        .uid = s->uid,
        .gid = s->gid,
        .pages = s->page_limit,
        .cpu_quota_ms = s->cpu_quota_ms,
        .cpu_period_ms = s->cpu_period_ms,
        .descriptors = s->descriptors,
        .retries = s->retry_limit,
        .custom_retries = true,
        .permissions = s->permissions,
        .binding = s->binding,
        .bind_port = s->bind_port};
    const uint64_t owner = proc_numbered_owner(s->task->owner);
    if (!process_service_start_limited(args, candidate, s->dependency, &limits)) { return false; }
    struct supervised_service *next = service_find(candidate);
    next->roll_owner = owner;
    next->roll_port = port;
    next->roll_deadline = proc_wait_until(2000);
    next->roll_state = 1;
    return true;
}

bool process_service_restart(const char *name)
{
    struct supervised_service *s = service_find(name ? name : "default");
    uint64_t flags;
    if (!s || s->cleanup_failed || !service_dependency_live(s->dependency) || !service_lock(&flags)) { return false; }
    bool ok = service_restart(s);
    irq_restore(flags);
    return ok;
}

const char *process_desktop_service_request(unsigned vt, const char *name, bool restart)
{
    unsigned uid = process_desktop_uid(vt);
    if (uid) {
        audit_record(UOS_AUDIT_SERVICE, 0, uid, (UINT64_C(2) << 32) | restart);
        return "Administrator required";
    }
    if (desktop_service.pending) { return "Service action already queued"; }
    if (!service_find(name)) { return "Service unavailable"; }
    proc_copy(desktop_service.name, name, proc_length(name) + 1);
    desktop_service.restart = restart;
    desktop_service.result = NULL;
    desktop_service.pending = true;
    return NULL;
}

const char *process_desktop_service_result(void)
{
    const char *result = desktop_service.result;
    desktop_service.result = NULL;
    return result;
}

unsigned process_desktop_services(char names[][SERVICE_NAME_MAX + 1], bool *enabled, unsigned capacity)
{
    unsigned n = 0;
    for (const struct supervised_service *s = proc_services; s && n < capacity; s = s->next) {
        proc_copy(names[n], s->name, proc_length(s->name) + 1);
        enabled[n++] = s->enabled;
    }
    return n;
}

void process_service_stop(const char *name)
{
    struct supervised_service *s = service_find(name ? name : "default");
    if (s) {
        uint64_t flags = irq_save();
        service_disable(s);
        irq_restore(flags);
    }
}

bool process_service_forget(const char *name)
{
    struct supervised_service *s = service_find(name ? name : "default");
    if (proc_running || !s || s->enabled || s->task || s->cleanup_failed) { return false; }
    uint64_t flags = irq_save();
    *proc_service_link(s->slot) = s->next;
    if (s->slot + 1 == proc_service_extent) {
        proc_service_extent = 0;
        for (const struct supervised_service *row = proc_services; row; row = row->next) {
            proc_service_extent = row->slot + 1;
        }
    }
    bool clean = kfree(s);
    unsigned charge = SERVICE_RECORD_PAGES;
    if (clean) { clean = page_budget_resize(&proc_service_budget, &charge, 0); }
    irq_restore(flags);
    return clean;
}

static void service_print(const struct supervised_service *s, bool named)
{
    console_write("Service");
    if (named) {
        console_write(" name=");
        console_write(s->name);
        console_write(" depends=");
        console_write(s->dependency[0] ? s->dependency : "-");
    }
    const struct process *p = s->task;
    console_write(" enabled=");
    console_write(s->enabled ? "yes" : "no");
    console_write(" active=");
    console_write(proc_live(p) ? "yes" : "no");
    console_write(" launches=");
    console_u64(s->launches);
    console_write(" restarts=");
    console_u64(s->restarts);
    console_write(" last_reason=");
    console_u64(s->last.reason);
    console_write(" last_code=");
    console_u64(s->last.code);
    console_write(" cleanup=");
    console_write(s->cleanup_failed ? "failed" : "ok");
    if (proc_live(p)) {
        console_write(" pid=");
        console_u64(process_pid(p));
        console_write(" path=");
        console_write(p->path);
    }
    if (s->last.reason == UOS_STOP_FAULT) {
        console_write(" ESR=");
        console_hex(s->last.esr);
        console_write(" PC=");
        console_hex(s->last.pc);
        if (s->last.flags & UOS_FAULT_FAR_VALID) {
            console_write(" FAR=");
            console_hex(s->last.far);
        }
    }
    if (named || s->permissions != UOS_POLICY_ALL) {
        console_write(" permissions=");
        console_u64(s->permissions);
    }
    if (s->roll_state) {
        console_write(" rollout=");
        console_write(s->roll_state == 1 ? "pending" : s->roll_state == 2 ? "published" : "failed");
    }
    console_write(" retry_budget=");
    console_u64(s->retry_limit);
    console_write(" retries_left=");
    console_u64(s->retries_left);
    if (s->interval) {
        console_write(" interval_seconds=");
        console_u64(s->interval / timer_frequency());
        console_write(" budget_seconds=");
        console_u64(s->budget / timer_frequency());
    }
    if (s->page_limit || s->descriptors || s->cpu_quota_ms) {
        console_write(" max_processes=1 max_pages=");
        console_u64(s->page_limit);
        console_write(" max_descriptors=");
        console_u64(s->descriptors);
        console_write(" cpu_quota_ms=");
        console_u64(s->cpu_quota_ms);
        console_write(" cpu_period_ms=");
        console_u64(s->cpu_period_ms);
        console_write(" charged_pages=");
        console_u64(p ? p->page_charge : 0);
        console_write(" open_descriptors=");
        console_u64(p ? proc_descriptor_count(p) : 0);
        if (p && p->group) {
            console_write(" cpu_used_us=");
            console_u64(proc_ticks_us(p->group->proc_total, timer_frequency()));
            console_write(" throttled=");
            console_u64(p->group->throttled);
        }
    }
    console_write("\n");
}

void process_service_info(const char *name)
{
    const struct supervised_service *s = service_find(name ? name : "default");
    if (s) {
        service_print(s, name != NULL);
    } else if (name) {
        console_write("No such service.\n");
    } else {
        console_write("Service enabled=no active=no launches=0 restarts=0 last_reason=0 last_code=0 cleanup=ok\n");
    }
}

void process_service_list(void)
{
    for (const struct supervised_service *s = proc_services; s; s = s->next) { service_print(s, true); }
    if (!proc_services) { console_write("No configured services.\n"); }
}

void process_service_matrix(void)
{
    console_write("Service privilege matrix v1\n");
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        console_write(s->name);
        console_write(" uid=");
        console_u64(s->uid);
        console_write(" gid=");
        console_u64(s->gid);
        console_write(" permissions=");
        console_u64(s->permissions);
        console_write(" tcp_bind=");
        console_u64(s->bind_port);
        console_write(" interface=");
        console_u64(s->binding.family ? s->binding.interface : 0);
        console_write(" family=");
        console_u64(s->binding.family);
        console_write(" umask=");
        console_write(s->uid ? "077\n" : "000\n");
    }
}

struct service_summary process_service_summary(void)
{
    struct service_summary summary = {0};
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        ++summary.configured;
        summary.active += proc_live(s->task);
        summary.failed += s->last.code != 0;
        summary.scheduled += s->interval != 0;
        summary.restricted += s->uid != 0 || s->permissions != UOS_POLICY_ALL || s->bind_port != 0;
    }
    return summary;
}

/* Tickless monitor idle (task 543): with no service runnable, wait for an
 * interrupt or the next process deadline instead of spinning. */
void process_monitor_idle(void)
{
#ifndef OUROS_TICKLESS
    return; /* Pi images keep the spinning monitor until a Pi 5 capture exists. */
#endif
    if (!irq_timer_running() || proc_compute_pending() || proc_hashes_pending) { return; }
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        if (s->task && proc_live(s->task) && s->task->status == READY && !s->task->suspended_at) { return; }
    }
    uint64_t flags = irq_save();
    if (!ARCH_IRQ_MASKED(flags)) { proc_monitor_wait(flags); }
    irq_restore(flags);
}

void process_service_step(void)
{
    bool enabled = false;
    for (const struct supervised_service *s = proc_services; s; s = s->next) { enabled |= s->enabled; }
    if (!enabled) { return; }
    uint64_t now = timer_ticks();
    if (now == proc_service_tick && irq_timer_running()) { return; }
    proc_service_tick = now;
    uint64_t flags = irq_save();
    proc_service_slice = true;
    proc_refresh();
    unsigned next = proc_next_ready(proc_service_cursor, proc_total, proc_service_extent);
    if (!ARCH_IRQ_MASKED(flags) && next != NO_TASK) {
        unsigned mask, workers = smp_user_workers(&mask);
        proc_cpu_online = 1u | (mask << 1);
        struct process *p = proc_task_at(next);
        unsigned foreground = proc_current;
        proc_current = next;
        proc_running = true;
        proc_service_cursor = (next - SERVICE_SLOT_BASE + 1) % proc_service_extent;
        if (workers) {
            proc_fp_release();
            proc_run_remote(mask, workers, flags);
        } else {
            p->last_cpu = 0;
            p->slice_left = p->quantum_ticks;
            ++p->dispatches;
            if (proc_deliver_signal(p, &p->context)) {
                mmu_switch_context(process_ttbr0(p));
                proc_fp_switch_to(p);
                if (p->group) { proc_group_enter(p); }
                arch_enter_user(&p->context, p->sp, p->thread_pointer, proc_kernel_stack(p));
            } else if (proc_live(p)) {
                proc_stop_process(p, FAULTED, 125, 0);
            }
        }
        proc_current = foreground;
        proc_running = false;
    }
    proc_service_slice = false;
    irq_restore(flags);
}
