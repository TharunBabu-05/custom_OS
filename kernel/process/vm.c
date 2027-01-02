#include "process_internal.h"
#include "page_cache.h"
#include "fault_inject.h"

static bool reclaim_page(struct process *requester, uint64_t address, bool global);

static bool oom_reap(struct process *requester);

static bool vm_fault_in(struct process *p, uint64_t first, uint64_t last);
static unsigned proc_vm_low = 24, proc_vm_high = 32;
static uint64_t proc_vm_pressure_events, proc_vm_evictions;
static bool proc_vm_reclaiming;

static void group_pressure(struct resource_group *g, unsigned kind, unsigned pages)
{
    struct uos_cgroup_pressure_info *info = &g->pressure;
    uint64_t sequence = ++info->sequence;
    info->events[(sequence - 1) % UOS_PRESSURE_HISTORY] =
        (struct uos_pressure_event){sequence, proc_ticks_us(timer_ticks(), timer_frequency()), kind, pages};
    if (kind == UOS_PRESSURE_WATERMARK) {
        ++info->pressure;
    } else if (kind == UOS_PRESSURE_LOCAL) {
        ++info->local_reclaims;
    } else if (kind == UOS_PRESSURE_GLOBAL) {
        info->global_reclaims += pages;
    } else {
        ++info->quota_refusals;
    }
}

static struct page_budget *process_budget(const struct process *p)
{ return p->slot < SERVICE_SLOT_BASE ? &proc_foreground_budget : &proc_service_budget; }

bool proc_resize_charge(struct process *p, unsigned pages)
{
    unsigned old = p->page_charge;
    if (p->page_limit && pages > p->page_limit && pages > old) { return false; }
    for (struct resource_group *g = p->group; g; g = g->parent) {
        if (!page_budget_allows(&g->memory, old, pages)) {
            if (g->memory.refused != UINT64_MAX) { ++g->memory.refused; }
            group_pressure(g, UOS_PRESSURE_QUOTA, pages > old ? pages - old : 0);
            if (p->group != g) { group_pressure(p->group, UOS_PRESSURE_QUOTA, pages > old ? pages - old : 0); }
            return false;
        }
    }
    if (!page_budget_resize(process_budget(p), &p->page_charge, pages)) { return false; }
    for (struct resource_group *g = p->group; g; g = g->parent) {
        unsigned charge = old;
        (void)page_budget_resize(&g->memory, &charge, pages);
    }
    return true;
}

/* Charge resident and swapped mappings so eviction cannot bypass quotas. */
unsigned proc_image_charge(unsigned pages, const struct user_tables *tables, const struct user_vm_space *vm)
{ return PROCESS_CONTEXT_PAGES + pages + 2 + tables->count + vm->resident + vm->swapped + vm->table_pages; }

bool proc_charge_image(struct process *p, unsigned pages, const struct user_tables *tables)
{ return proc_resize_charge(p, proc_image_charge(pages, tables, &p->vm) + p->io_page_charge); }

static bool belongs_to(const struct process *p, const struct resource_group *group)
{
    const struct resource_group *branch = p->group;
    while (branch && branch != group) { branch = branch->parent; }
    return group ? branch != NULL : p->group == NULL;
}

static void table_owner(uint64_t physical, uint64_t *checked, uint64_t *bad)
{
    struct page_frame_info frame;
    if (!physical) { return; }
    ++*checked;
    if (!page_frame_info(physical, &frame) || frame.refs != 1 || frame.kind != PAGE_KIND_TABLE) { ++*bad; }
}

/* Every address space: the foreground task list, then each supervised
 * service's task. Service tasks are not on proc_tasks. */
struct space_walk {
    const struct process *task;
    const struct supervised_service *service;
    bool services;
};

static const struct process *walk_next(struct space_walk *w)
{
    if (!w->services) {
        w->task = w->task ? w->task->next : proc_tasks;
        if (w->task) { return w->task; }
        w->services = true;
    }
    do {
        w->service = w->service ? w->service->next : proc_services;
    } while (w->service && !w->service->task);
    return w->service ? w->service->task : NULL;
}

/* Monitor context: no EL0 round is running while it walks address spaces. */
void process_page_owners(uint64_t *checked, uint64_t *bad)
{
    *checked = *bad = 0;
    struct space_walk walk = {0};
    for (const struct process *p; (p = walk_next(&walk)) != NULL;) {
        if (p->thread_stack || !proc_live(p)) { continue; }
        table_owner(p->tables.root.physical, checked, bad);
        table_owner(p->tables.directory.physical, checked, bad);
        table_owner(p->tables.middle.physical, checked, bad);
        for (unsigned i = 0; i < p->tables.count; ++i) { table_owner(p->tables.leaves[i].page.physical, checked, bad); }
        /* Image, stack and heap pages: each must be a live user frame. */
        for (unsigned i = 0; i < p->map_count; ++i) {
            struct page_frame_info frame;
            if (!page_frame_info(p->maps[i].physical, &frame)) { continue; } /* not managed RAM */
            ++*checked;
            if (!frame.refs || frame.kind != PAGE_KIND_USER) { ++*bad; }
        }
        unsigned mismatched = 0;
        *checked += user_vm_audit_frames(&p->vm, &mismatched);
        *bad += mismatched;
    }
}

static uint64_t owner_audits, owner_faults, owner_pages;
static struct {
    uint64_t audits, spaces, el0_pages, kernel_pages, el0_outside, el0_wx;
} vm_audit;

/* vmaudit (task 537): every live TTBR0 root must map EL0 pages only inside
 * the user range and never writable and executable at once. */
static void audit_spaces(void)
{
    ++vm_audit.audits;
    struct space_walk walk = {0};
    for (const struct process *p; (p = walk_next(&walk)) != NULL;) {
        if (p->thread_stack || !proc_live(p) || !p->tables.root.physical) { continue; }
        struct user_mmu_audit audit;
        user_mmu_audit(p->tables.root.physical, USER_VA_BASE, USER_MMAP_BASE + USER_MMAP_SIZE, &audit);
        ++vm_audit.spaces;
        vm_audit.el0_pages += audit.el0_pages;
        vm_audit.kernel_pages += audit.kernel_pages;
        vm_audit.el0_outside += audit.el0_outside;
        vm_audit.el0_wx += audit.el0_wx;
        if (audit.el0_outside || audit.el0_wx) {
            console_write("VMAUDIT: pid=");
            console_u64(process_pid(p));
            console_write(" el0_outside=");
            console_u64(audit.el0_outside);
            console_write(" el0_wx=");
            console_u64(audit.el0_wx);
            console_write("\n");
        }
    }
}

void process_vm_audit(void)
{
    audit_spaces();
    console_write(vm_audit.el0_outside || vm_audit.el0_wx ? "FAIL: vmaudit audits=" : "PASS: vmaudit audits=");
    console_u64(vm_audit.audits);
    console_write(" spaces=");
    console_u64(vm_audit.spaces);
    console_write(" el0_pages=");
    console_u64(vm_audit.el0_pages);
    console_write(" el0_outside=");
    console_u64(vm_audit.el0_outside);
    console_write(" el0_wx=");
    console_u64(vm_audit.el0_wx);
    console_write(" kernel_pages_in_ttbr0=");
    console_u64(vm_audit.kernel_pages);
    console_write("\n");
}
void proc_debug_page_owners(const char *where)
{
#ifdef OUROS_DEBUG_MEMORY
    /* -DebugMemory: after every fork, every live address space must still
     * map only live user frames from table frames. */
    uint64_t checked, bad;
    process_page_owners(&checked, &bad);
    audit_spaces();
    ++owner_audits;
    owner_pages += checked;
    if (bad) {
        ++owner_faults;
        console_write("PAGEAUDIT: ");
        console_u64(bad);
        console_write(" page owners mismatched after ");
        console_write(where);
        console_write("\n");
    }
#else
    (void)where;
#endif
}

void process_page_owner_stats(uint64_t *audits, uint64_t *faults, uint64_t *pages)
{
    *pages = owner_pages;
    *audits = owner_audits;
    *faults = owner_faults;
}

/* The syscall broker has quiesced every worker before walking address spaces. */
void proc_group_vm_info(const struct resource_group *group, struct uos_cgroup_vm_info *info)
{
    *info = (struct uos_cgroup_vm_info){
        .charged = group->memory.used, .pinned = group->io.pinned_pages, .reclaimed = group->reclaimed};
    for (const struct process *p = proc_tasks; p; p = p->next) {
        if (p->thread_stack || !belongs_to(p, group)) { continue; }
        info->resident += p->vm.resident;
        info->swapped += p->vm.swapped;
        info->unique += user_vm_mark_owned(&p->vm, true) - p->vm.table_pages;
    }
    for (const struct process *p = proc_tasks; p; p = p->next) {
        if (!p->thread_stack && belongs_to(p, group)) { (void)user_vm_mark_owned(&p->vm, false); }
    }
    info->mappings = info->resident + info->swapped;
}

static unsigned available_budget(const struct process *p)
{
    const struct page_budget *budget = process_budget(p);
    unsigned available = page_budget_remaining(budget);
    if (p->page_limit) {
        unsigned remaining = p->page_charge >= p->page_limit ? 0 : p->page_limit - p->page_charge;
        if (remaining < available) { available = remaining; }
    }
    for (const struct resource_group *g = p->group; g; g = g->parent) {
        unsigned remaining = page_budget_remaining(&g->memory);
        if (remaining < available) { available = remaining; }
    }
    return available;
}

