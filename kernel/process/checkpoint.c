/* Process checkpoints (task 579). A stopped child of the caller is written
 * to a file (UOS_SYS_CHILD_CORE with UOS_CHILD_CHECKPOINT) and started again,
 * in this boot or a later one, by a spawn with UOS_SPAWN_RESTORE.
 *
 * The file holds the image path and digest, the arguments, environment and
 * working directory, every writable page, the private anonymous mappings,
 * the saved user frame, the FP state, signal actions, mask and stack, and
 * the open files, pipes held at both ends and timers, followed by a
 * SHA-256 that catches damage. Nothing in it is trusted for privilege:
 * restore reloads the image through the normal loader and its signature
 * checks and refuses a changed image, rebuilds the frame with only the
 * general registers, pc and condition flags (arch_frame_restore_user),
 * validates every address through the page-table builder and the heap
 * against the rebuilt mappings, and spawn gives the child the restorer's
 * identity, permissions and limits. A process blocked in a system call
 * resumes with that call returning UOS_EINTR. */
#include "process_internal.h"
#include "kfile.h"
#include "local_socket.h"
#include "sha256.h"
#include "user_timers.h"

#define CK_MAGIC "OUROSCK1"
enum { CK_VERSION = 1, CK_MAX_BYTES = 1u << 20 };
enum { CK_STANDARD = 1, CK_FILE, CK_TIMER, CK_PIPE };

struct ck_header {
    char magic[8];
    uint32_t version, architecture, frame_bytes, fp_bytes;
    uint32_t pages, areas, area_pages, descriptors;
    uint32_t blocked, fp_used, signal_actions, reserved;
    uint64_t saved_pid, sp, stack_low, stack_top, thread_pointer, blocked_signals;
    unsigned char image_sha256[32];
    char path[RAMFS_PATH_MAX], cwd[RAMFS_PATH_MAX];
    struct app_args args;
    struct app_environment environment;
    struct user_heap heap;
    struct uos_sigstack sigstack;
};
struct ck_page {
    uint64_t va;
    unsigned char data[PAGE_SIZE];
};
struct ck_area {
    uint64_t first, end;
    uint32_t protection, pages;
};
struct ck_fd {
    uint32_t slot, kind, flags, access;
    uint64_t offset, remaining_us, interval_us;
    uint32_t peer_slot, standard;
    char path[RAMFS_PATH_MAX];
};
typedef struct uos_sigaction_ex ck_actions[UOS_SIGSYS + 1];

static size_t layout(uint32_t pages, uint32_t areas, uint32_t area_pages, uint32_t descriptors, bool actions)
{
    return sizeof(struct ck_header) + sizeof(struct exception_frame) + sizeof(struct fp_state) +
        (actions ? sizeof(ck_actions) : 0) + (size_t)pages * sizeof(struct ck_page) +
        (size_t)areas * sizeof(struct ck_area) + (size_t)area_pages * sizeof(struct ck_page) +
        (size_t)descriptors * sizeof(struct ck_fd) + 32;
}

static int64_t refuse(struct uos_checkpoint_report *report, unsigned reason, unsigned slot, int64_t error)
{
    report->reason = reason;
    report->slot = slot;
    return error;
}

/* ---- saving ---- */

struct area_walk {
    const struct user_vm_space *vm;
    unsigned char *at;
    uint32_t areas, pages;
    bool fill;
};

static void walk_area(uint64_t first, uint64_t end, unsigned protection, bool shared, void *context)
{
    (void)shared; /* refused earlier by user_vm_plain_anonymous */
    struct area_walk *w = context;
    struct ck_area *row = (struct ck_area *)w->at;
    if (w->fill) {
        *row = (struct ck_area){first, end, protection, 0};
        w->at += sizeof(*row);
    }
    ++w->areas;
    for (uint64_t va = first; va < end; va += PAGE_SIZE) {
        struct user_translation t;
        if (!user_vm_lookup(w->vm, va, &t)) { continue; }
        ++w->pages;
        if (!w->fill) { continue; }
        struct ck_page *page = (struct ck_page *)w->at;
        page->va = va;
        proc_copy(page->data, (const void *)(uintptr_t)(t.physical & ~(uint64_t)(PAGE_SIZE - 1)), PAGE_SIZE);
        w->at += sizeof(*page);
        ++row->pages;
    }
}

