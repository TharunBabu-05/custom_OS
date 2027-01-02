#include "process_internal.h"
#include "accounts.h"

static bool load_segments(
    struct process *p, const struct app_image_plan *plan, const unsigned char *image, bool share, unsigned inode,
    uint64_t revision)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct app_segment *s = &plan->segments[i];
        if (user_mmap_address(s->vaddr)) { continue; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        bool eager = p->debug_child || debug_rsp_attached();
#else
        bool eager = p->debug_child;
#endif
        if (!eager) {
            struct legacy_elf *backing = kvmalloc(sizeof(*backing) + s->filesz);
            if (!backing) { return false; }
            *backing = (struct legacy_elf){.next = p->lazy_elf, .segment = *s, .refs = 1, .share = share};
            proc_copy(backing->data, image + s->offset, s->filesz);
            p->lazy_elf = backing;
            continue;
        }
        enum user_page_kind kind = s->flags & APP_PF_X ? USER_PAGE_RX
            : s->flags & APP_PF_W                      ? USER_PAGE_RW
                                                       : USER_PAGE_RO;
        for (uint64_t at = 0; at < s->memsz; at += PAGE_SIZE) {
            unsigned bytes_here = at < s->filesz ? (unsigned)(s->filesz - at) : 0;
            if (bytes_here > PAGE_SIZE) { bytes_here = PAGE_SIZE; }
            if (!proc_load_elf_page(
                    p, s->vaddr + at, kind, image + s->offset + (bytes_here ? at : 0), bytes_here, share)) {
                return false;
            }
        }
    }
    for (uint64_t va = p->stack_top - USER_STACK_INITIAL_PAGES * PAGE_SIZE; va < p->stack_top; va += PAGE_SIZE) {
        if (!proc_allocate(p, va, USER_PAGE_RW)) { return false; }
    }
    enum user_mmu_result ur = user_mmu_build(
        &p->tables, (const uint64_t *)(uintptr_t)proc_kernel_root, p->maps, p->map_count,
        page_pool_range(PAGE_POOL_USER), &proc_table_ops);
    if (ur == USER_MMU_RELEASE) { proc_child_cleanup_failed = true; }
    if (ur != USER_MMU_OK) {
        console_write("User mapping failed: ");
        console_write(user_mmu_result_text(ur));
        console_write("\n");
        return false;
    }
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct app_segment *s = &plan->segments[i];
        if (user_mmap_address(s->vaddr) &&
            !user_vm_load_cached_segment(
                &p->vm, user_mmu_directory(&p->tables), s, image, share || inode, inode, revision)) {
            return false;
        }
    }
    return true;
}

bool proc_image_entropy(uint64_t *value)
{
    if (platform_random_bytes(value, sizeof(*value)) == BLOCK_OK) { return true; }
    if (proc_entropy_dtb && platform_rng_prepare(proc_entropy_dtb) &&
        platform_random_bytes(value, sizeof(*value)) == BLOCK_OK) {
        return true;
    }
    return arch_random64(value);
}

static bool relocation_store(void *context, uint64_t address, uint64_t value)
{
    struct process *p = context;
    struct user_translation page;
    if (!user_vm_lookup(&p->vm, address, &page) &&
        user_vm_fault(&p->vm, user_mmu_directory(&p->tables), 0, address & ~(PAGE_SIZE - 1), true, UINT32_MAX) !=
            USER_VM_FAULT_OK) {
        return false;
    }
    if (!user_vm_lookup(&p->vm, address, &page) || page.kind != USER_PAGE_RW) { return false; }
    proc_copy((void *)(uintptr_t)page.physical, &value, sizeof(value));
    return true;
}

static bool link_symbol(void *context, const char *name, uint64_t *value)
{
    const struct link_job *job = context;
    for (unsigned i = 0; i < job->count; ++i) {
        const struct link_object *m = &job->module[i];
        if (app_elf_symbol(m->image, &m->plan, &m->dynamic, name, value)) { return true; }
    }
    return false;
}

static bool link_store(void *context, uint64_t address, uint64_t value)
{ return relocation_store(((struct link_job *)context)->process, address, value); }

static bool object_name(const char *name)
{
    if (!name || !*name || *name == '.' || proc_length(name) > RAMFS_NAME_MAX) { return false; }
    for (const char *s = name; *s; ++s) {
        char ch = *s;
        if ((ch < 'a' || ch > 'z') && (ch < 'A' || ch > 'Z') && (ch < '0' || ch > '9') && ch != '.' && ch != '-' &&
            ch != '_') {
            return false;
        }
    }
    return true;
}

static bool
link_path(const struct process *p, const char *name, bool library, bool installed, char path[RAMFS_PATH_MAX])
{
    const char *const roots[] = {"/boot/lib/", "/boot/", "/data/lib/"};
    for (unsigned i = library ? 0 : 1; i < (library && installed ? 3u : 2u); ++i) {
        char requested[RAMFS_PATH_MAX];
        size_t prefix = proc_length(roots[i]);
        proc_copy(requested, roots[i], prefix);
        proc_copy(requested + prefix, name, proc_length(name) + 1);
        bool directory;
        enum fs_result result = vfs_resolve_in(process_root(p), "/", requested, path, &directory, true);
        if (result == FS_NOT_FOUND) { continue; }
        /* A namespace or symlink must not redirect executable dependencies
         * out of the volume selected by the search. */
        return result == FS_OK && !directory && proc_ancestor(i == 2 ? "/data/lib" : "/boot", path);
    }
    return false;
}