bool process_translation(const struct process *p, uint64_t va, struct user_translation *out)
{
    const struct process *space = p->thread_stack ? proc_task_at(p->parent) : p;
    return user_mmap_address(va) ? user_vm_lookup(&space->vm, va, out) : user_mmu_lookup(&space->tables, va, out);
}

const struct legacy_elf *proc_legacy_elf_at(const struct process *p, uint64_t page)
{
    for (const struct legacy_elf *s = p->lazy_elf; s; s = s->next) {
        if (page >= s->segment.vaddr && page - s->segment.vaddr < s->segment.memsz) { return s; }
    }
    return NULL;
}

bool proc_image_executable(const struct process *p, uint64_t address)
{
    const struct legacy_elf *s = proc_legacy_elf_at(p, address & ~(PAGE_SIZE - 1));
    return (s && (s->segment.flags & APP_PF_X)) || user_vm_executable(&p->vm, address);
}

/* For kernel accesses: finish a 2 MiB block that faults zero in parts. */
enum user_vm_fault_result proc_general_fault_whole(struct process *p, uint64_t va, bool write)
{
    enum user_vm_fault_result result;
    do {
        result = proc_general_fault(p, va, write, false);
    } while (result == USER_VM_FAULT_PARTIAL);
    return result;
}

enum user_vm_fault_result proc_general_fault(struct process *p, uint64_t va, bool write, bool reclaim)
{
    struct process *space = proc_address_space(p);
    /* memory.high (task 583): above it, a fault first reclaims a page
     * within the group (with swap on), and the event is counted. THP faults
     * fill 2 MiB blocks, so this does not wait for a new 4 KiB page. */
    if (reclaim && space->group) {
        for (struct resource_group *g = space->group; g; g = g->parent) {
            if (g->memory_high && g->memory.used >= g->memory_high) {
                ++g->high_events;
                group_pressure(g, UOS_PRESSURE_LOCAL, 0);
                if (page_swap_available()) { (void)reclaim_page(space, va, false); }
                break;
            }
        }
    }
    if (reclaim && page_swap_available() && user_vm_new_anon_page(&space->vm, va, write)) {
        uint64_t free = pages_stats().free_pages;
        if (free < proc_vm_low) {
            proc_vm_reclaiming = true;
        } else if (free >= proc_vm_high) {
            proc_vm_reclaiming = false;
        }
        if (proc_vm_reclaiming) {
            ++proc_vm_pressure_events;
            for (struct resource_group *g = space->group; g; g = g->parent) {
                group_pressure(g, UOS_PRESSURE_WATERMARK, 0);
            }
            /* Bound proactive work on this fault. Subsequent faults continue
             * reclaiming while memory stays under the pressure watermark. */
            (void)reclaim_page(space, va, false);
        }
    }
    unsigned budget = available_budget(space);
    enum user_vm_fault_result result =
        user_vm_fault_accounted(&space->vm, user_mmu_directory(&space->tables), space->asid, va, write, budget);
    while (result == USER_VM_FAULT_NO_PAGES && reclaim &&
           (reclaim_page(space, va, false) || reclaim_page(space, va, true))) {
        budget = available_budget(space);
        result =
            user_vm_fault_accounted(&space->vm, user_mmu_directory(&space->tables), space->asid, va, write, budget);
    }
    if (result == USER_VM_FAULT_NO_PAGES && reclaim && oom_reap(p)) {
        budget = available_budget(space);
        result =
            user_vm_fault_accounted(&space->vm, user_mmu_directory(&space->tables), space->asid, va, write, budget);
    }
    if (result == USER_VM_FAULT_QUOTA) {
        bool group_limited = false;
        for (struct resource_group *g = space->group; g; g = g->parent) {
            if (page_budget_remaining(&g->memory) == budget) {
                if (g->memory.refused != UINT64_MAX) { ++g->memory.refused; }
                group_pressure(g, UOS_PRESSURE_QUOTA, 0);
                group_limited = true;
            }
        }
        if (group_limited && page_budget_remaining(&space->group->memory) != budget) {
            group_pressure(space->group, UOS_PRESSURE_QUOTA, 0);
        }
        return USER_VM_FAULT_DENIED;
    }
    if (result == USER_VM_FAULT_NO_PAGES && reclaim) { ++proc_oom.unresolved; }
    if (result == USER_VM_FAULT_OK && !proc_charge_image(space, space->map_count, &space->tables)) {
        return USER_VM_FAULT_DENIED;
    }
    return result;
}

bool proc_stack_pending(const struct process *p, uint64_t address, unsigned allowance)
{
    uint64_t low = p->stack_top - USER_STACK_PAGES * PAGE_SIZE;
    return !p->thread_stack && p->sp >= low && p->sp <= p->stack_top && !(p->sp & 15) && address >= low &&
        address < p->stack_low && (address >= p->sp || p->sp - address <= allowance);
}

bool proc_user_range(struct process *p, uint64_t address, size_t bytes, bool write)
{
    if (!bytes) { return true; }
    if (address >= 1ULL << 39 || bytes > (1ULL << 39) - address) { return false; }
    struct process *space = proc_address_space(p);
    uint64_t first = address & ~4095ULL, last = (address + bytes - 1) & ~4095ULL;
    bool missing = false, cow = false, general = false;
    uint64_t stack_page = 0;
    for (uint64_t va = first; va <= last; va += 4096) {
        if (user_mmap_address(va)) {
            if (!user_vm_access(&space->vm, va, write)) { return false; }
            general = true;
            continue;
        }
        struct user_translation t;
        if (user_mmu_lookup(&space->tables, va, &t)) {
            if (write && t.kind != USER_PAGE_RW) {
                if (!proc_cow_present(space, va, &t)) { return false; }
                cow = true;
            }
        } else if (proc_stack_pending(p, va == first ? address : va, 0)) {
            if (!stack_page) { stack_page = va; }
        } else {
            const struct legacy_elf *segment = proc_legacy_elf_at(space, va);
            if (segment) {
                if (write && !(segment->segment.flags & APP_PF_W)) { return false; }
                continue;
            }
            const struct vm_region *region = proc_vm_demand_at(space, va);
            if (!region || (write && !(region->live_rights & UOS_WRITE))) { return false; }
            missing = true;
        }
    }
    if (stack_page && !proc_stack_grow(p, stack_page)) { return false; }
    if (missing && !vm_fault_in(space, first, last)) { return false; }
    for (uint64_t va = first; space->lazy_elf && va <= last; va += PAGE_SIZE) {
        if (proc_legacy_elf_at(space, va) && !user_mmu_lookup(&space->tables, va, &(struct user_translation){0}) &&
            !proc_legacy_elf_fault(space, va, write)) {
            return false;
        }
    }
    for (uint64_t va = first; general && va <= last; va += PAGE_SIZE) {
        if (!user_mmap_address(va)) { continue; }
        struct user_translation t;
        if ((!user_vm_lookup(&space->vm, va, &t) || (write && t.kind != USER_PAGE_RW)) &&
            proc_general_fault_whole(p, va, write) != USER_VM_FAULT_OK) {
            return false;
        }
        user_vm_touch(&space->vm, space->asid, va);
    }
    return !cow || proc_cow_write(space, first, last);
}

/* Slot + 1 of the first process with a failed copy, or 0. Syscalls that copy
 * user memory run on the boot CPU, but the state is atomic so a copy from any
 * CPU records its victim without losing or tearing it. */
static unsigned copy_fault_owner;
static uint64_t copy_faults;