static bool standard(unsigned kind) { return kind == FD_INPUT || kind == FD_OUTPUT || kind == FD_CONSOLE; }

/* Classify every descriptor; a pipe must have its other end in this table. */
static int64_t check_descriptors(const struct process *t, struct uos_checkpoint_report *report, uint32_t *count)
{
    *count = 0;
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = t->numbered[i];
        if (!fd.kind) { continue; }
        ++*count;
        if (standard(fd.kind) || fd.kind == FD_FILE || fd.kind == FD_TIMER) { continue; }
        if (fd.kind == FD_UDP || fd.kind == FD_TCP || fd.kind == FD_TCP_LISTENER) {
            return refuse(report, UOS_CKPT_SOCKET, i, UOS_EBADF);
        }
        if (fd.kind != FD_LOCAL) { return refuse(report, UOS_CKPT_DESCRIPTOR, i, UOS_EBADF); }
        if (!(fd.flags & NUMBERED_PIPE)) { return refuse(report, UOS_CKPT_SOCKET, i, UOS_EBADF); }
        uint64_t peer;
        unsigned queued;
        if (local_socket_pipe_state(fd.token, &peer, &queued)) {
            return refuse(report, UOS_CKPT_DESCRIPTOR, i, UOS_EBADF);
        }
        if (queued) { return refuse(report, UOS_CKPT_PIPE_DATA, i, UOS_EBUSY); }
        bool found = false;
        for (unsigned j = 0; j < UOS_NUMBERED_FD_MAX && !found; ++j) {
            found = j != i && t->numbered[j].kind == FD_LOCAL && t->numbered[j].token == peer &&
                (t->numbered[j].flags & NUMBERED_PIPE);
        }
        if (!found) { return refuse(report, UOS_CKPT_DESCRIPTOR, i, UOS_EBADF); }
    }
    return 0;
}

static bool fill_descriptors(const struct process *t, struct ck_fd *rows)
{
    uint64_t owner = proc_numbered_owner(t->owner), now = proc_ticks_us(timer_ticks(), timer_frequency());
    unsigned n = 0;
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        struct numbered_fd fd = t->numbered[i];
        if (!fd.kind) { continue; }
        struct ck_fd *row = &rows[n++];
        *row = (struct ck_fd){.slot = i, .flags = fd.flags};
        if (standard(fd.kind)) {
            row->kind = CK_STANDARD;
            row->standard = fd.kind;
        } else if (fd.kind == FD_FILE) {
            struct kfile_status status;
            row->kind = CK_FILE;
            if (kfile_stat(owner, fd.token, &status) != FS_OK ||
                kfile_handle_path(owner, fd.token, row->path) != FS_OK) {
                return false;
            }
            row->offset = status.offset;
            row->access = status.flags & (KFILE_READ | KFILE_WRITE | KFILE_APPEND);
        } else if (fd.kind == FD_TIMER) {
            struct uos_timer_info_us info;
            row->kind = CK_TIMER;
            if (user_timer_info(proc_fd_owner(t, fd), fd.token, now, &info)) { return false; }
            row->remaining_us = info.deadline_us > now ? info.deadline_us - now : info.deadline_us ? 1 : 0;
            row->interval_us = info.interval_us;
        } else {
            uint64_t peer;
            unsigned queued;
            row->kind = CK_PIPE;
            (void)local_socket_pipe_state(fd.token, &peer, &queued);
            for (unsigned j = 0; j < UOS_NUMBERED_FD_MAX; ++j) {
                if (j != i && t->numbered[j].kind == FD_LOCAL && t->numbered[j].token == peer) { row->peer_slot = j; }
            }
        }
    }
    return true;
}