static bool open_link_object(
    struct process *p, struct link_object *module, const char *name, uint64_t bias, bool library, bool installed,
    const char *program)
{
    char path[RAMFS_PATH_MAX];
    unsigned pin = 0;
    enum fs_result selected = library ? package_library(program, name, path, &pin) : FS_NOT_FOUND;
    if (selected == FS_NOT_FOUND) {
        if (!link_path(p, name, library, installed, path)) { return false; }
    } else if (selected != FS_OK) {
        return false;
    }
    if (pin) {
        unsigned i = 0;
        while (i < PACKAGE_LINK_PINS && p->package_pins[i]) { ++i; }
        if (i == PACKAGE_LINK_PINS) {
            package_link_release(pin);
            return false;
        }
        p->package_pins[i] = pin;
    }
    uint64_t handle;
    enum fs_result result = kfile_open(UINT64_MAX - 1, "/", path, KFILE_READ, &handle);
    if (result != FS_OK) { return false; }
    uint32_t bytes = 0;
    size_t got = 0;
    result = vfs_file_size(path, &bytes);
    if (result == FS_OK && bytes >= 64 && bytes <= APP_ELF_MAX_BYTES + APP_ELF_SIGNATURE_BYTES) {
        module->image = kvmalloc(bytes);
    }
    bool read =
        module->image && kfile_read(UINT64_MAX - 1, handle, module->image, bytes, &got) == FS_OK && got == bytes;
    (void)kfile_close(UINT64_MAX - 1, handle);
    size_t payload;
    if (!read) { return false; }
    if (!app_elf_authenticate(module->image, bytes, &payload, module->digest, &module->verified)) {
        audit_record(UOS_AUDIT_SIGNATURE, 0, p->uid, (uint64_t)library);
        console_write("ELF dependency signature refused: ");
        console_write(name);
        console_write("\n");
        return false;
    }
    if (app_elf_plan_at(module->image, payload, bias, library, &module->plan) != APP_ELF_OK || !module->plan.bias ||
        module->plan.interpreter_bytes || !app_elf_dynamic(module->image, &module->plan, &module->dynamic)) {
        return false;
    }
    unsigned inode = vfs_v7_file_id(path);
    uint64_t revision = vfs_v7_revision();
    for (unsigned i = 0; i < module->plan.count; ++i) {
        if (!user_vm_load_cached_segment(
                &p->vm, user_mmu_directory(&p->tables), &module->plan.segments[i], module->image, true, inode,
                revision)) {
            return false;
        }
    }
    proc_copy(module->name, name, proc_length(name) + 1);
    return true;
}

static bool dynamic_link(
    struct process *p, const unsigned char *image, const struct app_image_plan *plan,
    const struct app_elf_dynamic *dynamic, const char *program, uint64_t *entry)
{
    static const char interpreter[] = "/boot/LD-OUROS.SO";
    bool interpreted = plan->interpreter_bytes != 0;
    if (interpreted) {
        if (plan->interpreter_bytes != sizeof(interpreter)) { return false; }
        for (unsigned i = 0; i < sizeof(interpreter); ++i) {
            if ((unsigned char)interpreter[i] != image[plan->interpreter + i]) { return false; }
        }
    } else if (!plan->bias || !dynamic->needed_count) {
        return false;
    }
    struct link_job job = {.process = p};
    struct link_object loader = {0};
    struct app_elf_dynamic needed = *dynamic;
    const unsigned char *request_image = image;
    const struct app_image_plan *request_plan = plan;
    uint64_t high = plan->end;
    bool good = false;
    for (unsigned parent = 0;; ++parent) {
        for (unsigned i = 0; i < needed.needed_count; ++i) {
            const char *name = app_elf_string(request_image, request_plan, &needed, needed.needed[i]);
            if (!object_name(name)) { goto done; }
            bool seen = false;
            for (unsigned j = 0; j < job.count; ++j) {
                const char *a = name, *b = job.module[j].name;
                while (*a && *a == *b) {
                    ++a;
                    ++b;
                }
                if (*a == *b) {
                    seen = true;
                    break;
                }
            }
            if (seen) { continue; }
            if (job.count == LINK_OBJECTS) { goto done; }
            struct link_object *module = &job.module[job.count++];
            if (!open_link_object(p, module, name, high, true, proc_ancestor("/data", program), program)) { goto done; }
            high = module->plan.end;
        }
        if (parent >= job.count) { break; }
        const struct link_object *source = &job.module[parent];
        request_image = source->image;
        request_plan = &source->plan;
        needed = source->dynamic;
    }
    if (interpreted &&
        (!open_link_object(p, &loader, interpreter + 6, high, false, false, program) || loader.dynamic.needed_count)) {
        goto done;
    }
    for (unsigned i = 0; i < job.count; ++i) {
        const struct link_object *m = &job.module[i];
        if (!app_elf_relocate(m->image, &m->plan, &m->dynamic, link_symbol, link_store, &job)) { goto done; }
    }
    if (!app_elf_relocate(image, plan, dynamic, link_symbol, link_store, &job) ||
        (interpreted &&
         !app_elf_relocate(loader.image, &loader.plan, &loader.dynamic, link_symbol, link_store, &job))) {
        goto done;
    }
    for (unsigned i = 0; i < job.count; ++i) {
        const struct link_object *module = &job.module[i];
        attest_elf(module->name, module->digest, module->verified);
    }
    if (interpreted) {
        attest_elf(loader.name, loader.digest, loader.verified);
        *entry = loader.plan.entry;
    }
    good = true;
done:
    for (unsigned i = 0; i < job.count; ++i) { (void)kfree(job.module[i].image); }
    (void)kfree(loader.image);
    return good;
}