bool proc_user_copy(const struct process *p, uint64_t address, void *buffer, size_t bytes, bool to_user)
{
    unsigned char *b = buffer;
    while (bytes) {
        struct user_translation t;
        /* Writes need a page that is writable now. A deferred copy (pipe,
         * poll, terminal input) may run after another thread made the page
         * read-only, and a shared copy-on-write page must never be written. */
        if (!process_translation(p, address, &t) || (to_user && t.kind != USER_PAGE_RW)) {
            /* Never hand the syscall stale kernel stack bytes as user data. */
            if (!to_user) { proc_zero(b, bytes); }
            unsigned none = 0;
            (void)__atomic_compare_exchange_n(
                &copy_fault_owner, &none, p->slot + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            (void)__atomic_add_fetch(&copy_faults, 1, __ATOMIC_RELAXED);
            return false;
        }
        size_t n = 4096 - (size_t)(address & 4095);
        if (n > bytes) { n = bytes; }
        if (to_user) {
            proc_copy((void *)(uintptr_t)t.physical, b, n);
        } else {
            proc_copy(b, (const void *)(uintptr_t)t.physical, n);
        }
        address += n;
        b += n;
        bytes -= n;
    }
    return true;
}

bool proc_settle_copy_fault(struct exception_frame *f, bool handled)
{
    unsigned owner = __atomic_exchange_n(&copy_fault_owner, 0, __ATOMIC_ACQ_REL);
    if (!owner) { return handled; }
    unsigned copy_fault_slot = owner - 1;
    struct process *victim = proc_task_at(copy_fault_slot);
    if (!victim) { return handled; }
    console_write("Kernel user-copy check failed; stopping pid ");
    console_u64(process_pid(victim));
    console_write(" faults=");
    console_u64(__atomic_load_n(&copy_faults, __ATOMIC_RELAXED));
    console_write("\n");
    if (proc_live(victim)) {
        proc_stop_process(victim, FAULTED, 125, 0);
        proc_close_process_files(victim->owner);
    }
    /* The exception would resume the stopped process: pick another one. */
    if (handled && arch_frame_to_user(f) && proc_current == copy_fault_slot) { return proc_schedule(f, false); }
    return handled;
}

static bool allocate_backing(struct process *p, uint64_t *physical)
{
    struct memory_range pool = page_pool_range(PAGE_POOL_USER);
    if (fault_inject(FAULT_USER_PAGE)) { return false; }
    if (!(pool.size ? page_pool_alloc(PAGE_POOL_USER, 1, pool, physical) : page_alloc_user(physical))) { return false; }
    if (!mmu_user_page(*physical)) {
        if (!page_free(*physical)) {
            p->heap.failed = true;
            proc_child_cleanup_failed = true;
        }
        return false;
    }
    (void)page_set_kind(*physical, 1, PAGE_KIND_USER, (uint32_t)process_pid(p));
    (void)page_zero(*physical);
    return true;
}

bool proc_allocate(struct process *p, uint64_t va, enum user_page_kind kind)
{
    if (p->map_count == USER_MAPPING_LIMIT) { return false; }
    uint64_t physical;
    if (!allocate_backing(p, &physical)) { return false; }
    p->maps[p->map_count++] = (struct user_mapping){va, physical, kind};
    return true;
}

static bool same_elf_bytes(const unsigned char *disk, uint64_t physical, size_t bytes)
{
    const unsigned char *resident = (const void *)(uintptr_t)physical;
    for (size_t i = 0; i < bytes; ++i) {
        if (disk[i] != resident[i]) { return false; }
    }
    return true;
}

unsigned proc_shared_elf_slot(const struct user_mapping *map)
{
    if ((map->kind == USER_PAGE_RO || map->kind == USER_PAGE_RX) &&
        map->virtual_address < USER_VA_BASE + USER_IMAGE_PAGES * PAGE_SIZE) {
        for (unsigned i = 0; i < ELF_SHARED_LIMIT; ++i) {
            const struct shared_elf_page *entry = &proc_shared_elf[i];
            if (entry->refs && entry->map.physical == map->physical &&
                entry->map.virtual_address == map->virtual_address && entry->map.kind == map->kind) {
                return i;
            }
        }
    }
    return ELF_SHARED_LIMIT;
}

bool proc_cow_present(const struct process *p, uint64_t va, const struct user_translation *translation)
{
    if (translation->kind == USER_PAGE_COW) { return true; }
    if (translation->kind != USER_PAGE_RO) { return false; }
    /* In the image arena COW and immutable data have identical EL0 PTEs.
     * The process map records which read-only PTE may be promoted. */
    for (unsigned i = 0; i < p->map_count; ++i) {
        if (p->maps[i].virtual_address == va && p->maps[i].kind == USER_PAGE_COW) { return true; }
    }
    const struct user_mapping map = {va, translation->physical, USER_PAGE_RO};
    unsigned slot = proc_shared_elf_slot(&map);
    return slot < ELF_SHARED_LIMIT && proc_shared_elf[slot].cow;
}

bool proc_retain_mapping(const struct user_mapping *map)
{
    unsigned slot = proc_shared_elf_slot(map);
    if (slot == ELF_SHARED_LIMIT) { return page_retain(map->physical); }
    ++proc_shared_elf[slot].refs;
    if (!proc_shared_elf[slot].cow) {
        ++proc_elf_saved;
        if (proc_elf_saved > proc_elf_peak_saved) { proc_elf_peak_saved = proc_elf_saved; }
    }
    return true;
}

static bool release_mapping(const struct user_mapping *map)
{
    unsigned slot = proc_shared_elf_slot(map);
    if (slot < ELF_SHARED_LIMIT && --proc_shared_elf[slot].refs) {
        if (!proc_shared_elf[slot].cow) { --proc_elf_saved; }
        return true;
    }
    return page_release_user(map->physical);
}

bool proc_load_elf_page(
    struct process *p, uint64_t va, enum user_page_kind kind, const unsigned char *data, unsigned bytes,
    bool allow_sharing)
{
    if (p->map_count == USER_MAPPING_LIMIT) { return false; }
    struct shared_elf_page *empty = NULL;
    bool cow = kind == USER_PAGE_RW;
    enum user_page_kind shared_kind = cow ? USER_PAGE_RO : kind;
    if (allow_sharing) {
        for (unsigned i = 0; i < ELF_SHARED_LIMIT; ++i) {
            struct shared_elf_page *entry = &proc_shared_elf[i];
            if (!entry->refs) {
                if (!empty) { empty = entry; }
                continue;
            }
            if (entry->map.virtual_address != va || entry->map.kind != shared_kind || entry->cow != cow ||
                entry->bytes != bytes || !same_elf_bytes(data, entry->map.physical, bytes)) {
                continue;
            }
            /* Bytes beyond the file segment were zeroed on allocation. */
            p->maps[p->map_count++] = entry->map;
            ++entry->refs;
            if (!cow) {
                ++proc_elf_reuses;
                ++proc_elf_saved;
                if (proc_elf_saved > proc_elf_peak_saved) { proc_elf_peak_saved = proc_elf_saved; }
            }
            return true;
        }
    }
    if (!proc_allocate(p, va, empty ? shared_kind : kind)) { return false; }
    const struct user_mapping *map = &p->maps[p->map_count - 1];
    proc_copy((void *)(uintptr_t)map->physical, data, bytes);
    if (kind == USER_PAGE_RX) { mmu_clean_user_code(map->physical); }
    if (empty) {
        *empty = (struct shared_elf_page){.map = *map, .bytes = bytes, .refs = 1, .cow = cow};
    } else if (allow_sharing) {
        ++proc_elf_private_fallbacks;
    }
    return true;
}

void process_elf_share_info(void)
{
    unsigned rx = 0, ro = 0, refs = 0;
    unsigned templates = 0, cow_refs = 0;
    for (unsigned i = 0; i < ELF_SHARED_LIMIT; ++i) {
        const struct shared_elf_page *entry = &proc_shared_elf[i];
        if (!entry->refs) { continue; }
        if (entry->cow) {
            ++templates;
            cow_refs += entry->refs;
            continue;
        }
        if (entry->map.kind == USER_PAGE_RX) {
            ++rx;
        } else {
            ++ro;
        }
        refs += entry->refs;
    }
    console_write("ELF shared pages rx=");
    console_u64(rx);
    console_write(" ro=");
    console_u64(ro);
    console_write(" refs=");
    console_u64(refs);
    console_write(" saved=");
    console_u64(proc_elf_saved);
    console_write(" peak_saved=");
    console_u64(proc_elf_peak_saved);
    console_write(" reuses=");
    console_u64(proc_elf_reuses);
    console_write(" private_fallbacks=");
    console_u64(proc_elf_private_fallbacks);
    console_write(" limit=");
    console_u64(ELF_SHARED_LIMIT);
    console_write("\n");
    unsigned object_refs;
    unsigned object_pages = user_vm_image_shared(&object_refs);
    console_write("ELF shared object pages=");
    console_u64(object_pages);
    console_write(" refs=");
    console_u64(object_refs);
    console_write("\n");
    console_write("ELF COW templates pages=");
    console_u64(templates);
    console_write(" refs=");
    console_u64(cow_refs);
    console_write(" saved=");
    console_u64(cow_refs - templates);
    console_write(" copies=");
    console_u64(proc_cow_copies);
    console_write(" promotions=");
    console_u64(proc_cow_promotions);
    console_write(" failures=");
    console_u64(proc_cow_failures);
    console_write("\n");
}

void process_fork_info(void)
{
    console_write("Forks=");
    console_u64(proc_forks);
    console_write(" refused=");
    console_u64(proc_fork_failures);
    console_write(" shared_pages=");
    console_u64(page_shared_count());
    console_write(" copies=");
    console_u64(proc_fork_copies);
    console_write(" promotions=");
    console_u64(proc_fork_promotions);
    console_write(" cow_failures=");
    console_u64(proc_fork_cow_failures);
    console_write("\n");
}

static bool allocate_table(struct user_table_page *out)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return false; }
    (void)page_set_kind(physical, 1, PAGE_KIND_TABLE, 0);
    if (!mmu_dma_buffer(physical, PAGE_SIZE)) {
        if (!page_free(physical)) { proc_child_cleanup_failed = true; }
        return false;
    }
    *out = (struct user_table_page){physical, (void *)(uintptr_t)physical};
    return true;
}

static bool free_table(uint64_t physical)
{
    (void)page_zero(physical);
    return page_free(physical);
}

const struct user_table_ops proc_table_ops = {allocate_table, free_table};

_Static_assert((unsigned)USER_VM_REGION_PAGES == (unsigned)UOS_VM_MAX_PAGES, "VM page limit ABI");

_Static_assert((unsigned)USER_VM_REGIONS == (unsigned)UOS_VM_MAX_REGIONS, "VM table capacity ABI");

/* Distinct from user handle owners and the IPC descriptor escrow bit. */
uint64_t proc_vm_file_owner(uint64_t owner) { return owner | (1ULL << 62); }

