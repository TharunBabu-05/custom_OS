#include "runtime_internal.h"

struct app rv_apps[DEPTH];
struct record_locks rv_file_records;
struct app rv_stages_pool[UOS_PIPE_STAGES];
static struct rv_pipe rings[UOS_PIPE_STAGES - 1];
static bool pipeline_live;
const char *rv_pipeline_destination;
static struct app *running[RV_HARTS];
struct fat32_volume rv_boot_volume;
struct persist_volume rv_data_volume;
struct block_device rv_v7_device;
struct ourfs_v7_volume rv_v7_volume;
bool rv_v7_failed;
static const uint64_t *shared_root;
static uint64_t next_pid = 1;
static unsigned owner_hart;
static bool worker_online;
static unsigned worker_dispatches, pipeline_overlaps, preempted_harts;
unsigned rv_network_generation, rv_network_parks;
bool rv_skip_lf;
/* The runtime and its user page tables are currently owned by one hart. */
static uint8_t user_page_refs[RV_ARENA_BYTES / RV_PAGE];
static unsigned cow_copies, cow_promotions;
/* Cache entries are weak references. The final mapping clears its entry. */
static uint64_t library_pages[LIB_PAGES];
static unsigned library_text_reuses, library_rodata_reuses;

static uint64_t pte(uint64_t address) { return address >> 2; }
uint64_t rv_slot_pa(const struct app *app, unsigned slot) { return (app->leaf[slot] >> 10) << 12; }
static uint8_t *user_refs(uint64_t physical)
{
    if (physical < RV_ARENA || physical - RV_ARENA >= RV_ARENA_BYTES || physical % RV_PAGE) {
        rv_fail("RV64 user page outside arena");
    }
    return &user_page_refs[(physical - RV_ARENA) / RV_PAGE];
}
static uint64_t alloc_user_page(void)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return 0; }
    uint8_t *refs = user_refs(physical);
    if (*refs) { rv_fail("RV64 user page allocated twice"); }
    *refs = 1;
    return physical;
}
static void release_user_page(uint64_t physical)
{
    uint8_t *refs = user_refs(physical);
    if (!*refs) { rv_fail("RV64 user page reference underflow"); }
    if (--*refs) { return; }
    memset((void *)(uintptr_t)physical, 0, RV_PAGE);
    if (!page_free(physical)) { rv_fail("RV64 user page leak"); }
}
static void map_page_pa(struct app *app, unsigned slot, uint64_t physical, unsigned flags)
{ app->leaf[slot] = pte(physical) | 0xd1 | flags; }
static uint64_t alloc_slot_page(struct app *app, unsigned slot, unsigned flags)
{
    if (slot >= USER_SLOTS || (app->leaf[slot] & 1)) { return 0; }
    uint64_t pa = alloc_user_page();
    if (!pa) { return 0; }
    memset((void *)(uintptr_t)pa, 0, RV_PAGE);
    map_page_pa(app, slot, pa, flags);
    return pa;
}
static void unmap_slot_page(struct app *app, unsigned slot)
{
    if (slot >= USER_SLOTS || !(app->leaf[slot] & 1)) { return; }
    uint64_t pa = rv_slot_pa(app, slot);
    app->leaf[slot] = 0;
    if (slot >= LIB_FIRST && slot < IMAGE_PAGES && library_pages[slot - LIB_FIRST] == pa && *user_refs(pa) == 1) {
        library_pages[slot - LIB_FIRST] = 0;
    }
    release_user_page(pa);
}
static bool make_private(struct app *app, unsigned slot)
{
    uint64_t entry = app->leaf[slot];
    if (!(entry & USER_COW)) { return true; }
    uint64_t physical = rv_slot_pa(app, slot);
    if (*user_refs(physical) > 1) {
        uint64_t page = alloc_user_page();
        if (!page) { return false; }
        memcpy((void *)(uintptr_t)page, (const void *)(uintptr_t)physical, RV_PAGE);
        release_user_page(physical);
        physical = page;
        ++cow_copies;
    } else {
        ++cow_promotions;
    }
    map_page_pa(app, slot, physical, (unsigned)(entry & USER_R) | USER_W);
    uintptr_t va = RV_USER_CODE + (uint64_t)slot * RV_PAGE;
    __asm__ volatile("sfence.vma %0,zero" ::"r"(va) : "memory");
    return true;
}
bool rv_check_user_range(const struct app *app, uint64_t address, size_t size, unsigned rights)
{
    if (!app || address < RV_USER_CODE) { return false; }
    uint64_t offset = address - RV_USER_CODE;
    if (offset >= (uint64_t)USER_SLOTS * RV_PAGE || size > (uint64_t)USER_SLOTS * RV_PAGE - offset) { return false; }
    uint64_t end = (offset + (size ? size - 1 : 0)) / RV_PAGE;
    for (uint64_t i = offset / RV_PAGE; i <= end; ++i) {
        uint64_t entry = app->leaf[i];
        if (entry & USER_COW) { entry |= USER_W; }
        if ((entry & (1 | rights)) != (1 | rights)) { return false; }
    }
    return true;
}
bool rv_copy_from_user(const struct app *app, void *dst, uint64_t address, size_t size)
{
    if ((size && !dst) || !rv_check_user_range(app, address, size, USER_R)) { return false; }
    uint8_t *out = dst;
    uint64_t offset = address - RV_USER_CODE;
    for (size_t done = 0; done < size;) {
        unsigned slot = (unsigned)((offset + done) / RV_PAGE);
        size_t page_off = (size_t)((offset + done) % RV_PAGE);
        size_t chunk = RV_PAGE - page_off;
        if (chunk > size - done) { chunk = size - done; }
        memcpy(out + done, (const void *)(uintptr_t)(rv_slot_pa(app, slot) + page_off), chunk);
        done += chunk;
    }
    return true;
}
int64_t rv_prepare_user_write(struct app *app, uint64_t address, size_t size)
{
    if (!rv_check_user_range(app, address, size, USER_R | USER_W)) { return UOS_EFAULT; }
    if (size) {
        uint64_t offset = address - RV_USER_CODE;
        for (uint64_t i = offset / RV_PAGE; i <= (offset + size - 1) / RV_PAGE; ++i) {
            if (!make_private(app, (unsigned)i)) { return UOS_ENOMEM; }
        }
    }
    return 0;
}
bool rv_copy_to_user(struct app *app, uint64_t address, const void *src, size_t size)
{
    if ((size && !src) || rv_prepare_user_write(app, address, size) < 0) { return false; }
    const uint8_t *in = src;
    uint64_t offset = address - RV_USER_CODE;
    for (size_t done = 0; done < size;) {
        unsigned slot = (unsigned)((offset + done) / RV_PAGE);
        size_t page_off = (size_t)((offset + done) % RV_PAGE);
        size_t chunk = RV_PAGE - page_off;
        if (chunk > size - done) { chunk = size - done; }
        memcpy((void *)(uintptr_t)(rv_slot_pa(app, slot) + page_off), in + done, chunk);
        done += chunk;
    }
    return true;
}
static void release(struct app *p)
{
    if (p->child_pending) { release(p + 1); }
    record_release(&rv_file_records, (uintptr_t)p, 0);
    rv_hv_owner_close((uintptr_t)p);
    udp_close_owner((uintptr_t)p);
    tcp_close_owner((uintptr_t)p, rv_time() / (timer_frequency() / 1000));
    for (unsigned i = 0; i < HANDLES; ++i) {
        if (p->files[i].buf) {
            (void)kfree(p->files[i].buf);
            p->files[i].buf = NULL;
        }
    }
    for (unsigned i = 0; i < USER_SLOTS; ++i) {
        if (p->leaf[i] & 1) { unmap_slot_page(p, i); }
    }
    memset(p, 0, sizeof(*p));
}
static void prepare_tables(struct app *p)
{
    memset(p->root, 0, sizeof(p->root));
    memset(p->middle, 0, sizeof(p->middle));
    memset(p->leaf, 0, sizeof(p->leaf));
    memset(&p->fpu, 0, sizeof(p->fpu));
    memset(p->regions, 0, sizeof(p->regions));
    memset(p->pi_locks, 0, sizeof(p->pi_locks));
    memcpy(p->root, shared_root, RV_PAGE);
    p->root[RV_USER_CODE >> 30] = pte((uintptr_t)p->middle) | 1;
    p->middle[0] = pte((uintptr_t)p->leaf) | 1;
}
static bool prepare(struct app *p)
{
    prepare_tables(p);
    for (unsigned i = STACK_FIRST; i < USER_SLOTS; ++i) {
        if (!alloc_slot_page(p, i, USER_R | USER_W)) {
            release(p);
            return false;
        }
    }
    return true;
}
struct elf_module {
    unsigned char *image;
    size_t bytes;
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
};
enum { ELF_LIBRARY_LIMIT = 8 };
struct elf_link {
    struct app *app;
    struct elf_module application, libraries[ELF_LIBRARY_LIMIT];
    const char *names[ELF_LIBRARY_LIMIT];
    bool visiting[ELF_LIBRARY_LIMIT];
    unsigned count;
    uint64_t next;
};