static int64_t
save(struct process *p, struct process *t, uint64_t address, uint64_t length, struct uos_checkpoint_report *report)
{
    char requested[RAMFS_PATH_MAX], absolute[RAMFS_PATH_MAX];
    if (!length || length >= sizeof(requested)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)length, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, requested, (size_t)length, false);
    requested[length] = 0;
    if (proc_length(requested) != length) { return UOS_ERROR; }
    if (!proc_live(t) || t->thread_stack) { return UOS_ECHILD; }
    if (!t->suspended_at) { return refuse(report, UOS_CKPT_NOT_STOPPED, 0, UOS_EBUSY); }
    if (proc_thread_count(t)) { return refuse(report, UOS_CKPT_THREADS, 0, UOS_EBUSY); }
    for (struct process *q = proc_tasks; q; q = q->next) {
        if (q != t && proc_live(q) && !q->thread_stack && q->parent == t->slot) {
            return refuse(report, UOS_CKPT_CHILDREN, 0, UOS_EBUSY);
        }
    }
    if (t->pipe_stage || t->stdin_handle || t->stdout_handle) { return refuse(report, UOS_CKPT_STREAMS, 0, UOS_EBUSY); }
    if (t->signals && t->signals->depth) { return refuse(report, UOS_CKPT_SIGNAL, 0, UOS_EBUSY); }
    if (t->symbol_bias) { return refuse(report, UOS_CKPT_POSITION_INDEPENDENT, 0, UOS_EACCES); }
    uint32_t pages = 0, descriptors;
    for (unsigned i = 0; i < t->map_count; ++i) {
        if (user_vm_address(t->maps[i].virtual_address)) { return refuse(report, UOS_CKPT_MAPPING, 0, UOS_EBUSY); }
        pages += t->maps[i].kind == USER_PAGE_RW || t->maps[i].kind == USER_PAGE_COW;
    }
    if (!user_vm_plain_anonymous(&t->vm)) { return refuse(report, UOS_CKPT_MAPPING, 0, UOS_EBUSY); }
    int64_t r = check_descriptors(t, report, &descriptors);
    if (r) { return r; }
    struct area_walk walk = {.vm = &t->vm};
    user_vm_ranges(&t->vm, walk_area, &walk);
    size_t bytes = layout(pages, walk.areas, walk.pages, descriptors, t->signals != NULL);
    int64_t veto = proc_unveil_path(p, requested, UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE);
    if (veto) { return veto; }
    if (vfs_prepare_in(process_root(p), p->cwd, requested, absolute) != FS_OK) { return UOS_ENOENT; }
    if (bytes > CK_MAX_BYTES || bytes > vfs_write_limit(absolute)) {
        return refuse(report, UOS_CKPT_TOO_LARGE, 0, UOS_ENOSPC);
    }
    unsigned char *file = kvmalloc(bytes);
    if (!file) { return UOS_ENOMEM; }
    proc_zero(file, bytes);
    if (proc_fp_hw == t) {
        fp_save(&t->fp);
        ++proc_fp_saves;
    }
    struct ck_header *h = (struct ck_header *)file;
    proc_copy(h->magic, CK_MAGIC, 8);
    h->version = CK_VERSION;
    h->architecture = ARCH_CORE_ID;
    h->frame_bytes = sizeof(struct exception_frame);
    h->fp_bytes = sizeof(struct fp_state);
    h->pages = pages;
    h->areas = walk.areas;
    h->area_pages = walk.pages;
    h->descriptors = descriptors;
    h->blocked = t->status != READY;
    h->fp_used = t->fp_used;
    h->signal_actions = t->signals != NULL;
    h->saved_pid = process_pid(t);
    h->sp = t->sp;
    h->stack_low = t->stack_low;
    h->stack_top = t->stack_top;
    h->thread_pointer = t->thread_pointer;
    h->blocked_signals = t->blocked_signals;
    proc_copy(h->image_sha256, t->image_sha256, 32);
    proc_copy(h->path, t->path, sizeof(h->path));
    proc_copy(h->cwd, t->cwd, sizeof(h->cwd));
    h->args = t->args;
    h->environment = t->environment;
    h->heap = t->heap;
    if (t->signals) { h->sigstack = t->signals->stack; }
    unsigned char *at = file + sizeof(*h);
    proc_copy(at, &t->context, sizeof(t->context));
    at += sizeof(t->context);
    proc_copy(at, &t->fp, sizeof(t->fp));
    at += sizeof(t->fp);
    if (t->signals) {
        proc_copy(at, t->signals->actions, sizeof(ck_actions));
        at += sizeof(ck_actions);
    }
    for (unsigned i = 0; i < t->map_count; ++i) {
        if (t->maps[i].kind != USER_PAGE_RW && t->maps[i].kind != USER_PAGE_COW) { continue; }
        struct ck_page *page = (struct ck_page *)at;
        page->va = t->maps[i].virtual_address;
        proc_copy(page->data, (const void *)(uintptr_t)t->maps[i].physical, PAGE_SIZE);
        at += sizeof(*page);
    }
    walk = (struct area_walk){.vm = &t->vm, .at = at, .fill = true};
    user_vm_ranges(&t->vm, walk_area, &walk);
    at = walk.at;
    bool described = fill_descriptors(t, (struct ck_fd *)at);
    at += (size_t)descriptors * sizeof(struct ck_fd);
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, file, (size_t)(at - file));
    sha256_final(&sum, at);
    enum fs_result written = described && (size_t)(at + 32 - file) == bytes ? vfs_write(absolute, file, bytes) : FS_IO;
    proc_zero(file, bytes);
    (void)kfree(file);
    if (written != FS_OK) { return described ? proc_file_error(written, false) : UOS_EBADF; }
    report->pages = pages + walk.pages;
    report->bytes = bytes;
    return 0;
}