static bool vm_release(struct vm_region *region, uint64_t owner)
{
    if (!owner) { return true; }
    bool good = true;
    if (region->creator == owner) {
        if (region->boot_handle) {
            good = kfile_close(proc_vm_file_owner(owner), region->boot_handle) == FS_OK;
            region->boot_handle = 0;
        }
        region->creator = 0;
        if (!region->peer_mapped) { region->peer = 0; }
    }
    if (region->peer == owner) {
        region->peer = 0;
        region->peer_mapped = false;
    }
    if (!region->token || region->creator || region->peer) { return good; }
    for (unsigned i = 0; i < region->pages; ++i) {
        if (!region->physical[i]) { continue; }
        (void)page_zero(region->physical[i]);
        if (!page_free(region->physical[i])) { good = false; }
    }
    proc_zero(region, sizeof(*region));
    return good;
}

static unsigned asid_budget(void)
{
    unsigned limit = mmu_asid_bits() == 16 ? ASID_LIMIT : UINT8_MAX;
    uint64_t requested = (uint64_t)proc_foreground_limit + proc_service_limit + 1;
    return !proc_foreground_limit || !proc_service_limit || requested > limit ? limit : (unsigned)requested;
}

void proc_allocate_asid(struct process *space)
{
    unsigned limit = asid_budget(), tag = 1;
    while (tag <= limit && proc_asid_owners[tag]) { ++tag; }
    if (tag > limit) {
        /* Admission and dispatch run between user slices. Earlier picks
         * keep their tags until the next round has been assembled. */
        do {
            proc_asid_victim = proc_asid_victim < limit ? proc_asid_victim + 1 : 1;
        } while (proc_asid_pinned[proc_asid_victim]);
        tag = proc_asid_victim;
        mmu_invalidate_asid((uint16_t)tag);
        proc_asid_owners[tag]->asid = 0;
        ++proc_asid_evictions;
        ++proc_asid_retirements;
    }
    ++proc_asid_assignments;
    if (proc_asid_used[tag]) { ++proc_asid_reuses; }
    proc_asid_used[tag] = true;
    proc_asid_owners[tag] = space;
    space->asid = (uint16_t)tag;
}

uint64_t process_ttbr0(struct process *p)
{
    struct process *space = proc_address_space(p);
    if (!space->asid) { proc_allocate_asid(space); }
    return mmu_tagged_root(space->tables.root.physical, space->asid);
}

void process_asid_info(void)
{
    console_write(mmu_asid_bits() == 16 ? "EL0 ASIDs bits=16 kernel=0 in_use=" : "EL0 ASIDs bits=8 kernel=0 in_use=");
    console_u64(proc_asid_assignments - proc_asid_retirements);
    console_write(" limit=");
    console_u64(asid_budget());
    console_write(" assignments=");
    console_u64(proc_asid_assignments);
    console_write(" reuses=");
    console_u64(proc_asid_reuses);
    console_write(" mapping_invalidations=");
    console_u64(proc_asid_updates);
    console_write(" retirements=");
    console_u64(proc_asid_retirements);
    if (proc_asid_evictions) {
        console_write(" evictions=");
        console_u64(proc_asid_evictions);
    }
    console_write("\n");
}

bool proc_release_memory(struct process *p)
{
    bool good = true;
    for (unsigned i = 0; i < PACKAGE_LINK_PINS && p->package_pins[i]; ++i) {
        package_link_release(p->package_pins[i]);
        p->package_pins[i] = 0;
    }
    while (p->lazy_elf) {
        struct legacy_elf *segment = p->lazy_elf;
        p->lazy_elf = segment->next;
        if (!--segment->refs && !kfree(segment)) { good = false; }
    }
    if (p->asid) {
        /* The boot CPU owns this tag, and the scheduler has returned every
         * slice to the kernel root. Reuse only after the broadcast completes. */
        mmu_invalidate_asid(p->asid);
        proc_asid_owners[p->asid] = NULL;
        p->asid = 0;
        ++proc_asid_retirements;
    }
    for (unsigned i = 0; i < p->map_count; ++i) {
        const struct user_mapping *map = &p->maps[i];
        if (user_vm_address(map->virtual_address)) { continue; }
        if (!release_mapping(map)) { good = false; }
    }
    p->map_count = 0;
    if (!user_mmu_release(&p->tables, &proc_table_ops)) { good = false; }
    if (!user_vm_destroy(&p->vm, true)) { good = false; }
    proc_zero(&p->environment, sizeof(p->environment));
    proc_zero(p->heap.runs, sizeof(p->heap.runs));
    p->heap.live = 0;
    proc_zero(p->pipe_buffer, sizeof(p->pipe_buffer));
    p->pipe_bytes = p->pipe_address = 0;
    return good;
}

bool proc_release_vm(struct process *p)
{
    bool good = true;
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        if (!vm_release(&proc_regions[i], p->owner)) { good = false; }
    }
    return good;
}

bool proc_stop_for_oom(struct process *p)
{
    proc_stop_process(p, OOM_KILLED, 137, 0);
    bool clean = proc_reap_process(p);
    p->oom_reaped = true;
    if (!clean) {
        proc_child_cleanup_failed = true;
        p->code = 126;
    }
    return clean;
}

static bool reclaim_page(struct process *requester, uint64_t address, bool global)
{
    /* First prefer inactive pages of other address spaces. If scanning
     * clears access flags, give active pages one more pass before OOM. */
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
            struct process *p = proc_task_at(proc_scheduled_slot(i));
            if (!p || p == requester || !proc_live(p) || p->thread_stack || belongs_to(p, requester->group) == global) {
                continue;
            }
            if (user_vm_reclaim(&p->vm, p->asid, 0, pass == 1)) { goto reclaimed; }
        }
        if (!global && user_vm_reclaim(&requester->vm, requester->asid, address, pass == 1)) { goto reclaimed; }
    }
    if (global) {
        for (struct resource_group *g = requester->group; g; g = g->parent) {
            group_pressure(g, UOS_PRESSURE_GLOBAL, 0);
        }
    }
    return false;
reclaimed:
    ++proc_vm_evictions;
    for (struct resource_group *g = requester->group; g; g = g->parent) {
        ++g->reclaimed;
        group_pressure(g, global ? UOS_PRESSURE_GLOBAL : UOS_PRESSURE_LOCAL, 1);
    }
    return true;
}

void process_vm_pressure(unsigned low, unsigned high)
{
    if (high) {
        proc_vm_low = low;
        proc_vm_high = high;
        proc_vm_reclaiming = false;
    }
    struct user_vm_usage usage = {0};
    uint64_t pinned = 0;
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (!p->thread_stack) { user_vm_usage(&p->vm, &usage); }
        pinned += p->io_page_charge;
    }
    console_write("VM pressure v1 resident=");
    console_u64(usage.resident);
    console_write(" shared=");
    console_u64(usage.shared);
    console_write(" pinned=");
    console_u64(pinned);
    console_write(" dirty=");
    console_u64(usage.dirty);
    console_write(" swapped=");
    console_u64(usage.swapped);
    console_write(" low=");
    console_u64(proc_vm_low);
    console_write(" high=");
    console_u64(proc_vm_high);
    console_write(" pressure_events=");
    console_u64(proc_vm_pressure_events);
    console_write(" evictions=");
    console_u64(proc_vm_evictions);
    console_write("\n");
}

bool process_restore_disk_swap(void)
{
    for (unsigned i = 0; i < proc_scheduled_slots(); ++i) {
        struct process *p = proc_task_at(proc_scheduled_slot(i));
        if (p && p->asid && !user_vm_restore_disk(&p->vm, p->asid)) { return false; }
    }
    return true;
}

/* OOM policy (task 536): the victim is the eligible process using the
 * most memory relative to its allowance (its page limit, or all managed
 * pages without one), in per mille; services take part unless started
 * critical (svc start -c). Session roots, parents, pipeline stages and
 * processes with dirty shared file mappings are never chosen. */
static uint64_t oom_allowance(const struct process *p)
{
    uint64_t managed = pages_stats().managed_pages;
    return p->page_limit ? p->page_limit : (managed ? managed : 1);
}

static bool oom_candidate(const struct process *p, const struct process *request_space)
{
    if (!proc_live(p) || p == request_space || p->pipe_stage || p->thread_stack) { return false; }
    for (unsigned j = 1; j < proc_total; ++j) {
        if (proc_is_child(p->slot, proc_task_at(j))) { return false; }
    }
    return user_vm_discardable(&p->vm);
}