static bool read_elf(const char *path, struct elf_module *module)
{
    struct fat32_entry entry;
    if (!path || fat32_lookup(&rv_boot_volume, path, &entry) != FS_OK || entry.directory || !entry.size ||
        entry.size > IMAGE_PAGES * RV_PAGE) {
        return false;
    }
    module->image = kmalloc(entry.size);
    if (!module->image) { return false; }
    module->bytes = entry.size;
    size_t got;
    return fat32_read(&rv_boot_volume, &entry, 0, module->image, entry.size, &got) == FS_OK && got == entry.size;
}

static bool read_application(struct app *app, const char *name, struct elf_module *module)
{
    if (!rv_data_route(app, name)) { return read_elf(rv_boot_path(app, name), module); }
    char path[RAMFS_PATH_MAX];
    bool directory;
    uint64_t bytes;
    if (!rv_v7_volume.inode_count || rv_v7_failed || !rv_data_path(app, name, path) ||
        ourfs_v7_stat(&rv_v7_volume, path, &directory, &bytes) != FS_OK || directory || !bytes ||
        bytes > IMAGE_PAGES * RV_PAGE) {
        return false;
    }
    module->image = kmalloc((size_t)bytes);
    if (!module->image) { return false; }
    module->bytes = (size_t)bytes;
    size_t got;
    return rv_data_read(path, 0, module->image, module->bytes, &got) == FS_OK && got == module->bytes;
}

static bool load_dependencies(struct elf_link *link, const struct elf_module *parent)
{
    for (unsigned i = 0; i < parent->dynamic.needed_count; ++i) {
        const char *name = app_elf_string(parent->image, &parent->plan, &parent->dynamic, parent->dynamic.needed[i]);
        if (!name || !*name || rv_equals(name, ".") || rv_equals(name, "..")) { return false; }
        const char *c = name;
        for (; *c; ++c) {
            if (c - name == 48) { return false; }
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' ||
                  *c == '_' || *c == '-')) {
                return false;
            }
        }
        unsigned index = 0;
        while (index < link->count && !rv_equals(link->names[index], name)) { ++index; }
        if (index < link->count) {
            if (link->visiting[index]) { return false; }
            continue;
        }
        if (index == ELF_LIBRARY_LIMIT || link->next >= IMAGE_END) { return false; }
        ++link->count;
        link->names[index] = name;
        link->visiting[index] = true;
        char path[64] = "/lib/";
        memcpy(path + 5, name, (size_t)(c - name) + 1);
        struct elf_module *lib = &link->libraries[index];
        if (!read_elf(path, lib) ||
            app_elf_plan_at(lib->image, lib->bytes, link->next, true, &lib->plan) != APP_ELF_OK ||
            lib->plan.end > IMAGE_END || !lib->plan.dynamic_bytes ||
            !app_elf_dynamic(lib->image, &lib->plan, &lib->dynamic)) {
            return false;
        }
        link->next = (lib->plan.end + RV_PAGE - 1) & ~(uint64_t)(RV_PAGE - 1);
        if (!load_dependencies(link, lib)) { return false; }
        link->visiting[index] = false;
    }
    return true;
}

static bool plan_elf(struct elf_link *link)
{
    struct elf_module *app = &link->application;
    if (app_elf_plan(app->image, app->bytes, &app->plan) != APP_ELF_OK || app->plan.interpreter_bytes ||
        !app_elf_dynamic(app->image, &app->plan, &app->dynamic)) {
        return false;
    }
    uint64_t end = IMAGE_END;
    if (app->dynamic.needed_count) {
        if (!load_dependencies(link, app)) { return false; }
        end = LIB_BASE - RV_PAGE;
    } else if (app->dynamic.plt_bytes) {
        return false;
    }
    if (app->plan.end > end) { return false; }
    if (app_elf_pie(app->image, app->bytes)) {
        uint32_t sample;
        unsigned placements = (unsigned)((end - app->plan.end) / RV_PAGE);
        uint64_t bias = RV_USER_CODE;
        if (placements && virtio_rng_read(&sample, sizeof(sample)) == BLOCK_OK) {
            bias += (uint64_t)(1 + sample % placements) * RV_PAGE;
        }
        return app_elf_plan_at(app->image, app->bytes, bias, false, &app->plan) == APP_ELF_OK;
    }
    return true;
}

static bool map_elf(struct app *app, const struct elf_module *module, bool library)
{
    for (unsigned i = 0; i < module->plan.count; ++i) {
        const struct app_segment *s = &module->plan.segments[i];
        unsigned first = (unsigned)((s->vaddr - RV_USER_CODE) / RV_PAGE);
        bool writable = (s->flags & APP_PF_W) != 0;
        for (uint64_t page = 0; page < s->memsz; page += RV_PAGE) {
            unsigned slot = first + (unsigned)(page / RV_PAGE);
            uint64_t *cache = library && !writable ? &library_pages[slot - LIB_FIRST] : NULL;
            if (cache && *cache) {
                uint8_t *refs = user_refs(*cache);
                if (*refs == UINT8_MAX || (app->leaf[slot] & 1)) { return false; }
                ++*refs;
                map_page_pa(app, slot, *cache, USER_R);
                continue;
            }
            uint64_t pa = alloc_slot_page(app, slot, USER_R | (writable ? USER_W : 0));
            if (!pa) { return false; }
            if (page < s->filesz) {
                size_t chunk = s->filesz - page < RV_PAGE ? (size_t)(s->filesz - page) : RV_PAGE;
                memcpy((void *)(uintptr_t)pa, module->image + s->offset + page, chunk);
            }
        }
    }
    return true;
}