int64_t
proc_checkpoint_save(struct process *p, struct process *child, uint64_t path, uint64_t length, uint64_t report_address)
{
    struct uos_checkpoint_report report = {0};
    int64_t result = save(p, child, path, length, &report);
    if (report_address) {
        if (!proc_user_range(p, report_address, sizeof(report), true)) { return UOS_EFAULT; }
        proc_user_copy(p, report_address, &report, sizeof(report), true);
    }
    return result;
}

/* ---- restoring ---- */

static bool terminated(const char *text, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (!text[i]) { return i > 0; }
    }
    return false;
}

static int64_t read_file(struct process *p, const char *requested, unsigned char **out, size_t *bytes)
{
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    int64_t veto = proc_unveil_path(p, requested, UOS_UNVEIL_READ);
    if (veto) { return veto; }
    if (vfs_resolve_in(process_root(p), p->cwd, requested, absolute, &directory, true) != FS_OK) { return UOS_ENOENT; }
    struct fs_metadata info;
    if (directory || vfs_metadata(absolute, &info) != FS_OK) { return UOS_ENOENT; }
    if (info.bytes < sizeof(struct ck_header) + 32 || info.bytes > CK_MAX_BYTES) { return UOS_EIO; }
    unsigned char *file = kvmalloc((size_t)info.bytes);
    if (!file) { return UOS_ENOMEM; }
    size_t got = 0;
    if (vfs_read(absolute, 0, file, (size_t)info.bytes, &got) != FS_OK || got != info.bytes) {
        (void)kfree(file);
        return UOS_EIO;
    }
    *out = file;
    *bytes = got;
    return 0;
}