static bool oom_reap(struct process *requester)
{
    ++proc_oom.requests;
    const struct process *request_space = proc_address_space(requester);
    struct process *victim = NULL;
    uint64_t best_score = 0, best_pid = 0, best_raw = 0;
    bool best_service = false;
    for (unsigned pass = 0; pass < 2; ++pass) {
        const struct supervised_service *s = pass ? proc_services : NULL;
        for (unsigned i = 1; pass ? s != NULL : i < proc_total; pass ? (void)(s = s->next) : (void)++i) {
            struct process *p = pass ? s->task : proc_task_at(i);
            if (!p || (pass && s->critical) || (!pass && p->parent >= proc_total) || !oom_candidate(p, request_space)) {
                continue;
            }
            uint64_t raw = page_budget_oom_score(p->page_charge, p->heap.live, p->vm.resident);
            uint64_t score = raw * 1000 / oom_allowance(p), pid = process_pid(p);
            if (page_budget_oom_prefer(score, pid, best_score, best_pid)) {
                victim = p;
                best_score = score;
                best_pid = pid;
                best_raw = raw;
                best_service = pass != 0;
            }
        }
    }
    if (!victim) { return false; }
    proc_oom.last_charge = victim->page_charge;
    proc_oom.last_heap = victim->heap.live;
    proc_oom.last_resident = victim->vm.resident;
    proc_oom.last_allowance = oom_allowance(victim);
    proc_oom.last_service = best_service;
    size_t n = proc_length(victim->path);
    if (n >= sizeof(proc_oom.last_path)) { n = sizeof(proc_oom.last_path) - 1; }
    proc_copy(proc_oom.last_path, victim->path, n);
    proc_oom.last_path[n] = 0;
    /* User roots on other cores are quiescent during brokered faults. Keep
     * the exit record available to wait after returning all backing. */
    struct memory_range general = {0, PMM_ADDRESS_LIMIT};
    uint64_t free_before = page_window_layout(general).free;
    bool clean = proc_stop_for_oom(victim);
    uint64_t free_after = page_window_layout(general).free;
    if (free_after > free_before) { proc_oom.reclaimed += free_after - free_before; }
    ++proc_oom.victims;
    proc_oom.last_pid = best_pid;
    proc_oom.last_score = best_score;
    console_write("OOM: stopped pid=");
    console_u64(best_pid);
    console_write(best_service ? " service path=" : " path=");
    console_write(proc_oom.last_path);
    console_write(" reason=no-memory-after-reclaim pages=");
    console_u64(best_raw);
    console_write(" allowance=");
    console_u64(proc_oom.last_allowance);
    console_write(" score_permille=");
    console_u64(best_score);
    console_write(" requester=");
    console_u64(process_pid(requester));
    console_write("\n");
    return clean;
}

void process_oom_info(void)
{
    console_write("OOM requests=");
    console_u64(proc_oom.requests);
    console_write(" victims=");
    console_u64(proc_oom.victims);
    console_write(" unresolved=");
    console_u64(proc_oom.unresolved);
    console_write(" reclaimed_pages=");
    console_u64(proc_oom.reclaimed);
    console_write(" last_pid=");
    console_u64(proc_oom.last_pid);
    console_write(" last_score=");
    console_u64(proc_oom.last_score);
    console_write("\n");
    if (proc_oom.victims) {
        console_write("OOM last victim path=");
        console_write(proc_oom.last_path);
        console_write(proc_oom.last_service ? " service=yes" : " service=no");
        console_write(" charge=");
        console_u64(proc_oom.last_charge);
        console_write(" heap=");
        console_u64(proc_oom.last_heap);
        console_write(" resident=");
        console_u64(proc_oom.last_resident);
        console_write(" allowance=");
        console_u64(proc_oom.last_allowance);
        console_write(" score_permille=");
        console_u64(proc_oom.last_score);
        console_write("\n");
    }
}

static bool move_service_page(uint64_t source, uint64_t destination)
{
    for (const struct supervised_service *s = proc_services; s; s = s->next) {
        struct process *p = s->task;
        if (proc_live(p) && user_vm_move_page(&p->vm, p->asid, source, destination)) { return true; }
    }
    return false;
}

static bool compact_probe(void *context, uint64_t source)
{ return context ? user_vm_move_page(context, 0, source, 0) : move_service_page(source, 0); }

static void compact_move(void *context, uint64_t source, uint64_t destination)
{
    if (context) {
        (void)user_vm_move_page(context, 0, source, destination);
    } else {
        (void)move_service_page(source, destination);
    }
}

static const struct page_move_ops compact_ops = {compact_probe, compact_move};

bool process_compact_run(uint64_t physical, unsigned pages, unsigned *moved)
{
    /* Services run through the same broker as shell processes. At the
     * monitor there are no live slices or user-copy translations. */
    return !proc_running && page_compact_run(physical, pages, &compact_ops, NULL, moved);
}

bool process_compact_test(void)
{
    enum { TEST_PAGES = 24 };
    uint64_t *root = kmalloc(PAGE_SIZE);
    if (!root) { return false; }
    proc_zero(root, PAGE_SIZE);
    struct user_vm_space vm = {0};
    const uint64_t base = USER_MMAP_BASE, permissions = UOS_READ | UOS_WRITE;
    bool ok = user_vm_map(
                  &vm, root, base, TEST_PAGES * PAGE_SIZE, permissions, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0, 0,
                  false) == (int64_t)base;
    uint64_t frames[TEST_PAGES], proc_run = 0;
    unsigned moved = 0;
    for (unsigned i = 0; ok && i < TEST_PAGES; ++i) {
        uint64_t va = base + i * PAGE_SIZE;
        struct user_translation translation;
        ok = user_vm_fault(&vm, root, 0, va, true, UINT32_MAX) == USER_VM_FAULT_OK &&
            user_vm_lookup(&vm, va, &translation);
        if (ok) {
            frames[i] = translation.physical;
            *(uint64_t *)(uintptr_t)frames[i] = va;
        }
    }
    for (unsigned i = 0; ok && !proc_run && i < TEST_PAGES; ++i) {
        if (page_compact_run(frames[i], 2, &compact_ops, &vm, &moved)) { proc_run = frames[i]; }
    }
    unsigned relocated = 0;
    for (unsigned i = 0; ok && i < TEST_PAGES; ++i) {
        uint64_t va = base + i * PAGE_SIZE;
        struct user_translation translation;
        ok = user_vm_lookup(&vm, va, &translation) && translation.kind == USER_PAGE_RW &&
            *(const uint64_t *)(uintptr_t)translation.physical == va;
        if (ok && translation.physical != frames[i]) { ++relocated; }
    }
    bool clean = !proc_run || page_free_run(proc_run, 2);
    clean = user_vm_destroy(&vm, false) && clean;
    clean = kfree(root) && clean;
    return ok && proc_run && moved && relocated == moved && clean;
}

static bool heap_allocate_page(void *context, uint64_t *physical) { return allocate_backing(context, physical); }

static bool heap_release_page(void *context, uint64_t physical)
{
    (void)context;
    return page_release_user(physical);
}

bool proc_heap_publish(void *context, const struct user_mapping *maps, unsigned count)
{
    struct process *p = context;
    struct user_tables next = {0};
    enum user_mmu_result result = user_mmu_build(
        &next, (const uint64_t *)(uintptr_t)proc_kernel_root, maps, count, p->tables.writeback, &proc_table_ops);
    if (result == USER_MMU_RELEASE) { proc_child_cleanup_failed = true; }
    if (result != USER_MMU_OK) { return false; }
    if (!user_vm_install(&p->vm, user_mmu_directory(&next))) {
        if (!user_mmu_release(&next, &proc_table_ops)) { proc_child_cleanup_failed = true; }
        return false;
    }
    if (!proc_charge_image(p, count, &next)) {
        ++p->pressure.quota_failures;
        if (!user_mmu_release(&next, &proc_table_ops)) { proc_child_cleanup_failed = true; }
        return false;
    }
    /* No CPU is executing this ASID while the boot CPU publishes changes.
     * Flush all references to the old tree, including walk-cache entries. */
    mmu_invalidate_asid(p->asid);
    ++proc_asid_updates;
    struct user_tables old = p->tables;
    p->tables = next;
    if (!user_mmu_release(&old, &proc_table_ops)) { proc_child_cleanup_failed = true; }
    return true;
}

bool proc_legacy_elf_fault(struct process *p, uint64_t address, bool write)
{
    const struct legacy_elf *backing = proc_legacy_elf_at(p, address);
    if (!backing || (write && !(backing->segment.flags & APP_PF_W))) { return false; }
    const struct app_segment *s = &backing->segment;
    enum user_page_kind kind = s->flags & APP_PF_X ? USER_PAGE_RX : s->flags & APP_PF_W ? USER_PAGE_RW : USER_PAGE_RO;
    uint64_t offset = address - s->vaddr;
    unsigned bytes = offset < s->filesz ? (unsigned)(s->filesz - offset) : 0;
    if (bytes > PAGE_SIZE) { bytes = PAGE_SIZE; }
    if (!proc_load_elf_page(p, address, kind, backing->data + (bytes ? offset : 0), bytes, backing->share && !write)) {
        return false;
    }
    if (!proc_heap_publish(p, p->maps, p->map_count)) {
        if (!release_mapping(&p->maps[--p->map_count])) { proc_child_cleanup_failed = true; }
        return false;
    }
    if (kind == USER_PAGE_RX) { mmu_publish_user_code(); }
    return true;
}