static bool resolve_elf(void *context, const char *name, uint64_t *value)
{
    const struct elf_link *link = context;
    for (unsigned i = 0; i < link->count; ++i) {
        const struct elf_module *lib = &link->libraries[i];
        if (app_elf_symbol(lib->image, &lib->plan, &lib->dynamic, name, value)) { return true; }
    }
    return false;
}

static bool store_elf(void *context, uint64_t address, uint64_t value)
{
    struct app *app = ((struct elf_link *)context)->app;
    return value < IMAGE_END && rv_check_user_range(app, value, 1, USER_R) &&
        rv_copy_to_user(app, address, &value, sizeof(value));
}

static void seal_elf(struct app *app, const struct elf_module *module, bool library)
{
    for (unsigned i = 0; i < module->plan.count; ++i) {
        const struct app_segment *s = &module->plan.segments[i];
        unsigned first = (unsigned)((s->vaddr - RV_USER_CODE) / RV_PAGE);
        unsigned rights = USER_R | (s->flags & APP_PF_W ? USER_W : 0) | (s->flags & APP_PF_X ? USER_X : 0);
        for (unsigned page = 0; page < (s->memsz + RV_PAGE - 1) / RV_PAGE; ++page) {
            unsigned slot = first + page;
            uint64_t pa = rv_slot_pa(app, slot);
            map_page_pa(app, slot, pa, rights);
            if (library && !(rights & USER_W)) {
                uint64_t *cache = &library_pages[slot - LIB_FIRST];
                if (*cache == pa) {
                    if (rights & USER_X) {
                        ++library_text_reuses;
                    } else {
                        ++library_rodata_reuses;
                    }
                }
                *cache = pa;
            }
        }
    }
}

static bool load(struct app *app, const struct app_args *args)
{
    struct elf_link *link = kmalloc(sizeof(*link));
    if (!link) { return false; }
    memset(link, 0, sizeof(*link));
    link->app = app;
    link->next = LIB_BASE;
    struct elf_module *exe = &link->application;
    bool ok = read_application(app, args->bytes, exe) && plan_elf(link) && prepare(app) && map_elf(app, exe, false);
    bool cache = link->count == 1 && rv_equals(link->names[0], "libuos.so");
    for (unsigned i = 0; ok && i < link->count; ++i) { ok = map_elf(app, &link->libraries[i], cache); }
    for (unsigned i = 0; ok && i < link->count; ++i) {
        struct elf_module *lib = &link->libraries[i];
        ok = app_elf_relocate(lib->image, &lib->plan, &lib->dynamic, resolve_elf, store_elf, link);
    }
    ok = ok && app_elf_relocate(exe->image, &exe->plan, &exe->dynamic, resolve_elf, store_elf, link);
    if (ok) {
        seal_elf(app, exe, false);
        for (unsigned i = 0; i < link->count; ++i) { seal_elf(app, &link->libraries[i], cache); }
        app->entry = exe->plan.entry;
        app->args = *args;
        struct sha256 hash;
        sha256_init(&hash);
        sha256_update(&hash, exe->image, exe->bytes);
        sha256_final(&hash, app->image_sha256);
    }
    for (unsigned i = 0; i < link->count; ++i) {
        if (!kfree(link->libraries[i].image)) { rv_fail("RV64 library staging release"); }
    }
    if (!kfree(exe->image) || !kfree(link)) { rv_fail("RV64 ELF staging release"); }
    return ok;
}
void rv_set_deadline(uint64_t deadline)
{
    if (rv_sbi(0x54494d45, 0, deadline, 0, 0)) { rv_fail("RV64 user timer"); }
}
static uint64_t address_space(const struct app *app) { return (UINT64_C(8) << 60) | ((uintptr_t)app->root >> 12); }

static void execute(struct app *app, uint64_t deadline, const uint64_t *regs)
{
    uint64_t status = irq_save();
    unsigned hart = rv_hart();
    struct app *parent = running[hart];
    if (parent) { rv_fp_save(&parent->fpu); }
    app->deadline = deadline;
    running[hart] = app;
    uint64_t slice = rv_time() + PIPE_SLICE_MS * (timer_frequency() / 1000);
    rv_set_deadline((app->streaming || hart != owner_hart || app->deferred) && slice < deadline ? slice : deadline);
    rv_fp_restore(&app->fpu);
    app->user_entered = rv_time();
    app->user_trapped = 0;
    struct exception_frame frame = {.sepc = app->entry};
    if (regs) { memcpy(frame.regs, regs, sizeof(frame.regs)); }
    rv_satp(address_space(app));
    arch_enter_user(&frame, regs ? regs[RV_SP] : USER_TOP, frame.regs[RV_TP], 0);
    rv_fp_save(&app->fpu);
    running[hart] = parent;
    if (parent) {
        rv_fp_restore(&parent->fpu);
        rv_satp(address_space(parent));
    }
    rv_set_deadline(parent ? parent->deadline : UINT64_MAX);
    irq_restore(status);
}

bool rv_runtime_active(void) { return running[rv_hart()] != NULL; }

static void worker_slice(void *context)
{
    struct app *app = context;
    execute(app, app->deadline, app->resumed ? app->context : NULL);
}

static bool start_worker_slice(struct app *app, uint64_t deadline)
{
    if (!worker_online || app->deferred) { return false; }
    app->deadline = deadline;
    return rv_smp_worker_start(worker_slice, app);
}

static void run_foreground(struct app *app, uint64_t deadline, const uint64_t *regs, bool return_on_record)
{
    if (regs) {
        memcpy(app->context, regs, sizeof(app->context));
        app->resumed = true;
    }
    while (!app->finished) {
        if (app->pipe_wait == PIPE_RECORD_WAIT) {
            if (return_on_record) { break; }
            uint64_t next = rv_time() + timer_frequency() / 1000;
            rv_wait_irq(next < app->record_until ? next : app->record_until);
            app->pipe_wait = PIPE_READY;
        }
        if (start_worker_slice(app, deadline)) {
            rv_smp_worker_join();
            ++worker_dispatches;
        } else {
            execute(app, deadline, app->resumed ? app->context : NULL);
        }
    }
}
static unsigned finish(struct app *app, int status)
{
    app->status = status;
    app->finished = true;
    if (app->streaming) {
        tcp_close_owner((uintptr_t)app, rv_time() / (timer_frequency() / 1000));
        udp_close_owner((uintptr_t)app);
        ++rv_network_generation;
        app->pipe_wait = PIPE_FINISHED;
        if (app->reader) { app->reader->reader_closed = true; }
        if (app->writer) { app->writer->writer_closed = true; }
    }
    rv_satp(rv_kernel_satp);
    return 1;
}
static int64_t pipe_chain(struct app *, const struct app_args *, unsigned, uint64_t, const struct uos_stdio *, bool);
static uint64_t allocate_pid(struct app *parent)
{ return parent->pid_namespace ? parent->pid_namespace->next_namespace_pid++ : next_pid++; }