static bool proc_load_at(
    struct process *p, const char *path, const char *cwd, const struct app_args *args,
    const struct app_environment *env, uint64_t owner)
{
    /* Keep process owners clear of the reserved kernel file-owner IDs. */
    if (!owner && proc_pid_sequence >= (1ULL << 60) - 1) { return false; }
    p->owner = owner ? owner : (1ULL << 63) | ++proc_pid_sequence;
    p->status = UNUSED;
    p->parent = p->wait_child = SERVICE_SLOT_BASE;
    uint64_t h = 0;
    uint32_t bytes = 0;
    size_t n = 0;
    unsigned char *image = process_io.elf;
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    enum fs_result r = vfs_resolve_in(process_root(p), cwd, path, absolute, &directory, true);
    if (r == FS_OK && directory) { r = FS_IS_DIR; }
    if (r == FS_OK && !proc_unveil_allows(p, absolute, UOS_UNVEIL_EXEC)) { r = FS_ACCESS; } /* task 577 */
    if (r == FS_OK) { r = kfile_open(UINT64_MAX - 1, "/", absolute, KFILE_READ, &h); }
    if (r == FS_OK) { r = vfs_file_size(absolute, &bytes); }
    if (r == FS_OK && bytes > APP_ELF_MAX_BYTES + APP_ELF_SIGNATURE_BYTES) { r = FS_FILE_TOO_LARGE; }
    if (r == FS_OK && bytes > sizeof(process_io.elf)) {
        image = kvmalloc(bytes);
        if (!image) { r = FS_NO_MEMORY; }
    }
    if (r == FS_OK) {
        r = kfile_read(UINT64_MAX - 1, h, image, bytes, &n);
        if (r == FS_OK && n != bytes) { r = FS_IO; }
    }
    if (h) { (void)kfile_close(UINT64_MAX - 1, h); }
    if (r != FS_OK) {
        if (image != process_io.elf) { (void)kfree(image); }
        console_write("App load failed: ");
        console_write(ramfs_error(r));
        console_write(": ");
        for (const unsigned char *s = (const unsigned char *)path; *s; ++s) {
            console_putc(*s >= 32 && *s < 127 ? (char)*s : '.');
        }
        console_write("\n");
        return false;
    }
    size_t payload;
    unsigned char digest[32];
    bool verified;
    if (!app_elf_authenticate(image, bytes, &payload, digest, &verified)) {
        audit_record(UOS_AUDIT_SIGNATURE, 0, p->uid, 0);
        console_write("ELF signature refused.\n");
        if (image != process_io.elf) { (void)kfree(image); }
        return false;
    }
    bytes = (uint32_t)payload;
    struct app_image_plan plan;
    uint64_t bias = 0;
    p->stack_top = USER_STACK_TOP;
    if (app_elf_pie(image, bytes)) {
        uint64_t entropy;
        if (!proc_image_entropy(&entropy)) {
            console_write("App load refused: PIE needs platform entropy.\n");
            if (image != process_io.elf) { (void)kfree(image); }
            return false;
        }
        bias = APP_LARGE_BASE + (entropy % USER_ASLR_SLOTS) * PAGE_SIZE;
        p->heap.base = USER_HEAP_ASLR_BASE + ((entropy >> 8) % USER_ASLR_SLOTS) * PAGE_SIZE;
        p->stack_top = USER_STACK_ASLR_BASE + (USER_STACK_PAGES + ((entropy >> 16) % USER_ASLR_SLOTS)) * PAGE_SIZE;
    }
    enum app_elf_result er = app_elf_plan_at(image, bytes, bias, false, &plan);
    if (er != APP_ELF_OK) {
        console_write("ELF rejected: ");
        console_write(app_elf_error(er));
        console_write("\n");
    }
    struct app_elf_dynamic dynamic;
    uint64_t entry = er == APP_ELF_OK ? plan.entry : 0;
    unsigned inode = p->debug_child ? 0 : vfs_v7_file_id(absolute);
    bool loaded = er == APP_ELF_OK && (!p->debug_child || !plan.interpreter_bytes) &&
        app_elf_dynamic(image, &plan, &dynamic) &&
        load_segments(p, &plan, image, !p->debug_child && proc_ancestor("/boot", absolute), inode, vfs_v7_revision());
    if (loaded) {
        bool link_needed = plan.interpreter_bytes != 0;
#ifdef OUROS_RV64_SHARED_CORE
        /* Preserve the RV64 SDK's interpreter-free PIE executable format. */
        link_needed |= dynamic.needed_count != 0;
#endif
        loaded = link_needed
            ? dynamic_link(p, image, &plan, &dynamic, absolute, &entry)
            : !dynamic.needed_count && app_elf_relocate(image, &plan, &dynamic, NULL, relocation_store, p);
        if (!loaded) { console_write("ELF rejected: dynamic linking failed.\n"); }
    }
    if (image != process_io.elf) { (void)kfree(image); }
    if (!loaded) { return false; }
    attest_elf(absolute, digest, verified);
    proc_copy(p->image_sha256, digest, sizeof(p->image_sha256));
    proc_allocate_asid(p);
    arch_frame_init_user(&p->context, entry);
    if (plan.interpreter_bytes) { ARCH_CALL_ARG(&p->context, 0) = plan.entry; }
    /* A new image never inherits FP/SIMD contents from an earlier occupant. */
    p->fp_used = false;
    proc_zero(&p->fp, sizeof(p->fp));
    p->stack_low = p->stack_top - USER_STACK_INITIAL_PAGES * PAGE_SIZE;
    p->sp = p->stack_top - 16;
    p->status = READY;
    p->symbol_bias = plan.bias;
    p->quantum_ticks = UOS_SCHED_NORMAL;
    p->permissions = UOS_POLICY_ALL;
    p->numbered[0].kind = FD_INPUT;
    p->numbered[1].kind = FD_OUTPUT;
    p->numbered[2].kind = FD_CONSOLE;
    size_t i = 0;
    do {
        p->path[i] = absolute[i];
    } while (absolute[i++]);
    proc_copy(p->cwd, cwd, proc_length(cwd) + 1);
    if (args) {
        p->args = *args;
    } else {
        p->args.count = 1;
        p->args.used = (unsigned)proc_length(absolute) + 1;
        proc_copy(p->args.bytes, absolute, p->args.used);
    }
    if (env) {
        p->environment = *env;
    } else {
        app_env_init(&p->environment);
    }
    return true;
}