/* The file is whole, from this architecture and consistent with itself. */
static bool well_formed(const unsigned char *file, size_t bytes, struct app_environment *env)
{
    const struct ck_header *h = (const struct ck_header *)file;
    unsigned char digest[32];
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, file, bytes - 32);
    sha256_final(&sum, digest);
    if (!crypto_equal(digest, file + bytes - 32, 32) || !crypto_equal(h->magic, CK_MAGIC, 8) ||
        h->version != CK_VERSION || h->architecture != ARCH_CORE_ID ||
        h->frame_bytes != sizeof(struct exception_frame) || h->fp_bytes != sizeof(struct fp_state) ||
        h->pages > USER_MAPPING_LIMIT || h->areas > CK_MAX_BYTES / sizeof(struct ck_area) ||
        h->area_pages > CK_MAX_BYTES / sizeof(struct ck_page) || h->descriptors > UOS_NUMBERED_FD_MAX ||
        h->signal_actions > 1 || h->blocked > 1 || h->fp_used > 1 ||
        layout(h->pages, h->areas, h->area_pages, h->descriptors, h->signal_actions) != bytes ||
        !terminated(h->path, sizeof(h->path)) || h->path[0] != '/' || !terminated(h->cwd, sizeof(h->cwd)) ||
        h->cwd[0] != '/' || !app_args_valid(&h->args) || h->heap.failed || h->environment.count > APP_ENV_LIMIT ||
        h->stack_low > h->stack_top || (h->stack_low | h->stack_top) & (PAGE_SIZE - 1)) {
        return false;
    }
    app_env_init(env);
    for (unsigned i = 0; i < h->environment.count; ++i) {
        const struct app_env_entry *e = &h->environment.entries[i];
        if (!terminated(e->name, sizeof(e->name)) || !terminated(e->value, sizeof(e->value)) ||
            app_env_set(env, e->name, e->value) != APP_ENV_OK) {
            return false;
        }
    }
    return true;
}

static struct user_mapping *mapping_at(struct process *p, uint64_t va)
{
    for (unsigned i = 0; i < p->map_count; ++i) {
        if (p->maps[i].virtual_address == va) { return &p->maps[i]; }
    }
    return NULL;
}

static int64_t restore_pages(struct process *child, const struct ck_page *pages, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t va = pages[i].va;
        if (va & (PAGE_SIZE - 1) || user_vm_address(va) || user_mmap_address(va)) { return UOS_EIO; }
        struct user_mapping *map = mapping_at(child, va);
        if (map && map->kind != USER_PAGE_RW) { return UOS_EBUSY; } /* not the same layout */
        if (!map) {
            if (!proc_allocate(child, va, USER_PAGE_RW)) { return UOS_ENOMEM; }
            map = &child->maps[child->map_count - 1];
        }
        proc_copy((void *)(uintptr_t)map->physical, pages[i].data, PAGE_SIZE);
    }
    return 0;
}

static int64_t restore_areas(struct process *child, const unsigned char **at, uint32_t areas)
{
    for (uint32_t a = 0; a < areas; ++a) {
        const struct ck_area *area = (const struct ck_area *)*at;
        *at += sizeof(*area);
        if (area->first >= area->end || (area->first | area->end) & (PAGE_SIZE - 1) ||
            !user_mmap_address(area->first) || !user_mmap_address(area->end - 1) ||
            area->protection & ~(unsigned)(UOS_READ | UOS_WRITE) ||
            area->pages > (area->end - area->first) / PAGE_SIZE) {
            return UOS_EIO;
        }
        int64_t mapped = user_vm_map(
            &child->vm, user_mmu_directory(&child->tables), area->first, area->end - area->first, area->protection,
            UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_NOHUGE, child->owner, 0, 0, false);
        if (mapped != (int64_t)area->first) { return mapped < 0 ? mapped : UOS_EBUSY; }
        for (uint32_t i = 0; i < area->pages; ++i) {
            const struct ck_page *page = (const struct ck_page *)*at;
            *at += sizeof(*page);
            struct user_translation t;
            if (page->va < area->first || page->va >= area->end || page->va & (PAGE_SIZE - 1) ||
                user_vm_fault(
                    &child->vm, user_mmu_directory(&child->tables), child->asid, page->va, false, UINT32_MAX) !=
                    USER_VM_FAULT_OK ||
                !user_vm_lookup(&child->vm, page->va, &t)) {
                return UOS_EIO;
            }
            proc_copy((void *)(uintptr_t)(t.physical & ~(uint64_t)(PAGE_SIZE - 1)), page->data, PAGE_SIZE);
        }
    }
    return 0;
}