static uint64_t inherit_pid(struct app *parent, struct app *child, bool new_namespace)
{
    uint64_t visible = allocate_pid(parent);
    child->pid_namespace = new_namespace ? child : parent->pid_namespace;
    child->pid = new_namespace ? 1 : visible;
    if (new_namespace) { child->next_namespace_pid = 2; }
    return visible;
}
int64_t rv_spawn(struct app *p, uint64_t args_va, uint64_t seconds, uint64_t io, uint64_t flags)
{
    struct app_args args;
    if (!rv_copy_from_user(p, &args, args_va, sizeof(args))) { return UOS_EFAULT; }
    if (!app_args_valid(&args) ||
        (flags & ~(UOS_SPAWN_TERMINAL_IDLE | UOS_SPAWN_INHERIT_STREAMS | UOS_SPAWN_STDOUT_APPEND)) || !seconds ||
        seconds > UOS_SPAWN_TIMEOUT_MAX || p->child || p->streaming || p == &rv_apps[DEPTH - 1]) {
        return UOS_ERROR;
    }
    if (io) {
        struct uos_stdio paths;
        if (!rv_copy_from_user(p, &paths, io, sizeof(paths))) { return UOS_EFAULT; }
        int64_t result = pipe_chain(p, &args, 1, seconds, &paths, (flags & UOS_SPAWN_STDOUT_APPEND) != 0);
        if (result < 0) { return result; }
        p->child_status = (int)result;
        p->child = allocate_pid(p);
        p->child_fault = (struct uos_child_core){0};
        return (int64_t)p->child;
    }
    struct app *child = p + 1;
    child->cwd = p->cwd;
    child->policy = p->policy;
    memcpy(child->data_cwd, p->data_cwd, sizeof(child->data_cwd));
    if (!load(child, &args)) {
        release(child);
        return UOS_ENOENT;
    }
    uint64_t pid = inherit_pid(p, child, false);
    uint64_t deadline = rv_time() + seconds * timer_frequency();
    run_foreground(child, deadline < p->deadline ? deadline : p->deadline, NULL, false);
    p->child_status = child->status;
    p->child = pid;
    p->child_fault = child->fault;
    release(child);
    return (int64_t)p->child;
}

int64_t rv_fork_app(struct app *p, struct exception_frame *frame, bool new_pid_namespace)
{
    if (p->child || p->streaming || p == &rv_apps[DEPTH - 1]) { return UOS_EBUSY; }
    struct app *child = p + 1;
    prepare_tables(child);
    for (unsigned i = 0; i < USER_SLOTS; ++i) {
        uint64_t entry = p->leaf[i];
        if (!(entry & 1)) { continue; }
        uint8_t *refs = user_refs(rv_slot_pa(p, i));
        if (*refs == UINT8_MAX) {
            release(child);
            return UOS_ENOMEM;
        }
        ++*refs;
        bool shared = false;
        uint64_t va = RV_USER_CODE + (uint64_t)i * RV_PAGE;
        for (unsigned r = 0; r < RV_REGION_MAX; ++r) {
            const struct rv_region *region = &p->regions[r];
            if (region->used && region->shared && va >= region->base &&
                va - region->base < (uint64_t)region->pages * RV_PAGE) {
                shared = true;
                break;
            }
        }
        child->leaf[i] = (!shared && (entry & USER_W)) ? (entry & ~(uint64_t)USER_W) | USER_COW : entry;
    }
    rv_fp_save(&p->fpu);
    child->fpu = p->fpu;
    memcpy(child->regions, p->regions, sizeof(child->regions));
    child->args = p->args;
    child->cwd = p->cwd;
    child->policy = p->policy;
    memcpy(child->image_sha256, p->image_sha256, sizeof(child->image_sha256));
    memcpy(child->data_cwd, p->data_cwd, sizeof(child->data_cwd));
    for (unsigned i = 0; i < HANDLES; ++i) {
        if (!p->files[i].live) { continue; }
        child->files[i] = p->files[i];
        if (p->files[i].buf) {
            child->files[i].buf = kmalloc(p->files[i].capacity);
            if (child->files[i].buf) {
                memcpy(child->files[i].buf, p->files[i].buf, p->files[i].size);
            } else {
                release(child);
                return UOS_ENOMEM;
            }
        }
    }
    /* Publish the parent downgrade only after all fallible setup. Entry and
     * return through execute() flush translations on the owning hart. */
    for (unsigned i = 0; i < USER_SLOTS; ++i) { p->leaf[i] = child->leaf[i]; }
    uint64_t copy[32];
    memcpy(copy, frame->regs, sizeof(copy));
    copy[RV_A0] = 0;
    child->entry = arch_frame_pc(frame);
    uint64_t pid = inherit_pid(p, child, new_pid_namespace);
    run_foreground(child, p->deadline, copy, true);
    p->child = pid;
    if (child->finished) {
        p->child_status = child->status;
        p->child_fault = child->fault;
        release(child);
    } else {
        p->child_pending = true;
    }
    return (int64_t)p->child;
}

void rv_resume_record_child(struct app *parent, bool wait)
{
    if (!parent->child_pending) { return; }
    struct app *child = parent + 1;
    if (!wait) { child->pipe_wait = PIPE_READY; }
    run_foreground(child, child->deadline, NULL, !wait);
    if (child->finished) {
        parent->child_status = child->status;
        parent->child_fault = child->fault;
        release(child);
        parent->child_pending = false;
    }
}

static bool terminated(const char *path, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        if (!path[i]) { return true; }
    }
    return false;
}

static bool pipeline_runnable(struct app *p)
{
    switch (p->pipe_wait) {
        case PIPE_FINISHED: return false;
        case PIPE_READ_WAIT: return p->reader->used || p->reader->writer_closed;
        case PIPE_WRITE_WAIT: return p->writer->reader_closed || PIPE_BYTES - p->writer->used >= p->write_needed;
        case PIPE_NET_WAIT:
            return rv_time() >= p->network_next || p->network_irqs != rv_net_interrupts() ||
                p->network_generation != rv_network_generation;
        case PIPE_RECORD_WAIT: return true;
        case PIPE_READY: return true;
    }
    return false;
}

static int64_t flush_pipe_output(struct pipe_output *output)
{
    if (output->error || !output->used) { return output->error; }
    if (output->used > UINT32_MAX - output->offset) { return output->error = UOS_ENOSPC; }
    uint32_t end = output->offset + (uint32_t)output->used;
    enum fs_result r = ourfs_v7_patch_inode(
        &rv_v7_volume, output->work, output->inode, end, output->offset, output->buffer, output->used);
    if (r == FS_IO || r == FS_CORRUPT) { rv_v7_failed = true; }
    if (r != FS_OK) { return output->error = rv_data_error(r); }
    output->offset = end;
    output->used = 0;
    return 0;
}

int64_t rv_stream_pipe_output(struct pipe_output *output, const char *data, size_t bytes)
{
    if (output->error) { return output->error; }
    for (size_t at = 0; at < bytes;) {
        size_t room = sizeof(output->buffer) - output->used;
        size_t n = bytes - at < room ? bytes - at : room;
        memcpy(output->buffer + output->used, data + at, n);
        output->used += n;
        at += n;
        if (output->used == sizeof(output->buffer) && flush_pipe_output(output)) { return output->error; }
    }
    return (int64_t)bytes;
}