static int64_t load_owned(
    struct process *p, const char *path, const char *cwd, const struct app_args *args,
    const struct app_environment *env, uint64_t owner)
{
    if (!proc_load_at(p, path, cwd, args, env, owner)) { return UOS_ERROR; }
    if (!proc_charge_image(p, p->map_count, &p->tables)) {
        p->status = UNUSED;
        console_write("App load refused: process page budget exhausted.\n");
        return UOS_ENOMEM;
    }
    p->cwd_mount = vfs_mount_hold(p->cwd);
    return 0;
}

int64_t proc_load(
    struct process *p, const char *path, const char *cwd, const struct app_args *args,
    const struct app_environment *env)
{ return load_owned(p, path, cwd, args, env, 0); }

int64_t proc_load_init(struct process *p, const char *path, const char *cwd, const struct app_args *args)
{ return load_owned(p, path, cwd, args, NULL, PROCESS_INIT_OWNER); }

int64_t proc_replace_image(
    struct process *p, uint64_t address, uint64_t path_address, uint64_t env_address, struct exception_frame *f)
{
    if (proc_has_children()) { return UOS_EBUSY; }
    if (!proc_user_range(p, address, sizeof(struct app_args), false)) { return UOS_EFAULT; }
    struct app_args args;
    proc_user_copy(p, address, &args, sizeof(args), false);
    if (!app_args_valid(&args) || p->execs == UINT64_MAX) { return UOS_ERROR; }
    const char *path = args.bytes;
    const struct app_environment *environment = &p->environment;
    char requested[RAMFS_PATH_MAX];
    struct app_environment updated;
    if (path_address) {
        if (!proc_user_range(p, path_address, sizeof(requested), false)) { return UOS_EFAULT; }
        proc_user_copy(p, path_address, requested, sizeof(requested), false);
        size_t count = 0;
        while (count < sizeof(requested) && requested[count]) { ++count; }
        if (!count || count == sizeof(requested)) { return UOS_ERROR; }
        char canonical[RAMFS_PATH_MAX];
        bool directory;
        enum fs_result access = vfs_resolve_in(process_root(p), p->cwd, requested, canonical, &directory, true);
        if (access != FS_OK) { return proc_numbered_error(access); }
        struct fs_metadata mode;
        if (directory || vfs_metadata(canonical, &mode) != FS_OK || !fs_mode_allows(&mode, 0100)) { return UOS_EACCES; }
        path = requested;
        struct app_environment input = {0};
        if (env_address) {
            if (!proc_user_range(p, env_address, sizeof(input), false)) { return UOS_EFAULT; }
            proc_user_copy(p, env_address, &input, sizeof(input), false);
        }
        if (input.count > APP_ENV_LIMIT) { return UOS_ERROR; }
        app_env_init(&updated);
        for (unsigned i = 0; i < input.count; ++i) {
            const struct app_env_entry *e = &input.entries[i];
            if (app_env_set(&updated, e->name, e->value) != APP_ENV_OK) { return UOS_ERROR; }
        }
        environment = &updated;
    }
    struct process *staged = &process_staging;
    proc_zero(staged, sizeof(*staged));
    staged->namespaces = p->namespaces;
    staged->syscall_filter = p->syscall_filter;
    /* Task 577: the exec-time filter joins the new image's filter, and the
     * unveil list moves over unchanged (the reference transfers). */
    (void)syscall_filter_merge(&staged->syscall_filter, &p->exec_filter);
    staged->unveil = p->unveil;
    staged->next_namespace_pid = p->next_namespace_pid;
    staged->uid = p->uid;
    staged->gid = p->gid;
    staged->cred = p->cred;
    proc_copy(staged->limits, p->limits, sizeof(p->limits));
    staged->permissions = p->permissions;
    staged->file_mask = p->file_mask;
    /* The kernel root is active. Old pages, handles and frame remain intact
     * until every ELF byte, allocation and new table has been prepared. */
    bool loaded = proc_load_at(staged, path, p->cwd, &args, environment, p->owner);
    proc_zero(process_io.elf, sizeof(process_io.elf));
    unsigned old_charge = p->page_charge;
    if (!loaded || !proc_resize_charge(p, proc_image_charge(staged->map_count, &staged->tables, &staged->vm))) {
        if (!proc_release_memory(staged)) { proc_child_cleanup_failed = true; }
        proc_zero(staged, sizeof(*staged));
        return loaded ? UOS_ENOMEM : UOS_ERROR;
    }
    staged->page_charge = p->page_charge;
    staged->group = p->group;
    staged->page_limit = p->page_limit;
    staged->descriptor_limit = p->descriptor_limit;
    staged->parent = p->parent;
    staged->deadline = p->deadline;
    staged->permissions = p->permissions;
    staged->file_mask = p->file_mask;
    staged->vt = p->vt;
    staged->pgid = p->pgid;
    staged->sid = p->sid;
    staged->tty_flags_xor = p->tty_flags_xor;
    staged->uid = p->uid;
    staged->gid = p->gid;
    staged->cred = p->cred;
    proc_copy(staged->limits, p->limits, sizeof(p->limits));
    staged->slot = p->slot;
    staged->kstack_top = p->kstack_top; /* exec runs on this stack */
    staged->last_cpu = p->last_cpu;
    staged->next = p->next;
    staged->ready_link = p->ready_link;
    staged->terminal_idle = p->terminal_idle;
    if (!proc_budget_seconds && p == proc_task_at(0) && !p->execs) {
        staged->deadline = timer_ticks() + timer_frequency() * 30;
    }
    staged->io_failed = p->io_failed;
    staged->pipe_stage = p->pipe_stage;
    staged->calls = p->calls;
    staged->dispatches = p->dispatches;
    staged->quantum_ticks = p->quantum_ticks;
    staged->slice_left = p->slice_left;
    proc_inherit_cpu_policy(staged, p);
    staged->edf = p->edf;
    staged->edf_rejoin = p->edf_rejoin;
    staged->visited = p->visited;
    staged->user_ticks = p->user_ticks;
    staged->ready_ticks = p->ready_ticks;
    staged->user_tick_remainder = p->user_tick_remainder;
    staged->ready_tick_remainder = p->ready_tick_remainder;
    staged->sleeps = p->sleeps;
    staged->wakes = p->wakes;
    staged->lines = p->lines;
    staged->execs = p->execs + 1;
    staged->heap.peak = p->heap.peak;
    staged->heap.allocations = p->heap.allocations;
    staged->heap.free_calls = p->heap.free_calls;
    staged->pressure = p->pressure;
    /* No fallible load operation remains. An allocator corruption during
     * teardown is contained as a process fault, never a return to freed code. */
    proc_pi_revoke(p, 0, UINT64_MAX);
    if (!proc_release_memory(p)) {
        (void)proc_resize_charge(p, old_charge);
        proc_child_cleanup_failed = true;
        proc_stop_process(p, FAULTED, 126, 0);
        (void)proc_release_memory(staged);
        proc_zero(staged, sizeof(*staged));
        return UOS_ERROR;
    }
    deadline_remove(&p->wake);
    proc_poll_close(p);
    (void)kfree(p->signals);
    p->signals = NULL;
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    if (!proc_release_vm(p)) { proc_child_cleanup_failed = true; }
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = p->numbered[i];
        if ((fd.flags & UOS_CLOEXEC) || proc_numbered_ipc(fd.kind) ||
            (!(fd.flags & (NUMBERED_PIPE | NUMBERED_INHERIT | NUMBERED_PTY)) &&
             (proc_numbered_socket(fd.kind) || fd.kind == FD_TIMER || fd.kind == FD_LOCAL))) {
            proc_numbered_close(p, i);
        }
    }
    proc_copy(staged->numbered, p->numbered, sizeof(p->numbered));
    proc_copy(staged->fd_generation, p->fd_generation, sizeof(staged->fd_generation));
    staged->stdin_handle = p->stdin_handle;
    staged->stdout_handle = p->stdout_handle;
    (void)kfile_close_on_exec(p->owner);
    fuse_cancel(proc_numbered_owner(p->owner));
    fb_desktop_canvas_release(p->owner);
    fb_desktop_canvas_release(proc_numbered_owner(p->owner));
    user_timers_close_owner(p->owner);
    keyring_drop(p->owner);
    proc_fp_forget(p);
    staged->cwd_mount = p->cwd_mount;
    proc_copy(p, staged, sizeof(*p));
    proc_zero(staged, sizeof(*staged));
    if (p->asid) { proc_asid_owners[p->asid] = p; }
    proc_record_event(p, UOS_PROCESS_EVENT_EXEC, 0);
    proc_secmon(p, SECMON_EXEC, 0, 0, 0, p->args.bytes); /* task 597 */
    mmu_publish_user_code();
    *f = p->context;
    proc_restore_user_registers(p->sp, p->thread_pointer);
    return 0;
}