bool proc_cow_write(struct process *p, uint64_t first, uint64_t last)
{
    /* Other CPUs are out of EL0. Stage every changed mapping before
     * publishing the leaf so a failed cross-page write commits none. */
    struct {
        struct user_mapping old;
        unsigned index, slot;
        bool copied;
    } changes[USER_MAPPING_LIMIT];
    unsigned count = 0;
    bool private = false;
    for (unsigned i = 0; i < p->map_count; ++i) {
        struct user_mapping *map = &p->maps[i];
        if (map->virtual_address < first || map->virtual_address > last) { continue; }
        unsigned slot = proc_shared_elf_slot(map);
        bool fork = map->kind == USER_PAGE_COW;
        if (!fork && (slot == ELF_SHARED_LIMIT || !proc_shared_elf[slot].cow)) { continue; }
      private
        |= fork;
        unsigned refs = fork ? page_references(map->physical) : proc_shared_elf[slot].refs;
        bool copied = refs > 1;
        uint64_t physical = map->physical;
        if (!refs || (copied && !allocate_backing(p, &physical))) { goto fail; }
        if (copied) { proc_copy((void *)(uintptr_t)physical, (const void *)(uintptr_t)map->physical, PAGE_SIZE); }
        changes[count].old = *map;
        changes[count].index = i;
        changes[count].slot = slot;
        changes[count++].copied = copied;
        map->kind = USER_PAGE_RW;
        map->physical = physical;
    }
    if (!count || !proc_heap_publish(p, p->maps, p->map_count)) { goto fail; }
    for (unsigned i = 0; i < count; ++i) {
        if (changes[i].slot < ELF_SHARED_LIMIT) {
            --proc_shared_elf[changes[i].slot].refs;
            if (changes[i].copied) {
                ++proc_cow_copies;
            } else {
                ++proc_cow_promotions;
            }
        } else if (changes[i].copied) {
            if (!page_release_user(changes[i].old.physical)) { proc_child_cleanup_failed = true; }
            ++proc_fork_copies;
        } else {
            ++proc_fork_promotions;
        }
    }
    return true;
fail:
    while (count) {
        --count;
        struct user_mapping *map = &p->maps[changes[count].index];
        if (changes[count].copied && !heap_release_page(p, map->physical)) { proc_child_cleanup_failed = true; }
        *map = changes[count].old;
    }
    if (private) {
        ++proc_fork_cow_failures;
    } else {
        ++proc_cow_failures;
    }
    return false;
}

bool proc_stack_grow(struct process *p, uint64_t first)
{
    uint64_t stack = proc_address_space(p)->limits[UOS_RLIMIT_STACK];
    if (stack && p->stack_top - first > stack) { return false; }
    unsigned count = p->map_count;
    for (uint64_t va = first; va < p->stack_low; va += PAGE_SIZE) {
        uint64_t physical;
        if (count == USER_MAPPING_LIMIT || !allocate_backing(p, &physical)) { goto fail; }
        p->maps[count++] = (struct user_mapping){va, physical, USER_PAGE_RW};
    }
    if (!proc_heap_publish(p, p->maps, count)) { goto fail; }
    p->stack_low = first;
    p->map_count = count;
    return true;
fail:
    while (count > p->map_count) {
        if (!heap_release_page(p, p->maps[--count].physical)) { proc_child_cleanup_failed = true; }
    }
    return false;
}

const struct vm_region *proc_vm_demand_at(const struct process *p, uint64_t address)
{
    if (address < USER_VM_BASE) { return NULL; }
    uint64_t index = (address - USER_VM_BASE) / (USER_VM_REGION_PAGES * 4096);
    if (index >= USER_VM_REGIONS) { return NULL; }
    const struct vm_region *r = &proc_regions[nospec_index(index, USER_VM_REGIONS)];
    return r->demand && r->creator == p->owner && address - proc_region_address(r) < (uint64_t)r->pages * PAGE_SIZE
        ? r
        : NULL;
}

static unsigned vm_resident(const struct vm_region *r)
{
    unsigned count = 0;
    for (unsigned i = 0; i < r->pages; ++i) { count += r->physical[i] != 0; }
    return count;
}

static bool vm_fits(const struct process *p, unsigned pages)
{
    unsigned mapped = 0;
    for (unsigned i = 0; i < p->map_count; ++i) { mapped += user_vm_address(p->maps[i].virtual_address); }
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        const struct vm_region *r = &proc_regions[i];
        if (r->demand && r->creator == p->owner) { mapped += r->pages - vm_resident(r); }
    }
    return mapped <= USER_VM_MAPPED_PAGES && pages <= USER_VM_MAPPED_PAGES - mapped;
}

static int64_t vm_attach(struct process *p, struct vm_region *region, enum user_page_kind kind)
{
    if (!vm_fits(p, region->pages)) { return UOS_ENOSPC; }
    uint64_t address = proc_region_address(region);
    for (unsigned i = 0; i < region->pages; ++i) {
        p->maps[p->map_count + i] = (struct user_mapping){address + (uint64_t)i * 4096, region->physical[i], kind};
    }
    uint64_t refused = p->pressure.quota_failures;
    if (!proc_heap_publish(p, p->maps, p->map_count + region->pages)) {
        return p->pressure.quota_failures != refused ? UOS_ENOMEM : UOS_ERROR;
    }
    p->map_count += region->pages;
    return (int64_t)address;
}

static bool vm_rights_valid(uint64_t rights) { return rights == UOS_READ || rights == (UOS_READ | UOS_WRITE); }

static enum user_page_kind vm_page_kind(unsigned rights) { return rights & UOS_WRITE ? USER_PAGE_RW : USER_PAGE_RO; }

static bool vm_fault_in(struct process *p, uint64_t first, uint64_t last)
{
    unsigned count = p->map_count;
    for (uint64_t va = first; va <= last; va += 4096) {
        struct user_translation t;
        if (user_mmu_lookup(&p->tables, va, &t)) { continue; }
        const struct vm_region *r = proc_vm_demand_at(p, va);
        uint64_t physical;
        if (!r || r->physical[(va - proc_region_address(r)) / 4096] || count == USER_MAPPING_LIMIT ||
            !heap_allocate_page(p, &physical)) {
            goto fail;
        }
        p->maps[count++] = (struct user_mapping){va, physical, vm_page_kind(r->live_rights)};
        size_t offset = (size_t)(va - proc_region_address(r));
        if (r->boot_handle && offset < r->boot_bytes) {
            size_t want = r->boot_bytes - offset, got = 0;
            if (want > PAGE_SIZE) { want = PAGE_SIZE; }
            if (kfile_pread(
                    proc_vm_file_owner(p->owner), r->boot_handle, (void *)(uintptr_t)physical, want,
                    r->file_offset + offset, &got) != FS_OK ||
                got != want) {
                goto fail;
            }
        }
    }
    if (!proc_heap_publish(p, p->maps, count)) { goto fail; }
    for (; p->map_count < count; ++p->map_count) {
        const struct user_mapping *m = &p->maps[p->map_count];
        struct vm_region *r = &proc_regions[(m->virtual_address - USER_VM_BASE) / (USER_VM_REGION_PAGES * 4096)];
        r->physical[(m->virtual_address - proc_region_address(r)) / 4096] = m->physical;
    }
    return true;
fail:
    while (count > p->map_count) {
        if (!heap_release_page(p, p->maps[--count].physical)) { proc_child_cleanup_failed = true; }
    }
    return false;
}

static struct vm_region *vm_reserve(struct process *p, unsigned pages, unsigned bytes, unsigned rights)
{
    if (!vm_fits(p, pages) || proc_region_sequence == UINT64_MAX) { return NULL; }
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        struct vm_region *region = &proc_regions[i];
        if (region->token) { continue; }
        region->token = ++proc_region_sequence;
        region->creator = p->owner;
        region->bytes = bytes;
        region->owner_rights = rights;
        return region;
    }
    return NULL;
}

static int64_t vm_back_pages(struct process *p, struct vm_region *region, unsigned pages)
{
    for (; region->pages < pages; ++region->pages) {
        if (!heap_allocate_page(p, &region->physical[region->pages])) { return UOS_ENOMEM; }
    }
    return 0;
}

static int64_t vm_finish(struct process *p, struct vm_region *region, uint64_t out, int64_t result)
{
    if (!result) { result = vm_attach(p, region, vm_page_kind(region->owner_rights)); }
    if (result < 0) {
        if (!vm_release(region, p->owner)) { proc_child_cleanup_failed = true; }
        return result;
    }
    proc_user_copy(p, out, &region->token, sizeof(region->token), true);
    return result;
}

static int64_t vm_create(struct process *p, const struct exception_frame *f)
{
    uint64_t peer_pid = ARCH_SYSCALL_ARG(f, 0), pages = ARCH_SYSCALL_ARG(f, 1), rights = ARCH_SYSCALL_ARG(f, 2),
             out = ARCH_SYSCALL_ARG(f, 3);
    if (!pages || pages > USER_VM_REGION_PAGES || (peer_pid ? !vm_rights_valid(rights) : rights != 0)) {
        return UOS_ERROR;
    }
    if (!proc_user_range(p, out, sizeof(uint64_t), true)) { return UOS_EFAULT; }
    struct process *peer = peer_pid ? proc_owned_child(peer_pid) : NULL;
    if (peer_pid && (!peer || !proc_live(peer))) { return UOS_ECHILD; }
    if (peer && peer->namespaces.ipc != p->namespaces.ipc) { return UOS_EACCES; }
    struct vm_region *region = vm_reserve(p, (unsigned)pages, (unsigned)pages * 4096, UOS_READ | UOS_WRITE);
    if (!region) { return UOS_ENOSPC; }
    region->peer = peer ? peer->owner : 0;
    region->peer_rights = (unsigned)rights;
    return vm_finish(p, region, out, vm_back_pages(p, region, (unsigned)pages));
}

static int64_t vm_create_demand(struct process *p, const struct exception_frame *f)
{
    uint64_t pages = ARCH_SYSCALL_ARG(f, 0), rights = ARCH_SYSCALL_ARG(f, 1), out = ARCH_SYSCALL_ARG(f, 2);
    if (!pages || pages > USER_VM_REGION_PAGES || !vm_rights_valid(rights)) { return UOS_ERROR; }
    if (!proc_user_range(p, out, sizeof(uint64_t), true)) { return UOS_EFAULT; }
    struct vm_region *region = vm_reserve(p, (unsigned)pages, (unsigned)pages * 4096, (unsigned)rights);
    if (!region) { return UOS_ENOSPC; }
    region->demand = true;
    region->pages = (unsigned)pages;
    region->live_rights = (unsigned)rights;
    proc_user_copy(p, out, &region->token, sizeof(region->token), true);
    return (int64_t)proc_region_address(region);
}