static int64_t pipe_chain(
    struct app *parent, const struct app_args *stages, unsigned count, uint64_t seconds, const struct uos_stdio *io,
    bool append)
{
    if (!stages) { return UOS_EFAULT; }
    if (pipeline_live || parent->child || !seconds || seconds > UOS_SPAWN_TIMEOUT_MAX) { return UOS_EBUSY; }
    for (unsigned i = 0; i < count; ++i) {
        if (!app_args_valid(&stages[i])) { return UOS_ERROR; }
    }
    if (io && (!terminated(io->input, sizeof(io->input)) || !terminated(io->output, sizeof(io->output)))) {
        return UOS_ERROR;
    }
    char output_path[RAMFS_PATH_MAX], *output = NULL;
    struct pipe_output *staged = NULL;
    size_t prefix = 0;
    /* The kernel writes the output file for the last stage; that is a write by the caller. */
    if (io && io->output[0] && (parent->policy.denied & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    if (io && io->output[0]) {
        if (!rv_data_route(parent, io->output) || !rv_data_writable() ||
            !rv_data_path(parent, io->output, output_path)) {
            return UOS_EACCES;
        }
        if (rv_v7_path_busy(output_path, true, false)) { return UOS_EBUSY; }
        bool directory;
        uint64_t bytes;
        enum fs_result stat = rv_data_stat(output_path, &directory, &bytes);
        if (stat == FS_OK && (!append || directory)) { return UOS_EEXIST; }
        if (stat != FS_OK && stat != FS_NOT_FOUND) { return rv_data_error(stat); }
        if (rv_v7_volume.inode_count) {
            if (stat == FS_OK && bytes > UINT32_MAX) { return UOS_ENOSPC; }
            staged = kcalloc(1, sizeof(*staged));
            if (!staged) { return UOS_ENOMEM; }
            staged->work = kmalloc(sizeof(*staged->work));
            uint64_t size;
            enum fs_result r = staged->work
                ? ourfs_v7_stage_file(&rv_v7_volume, staged->work, output_path, append, &staged->inode, &size)
                : FS_NO_MEMORY;
            if (r == FS_OK) {
                staged->offset = (uint32_t)size;
                while (stat == FS_OK && staged->offset < bytes) {
                    size_t want = bytes - staged->offset < sizeof(staged->buffer) ? (size_t)(bytes - staged->offset)
                                                                                  : sizeof(staged->buffer);
                    r = rv_data_read(output_path, staged->offset, staged->buffer, want, &staged->used);
                    if (r != FS_OK || staged->used != want) {
                        staged->error = rv_data_error(r == FS_OK ? FS_IO : r);
                        break;
                    }
                    if (flush_pipe_output(staged)) { break; }
                }
                rv_pipeline_destination = output_path;
            } else {
                if (r == FS_IO || r == FS_CORRUPT) { rv_v7_failed = true; }
                (void)kfree(staged->work);
                (void)kfree(staged);
                return rv_data_error(r);
            }
        } else {
            if (stat == FS_OK && bytes > DATA_V5_FILE_BYTES) { return UOS_ENOSPC; }
            output = kmalloc(DATA_V5_FILE_BYTES);
            if (!output) { return UOS_ENOMEM; }
            if (stat == FS_OK) {
                enum fs_result read = rv_data_read(output_path, 0, output, DATA_V5_FILE_BYTES, &prefix);
                if (read != FS_OK) {
                    (void)kfree(output);
                    return rv_data_error(read);
                }
            }
        }
    }
    pipeline_live = true;
    memset(rings, 0, sizeof(rings));
    int64_t status = staged ? staged->error : 0;
    unsigned ready = 0;
    while (!status && ready < count) {
        struct app *child = &rv_stages_pool[ready];
        child->cwd = parent->cwd;
        child->policy = parent->policy;
        memcpy(child->data_cwd, parent->data_cwd, sizeof(child->data_cwd));
        if (!load(child, &stages[ready])) {
            status = UOS_ENOENT;
            release(child);
            break;
        }
        (void)inherit_pid(parent, child, false);
        child->streaming = true;
        child->reader = ready ? &rings[ready - 1] : NULL;
        child->writer = ready + 1 < count ? &rings[ready] : NULL;
        ++ready;
    }
    if (!status && io && io->input[0]) {
        int64_t file = rv_open_file(&rv_stages_pool[0], io->input, UOS_READ);
        if (file < 0) {
            status = file;
        } else {
            rv_stages_pool[0].input_file = (unsigned)file;
        }
    }
    struct app *last = &rv_stages_pool[count - 1];
    last->output = output;
    last->output_size = prefix;
    last->staged_output = staged;
    if (!status) {
        uint64_t deadline = rv_time() + seconds * timer_frequency();
        if (deadline > parent->deadline) { deadline = parent->deadline; }
        unsigned finished = 0;
        unsigned cursor = 0;
        while (finished < count && !status) {
            bool progress = false;
            struct app *remote = NULL;
            struct app *local = NULL;
            if (count > 1 && rv_time() < deadline) {
                for (unsigned step = 0; step < count; ++step) {
                    unsigned i = (cursor + step) % count;
                    struct app *candidate = &rv_stages_pool[i];
                    if (!pipeline_runnable(candidate) || !start_worker_slice(candidate, deadline)) { continue; }
                    remote = candidate;
                    cursor = (i + 1) % count;
                    progress = true;
                    break;
                }
            }
            for (unsigned i = 0; i < count; ++i) {
                struct app *child = &rv_stages_pool[i];
                if (child == remote) { continue; }
                if (rv_time() >= deadline) {
                    status = 124;
                    break;
                }
                if (!pipeline_runnable(child)) { continue; }
                progress = true;
                child->pipe_wait = PIPE_READY;
                execute(child, deadline, child->resumed ? child->context : NULL);
                if (!local) { local = child; }
                if (child->pipe_wait == PIPE_FINISHED) {
                    ++finished;
                    if (child->output_full) {
                        status = UOS_ENOSPC;
                        break;
                    }
                    if (child->status == 124 || child->status == 125) {
                        status = child->status;
                        break;
                    }
                }
            }
            if (remote) {
                rv_smp_worker_join();
                if (local && local->user_trapped > remote->user_entered && remote->user_trapped > local->user_entered) {
                    ++pipeline_overlaps;
                }
            }
            if (!progress && !status) {
                bool waiting = false;
                uint64_t wake = deadline;
                for (unsigned i = 0; i < count; ++i) {
                    struct app *child = &rv_stages_pool[i];
                    if (child->pipe_wait != PIPE_NET_WAIT) { continue; }
                    waiting = true;
                    if (pipeline_runnable(child)) {
                        wake = rv_time();
                        break;
                    }
                    if (child->network_next < wake) { wake = child->network_next; }
                }
                if (!waiting) {
                    status = UOS_ERROR;
                } else if (wake > rv_time()) {
                    ++rv_network_parks;
                    rv_wait_irq(wake);
                }
            }
        }
        if (!status) {
            for (unsigned i = 0; i < count; ++i) {
                if (rv_stages_pool[i].status) { status = rv_stages_pool[i].status; }
            }
        }
        if (!status && output) {
            status = rv_v7_path_busy(output_path, true, false)
                ? UOS_EBUSY
                : rv_data_error(rv_data_replace(output_path, output, last->output_size));
        }
    }
    for (unsigned i = 0; i < ready; ++i) { release(&rv_stages_pool[i]); }
    if (ready < count) {
        last->output = NULL;
        last->output_size = 0;
    }
    if (output && !kfree(output)) { rv_fail("RV64 redirection buffer release"); }
    rv_pipeline_destination = NULL;
    if (staged) {
        last->staged_output = NULL;
        if (!status) { status = flush_pipe_output(staged); }
        if (!status && rv_v7_path_busy(output_path, true, false)) { status = UOS_EBUSY; }
        if (!status) {
            enum fs_result r = ourfs_v7_publish_file(&rv_v7_volume, staged->work, output_path, staged->inode, append);
            if (r == FS_IO || r == FS_CORRUPT) { rv_v7_failed = true; }
            status = rv_data_error(r);
        }
        if (!rv_v7_failed) {
            enum fs_result r = ourfs_v7_reap(&rv_v7_volume, staged->work, staged->inode);
            if (r != FS_OK) {
                rv_v7_failed = true;
                if (!status) { status = rv_data_error(r); }
            }
        }
        (void)kfree(staged->work);
        (void)kfree(staged);
    }
    pipeline_live = false;
    return status;
}

int64_t rv_pipeline_syscall(struct app *p, const uint64_t *regs, bool chain)
{
    uint64_t first = regs[RV_A0], count = chain ? regs[RV_A1] : 2, io = regs[RV_A3];
    uint64_t flags = chain ? regs[RV_A3 + 1] : regs[RV_A7] == UOS_SYS_PIPE_APPEND ? UOS_PIPE_APPEND : 0;
    if (count < 2 || count > UOS_PIPE_STAGES || (flags & ~(uint64_t)UOS_PIPE_APPEND)) { return UOS_ERROR; }
    struct uos_stdio paths;
    if (io && !rv_copy_from_user(p, &paths, io, sizeof(paths))) { return UOS_EFAULT; }
    if (first % _Alignof(struct app_args)) { return UOS_EFAULT; }
    struct app_args stages[UOS_PIPE_STAGES];
    if (chain) {
        if (!rv_copy_from_user(p, stages, first, count * sizeof(struct app_args))) { return UOS_EFAULT; }
        return pipe_chain(p, stages, (unsigned)count, regs[RV_A2], io ? &paths : NULL, (flags & UOS_PIPE_APPEND) != 0);
    }
    uint64_t second = regs[RV_A1];
    if (second % _Alignof(struct app_args)) { return UOS_EFAULT; }
    if (!rv_copy_from_user(p, &stages[0], first, sizeof(stages[0])) ||
        !rv_copy_from_user(p, &stages[1], second, sizeof(stages[1]))) {
        return UOS_EFAULT;
    }
    return pipe_chain(p, stages, 2, regs[RV_A2], io ? &paths : NULL, (flags & UOS_PIPE_APPEND) != 0);
}

int64_t rv_pipe_write(struct app *p, const char *data, size_t bytes)
{
    struct rv_pipe *pipe = p->writer;
    if (pipe->reader_closed) { return UOS_EPIPE; }
    if (bytes > PIPE_BYTES - pipe->used) {
        p->write_needed = bytes;
        p->pipe_wait = PIPE_WRITE_WAIT;
        return UOS_EAGAIN;
    }
    unsigned at = (pipe->head + pipe->used) % PIPE_BYTES;
    size_t first = bytes < PIPE_BYTES - at ? bytes : PIPE_BYTES - at;
    memcpy(pipe->bytes + at, data, first);
    if (bytes > first) { memcpy(pipe->bytes, data + first, bytes - first); }
    pipe->used += (unsigned)bytes;
    ++rv_network_generation;
    return (int64_t)bytes;
}

int64_t rv_pipe_read(struct app *p, char *out, size_t bytes)
{
    struct rv_pipe *pipe = p->reader;
    if (!pipe->used) {
        if (pipe->writer_closed) { return 0; }
        p->pipe_wait = PIPE_READ_WAIT;
        return UOS_EAGAIN;
    }
    if (bytes > pipe->used) { bytes = pipe->used; }
    size_t first = bytes < PIPE_BYTES - pipe->head ? bytes : PIPE_BYTES - pipe->head;
    memcpy(out, pipe->bytes + pipe->head, first);
    if (bytes > first) { memcpy(out + first, pipe->bytes, bytes - first); }
    pipe->head = (pipe->head + (unsigned)bytes) % PIPE_BYTES;
    pipe->used -= (unsigned)bytes;
    ++rv_network_generation;
    return (int64_t)bytes;
}

struct rv_region *rv_find_region(struct app *app, uint64_t base, uint32_t pages)
{
    for (unsigned i = 0; i < RV_REGION_MAX; ++i) {
        if (app->regions[i].used && app->regions[i].base == base && (!pages || app->regions[i].pages == pages)) {
            return &app->regions[i];
        }
    }
    return NULL;
}

int64_t rv_vm_map(struct app *app, uint64_t req_va, uint64_t bytes, uint64_t prot, uint64_t flags)
{
    if (!bytes || (bytes % RV_PAGE) || bytes > (uint64_t)(MMAP_END - MMAP_FIRST) * RV_PAGE) { return UOS_ERROR; }
    bool jit = (flags & UOS_MAP_JIT) != 0;
    if (((prot & UOS_WRITE) && (prot & UOS_PROT_EXEC)) || (prot & UOS_PROT_EXEC)) { return UOS_EACCES; }
    if ((prot & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_PROT_EXEC)) || !(flags & UOS_MAP_ANON) ||
        (flags & ~(uint64_t)(UOS_MAP_PRIVATE | UOS_MAP_SHARED | UOS_MAP_ANON | UOS_MAP_JIT)) ||
        ((flags & UOS_MAP_PRIVATE) && (flags & UOS_MAP_SHARED)) ||
        (jit &&
         ((flags & (UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT)) != (UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT) ||
          (flags & UOS_MAP_SHARED) || prot != (UOS_READ | UOS_WRITE) || bytes > (uint64_t)JIT_MAX_PAGES * RV_PAGE))) {
        return UOS_ERROR;
    }
    struct rv_region *reg = NULL;
    for (unsigned i = 0; i < RV_REGION_MAX; ++i) {
        if (!app->regions[i].used) {
            reg = &app->regions[i];
            break;
        }
    }
    if (!reg) { return UOS_ENOSPC; }
    unsigned pages = (unsigned)(bytes / RV_PAGE), first = 0;
    if (req_va) {
        if (req_va % RV_PAGE || req_va < RV_USER_CODE + (uint64_t)MMAP_FIRST * RV_PAGE) { return UOS_ERROR; }
        uint64_t slot64 = (req_va - RV_USER_CODE) / RV_PAGE;
        if (slot64 >= MMAP_END || pages > MMAP_END - (unsigned)slot64) { return UOS_ERROR; }
        first = (unsigned)slot64;
        for (unsigned i = 0; i < pages; ++i) {
            if (app->leaf[first + i] & 1) { return UOS_ENOMEM; }
        }
    } else {
        unsigned run = 0;
        for (unsigned s = MMAP_FIRST; s < MMAP_END; ++s) {
            run = (app->leaf[s] & 1) ? 0 : run + 1;
            if (run == pages) {
                first = s - pages + 1;
                break;
            }
        }
        if (!first) { return UOS_ENOMEM; }
    }
    unsigned pte_flags = (prot & UOS_READ ? USER_R : 0) | (prot & UOS_WRITE ? USER_W : 0);
    for (unsigned i = 0; i < pages; ++i) {
        if (!alloc_slot_page(app, first + i, pte_flags)) {
            for (unsigned j = 0; j < i; ++j) { unmap_slot_page(app, first + j); }
            return UOS_ENOMEM;
        }
    }
    uint64_t va = RV_USER_CODE + (uint64_t)first * RV_PAGE;
    *reg = (struct rv_region){
        .base = va,
        .pages = pages,
        .rights = (uint8_t)prot,
        .used = true,
        .jit = jit,
        .shared = (flags & UOS_MAP_SHARED) != 0};
    rv_satp(address_space(app));
    return (int64_t)va;
}

int64_t rv_vm_unmap(struct app *app, uint64_t base, uint64_t bytes, bool exact_zero)
{
    if (!base || (base % RV_PAGE) || (!exact_zero && (!bytes || (bytes % RV_PAGE)))) { return UOS_ERROR; }
    uint32_t expected = exact_zero ? 0 : (uint32_t)(bytes / RV_PAGE);
    struct rv_region *reg = rv_find_region(app, base, expected);
    if (!reg) { return UOS_ERROR; }
    unsigned first = (unsigned)((reg->base - RV_USER_CODE) / RV_PAGE);
    for (unsigned i = 0; i < reg->pages; ++i) { unmap_slot_page(app, first + i); }
    *reg = (struct rv_region){0};
    rv_satp(address_space(app));
    return 0;
}

int64_t rv_vm_resize(struct app *app, uint64_t base, uint64_t new_pages)
{
    if (!base || (base % RV_PAGE) || !new_pages || new_pages > 16) { return UOS_ERROR; }
    struct rv_region *reg = rv_find_region(app, base, 0);
    if (!reg || reg->jit || reg->file || (reg->rights & UOS_PROT_EXEC)) { return UOS_ERROR; }
    if (new_pages == reg->pages) { return 0; }
    unsigned first = (unsigned)((reg->base - RV_USER_CODE) / RV_PAGE);
    if (new_pages < reg->pages) {
        for (unsigned i = (unsigned)new_pages; i < reg->pages; ++i) { unmap_slot_page(app, first + i); }
        reg->pages = (uint32_t)new_pages;
        rv_satp(address_space(app));
        return 0;
    }
    if (first + (unsigned)new_pages > MMAP_END) { return UOS_ENOMEM; }
    for (unsigned i = reg->pages; i < new_pages; ++i) {
        if (app->leaf[first + i] & 1) { return UOS_ENOMEM; }
    }
    unsigned pte_flags = (reg->rights & UOS_READ ? USER_R : 0) | (reg->rights & UOS_WRITE ? USER_W : 0);
    for (unsigned i = reg->pages; i < new_pages; ++i) {
        if (!alloc_slot_page(app, first + i, pte_flags)) {
            for (unsigned j = reg->pages; j < i; ++j) { unmap_slot_page(app, first + j); }
            return UOS_ENOMEM;
        }
    }
    reg->pages = (uint32_t)new_pages;
    rv_satp(address_space(app));
    return 0;
}

int64_t rv_vm_protect(struct app *app, uint64_t base, uint64_t bytes, uint64_t prot)
{
    if (base < RV_USER_CODE || base >= USER_TOP || base % RV_PAGE || !bytes || bytes % RV_PAGE ||
        bytes > USER_TOP - base) {
        return UOS_ERROR;
    }
    if ((prot & UOS_WRITE) && (prot & UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_PROT_EXEC)) { return UOS_ERROR; }
    unsigned pages = (unsigned)(bytes / RV_PAGE);
    struct rv_region *reg = rv_find_region(app, base, pages);
    if (!reg) {
        for (unsigned i = 0; i < RV_REGION_MAX; ++i) {
            struct rv_region *r = &app->regions[i];
            if (!r->used || r->jit) { continue; }
            if (base >= r->base && base + bytes <= r->base + (uint64_t)r->pages * RV_PAGE) {
                reg = r;
                break;
            }
        }
    }
    if (!reg) { return prot == (UOS_READ | UOS_PROT_EXEC) ? UOS_EACCES : UOS_ERROR; }
    if (reg->file && (prot & UOS_WRITE)) { return UOS_EACCES; }
    if (prot == (UOS_READ | UOS_PROT_EXEC)) {
        if (!reg->jit || reg->base != base || reg->pages != pages || reg->rights != (UOS_READ | UOS_WRITE)) {
            return UOS_EACCES;
        }
    } else if (reg->jit || (prot & UOS_PROT_EXEC)) {
        return UOS_EACCES;
    }
    unsigned first = (unsigned)((base - RV_USER_CODE) / RV_PAGE);
    unsigned pte_flags =
        (prot & UOS_READ ? USER_R : 0) | (prot & UOS_WRITE ? USER_W : 0) | (prot & UOS_PROT_EXEC ? USER_X : 0);
    for (unsigned i = 0; i < pages; ++i) {
        if (!(app->leaf[first + i] & 1)) { return reg->jit ? UOS_EFAULT : UOS_ERROR; }
    }
    for (unsigned i = 0; i < pages; ++i) {
        uint64_t physical = rv_slot_pa(app, first + i);
        unsigned flags = pte_flags;
        if (!reg->shared && (flags & USER_W) && *user_refs(physical) > 1) { flags = (flags & ~USER_W) | USER_COW; }
        map_page_pa(app, first + i, physical, flags);
    }
    reg->rights = (uint8_t)prot;
    rv_satp(address_space(app)); /* Executes sfence.vma and fence.i */
    return 0;
}

int64_t rv_pi_call(struct app *p, uint64_t addr, uint64_t val, bool wake)
{
    if (val != UOS_FUTEX_PI) { return UOS_ERROR; }
    if (addr % sizeof(uint32_t) || !rv_check_user_range(p, addr, sizeof(uint32_t), USER_R | USER_W)) {
        return UOS_EFAULT;
    }
    int found = -1, empty = -1;
    for (unsigned i = 0; i < RV_PI_MAX; ++i) {
        if (p->pi_locks[i] == addr) {
            found = (int)i;
            break;
        }
        if (!p->pi_locks[i] && empty < 0) { empty = (int)i; }
    }
    if (wake) {
        if (found < 0) { return UOS_EACCES; }
        p->pi_locks[found] = 0;
        return 0;
    }
    if (found >= 0) { return UOS_EDEADLK; }
    if (empty < 0) { return UOS_ENOSPC; }
    p->pi_locks[empty] = addr;
    return 0;
}

unsigned rv_runtime_trap(struct exception_frame *frame)
{
    uint64_t *regs = frame->regs, cause = arch_frame_syndrome(frame);
    unsigned hart = rv_hart();
    struct app *p = running[hart];
    bool timer = cause == (UINT64_C(1) << 63 | 5);
    uint64_t fault_addr = arch_frame_fault_address(frame);
    if (!p->user_trapped) { p->user_trapped = rv_time(); }
    if (timer) { __atomic_fetch_or(&preempted_harts, 1u << hart, __ATOMIC_RELAXED); }
    if (hart != owner_hart) {
        /* Only U-mode runs here. The boot hart replays synchronous traps,
         * keeping file, network, pipe, and page operations on their owner. */
        p->deferred = !timer || rv_time() >= p->deadline;
    } else if (timer) {
        if ((!p->streaming && !p->deferred) || rv_time() >= p->deadline) { return finish(p, 124); }
    } else {
        bool deferred = p->deferred;
        p->deferred = false;
        if (cause == 15) {
            uint64_t address = fault_addr;
            if (address >= RV_USER_CODE && address < USER_TOP) {
                unsigned slot = (unsigned)((address - RV_USER_CODE) / RV_PAGE);
                if ((p->leaf[slot] & USER_COW) && make_private(p, slot)) {
                    if (deferred) { goto yield; }
                    return 0;
                }
            }
        }
        if (cause != 8) {
            bool address = cause == 0 || cause == 1 || cause == 4 || cause == 5 || cause == 6 || cause == 7 ||
                cause == 12 || cause == 13 || cause == 15;
            p->fault = (struct uos_child_core){
                .version = UOS_CORE_VERSION,
                .architecture = UOS_CORE_RISCV64,
                .register_count = 32,
                .fault =
                    {.pc = arch_frame_pc(frame),
                     .esr = cause,
                     .far = address ? fault_addr : 0,
                     .reason = UOS_STOP_FAULT,
                     .code = 125,
                     .flags = address ? UOS_FAULT_FAR_VALID : 0},
                .stack_pointer = regs[2],
                .status = arch_frame_status(frame)};
            memcpy(p->fault.registers, regs, sizeof(p->fault.registers));
            p->fault.registers[0] = 0;
            memcpy(p->fault.image_sha256, p->image_sha256, sizeof(p->image_sha256));
            rv_print("RV64: user exception\n");
            return finish(p, 125);
        }
        /* Shared sandbox filter at entry; permissions are also checked in
         * rv_syscall so that its recursive numbered-descriptor calls see them. */
        const uint64_t args[6] = {regs[RV_A0], regs[RV_A1], regs[RV_A2], regs[RV_A3], regs[RV_A4], regs[RV_A5]};
        int64_t verdict_result = 0;
        enum syscall_verdict verdict = syscall_policy_check(
            &p->policy, regs[RV_A7], args, p->output != NULL || p->staged_output != NULL, &verdict_result);
        if (verdict == SYSCALL_KILL) { return finish(p, 128 + UOS_SIGSYS); }
        if (verdict == SYSCALL_RETURN) {
            arch_frame_set_pc(frame, arch_frame_pc(frame) + 4);
            regs[RV_A0] = (uint64_t)verdict_result;
            if (deferred) { goto yield; }
            return 0;
        }
        if (regs[RV_A7] == UOS_SYS_EXIT) { return finish(p, (int)(regs[RV_A0] & 255)); }
        arch_frame_set_pc(frame, arch_frame_pc(frame) + 4);
        int64_t result = rv_syscall(p, frame);
        if (p->pipe_wait == PIPE_READY) {
            regs[RV_A0] = (uint64_t)result;
            if (deferred) { goto yield; }
            return 0;
        }
        arch_frame_restart_syscall(frame);
    }
yield:
    memcpy(p->context, regs, sizeof(p->context));
    p->entry = arch_frame_pc(frame);
    p->resumed = true;
    rv_satp(rv_kernel_satp);
    return 1;
}
void rv_runtime_boot(const uint64_t *kernel_root, const struct platform_boot *handoff, const struct memory_range *arena)
{
    struct block_device device;
    if (!platform_storage_attach(&device, (uintptr_t)handoff->table.base)) {
        rv_print("RV64: no VirtIO block boot disk\n");
        return;
    }
    if (fat32_mount(&rv_boot_volume, &device) != FS_OK) { rv_fail("RV64 FAT32 boot volume"); }
    rv_print("PASS: RV64 VirtIO block mounted read-only FAT32 /boot\n");
    struct memory_map map = {.ram = {*arena}, .ram_count = 1};
    uint64_t work;
    if (!memory_claim_pmm(&map, &work) ||
        !pages_init(&map, (void *)(uintptr_t)work, memory_pmm_workspace_bytes(&map)) || !heap_init() ||
        ramfs_init("qemu-rv64") != FS_OK) {
        rv_fail("RV64 shared PMM, heap or RAMFS");
    }
    rv_print("PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized\n");
    enum fs_result mounted = rv_mount_v7(&device);
    if (mounted == FS_OK) {
        rv_print(
            rv_v7_writable() ? "RV64 persistent /data: OurFS v7 writable\n"
                             : "RV64 persistent /data: OurFS v7 read-only\n");
    } else if (mounted == FS_UNSUPPORTED && persist_mount(&rv_data_volume, &device) == FS_OK) {
        rv_print("RV64 persistent /data: writable\n");
    } else {
        rv_print("RV64 persistent /data unavailable\n");
    }
    (void)virtio_rng_ready();
    (void)rv_net_start();
    struct page_stats before = pages_stats();
    struct heap_stats heap_before = heap_get_stats();
    struct app_args args;
    shared_root = kernel_root;
    owner_hart = rv_hart();
    worker_online = rv_smp_ensure_worker(owner_hart);
    virtio_mmio_inventory(rv_print);
    if (!platform_bringup(rv_print, &rv_platform_ops)) { rv_fail("RV64 platform checks"); }
    platform_memory_report(rv_print);
    if (!app_args_parse("/boot/SHELL.ELF", &args) || !load(rv_apps, &args)) { rv_fail("RV64 load SHELL.ELF"); }
    rv_apps[0].pid = next_pid++;
    execute(rv_apps, UINT64_MAX, NULL);
    int result = rv_apps[0].status;
    release(rv_apps);
    for (unsigned i = 0; i < sizeof(user_page_refs); ++i) {
        if (user_page_refs[i]) { rv_fail("RV64 shell leaked a user page reference"); }
    }
    for (unsigned i = 0; i < LIB_PAGES; ++i) {
        if (library_pages[i]) { rv_fail("RV64 shell leaked a library page"); }
    }
    if (result || udp_open_count() || tcp_open_count() || pages_stats().free_pages != before.free_pages ||
        heap_get_stats().objects != heap_before.objects || !heap_check() ||
        ((rv_v7_volume.inode_count || (rv_data_volume.ready && device.write)) && rv_data_sync() != FS_OK) ||
        platform_storage_quiesce() != BLOCK_OK) {
        rv_fail("RV64 shell exit or resource cleanup");
    }
    if (!rv_net_stop()) { rv_fail("RV64 network shutdown"); }
    if (cow_copies && cow_promotions) {
        rv_print("PASS: RV64 fork copied shared pages and promoted private pages on write\n");
    }
    if (worker_dispatches) { rv_print("PASS: RV64 foreground children ran on the secondary hart\n"); }
    if (pipeline_overlaps) { rv_print("PASS: RV64 pipeline user slices overlapped across harts\n"); }
    if (preempted_harts == ((1u << owner_hart) | (1u << rv_smp_worker_hart()))) {
        rv_print("PASS: RV64 timer preempted user execution on both harts\n");
    }
    if (library_text_reuses && library_rodata_reuses) {
        rv_print("PASS: RV64 shared resident library pages and released all mappings\n");
    }
    if (rv_network_parks) { rv_print("PASS: RV64 socket readiness parked on interrupts and deadlines\n"); }
    rv_print("PASS: RV64 native shell exited and restored allocator baseline\n");
}