static int64_t
streams_copy(struct process *p, uint64_t address, struct uos_stdio *io, char *output, bool append, unsigned permissions)
{
    if (!proc_user_range(p, address, sizeof(*io), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, io, sizeof(*io), false);
    unsigned in = 0, out = 0;
    while (in < sizeof(io->input) && io->input[in]) { ++in; }
    while (out < sizeof(io->output) && io->output[out]) { ++out; }
    if (in == sizeof(io->input) || out == sizeof(io->output) || (append && !out)) { return UOS_ERROR; }
    if (out && !(permissions & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    bool dir;
    const char *root = process_root(p);
    if (out &&
        (io->output[out - 1] == '/' ||
         (!append && vfs_resolve_in(root, p->cwd, io->output, output, &dir, true) != FS_NOT_FOUND) ||
         vfs_prepare_in(root, p->cwd, io->output, output) != FS_OK)) {
        return UOS_ERROR;
    }
    /* Task 577: redirections obey the caller's unveiled paths. */
    if (out && !proc_unveil_allows(p, output, UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE)) { return UOS_EACCES; }
    if (in && proc_unveil_path(p, io->input, UOS_UNVEIL_READ)) { return UOS_EACCES; }
    return 0;
}

static bool inherit_stream(struct process *from, struct process *to, bool input)
{
    unsigned slot = input ? 0 : 1;
    uint64_t handle = input ? from->stdin_handle : from->stdout_handle;
    uint64_t *target = input ? &to->stdin_handle : &to->stdout_handle;
    struct numbered_fd fd = from->numbered[slot];
    if (!*target && fd.kind == FD_LOCAL) {
        if (!local_socket_retain(fd.token)) { return false; }
        to->numbered[slot] = fd;
        return true;
    }
    return !handle || *target ||
        kfile_dup_to(from->owner, handle, to->owner, input ? KFILE_READ : KFILE_WRITE, 0, target) == FS_OK;
}

int64_t proc_spawn(struct process *p, const struct exception_frame *f)
{
    uint64_t call = ARCH_SYSCALL_NUMBER(f), address = ARCH_SYSCALL_ARG(f, 0), seconds = ARCH_SYSCALL_ARG(f, 1),
             streams = ARCH_SYSCALL_ARG(f, 2);
    bool limited = call == UOS_SYS_SPAWN_LIMITED;
    bool extended = limited || call == UOS_SYS_SPAWN_EX;
    uint64_t permissions = limited ? ARCH_SYSCALL_ARG(f, 4) : p->permissions;
    if (permissions > UOS_POLICY_ALL) { return UOS_ERROR; }
    if (permissions & ~(uint64_t)p->permissions) { return UOS_EACCES; }
    uint64_t flags_arg = extended ? ARCH_SYSCALL_ARG(f, 3) : 0;
    bool inherit = (flags_arg & UOS_SPAWN_INHERIT_STREAMS) != 0;
    bool debug = (flags_arg & UOS_SPAWN_DEBUG) != 0, new_group = (flags_arg & UOS_SPAWN_PGROUP) != 0;
    bool foreground = (flags_arg & UOS_SPAWN_FOREGROUND) != 0, restore = (flags_arg & UOS_SPAWN_RESTORE) != 0;
    if (foreground && !new_group) { return UOS_ERROR; }
    if (restore && (limited || debug || streams || (flags_arg & UOS_SPAWN_INHERIT_STREAMS))) { return UOS_ERROR; }
    if (debug &&
        (!extended || limited || proc_remote_dispatch || proc_service_slice || p->debug_child || p->thread_stack ||
         p->permissions != UOS_POLICY_ALL || streams)) {
        return UOS_EACCES;
    }
    flags_arg &= ~(uint64_t)(UOS_SPAWN_INHERIT_STREAMS | UOS_SPAWN_DEBUG | UOS_SPAWN_PGROUP | UOS_SPAWN_FOREGROUND |
                             UOS_SPAWN_RESTORE);
    bool terminal_idle = flags_arg == UOS_SPAWN_TERMINAL_IDLE;
    if (terminal_idle) {
        if (limited || streams || !proc_terminal_can_read(p) || proc_current != proc_terminal_owner_on(p->vt)) {
            return UOS_ENOTTY;
        }
    } else if (flags_arg > UOS_SPAWN_STDOUT_APPEND || (flags_arg && !streams)) {
        return UOS_ERROR;
    }
    bool redirected = extended ? streams != 0 : call != UOS_SYS_SPAWN;
    bool append = call == UOS_SYS_SPAWN_APPEND || (extended && flags_arg == UOS_SPAWN_STDOUT_APPEND);
    unsigned limit = call == UOS_SYS_SPAWN_EX && !redirected ? UOS_SPAWN_TIMEOUT_MAX : 30;
    if (proc_current >= SERVICE_SLOT_BASE || p->pipe_stage || !seconds || seconds > limit) { return UOS_ERROR; }
    unsigned children = 0;
    for (unsigned i = 0; i < proc_total; ++i) {
        const struct process *child = proc_task_at(i);
        children += proc_is_child(proc_current, child) && !child->thread_stack;
    }
    if (p->limits[UOS_RLIMIT_NPROC] && children >= p->limits[UOS_RLIMIT_NPROC]) { return UOS_EAGAIN; }
    if (children >= (extended ? UOS_JOB_MAX : 2)) { return UOS_ERROR; }
    unsigned slot = proc_free_foreground_slot();
    if (slot == NO_TASK) { return UOS_ERROR; }
    if (!proc_user_range(p, address, sizeof(struct app_args), false)) { return UOS_EFAULT; }
    struct app_args args;
    proc_user_copy(p, address, &args, sizeof(args), false);
    if (!app_args_valid(&args)) { return UOS_ERROR; }
    struct uos_stdio io = {0};
    char output[RAMFS_PATH_MAX];
    if (redirected) {
        int64_t result = streams_copy(p, streams, &io, output, append, (unsigned)permissions);
        if (result) { return result; }
    }
    unsigned flags = KFILE_WRITE | KFILE_CREATE | (append ? KFILE_APPEND : KFILE_EXCL);
    if (!proc_group_admit(p)) { return UOS_EAGAIN; } /* pids.max (task 583) */
    struct process *child = proc_allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->namespaces = p->namespaces;
    child->debug_child = debug;
    child->syscall_filter = p->syscall_filter;
    proc_unveil_inherit(child, p);
    proc_job_inherit(child, p, false);
    proc_inherit_group(child, p);
    /* Task 579: a restore loads the saved image and state instead. */
    int64_t result = restore ? proc_checkpoint_restore(p, child, args.bytes)
                             : proc_load(child, args.bytes, p->cwd, &args, &p->environment);
    if (!result && new_group) { /* the PID exists once loaded */
        child->pgid = process_pid(child);
        if (foreground) { proc_job_foreground(p, child); }
    }
    if (result ||
        (io.input[0] &&
         kfile_open_in(child->owner, process_root(p), p->cwd, io.input, KFILE_READ, &child->stdin_handle) != FS_OK) ||
        (io.output[0] && kfile_open(child->owner, "/", output, flags, &child->stdout_handle) != FS_OK) ||
        (inherit && (!inherit_stream(p, child, true) || !inherit_stream(p, child, false)))) {
        if (!proc_release(child)) { proc_child_cleanup_failed = true; }
        if (!proc_free_task(slot)) { proc_child_cleanup_failed = true; }
        proc_zero(process_io.elf, sizeof(process_io.elf));
        return result ? result : UOS_ERROR;
    }
    proc_zero(process_io.elf, sizeof(process_io.elf));
    child->parent = proc_current;
    child->deadline = timer_ticks() + timer_frequency() * seconds;
    child->vt = p->vt;
    child->tty_flags_xor = p->tty_flags_xor;
    child->uid = p->uid;
    child->gid = p->gid;
    child->cred = p->cred;
    proc_copy(child->limits, p->limits, sizeof(p->limits));
    child->terminal_idle = terminal_idle;
    child->listen_binding = p->listen_binding;
    child->quantum_ticks = p->quantum_ticks;
    child->permissions = (unsigned)permissions;
    child->file_mask = p->file_mask;
    if (debug) {
        child->permissions &= ~(unsigned)UOS_ALLOW_SPAWN;
        child->suspended_at = timer_ticks();
        child->debug_stop = UOS_DEBUG_ENTRY;
    }
    proc_inherit_cpu_policy(child, p);
    proc_assign_namespace_pids(child, false);
    proc_set_status(child, READY);
    if (slot >= proc_total) { proc_total = slot + 1; }
    ++proc_children_spawned;
    proc_record_event(child, UOS_PROCESS_EVENT_START, 0);
    mmu_publish_user_code();
    proc_secmon(p, SECMON_SPAWN, 0, 0, 0, NULL); /* task 597: as the parent, */
    proc_secmon(p, SECMON_EXEC, 0, 0, 0, args.bytes); /* whose ancestry decides */
    return (int64_t)proc_visible_pid(p, child);
}

int64_t proc_pipeline_start(struct process *p, struct exception_frame *f)
{
    bool chain = ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PIPE_CHAIN;
    bool inherit = chain && (ARCH_SYSCALL_ARG(f, 4) & UOS_PIPE_INHERIT_STREAMS);
    uint64_t count = chain ? ARCH_SYSCALL_ARG(f, 1) : 2;
    if (count < 2 || count > UOS_PIPE_STAGES ||
        (chain && ARCH_SYSCALL_ARG(f, 4) > (UOS_PIPE_APPEND | UOS_PIPE_INHERIT_STREAMS)) || proc_channel.proc_active ||
        proc_current >= SERVICE_SLOT_BASE || p->pipe_stage || (!inherit && p->parent != SERVICE_SLOT_BASE) ||
        proc_has_children() || !ARCH_SYSCALL_ARG(f, 2) || ARCH_SYSCALL_ARG(f, 2) > 30) {
        return UOS_ERROR;
    }
    bool append =
        chain ? (ARCH_SYSCALL_ARG(f, 4) & UOS_PIPE_APPEND) != 0 : ARCH_SYSCALL_NUMBER(f) == UOS_SYS_PIPE_APPEND;
    if (append && !ARCH_SYSCALL_ARG(f, 3)) { return UOS_ERROR; }
    struct app_args args[UOS_PIPE_STAGES];
    if (chain) {
        size_t bytes = (size_t)count * sizeof(args[0]);
        if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, 0), bytes, false)) { return UOS_EFAULT; }
        proc_user_copy(p, ARCH_SYSCALL_ARG(f, 0), args, bytes, false);
    } else {
        for (unsigned i = 0; i < 2; ++i) {
            if (!proc_user_range(p, ARCH_SYSCALL_ARG(f, i), sizeof(args[i]), false)) { return UOS_EFAULT; }
            proc_user_copy(p, ARCH_SYSCALL_ARG(f, i), &args[i], sizeof(args[i]), false);
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!app_args_valid(&args[i])) { return UOS_ERROR; }
    }
    struct uos_stdio io = {0};
    char output[RAMFS_PATH_MAX];
    if (ARCH_SYSCALL_ARG(f, 3)) {
        int64_t result = streams_copy(p, ARCH_SYSCALL_ARG(f, 3), &io, output, append, p->permissions);
        if (result) { return result; }
    }
    unsigned flags = KFILE_WRITE | KFILE_CREATE | (append ? KFILE_APPEND : KFILE_EXCL);
    unsigned slots[UOS_PIPE_STAGES], found = 0;
    for (unsigned i = 0;
         i < SERVICE_SLOT_BASE && (!proc_foreground_limit || i < proc_foreground_limit) && found < count; ++i) {
        if (!proc_task_at(i)) { slots[found++] = i; }
    }
    if (found != count) { return UOS_ERROR; }
    unsigned prepared = 0;
    int64_t error = UOS_ERROR;
    for (unsigned i = 0; i < count; ++i) {
        if (!proc_group_admit(p)) {
            error = UOS_EAGAIN;
            goto fail;
        }
        struct process *stage = proc_allocate_task(slots[i]);
        if (!stage) {
            error = UOS_ENOMEM;
            goto fail;
        }
        stage->namespaces = p->namespaces;
        stage->syscall_filter = p->syscall_filter;
        proc_unveil_inherit(stage, p);
        proc_job_inherit(stage, p, false);
        proc_inherit_group(stage, p);
        ++prepared;
        int64_t result = proc_load(stage, args[i].bytes, p->cwd, &args[i], &p->environment);
        if (result) {
            error = result;
            goto fail;
        }
    }
    struct process *first = proc_task_at(slots[0]), *last = proc_task_at(slots[count - 1]);
    uint64_t staged_output = 0;
#ifdef OUROS_RV64_SHARED_CORE
    if (io.output[0] && vfs_on_v7(output)) { flags |= KFILE_STAGE; }
#endif
    if ((io.input[0] &&
         kfile_open_in(first->owner, process_root(p), p->cwd, io.input, KFILE_READ, &first->stdin_handle) != FS_OK) ||
        (io.output[0] && kfile_open(last->owner, "/", output, flags, &last->stdout_handle) != FS_OK) ||
        (inherit && (!inherit_stream(p, first, true) || !inherit_stream(p, last, false)))) {
        goto fail;
    }
    if ((flags & KFILE_STAGE) &&
        kfile_dup_to(last->owner, last->stdout_handle, PROCESS_PIPE_OUTPUT_OWNER, KFILE_WRITE, 0, &staged_output) !=
            FS_OK) {
        goto fail;
    }
    uint64_t deadline = timer_ticks() + timer_frequency() * ARCH_SYSCALL_ARG(f, 2);
    for (unsigned i = 0; i < count; ++i) {
        struct process *stage = proc_task_at(slots[i]);
        stage->parent = proc_current;
        stage->deadline = deadline;
        stage->pipe_stage = i + 1;
        stage->vt = p->vt;
        proc_channel.slots[i] = slots[i];
        stage->quantum_ticks = p->quantum_ticks;
        stage->permissions = p->permissions;
        stage->file_mask = p->file_mask;
        proc_inherit_cpu_policy(stage, p);
        stage->uid = p->uid;
        stage->gid = p->gid;
        stage->cred = p->cred;
        proc_copy(stage->limits, p->limits, sizeof(p->limits));
        proc_assign_namespace_pids(stage, false);
        proc_set_status(stage, READY);
        proc_record_event(stage, UOS_PROCESS_EVENT_START, 0);
        if (i + 1 < count) { byte_pipe_init(&proc_channel.rings[i]); }
    }
    proc_zero(process_io.elf, sizeof(process_io.elf));
    proc_channel.proc_active = true;
    proc_channel.attached = true;
    proc_channel.parent = proc_current;
    proc_channel.count = (unsigned)count;
    proc_channel.staged_output = staged_output;
    proc_set_status(p, CHILD_WAIT);
    if (slots[count - 1] >= proc_total) { proc_total = slots[count - 1] + 1; }
    proc_children_spawned += count;
    ++proc_pipe_runs;
    proc_input_clear_on(p->vt);
    mmu_publish_user_code();
    return 0;
fail:
    for (unsigned i = 0; i < prepared; ++i) {
        struct process *stage = proc_task_at(slots[i]);
        if (!proc_release(stage)) { proc_child_cleanup_failed = true; }
        if (!proc_free_task(slots[i])) { proc_child_cleanup_failed = true; }
    }
    proc_zero(process_io.elf, sizeof(process_io.elf));
    return error;
}