static int64_t vm_boot_file(struct process *p, const struct exception_frame *f)
{
    uint64_t handle = ARCH_SYSCALL_ARG(f, 0), offset = ARCH_SYSCALL_ARG(f, 1), bytes = ARCH_SYSCALL_ARG(f, 2),
             out = ARCH_SYSCALL_ARG(f, 3);
    if (!bytes || bytes > USER_VM_REGION_PAGES * 4096ULL) { return UOS_ERROR; }
    if (!proc_user_range(p, out, sizeof(uint64_t), true)) { return UOS_EFAULT; }
    struct kfile_status file;
    enum fs_result result = kfile_stat(p->owner, handle, &file);
    if (result != FS_OK) { return proc_file_error(result, true); }
    if (offset > file.bytes) { return UOS_ERROR; }
    unsigned pages = (unsigned)((bytes + 4095) / 4096);
    struct vm_region *region = vm_reserve(p, pages, (unsigned)bytes, UOS_READ);
    if (!region) { return UOS_ENOSPC; }
    result = kfile_pin_boot(p->owner, handle, proc_vm_file_owner(p->owner), &region->boot_handle);
    if (result != FS_OK) {
        (void)vm_release(region, p->owner);
        if (result == FS_NO_HANDLES) { return UOS_ENOSPC; }
        if (result == FS_ACCESS) { return UOS_EACCES; }
        return proc_file_error(result, true);
    }
    uint64_t available = file.bytes - offset;
    region->boot_bytes = (unsigned)(bytes < available ? bytes : available);
    region->file_backed = true;
    region->file_offset = offset;
    region->demand = true;
    region->pages = pages;
    region->live_rights = UOS_READ;
    proc_user_copy(p, out, &region->token, sizeof(region->token), true);
    return (int64_t)proc_region_address(region);
}

static int64_t vm_file(struct process *p, const struct exception_frame *f)
{
    uint64_t handle = ARCH_SYSCALL_ARG(f, 0), offset = ARCH_SYSCALL_ARG(f, 1), bytes = ARCH_SYSCALL_ARG(f, 2),
             rights = ARCH_SYSCALL_ARG(f, 3), out = ARCH_SYSCALL_ARG(f, 4);
    if (!bytes || bytes > USER_VM_REGION_PAGES * 4096ULL || !vm_rights_valid(rights)) { return UOS_ERROR; }
    if (!proc_user_range(p, out, sizeof(uint64_t), true)) { return UOS_EFAULT; }
    struct kfile_status file;
    enum fs_result status = kfile_stat(p->owner, handle, &file);
    if (status != FS_OK) { return proc_file_error(status, true); }
    if (!(file.flags & KFILE_READ)) { return UOS_EACCES; }
    if (offset > file.bytes) { return UOS_ERROR; }
    unsigned pages = (unsigned)((bytes + 4095) / 4096);
    struct vm_region *region = vm_reserve(p, pages, (unsigned)bytes, (unsigned)rights);
    if (!region) { return UOS_ENOSPC; }
    region->file_backed = true;
    region->file_offset = offset;
    int64_t result = vm_back_pages(p, region, pages);
    size_t remaining = (size_t)(file.bytes - offset);
    if (remaining > bytes) { remaining = (size_t)bytes; }
    for (unsigned i = 0; !result && remaining; ++i) {
        size_t want = remaining > 4096 ? 4096 : remaining, got = 0;
        status = kfile_pread(
            p->owner, handle, (void *)(uintptr_t)region->physical[i], want, offset + (uint64_t)i * 4096, &got);
        if (status != FS_OK || got != want) { result = UOS_ERROR; }
        remaining -= want;
    }
    return vm_finish(p, region, out, result);
}

static bool vm_change(struct process *p, const struct vm_region *region, bool remove, enum user_page_kind kind)
{
    uint64_t address = proc_region_address(region);
    struct user_mapping next[USER_MAPPING_LIMIT];
    unsigned count = 0, changed = 0;
    for (unsigned i = 0; i < p->map_count; ++i) {
        struct user_mapping row = p->maps[i];
        if (row.virtual_address >= address && row.virtual_address - address < region->pages * 4096ULL) {
            ++changed;
            if (remove) { continue; }
            row.kind = kind;
        }
        next[count++] = row;
    }
    unsigned resident = region->demand ? vm_resident(region) : region->pages;
    if (changed != resident || (changed && !proc_heap_publish(p, next, count))) { return false; }
    proc_copy(p->maps, next, count * sizeof(next[0]));
    p->map_count = count;
    if (remove) { proc_word_unmapped(p, address, region->pages * PAGE_SIZE); }
    return true;
}

static int64_t vm_info(struct process *p, uint64_t pid, uint64_t out)
{
    const struct process *target = pid ? proc_owned_child(pid) : p;
    if (!target) { return UOS_ECHILD; }
    if (!proc_user_range(p, out, sizeof(struct uos_vm_info), true)) { return UOS_EFAULT; }
    struct uos_vm_info info = {.pid = proc_visible_pid(p, target), .page_limit = USER_VM_MAPPED_PAGES};
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        const struct vm_region *r = &proc_regions[i];
        bool owner = r->creator == target->owner;
        if (!owner && !(r->peer == target->owner && r->peer_mapped)) { continue; }
        uint64_t address = proc_region_address(r);
        struct user_translation map;
        if (!r->demand && !user_mmu_lookup(&target->tables, address, &map)) { return UOS_ERROR; }
        struct uos_vm_entry *e = &info.entries[info.count++];
        if (target == p) {
            e->address = address;
            e->token = r->token;
            e->file_offset = r->file_offset;
        }
        e->bytes = r->bytes;
        e->pages = r->pages;
        e->rights = r->demand ? r->live_rights : UOS_READ | (map.kind == USER_PAGE_RW ? UOS_WRITE : 0);
        e->ceiling = owner ? r->owner_rights : r->peer_rights;
        e->flags =
            (r->file_backed ? UOS_VM_FILE_BACKED : 0) | (r->peer ? UOS_VM_SHARED : 0) | (owner ? 0 : UOS_VM_PEER);
        if (r->demand) {
            e->flags |= UOS_VM_DEMAND;
            e->resident_pages = vm_resident(r);
        }
        info.pages += e->pages;
    }
    proc_user_copy(p, out, &info, sizeof(info), true);
    return 0;
}

int64_t proc_vm_call(struct process *p, struct exception_frame *f)
{
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_CREATE) { return vm_create(p, f); }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_RESERVE) { return vm_create_demand(p, f); }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_BOOT_FILE) { return vm_boot_file(p, f); }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_FILE) { return vm_file(p, f); }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_INFO) {
        return vm_info(p, ARCH_SYSCALL_ARG(f, 0), ARCH_SYSCALL_ARG(f, 1));
    }
    struct vm_region *region = NULL;
    for (unsigned i = 0; i < USER_VM_REGIONS; ++i) {
        if (ARCH_SYSCALL_ARG(f, 0) && proc_regions[i].token == ARCH_SYSCALL_ARG(f, 0)) {
            region = &proc_regions[i];
            break;
        }
    }
    if (!region) { return UOS_ENOENT; }
    bool creator = region->creator == p->owner, peer = region->peer == p->owner;
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_MAP) {
        if (!peer || region->peer_mapped || !proc_ipc_peer(p, proc_visible_pid(p, proc_ipc_owner(region->creator)))) {
            return UOS_ENOENT;
        }
        int64_t address = vm_attach(p, region, vm_page_kind(region->peer_rights));
        if (address > 0) { region->peer_mapped = true; }
        return address;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_REVOKE) {
        if (!creator || !region->peer) { return UOS_ENOENT; }
        if (region->peer_mapped) {
            struct process *mapped = proc_task(region->peer, true);
            if (mapped && mapped->tables.ready && !vm_change(mapped, region, true, USER_PAGE_RO)) { return UOS_ERROR; }
        }
        (void)vm_release(region, region->peer);
        return 0;
    }
    if (!creator && !(peer && region->peer_mapped)) { return UOS_ENOENT; }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_VM_PROTECT) {
        uint64_t rights = ARCH_SYSCALL_ARG(f, 1);
        if (!vm_rights_valid(rights)) { return UOS_ERROR; }
        if (rights & ~(uint64_t)(creator ? region->owner_rights : region->peer_rights)) { return UOS_EACCES; }
        if (!vm_change(p, region, false, vm_page_kind((unsigned)rights))) { return UOS_ERROR; }
        if (region->demand) { region->live_rights = (unsigned)rights; }
        return 0;
    }
    if (!vm_change(p, region, true, USER_PAGE_RO)) { return UOS_ERROR; }
    if (vm_release(region, p->owner)) { return 0; }
    proc_child_cleanup_failed = true;
    proc_stop_process(p, FAULTED, 126, 0);
    return UOS_ERROR;
}

static bool thread_stack_overlaps(const struct process *owner, uint64_t base, uint64_t proc_length)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        const struct process *thread = proc_task_at(i);
        if (!thread || !thread->thread_stack || thread->parent != owner->slot) { continue; }
        if (base < thread->thread_stack + THREAD_STACK_BYTES && thread->thread_stack < base + proc_length) {
            return true;
        }
    }
    return false;
}