static int64_t restore_descriptors(struct process *child, const struct ck_fd *rows, uint32_t count)
{
    uint64_t owner = proc_numbered_owner(child->owner), now = proc_ticks_us(timer_ticks(), timer_frequency());
    const unsigned keep = UOS_CLOEXEC | NUMBERED_NO_READ | NUMBERED_NO_WRITE | NUMBERED_PIPE;
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
        if (standard(child->numbered[i].kind)) { child->numbered[i] = (struct numbered_fd){0}; }
    }
    for (uint32_t i = 0; i < count; ++i) {
        const struct ck_fd *row = &rows[i];
        unsigned flags = row->flags & keep;
        /* A pipe's write end is installed with its read end, below. */
        if (row->kind == CK_PIPE && (row->flags & NUMBERED_NO_READ)) { continue; }
        if (row->slot >= UOS_NUMBERED_FD_MAX || child->numbered[row->slot].kind) { return UOS_EIO; }
        if (row->kind == CK_STANDARD) {
            if (!standard(row->standard)) { return UOS_EIO; }
            child->numbered[row->slot] = (struct numbered_fd){.kind = (uint8_t)row->standard};
        } else if (row->kind == CK_FILE) {
            unsigned access = row->access & (KFILE_READ | KFILE_WRITE | KFILE_APPEND);
            uint64_t handle, position;
            if (!terminated(row->path, sizeof(row->path)) || row->path[0] != '/' ||
                !(access & (KFILE_READ | KFILE_WRITE))) {
                return UOS_EIO;
            }
            int64_t veto = proc_unveil_path(
                child, row->path,
                (access & KFILE_WRITE ? UOS_UNVEIL_WRITE : 0) | (access & KFILE_READ ? UOS_UNVEIL_READ : 0));
            if (veto) { return veto; }
            enum fs_result r = kfile_open_in(owner, process_root(child), "/", row->path, access, &handle);
            if (r != FS_OK) { return r == FS_NOT_FOUND ? UOS_ENOENT : proc_file_error(r, false); }
            if (row->offset > INT64_MAX ||
                kfile_seek64(owner, handle, (int64_t)row->offset, KFILE_SET, &position) != FS_OK ||
                proc_numbered_restore(child, row->slot, FD_FILE, handle, flags) < 0) {
                (void)kfile_close(owner, handle);
                return UOS_EIO;
            }
        } else if (row->kind == CK_TIMER) {
            int64_t token = user_timer_open(owner);
            if (token < 0) { return token; }
            if (row->remaining_us &&
                user_timer_arm(owner, (uint64_t)token, now, row->remaining_us, row->interval_us, false)) {
                (void)user_timer_close(owner, (uint64_t)token);
                return UOS_EIO;
            }
            if (proc_numbered_restore(child, row->slot, FD_TIMER, (uint64_t)token, flags) < 0) { return UOS_EIO; }
        } else if (row->kind == CK_PIPE) {
            /* Each pair is rebuilt once, from its read end. */
            if (row->peer_slot >= UOS_NUMBERED_FD_MAX || row->peer_slot == row->slot ||
                (row->flags & (NUMBERED_PIPE | NUMBERED_NO_WRITE)) != (NUMBERED_PIPE | NUMBERED_NO_WRITE)) {
                return UOS_EIO;
            }
            const struct ck_fd *peer = NULL;
            for (uint32_t j = 0; j < count; ++j) {
                if (rows[j].slot == row->peer_slot && rows[j].kind == CK_PIPE && rows[j].peer_slot == row->slot) {
                    peer = &rows[j];
                }
            }
            if (!peer || (peer->flags & (NUMBERED_PIPE | NUMBERED_NO_READ)) != (NUMBERED_PIPE | NUMBERED_NO_READ) ||
                child->numbered[peer->slot].kind) {
                return UOS_EIO;
            }
            uint64_t ends[2];
            if (local_socket_pair(child->owner, ends)) { return UOS_ENOMEM; }
            if (proc_numbered_restore(child, row->slot, FD_LOCAL, ends[0], flags) < 0 ||
                proc_numbered_restore(child, peer->slot, FD_LOCAL, ends[1], peer->flags & keep) < 0) {
                local_socket_close(ends[0]);
                local_socket_close(ends[1]);
                return UOS_EIO;
            }
        } else {
            return UOS_EIO;
        }
    }
    return 0;
}