int64_t proc_general_vm_call(struct process *p, const struct exception_frame *f)
{
    uint64_t address = ARCH_SYSCALL_ARG(f, 0), bytes = ARCH_SYSCALL_ARG(f, 1);
    uint64_t proc_length = bytes <= USER_MMAP_SIZE ? (bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1) : 0;
    if ((ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MPROTECT || ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MUNMAP) && proc_length &&
        user_mmap_address(address) && thread_stack_overlaps(p, address, proc_length)) {
        return UOS_EBUSY;
    }
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_MMAP: {
            uint64_t flags = ARCH_SYSCALL_ARG(f, 3), owner = p->owner, handle = ARCH_SYSCALL_ARG(f, 4);
            if ((flags & UOS_MAP_JIT) && exec_signature_required()) { return UOS_EACCES; }
            struct numbered_fd shm = {0};
            if (flags & UOS_MAP_NUMBERED) {
                if (flags & UOS_MAP_ANON) { return UOS_ERROR; }
                if (handle >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
                struct numbered_fd fd = p->numbered[nospec_index(handle, UOS_NUMBERED_FD_MAX)];
                if (fd.kind == FD_SHM) {
                    shm = fd;
                } else if (!(handle = proc_descriptor_file(p, fd, &owner))) {
                    return UOS_EBADF;
                }
                flags &= ~(uint64_t)UOS_MAP_NUMBERED;
            }
            uint64_t as = p->limits[UOS_RLIMIT_AS];
            if (as && (bytes > as || user_vm_mapped_bytes(&p->vm) > as - bytes)) { return UOS_ENOMEM; }
            if (shm.kind) { /* task 578 */
                return user_vm_map_shm(
                    &p->vm, user_mmu_directory(&p->tables), address, bytes, ARCH_SYSCALL_ARG(f, 2), flags,
                    (struct user_shm *)(uintptr_t)shm.token, ARCH_SYSCALL_ARG(f, 5), !(shm.flags & NUMBERED_NO_WRITE));
            }
            if (flags == (UOS_MAP_ANON | UOS_MAP_SHARED)) {
                if (handle || ARCH_SYSCALL_ARG(f, 5) || !bytes) { return UOS_ERROR; }
                struct user_shm *anonymous = user_shm_create();
                if (!anonymous) { return UOS_ENOMEM; }
                user_shm_set_release(proc_pi_forget);
                int64_t result = user_shm_resize(anonymous, bytes);
                if (!result) {
                    result = user_vm_map_shm(
                        &p->vm, user_mmu_directory(&p->tables), address, bytes, ARCH_SYSCALL_ARG(f, 2), UOS_MAP_SHARED,
                        anonymous, 0, true);
                }
                (void)user_shm_put(anonymous);
                return result;
            }
            return user_vm_map(
                &p->vm, user_mmu_directory(&p->tables), address, bytes, ARCH_SYSCALL_ARG(f, 2), flags, owner, handle,
                ARCH_SYSCALL_ARG(f, 5), (p->permissions & UOS_ALLOW_FILE_WRITE) != 0);
        }
        case UOS_SYS_MPROTECT: {
            if ((ARCH_SYSCALL_ARG(f, 2) & UOS_PROT_EXEC) && exec_signature_required()) { return UOS_EACCES; }
            int64_t result = user_vm_protect(&p->vm, p->asid, address, bytes, ARCH_SYSCALL_ARG(f, 2));
            if (!result && !ARCH_SYSCALL_ARG(f, 2)) {
                proc_word_unmapped(p, address, proc_length);
            } else if (!result && !(ARCH_SYSCALL_ARG(f, 2) & UOS_WRITE)) {
                proc_pi_revoke(p, address, proc_length);
            }
            return result;
        }
        case UOS_SYS_MSYNC: return user_vm_sync(&p->vm, address, bytes);
        default: {
            int64_t result = user_vm_unmap(&p->vm, user_mmu_directory(&p->tables), p->asid, address, bytes);
            if (!result) { proc_word_unmapped(p, address, proc_length); }
            if (!proc_charge_image(p, p->map_count, &p->tables)) { proc_child_cleanup_failed = true; }
            return result;
        }
    }
}

struct uos_memory_info proc_memory_snapshot(const struct process *p)
{
    return (struct uos_memory_info){PAGE_SIZE,    USER_HEAP_PAGES,     p->heap.live,
                                    p->heap.peak, p->heap.allocations, p->heap.free_calls};
}

struct uos_memory_pressure proc_pressure_snapshot(const struct process *p)
{
    struct uos_memory_pressure info = p->pressure;
    info.free_pages = USER_HEAP_PAGES - p->heap.live;
    info.largest_run = user_heap_largest_free_run(&p->heap);
    return info;
}

int64_t proc_memory_call(struct process *p, struct exception_frame *f)
{
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MEMORY_PRESSURE) {
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 0), sizeof(struct uos_memory_pressure), true)) {
            return UOS_EFAULT;
        }
        struct uos_memory_pressure info = proc_pressure_snapshot(p);
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 0), &info, sizeof(info), true);
        return 0;
    }
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_MEMORY_INFO) {
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 0), sizeof(struct uos_memory_info), true)) { return UOS_EFAULT; }
        struct uos_memory_info info = proc_memory_snapshot(p);
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 0), &info, sizeof(info), true);
        return 0;
    }
    struct user_heap_ops ops = {heap_allocate_page, heap_release_page, proc_heap_publish, p};
    enum user_heap_result r;
    uint64_t address = 0;
    uint64_t refused = p->pressure.quota_failures;
    if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_ALLOC_PAGES) {
        if (!ARCH_SYSCALL_ARG(f, 0) || ARCH_SYSCALL_ARG(f, 0) > USER_HEAP_PAGES) { return UOS_ERROR; }
        r = user_heap_allocate(&p->heap, p->maps, &p->map_count, (unsigned)ARCH_SYSCALL_ARG(f, 0), &ops, &address);
    } else if (ARCH_SYSCALL_NUMBER(f) == UOS_SYS_RESIZE_PAGES) {
        if (!ARCH_SYSCALL_ARG(f, 1) || ARCH_SYSCALL_ARG(f, 1) > USER_HEAP_PAGES) { return UOS_ERROR; }
        r = user_heap_resize(
            &p->heap, p->maps, &p->map_count, ARCH_SYSCALL_ARG(f, 0), (unsigned)ARCH_SYSCALL_ARG(f, 1), &ops);
    } else {
        r = user_heap_free(&p->heap, p->maps, &p->map_count, ARCH_SYSCALL_ARG(f, 0), &ops);
    }
    if (r == USER_HEAP_CORRUPT) {
        proc_child_cleanup_failed = true;
        proc_stop_process(p, FAULTED, 126, 0);
    }
    switch (r) {
        case USER_HEAP_QUOTA: ++p->pressure.quota_failures; return UOS_ENOMEM;
        case USER_HEAP_FRAGMENTED: ++p->pressure.fragmentation_failures; return UOS_ENOMEM;
        case USER_HEAP_NO_MEMORY: ++p->pressure.backing_failures; return UOS_ENOMEM;
        case USER_HEAP_MAP_FAILED:
            if (p->pressure.quota_failures != refused) { return UOS_ENOMEM; }
            ++p->pressure.mapping_failures;
            break;
        default: break;
    }
    if (r == USER_HEAP_OK && ARCH_SYSCALL_NUMBER(f) != UOS_SYS_ALLOC_PAGES) { proc_word_heap_trimmed(p); }
    return r == USER_HEAP_OK ? (int64_t)address : UOS_ERROR;
}

/* /proc/vmstat (task 560): one "name value" line per counter. */
static void vmstat_line(struct proc_output *out, const char *name, uint64_t value)
{
    proc_text(out, name);
    proc_text(out, " ");
    proc_number(out, value, 10, 0);
    proc_text(out, "\n");
}

void process_proc_vmstat(struct proc_output *out)
{
    struct page_stats pages = pages_stats();
    struct page_reclaim_stats reclaim = page_reclaim_stats();
    struct page_cache_stats cache = page_cache_stats();
    struct user_vm_thp_stats thp = user_vm_thp_stats();
    vmstat_line(out, "nr_free_pages", pages.free_pages);
    vmstat_line(out, "nr_page_cache", cache.pages);
    vmstat_line(out, "page_cache_hits", cache.hits);
    vmstat_line(out, "page_cache_misses", cache.misses);
    vmstat_line(out, "page_cache_evictions", cache.evictions);
    vmstat_line(out, "nr_swap_pages", page_swap_pages());
    vmstat_line(out, "watermark_min", reclaim.min);
    vmstat_line(out, "watermark_low", reclaim.low);
    vmstat_line(out, "watermark_high", reclaim.high);
    vmstat_line(out, "reclaim_direct_runs", reclaim.direct_runs);
    vmstat_line(out, "reclaim_direct_pages", reclaim.direct_pages);
    vmstat_line(out, "reclaim_background_runs", reclaim.background_runs);
    vmstat_line(out, "reclaim_background_pages", reclaim.background_pages);
    vmstat_line(out, "pressure_events", proc_vm_pressure_events);
    vmstat_line(out, "oom_requests", proc_oom.requests);
    vmstat_line(out, "oom_kills", proc_oom.victims);
    vmstat_line(out, "thp_blocks", thp.blocks);
    vmstat_line(out, "thp_splits", thp.splits);
    vmstat_line(out, "thp_fallbacks", thp.fallbacks);
}