static int64_t apply(struct process *child, const unsigned char *file)
{
    const struct ck_header *h = (const struct ck_header *)file;
    if (!crypto_equal(child->image_sha256, h->image_sha256, 32) || child->symbol_bias) { return UOS_EACCES; }
    if (h->stack_top != child->stack_top || h->stack_low < USER_STACK_LIMIT) { return UOS_EIO; }
    const unsigned char *at = file + sizeof(*h);
    struct exception_frame saved;
    proc_copy(&saved, at, sizeof(saved));
    at += sizeof(saved);
    const unsigned char *fp = at;
    at += sizeof(struct fp_state);
    const unsigned char *actions = h->signal_actions ? at : NULL;
    if (actions) { at += sizeof(ck_actions); }
    int64_t r = restore_pages(child, (const struct ck_page *)at, h->pages);
    at += (size_t)h->pages * sizeof(struct ck_page);
    if (r) { return r; }
    child->heap = h->heap;
    if (!user_heap_valid(&child->heap, child->maps, child->map_count)) { return UOS_EIO; }
    child->stack_low = h->stack_low;
    if (!proc_heap_publish(child, child->maps, child->map_count)) { return UOS_ENOMEM; }
    if ((r = restore_areas(child, &at, h->areas))) { return r; }
    if (!proc_resize_charge(child, proc_image_charge(child->map_count, &child->tables, &child->vm))) {
        return UOS_ENOMEM;
    }
    if ((r = restore_descriptors(child, (const struct ck_fd *)at, h->descriptors))) { return r; }
    arch_frame_restore_user(&child->context, &saved);
    if (h->blocked) { ARCH_SYSCALL_RESULT(&child->context) = (uint64_t)UOS_EINTR; }
    child->sp = h->sp;
    child->thread_pointer = h->thread_pointer;
    child->fp_used = h->fp_used != 0;
    if (child->fp_used) { proc_copy(&child->fp, fp, sizeof(child->fp)); }
    child->blocked_signals = (unsigned)h->blocked_signals;
    if (actions) {
        if (!(child->signals = kcalloc(1, sizeof(*child->signals)))) { return UOS_ENOMEM; }
        proc_copy(child->signals->actions, actions, sizeof(ck_actions));
        for (unsigned s = 0; s <= UOS_SIGSYS; ++s) {
            child->signals->actions[s].flags &=
                UOS_SA_ONSTACK | UOS_SA_NODEFER | UOS_SA_RESTART | UOS_SA_SIGINFO; /* known flags only */
        }
        child->signals->stack = h->sigstack;
        child->signals->stack.flags &= UOS_SS_DISABLE;
    }
    return 0;
}

int64_t proc_checkpoint_restore(struct process *p, struct process *child, const char *path)
{
    unsigned char *file = NULL;
    size_t bytes = 0;
    int64_t r = read_file(p, path, &file, &bytes);
    if (r) { return r; }
    struct app_environment env;
    if (!well_formed(file, bytes, &env)) {
        r = UOS_EIO;
    } else {
        const struct ck_header *h = (const struct ck_header *)file;
        r = proc_load(child, h->path, h->cwd, &h->args, &env);
        if (!r) { r = apply(child, file); }
    }
    proc_zero(file, bytes);
    (void)kfree(file);
    return r;
}
