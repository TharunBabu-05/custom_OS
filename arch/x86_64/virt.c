#include "runtime_internal.h"
#include "mmu.h"
#include "task.h"
#include "user_vm.h"

struct x86_pipeline x86_pipeline;
struct addr_space x86_mms[MM_SLOTS];
struct process x86_processes[PROCESS_SLOTS];
struct x86_pi_lock x86_pi_locks[PI_MUTEX_LIMIT];
unsigned x86_rr_cursor[X86_AP_LIMIT];
uint64_t x86_next_pid = 1;
static struct block_device boot_device;
struct fat32_volume x86_boot_volume;
struct persist_volume x86_data_volume;
static struct block_device v7_device;
struct ourfs_v7_volume x86_data_v7;
bool x86_v7_failed;
bool x86_shell_running;
uint64_t x86_free_pages;
uint64_t x86_tsc_base, x86_tsc_per_us = 1000;
uint32_t x86_timer_reload = 625000; /* Legacy QEMU APIC clock divided by 16. */
_Alignas(16) unsigned char x86_fpu_default[512];

struct x86_spinlock x86_fs_lock, x86_vm_lock, x86_alloc_lock, x86_net_lock, x86_sched_lock;
struct record_locks x86_file_records;
unsigned x86_record_open_refs[OURFS_V7_INODES + 1];

void x86_out8(uint16_t port, uint8_t value) { __asm__ volatile("outb %0,%1" ::"a"(value), "Nd"(port)); }

enum { POWER_BUTTON = 1u << 8 };
static struct x86_spinlock power_event_lock;
static struct power_event_bank {
    uint16_t port;
    bool enabled_before;
} power_events[2];
static uint16_t in16(uint16_t port)
{
    uint16_t value;
    __asm__ volatile("inw %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}
static void out16(uint16_t port, uint16_t value) { __asm__ volatile("outw %0,%1" ::"a"(value), "Nd"(port)); }

uint32_t x86_in32(uint16_t port)
{
    uint32_t value;
    __asm__ volatile("inl %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

static void configure_power_event(struct power_event_bank *bank, uint16_t port)
{
    if (!port) { return; }
    uint16_t enable = in16(port + 2);
    bank->port = port;
    bank->enabled_before = (enable & POWER_BUTTON) != 0;
    out16(port, POWER_BUTTON); /* PM1_STS is write-one-to-clear. */
    out16(port + 2, enable | POWER_BUTTON);
}

void x86_poll_power_button(void)
{
    if (!power_events[0].port && !power_events[1].port) { return; }
    /* Read and acknowledge one latched event across both banks. */
    struct x86_lock_guard guard = x86_lock(&power_event_lock);
    bool pressed = false;
    for (unsigned i = 0; i < 2; ++i) {
        uint16_t port = power_events[i].port;
        if (port && (in16(port) & POWER_BUTTON)) {
            out16(port, POWER_BUTTON);
            pressed = true;
        }
    }
    x86_unlock(guard);
    if (pressed) { x86_console_print("\nACPI fixed power-button event observed.\n"); }
}

uint64_t x86_read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

uint64_t x86_now_us(void)
{
    uint64_t tsc = x86_read_tsc();
    uint64_t delta = tsc >= x86_tsc_base ? tsc - x86_tsc_base : 0;
    uint64_t per = x86_tsc_per_us ? x86_tsc_per_us : 1000;
    return delta / per;
}

uint64_t x86_now_ticks(void) { return __atomic_load_n(&x86_ticks, __ATOMIC_RELAXED); }

uint64_t x86_now_ms(void) { return x86_now_ticks() * 10ULL; }

bool x86_pmm_alloc(uint64_t *physical)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    bool ok = page_alloc(physical);
    x86_unlock(g);
    return ok;
}

bool x86_pmm_free(uint64_t physical)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    bool ok = page_free(physical);
    x86_unlock(g);
    return ok;
}

uint64_t x86_pmm_free_pages(void)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    uint64_t free = pages_stats().free_pages;
    x86_unlock(g);
    return free;
}

void *x86_kheap_alloc(size_t bytes)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    void *ptr = kmalloc(bytes);
    x86_unlock(g);
    return ptr;
}

bool x86_kheap_free(void *ptr)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    bool ok = kfree(ptr);
    x86_unlock(g);
    return ok;
}

bool x86_kheap_check(void)
{
    struct x86_lock_guard g = x86_lock(&x86_alloc_lock);
    bool ok = heap_check();
    x86_unlock(g);
    return ok;
}

void x86_poll_net(void)
{
    struct x86_lock_guard ng = x86_lock(&x86_net_lock);
    x86_virtio_net_poll(x86_now_ms());
    x86_unlock(ng);
}

static bool prefixed_path(const char *raw, size_t bytes, const char *prefix, char out[RAMFS_PATH_MAX])
{
    if (bytes < 5 || bytes >= RAMFS_PATH_MAX) { return false; }
    for (unsigned i = 0; i < 5; ++i) {
        if (raw[i] != prefix[i]) { return false; }
    }
    if (bytes > 5 && raw[5] != '/') { return false; }
    if (bytes == 5) {
        memcpy(out, "/", 2);
        return true;
    }
    for (unsigned i = 5; i < bytes; ++i) {
        if ((unsigned char)raw[i] < 32 || (unsigned char)raw[i] > 126) { return false; }
        out[i - 5] = raw[i];
    }
    out[bytes - 5] = 0;
    return true;
}

static bool
prefixed_path_copy(struct addr_space *mm, uint64_t source, uint64_t bytes, const char *prefix, char out[RAMFS_PATH_MAX])
{
    char raw[RAMFS_PATH_MAX];
    return bytes < sizeof(raw) && x86_copy_from_user(mm, raw, source, (size_t)bytes) &&
        prefixed_path(raw, (size_t)bytes, prefix, out);
}

bool x86_boot_path_copy(struct addr_space *mm, uint64_t source, uint64_t bytes, char out[RAMFS_PATH_MAX])
{ return prefixed_path_copy(mm, source, bytes, "/boot", out); }

bool x86_data_path(struct addr_space *mm, uint64_t source, uint64_t bytes, char out[RAMFS_PATH_MAX])
{ return prefixed_path_copy(mm, source, bytes, "/data", out); }

int64_t x86_data_result(enum fs_result result)
{
    switch (result) {
        case FS_OK: return 0;
        case FS_NOT_FOUND: return UOS_ENOENT;
        case FS_EXISTS: return UOS_EEXIST;
        case FS_NO_NODES:
        case FS_NO_SPACE: return UOS_ENOSPC;
        case FS_READ_ONLY: return UOS_EROFS;
        default: return UOS_ERROR;
    }
}

static enum fs_result mount_data_v7(void)
{
    unsigned char mbr[OURFS_V7_SECTOR];
    uint32_t first, sectors;
    if (block_read(&boot_device, 0, mbr) != BLOCK_OK) { return FS_IO; }
    enum fs_result result = persist_data_partition(mbr, boot_device.sectors, &first, &sectors);
    if (result != FS_OK) { return result; }
    if (block_read(&boot_device, first, mbr) != BLOCK_OK) { return FS_IO; }
    const char signature[] = "OUROSFV7";
    for (unsigned i = 0; i < sizeof(signature) - 1; ++i) {
        if (mbr[i] != signature[i]) { return FS_UNSUPPORTED; }
    }
    v7_device = boot_device;
    v7_device.cached = false;
    v7_device.sectors = (uint64_t)first + sectors;
    struct ourfs_v7_volume volume;
    result = ourfs_v7_volume_open(&volume, &v7_device, first);
    if (result != FS_OK || !volume.journal.log_sectors) { return FS_CORRUPT; }
    /* This runtime still has 32-bit limits in its writable file path. */
    if (volume.features & OURFS_V7_WIDE_FILES) { return FS_UNSUPPORTED; }
    bool pending;
    result = ourfs_v7_check(&volume.journal, &pending);
    if (result == FS_OK && pending) {
        result = ourfs_v7_replay(&volume.journal);
        if (result == FS_OK) { x86_console_print("PASS: x86_64 replayed the OurFS v7 redo journal.\n"); }
    }
    if (result != FS_OK) { return result; }
    if (volume.features & OURFS_V7_LARGE_INDEX) {
        struct ourfs_v7_mutation *work = x86_kheap_alloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        result = ourfs_v7_resume(&volume, work);
        (void)x86_kheap_free(work);
        if (result != FS_OK) { return result; }
    }
    size_t needed = ourfs_v7_workspace(&volume);
    void *workspace = needed ? x86_kheap_alloc(needed) : NULL;
    if (needed && !workspace) { return FS_NO_MEMORY; }
    result = ourfs_v7_validate(&volume, workspace, needed);
    if (workspace) { (void)x86_kheap_free(workspace); }
    if (result == FS_OK) { x86_data_v7 = volume; }
    return result;
}

static bool v7_writable(void)
{ return (x86_data_v7.features & OURFS_V7_CHECKED) && v7_device.write && v7_device.flush; }

enum fs_result x86_data_sync(void)
{
    if (x86_v7_failed) { return FS_IO; }
    if (x86_data_v7.inode_count) { return !v7_writable() || block_flush(&v7_device) == BLOCK_OK ? FS_OK : FS_IO; }
    return x86_data_volume.ready ? persist_sync(&x86_data_volume) : FS_OK;
}

enum fs_result x86_v7_mutation(
    uint64_t call, uint64_t op, const char *path, const char *target, uint64_t flags, const void *data, size_t bytes)
{
    const char *component = path;
    while (*component == '/') { ++component; }
    if (call == UOS_SYS_VFS_CONTROL && !*component && op == UOS_VFS_SNAPSHOT) {
        const char *const reserved[] = {"/.passwd", "/.audit", "/.pkg"};
        for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i) {
            bool dir;
            uint64_t size;
            enum fs_result present = ourfs_v7_stat(&x86_data_v7, reserved[i], &dir, &size);
            if (present != FS_NOT_FOUND) { return present == FS_OK ? FS_ACCESS : present; }
        }
    }
    struct ourfs_v7_mutation *work = x86_kheap_alloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result result;
    switch (call) {
        case UOS_SYS_MKDIR: result = ourfs_v7_mkdir(&x86_data_v7, work, path); break;
        case UOS_SYS_REMOVE: result = ourfs_v7_unlink(&x86_data_v7, work, path, flags != 0); break;
        case UOS_SYS_RENAME: result = ourfs_v7_rename(&x86_data_v7, work, path, target, true); break;
        case UOS_SYS_REPLACE: result = ourfs_v7_replace(&x86_data_v7, work, path, bytes, 0, data, bytes, false); break;
        default:
            result = op == UOS_VFS_REFLINK ? ourfs_v7_reflink(&x86_data_v7, work, path, target)
                                           : ourfs_v7_snapshot(&x86_data_v7, work, path, target);
            break;
    }
    (void)x86_kheap_free(work);
    if (result == FS_IO || result == FS_CORRUPT) { x86_v7_failed = true; }
    return result;
}

/* Called under fs_lock so a concurrent writer cannot replace the destination
 * between validation and commit. Append checks the prefix captured at open. */
static enum fs_result check_pipeline_destination(const struct data_handle *file, uint32_t initial)
{
    bool directory = false;
    uint64_t size = 0;
    enum fs_result result = file->v7 ? ourfs_v7_stat(&x86_data_v7, file->path, &directory, &size)
                                     : persist_stat(&x86_data_volume, file->path, &directory);
    if (result == FS_NOT_FOUND) { return initial ? FS_BUSY : FS_OK; }
    if (result != FS_OK) { return result; }
    if (file->flags & UOS_EXCL) { return FS_EXISTS; }
    if (directory || (file->v7 && size != initial)) { return FS_BUSY; }

    unsigned char bytes[512];
    uint32_t offset = 0;
    while (offset < initial) {
        size_t got = 0, want = initial - offset;
        if (want > sizeof(bytes)) { want = sizeof(bytes); }
        result = file->v7 ? ourfs_v7_read(&x86_data_v7, file->path, offset, bytes, want, &got)
                          : persist_read(&x86_data_volume, file->path, offset, bytes, want, &got);
        if (result != FS_OK) { return result; }
        if (got != want || !crypto_equal(bytes, file->buf + offset, got)) { return FS_BUSY; }
        offset += (uint32_t)got;
    }
    if (file->v7) { return FS_OK; }
    size_t got = 0;
    result = persist_read(&x86_data_volume, file->path, initial, bytes, 1, &got);
    return result == FS_OK && got ? FS_BUSY : result;
}

int64_t x86_commit_process_file(const struct data_handle *file, const uint32_t *initial)
{
    struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
    const void *bytes = file->buf ? file->buf : (const void *)"";
    enum fs_result result = x86_v7_failed ? FS_IO : initial ? check_pipeline_destination(file, *initial) : FS_OK;
    if (result == FS_OK) {
        result = file->v7 ? x86_v7_mutation(UOS_SYS_REPLACE, 0, file->path, NULL, 0, bytes, file->size)
                          : persist_write(&x86_data_volume, file->path, bytes, file->size, false);
    }
    x86_unlock(fg);
    return result == FS_BUSY && initial ? UOS_EBUSY : x86_data_result(result);
}

/* Release one open data handle, committing buffered writes and clearing record locks. */
int64_t x86_close_file_handle(struct process *p, struct data_handle *file, bool commit)
{
    int64_t close_result = (commit && file->writable) ? x86_commit_process_file(file, NULL) : 0;
    if (x86_data_v7.inode_count && !file->boot) {
        struct x86_lock_guard guard = x86_lock(&x86_fs_lock);
        unsigned inode = file->record_inode;
        if (inode) {
            --x86_record_open_refs[inode];
        } else if (ourfs_v7_file_id(&x86_data_v7, file->path, &inode) != FS_OK) {
            inode = 0;
        }
        if (inode) { record_release(&x86_file_records, (uintptr_t)p, inode); }
        x86_unlock(guard);
    }
    if (file->buf) { (void)x86_kheap_free(file->buf); }
    *file = (struct data_handle){0};
    return close_result;
}

/* Kernel paths are used only to open standard streams before publishing a pipeline. */
int64_t x86_data_io_path(struct process *p, const struct exception_frame *frame, const char *open_path)
{
    uint64_t a = frame->rdi, b = frame->rsi, c = frame->rdx, d = frame->r10;
    bool v7 = x86_data_v7.inode_count != 0;
    if (frame->rax == UOS_SYS_FSTAT || frame->rax == UOS_SYS_SEEK) {
        if (!a || a > DATA_HANDLES || !p->files[a - 1].used) { return UOS_EBADF; }
        struct data_handle *file = &p->files[a - 1];
        if (frame->rax == UOS_SYS_SEEK) {
            if (c > UOS_SEEK_END) { return UOS_ERROR; }
            uint64_t base = c == UOS_SEEK_SET ? 0 : c == UOS_SEEK_CUR ? file->cursor : file->size;
            uint64_t limit = file->writable && file->v7 ? ourfs_v7_write_limit(&x86_data_v7) : file->size;
            uint64_t offset = base + b;
            if (offset > limit || ((int64_t)b >= 0 ? offset < base : offset > base)) { return UOS_ERROR; }
            file->cursor = (uint32_t)offset;
            return (int64_t)offset;
        }
        struct uos_file_info info = {
            .bytes = file->size, .offset = file->cursor, .flags = file->flags & (UOS_READ | UOS_WRITE)};
        return x86_copy_to_user(p->mm, b, &info, sizeof(info)) ? 0 : UOS_EFAULT;
    }
    if (frame->rax == UOS_SYS_READ || frame->rax == UOS_SYS_PREAD || frame->rax == UOS_SYS_WRITE_FILE ||
        frame->rax == UOS_SYS_PWRITE || frame->rax == UOS_SYS_CLOSE) {
        if (!a || a > DATA_HANDLES || !p->files[a - 1].used) { return UOS_EBADF; }
        struct data_handle *file = &p->files[a - 1];
        if (frame->rax == UOS_SYS_CLOSE) { return x86_close_file_handle(p, file, true); }
        if (frame->rax == UOS_SYS_WRITE_FILE || frame->rax == UOS_SYS_PWRITE) {
            bool positioned = frame->rax == UOS_SYS_PWRITE;
            if (!file->writable || !(file->flags & UOS_WRITE)) { return UOS_EACCES; }
            if (c > PAGE) { return UOS_EFAULT; }
            if (!c) { return 0; }
            uint32_t max_bytes = file->v7 ? (uint32_t)ourfs_v7_write_limit(&x86_data_v7) : DATA_V5_FILE_BYTES;
            uint64_t at = positioned ? d : (file->flags & UOS_APPEND) ? file->size : file->cursor;
            if (at > max_bytes || c > max_bytes - at) { return UOS_ENOSPC; }
            uint32_t needed = at + (uint32_t)c;
            if (needed > file->capacity) {
                uint32_t next_cap = file->capacity ? file->capacity : 4096;
                while (next_cap < needed) { next_cap = next_cap <= max_bytes / 2 ? next_cap * 2 : max_bytes; }
                if (next_cap > max_bytes) { next_cap = max_bytes; }
                uint8_t *grown = x86_kheap_alloc(next_cap);
                if (!grown) { return UOS_ENOMEM; }
                if (file->buf && file->size) { memcpy(grown, file->buf, file->size); }
                if (file->buf) { (void)x86_kheap_free(file->buf); }
                file->buf = grown;
                file->capacity = next_cap;
            }
            if (!x86_copy_from_user(p->mm, file->buf + at, b, (size_t)c)) { return UOS_EFAULT; }
            if (at > file->size) { memset(file->buf + file->size, 0, (size_t)(at - file->size)); }
            if (!positioned) { file->cursor = needed; }
            if (needed > file->size) { file->size = needed; }
            return (int64_t)c;
        }
        if (c > PAGE) { return UOS_ERROR; }
        if (!c || !(file->flags & UOS_READ)) { return !(file->flags & UOS_READ) ? UOS_EACCES : 0; }
        bool positioned = frame->rax == UOS_SYS_PREAD;
        uint64_t offset = positioned ? d : file->cursor;
        if (offset >= file->size) { return 0; }
        if (file->writable) {
            uint32_t avail = (uint32_t)(file->size - offset);
            size_t got = avail < c ? avail : (size_t)c;
            if (got && !x86_copy_to_user(p->mm, b, file->buf + offset, got)) { return UOS_EFAULT; }
            if (!positioned) { file->cursor += (uint32_t)got; }
            return (int64_t)got;
        }
        void *tmp = x86_kheap_alloc((size_t)c);
        if (!tmp) { return UOS_ENOMEM; }
        size_t got = 0;
        struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
        enum fs_result result = file->boot
            ? fat32_read(&x86_boot_volume, &file->boot_entry, (uint32_t)offset, tmp, (size_t)c, &got)
            : x86_v7_failed ? FS_IO
            : v7            ? ourfs_v7_read(&x86_data_v7, file->path, offset, tmp, (size_t)c, &got)
                            : persist_read(&x86_data_volume, file->path, offset, tmp, (size_t)c, &got);
        x86_unlock(fg);
        if (result == FS_OK && !x86_copy_to_user(p->mm, b, tmp, got)) {
            (void)x86_kheap_free(tmp);
            return UOS_EFAULT;
        }
        (void)x86_kheap_free(tmp);
        if (result != FS_OK) { return x86_data_result(result); }
        if (!positioned) { file->cursor += (uint32_t)got; }
        return (int64_t)got;
    }
    struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
    char path[RAMFS_PATH_MAX] = {0}, target[RAMFS_PATH_MAX];
    if (frame->rax == UOS_SYS_OPEN &&
        (open_path ? prefixed_path(open_path, b, "/boot", path) : x86_boot_path_copy(p->mm, a, b, path))) {
        if (c & ~(uint64_t)(UOS_READ | UOS_CLOEXEC)) {
            x86_unlock(fg);
            return UOS_EACCES;
        }
        if (!(c & UOS_READ)) {
            x86_unlock(fg);
            return UOS_EACCES;
        }
        struct fat32_entry entry;
        enum fs_result r = fat32_lookup(&x86_boot_volume, path, &entry);
        x86_unlock(fg);
        if (r != FS_OK) { return x86_data_result(r); }
        if (entry.directory) { return UOS_ERROR; }
        for (unsigned i = 0; i < DATA_HANDLES; ++i) {
            if (!p->files[i].used) {
                p->files[i] = (struct data_handle){
                    .boot_entry = entry, .size = entry.size, .flags = (uint32_t)c, .used = true, .boot = true};
                return (int64_t)(i + 1);
            }
        }
        return UOS_ENOSPC;
    }
    if (!v7 && !x86_data_volume.ready) {
        x86_unlock(fg);
        return UOS_ENOENT;
    }
    if (x86_v7_failed) {
        x86_unlock(fg);
        return UOS_ERROR;
    }
    if (frame->rax == UOS_SYS_SYNC) {
        enum fs_result r = x86_data_sync();
        x86_unlock(fg);
        return x86_data_result(r);
    }
    if (frame->rax == UOS_SYS_VFS_CONTROL) {
        if (!v7 || (a != UOS_VFS_REFLINK && a != UOS_VFS_SNAPSHOT)) {
            x86_unlock(fg);
            return UOS_ERROR;
        }
        if (!v7_writable()) {
            x86_unlock(fg);
            return UOS_EROFS;
        }
        if (!x86_data_path(p->mm, b, c, path) || !x86_data_path(p->mm, d, frame->r8, target)) {
            x86_unlock(fg);
            return UOS_EXDEV;
        }
        enum fs_result r = x86_v7_mutation(frame->rax, a, path, target, 0, NULL, 0);
        x86_unlock(fg);
        return x86_data_result(r);
    }
    if (!(open_path ? prefixed_path(open_path, b, "/data", path) : x86_data_path(p->mm, a, b, path))) {
        x86_unlock(fg);
        return UOS_ENOENT;
    }
    if (frame->rax == UOS_SYS_OPEN) {
        if (c & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC | UOS_EXCL | UOS_APPEND | UOS_CLOEXEC)) {
            x86_unlock(fg);
            return UOS_ERROR;
        }
        bool directory = false;
        uint64_t size = 0;
        enum fs_result result = v7 ? ourfs_v7_stat(&x86_data_v7, path, &directory, &size)
                                   : persist_stat(&x86_data_volume, path, &directory);
        if (c & UOS_WRITE) {
            if (v7 ? !v7_writable() : !x86_data_volume.device.write) {
                x86_unlock(fg);
                return UOS_EROFS;
            }
            if (result == FS_OK && directory) {
                x86_unlock(fg);
                return UOS_ERROR;
            }
            if (result == FS_OK && (c & UOS_EXCL)) {
                x86_unlock(fg);
                return UOS_EEXIST;
            }
            if (result == FS_NOT_FOUND && !(c & UOS_CREATE)) {
                x86_unlock(fg);
                return UOS_ENOENT;
            }
            if (result != FS_OK && result != FS_NOT_FOUND) {
                x86_unlock(fg);
                return x86_data_result(result);
            }
            uint32_t max_bytes = v7 ? (uint32_t)ourfs_v7_write_limit(&x86_data_v7) : DATA_V5_FILE_BYTES;
            if (result == FS_OK && !(c & UOS_TRUNC)) {
                size_t got = 0;
                if (!v7) {
                    uint8_t probe[1];
                    (void)persist_read(&x86_data_volume, path, 0, probe, 0, &got);
                } else if (size > max_bytes) {
                    x86_unlock(fg);
                    return UOS_ENOSPC;
                }
            }
            uint32_t initial = 0, cap = 4096;
            uint8_t *buf = x86_kheap_alloc(cap);
            if (!buf) {
                x86_unlock(fg);
                return UOS_ENOMEM;
            }
            if (result == FS_OK && !(c & UOS_TRUNC)) {
                size_t got = 0;
                if (v7 && size > cap) {
                    (void)x86_kheap_free(buf);
                    cap = (uint32_t)size;
                    buf = x86_kheap_alloc(cap);
                    if (!buf) {
                        x86_unlock(fg);
                        return UOS_ENOMEM;
                    }
                }
                if (!v7 && cap < max_bytes) {
                    (void)x86_kheap_free(buf);
                    cap = max_bytes;
                    buf = x86_kheap_alloc(cap);
                    if (!buf) {
                        x86_unlock(fg);
                        return UOS_ENOMEM;
                    }
                }
                enum fs_result rd = v7 ? ourfs_v7_read(&x86_data_v7, path, 0, buf, cap, &got)
                                       : persist_read(&x86_data_volume, path, 0, buf, cap, &got);
                if (rd != FS_OK) {
                    (void)x86_kheap_free(buf);
                    x86_unlock(fg);
                    return x86_data_result(rd);
                }
                initial = (uint32_t)got;
            }
            x86_unlock(fg);
            for (unsigned i = 0; i < DATA_HANDLES; ++i) {
                if (!p->files[i].used) {
                    p->files[i] = (struct data_handle){
                        .buf = buf,
                        .size = initial,
                        .capacity = cap,
                        .flags = (uint32_t)c,
                        .used = true,
                        .writable = true,
                        .v7 = v7};
                    memcpy(p->files[i].path, path, sizeof(path));
                    return (int64_t)(i + 1);
                }
            }
            (void)x86_kheap_free(buf);
            return UOS_ENOSPC;
        }
        if (c != UOS_READ) {
            x86_unlock(fg);
            return UOS_EACCES;
        }
        x86_unlock(fg);
        if (result != FS_OK) { return x86_data_result(result); }
        if (directory || (v7 && size > UINT32_MAX)) { return UOS_ERROR; }
        if (!v7) {
            uint8_t tmp[4096];
            size_t got = 0;
            struct x86_lock_guard fg2 = x86_lock(&x86_fs_lock);
            enum fs_result rd = persist_read(&x86_data_volume, path, 0, tmp, sizeof(tmp), &got);
            size = got;
            if (rd == FS_OK && got == sizeof(tmp)) {
                void *big = x86_kheap_alloc(DATA_V5_FILE_BYTES);
                if (big) {
                    rd = persist_read(&x86_data_volume, path, 0, big, DATA_V5_FILE_BYTES, &got);
                    size = got;
                    (void)x86_kheap_free(big);
                }
            }
            x86_unlock(fg2);
            if (rd != FS_OK) { return x86_data_result(rd); }
        }
        for (unsigned i = 0; i < DATA_HANDLES; ++i) {
            if (!p->files[i].used) {
                memcpy(p->files[i].path, path, sizeof(path));
                p->files[i].cursor = 0;
                p->files[i].size = (uint32_t)size;
                p->files[i].flags = (uint32_t)c;
                p->files[i].used = true;
                p->files[i].boot = false;
                p->files[i].writable = false;
                p->files[i].buf = NULL;
                return (int64_t)(i + 1);
            }
        }
        return UOS_ENOSPC;
    }
    if (v7 ? !v7_writable() : !x86_data_volume.device.write) {
        x86_unlock(fg);
        return UOS_EROFS;
    }
    if (v7) {
        if (frame->rax == UOS_SYS_RENAME && !x86_data_path(p->mm, c, d, target)) {
            x86_unlock(fg);
            return UOS_EXDEV;
        }
        if (frame->rax == UOS_SYS_REMOVE || frame->rax == UOS_SYS_RENAME) {
            unsigned inode;
            const char *removed = frame->rax == UOS_SYS_RENAME ? target : path;
            if (ourfs_v7_file_id(&x86_data_v7, removed, &inode) == FS_OK && x86_record_open_refs[inode]) {
                x86_unlock(fg);
                return UOS_EBUSY;
            }
            if (frame->rax == UOS_SYS_RENAME && ourfs_v7_file_id(&x86_data_v7, path, &inode) == FS_OK &&
                x86_record_open_refs[inode]) {
                x86_unlock(fg);
                return UOS_EBUSY;
            }
        }
        bool replace = frame->rax == UOS_SYS_REPLACE;
        void *payload = NULL;
        if (replace) {
            if (d > ourfs_v7_write_limit(&x86_data_v7)) {
                x86_unlock(fg);
                return UOS_EFAULT;
            }
            payload = x86_kheap_alloc(d ? (size_t)d : 1);
            if (!payload) {
                x86_unlock(fg);
                return UOS_ENOMEM;
            }
            if (d && !x86_copy_from_user(p->mm, payload, c, (size_t)d)) {
                (void)x86_kheap_free(payload);
                x86_unlock(fg);
                return UOS_EFAULT;
            }
        }
        enum fs_result result = x86_v7_mutation(frame->rax, 0, path, target, c, payload, replace ? (size_t)d : 0);
        if (payload) { (void)x86_kheap_free(payload); }
        x86_unlock(fg);
        return result == FS_OK && replace ? (int64_t)d : x86_data_result(result);
    }
    enum fs_result result;
    switch (frame->rax) {
        case UOS_SYS_MKDIR: result = persist_mkdir(&x86_data_volume, path); break;
        case UOS_SYS_REMOVE: result = persist_remove(&x86_data_volume, path, c != 0); break;
        case UOS_SYS_RENAME:
            if (!x86_data_path(p->mm, c, d, target)) {
                x86_unlock(fg);
                return UOS_EXDEV;
            }
            result = persist_rename(&x86_data_volume, path, target);
            break;
        case UOS_SYS_REPLACE: {
            if (d > DATA_V5_FILE_BYTES) {
                x86_unlock(fg);
                return UOS_EFAULT;
            }
            void *payload = x86_kheap_alloc(d ? (size_t)d : 1);
            if (!payload) {
                x86_unlock(fg);
                return UOS_ENOMEM;
            }
            if (d && !x86_copy_from_user(p->mm, payload, c, (size_t)d)) {
                (void)x86_kheap_free(payload);
                x86_unlock(fg);
                return UOS_EFAULT;
            }
            result = persist_write(&x86_data_volume, path, payload, (size_t)d, false);
            (void)x86_kheap_free(payload);
            x86_unlock(fg);
            return result == FS_OK ? (int64_t)d : x86_data_result(result);
        }
        default: result = FS_BAD_ARGUMENT; break;
    }
    x86_unlock(fg);
    return x86_data_result(result);
}

/* Every user file operation, including numbered-descriptor opens and writes,
 * passes here, so the shared permission table is applied once more after the
 * syscall-entry check. Reflinks and snapshots also write. */
int64_t x86_data_io(struct process *p, const struct exception_frame *frame)
{
    const uint64_t args[6] = {frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9};
    unsigned needed = syscall_policy_required(frame->rax, args, false);
    if (frame->rax == UOS_SYS_VFS_CONTROL) { needed |= UOS_ALLOW_FILE_WRITE; }
    if (needed & p->policy.denied) { return UOS_EACCES; }
    return x86_data_io_path(p, frame, NULL);
}

static void shared_kernel_init(struct memory_range arena)
{
    struct memory_map map = {.ram = {arena}, .ram_count = 1};
    uint64_t workspace;
    if (!memory_claim_pmm(&map, &workspace) ||
        !pages_init(&map, (void *)(uintptr_t)workspace, memory_pmm_workspace_bytes(&map)) || !heap_init() ||
        ramfs_init("qemu-x86_64") != FS_OK) {
        x86_fault();
    }
    static const char expected[] = "shared kernel storage";
    const char *data;
    size_t length;
    if (ramfs_write(0, "/tmp/probe", expected, sizeof(expected)) != FS_OK ||
        ramfs_read(0, "/tmp/probe", &data, &length) != FS_OK || length != sizeof(expected)) {
        x86_fault();
    }
    for (size_t i = 0; i < length; ++i) {
        if (data[i] != expected[i]) { x86_fault(); }
    }
    if (ramfs_remove(0, "/tmp/probe", false) != FS_OK || !x86_kheap_check()) { x86_fault(); }
    x86_console_print("PASS: x86_64 shared buddy PMM, slab heap, and RAMFS.\n");
}

static bool boot_window(uint64_t address, uint64_t bytes)
{ return address && address < UINT64_C(0x100000000) && bytes <= UINT64_C(0x100000000) - address; }

static uint32_t boot_u32(const void *address)
{
    uint32_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

static uint64_t boot_u64(const void *address)
{
    uint64_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

static bool boot_add_ram(struct memory_map *map, uint64_t start, uint64_t size)
{
    if (map->ram_count == MEMORY_MAX_RAM || !size || size > UINT64_MAX - start) { return false; }
    map->ram[map->ram_count++] = (struct memory_range){start, size};
    return true;
}

static bool boot_e820(struct memory_map *map, struct memory_range table, unsigned stride)
{
    if (!boot_window(table.base, table.size) || table.size > 65536) { return false; }
    const unsigned char *bytes = (const void *)(uintptr_t)table.base;
    for (uint64_t at = 0; at < table.size;) {
        unsigned skip = stride ? 0 : 4;
        if (table.size - at < 20u + skip) { return false; }
        uint64_t length = stride ? stride : (uint64_t)boot_u32(bytes + at) + 4;
        if (length < 20 + skip || length > table.size - at) { return false; }
        const unsigned char *entry = bytes + at + skip;
        uint64_t start = boot_u64(entry), size = boot_u64(entry + 8);
        if (size &&
            (boot_u32(entry + 16) == 1 ? !boot_add_ram(map, start, size)
                                       : !memory_reserve(map, start, size, "multiboot reserved"))) {
            return false;
        }
        at += length;
    }
    return map->ram_count != 0;
}

static bool multiboot_map(uint32_t magic, const unsigned char *info, struct platform_boot *boot, struct memory_map *map)
{
    uint64_t base = (uintptr_t)info;
    if (!boot_window(base, magic == 0x2badb002 ? 52 : 8)) { return false; }
    if (magic == 0x2badb002) {
        unsigned flags = boot_u32(info);
        if (flags & 64) {
            boot->table = (struct memory_range){boot_u32(info + 48), boot_u32(info + 44)};
            return boot_e820(map, boot->table, 0);
        }
        boot->table = (struct memory_range){base, 12};
        return (flags & 1) && boot_add_ram(map, 0x100000, (uint64_t)boot_u32(info + 8) * 1024);
    }
    uint32_t size = boot_u32(info);
    if (size < 16 || size > 65536 || !boot_window(base, size) || (base & 7) || (size & 7)) { return false; }
    boot->table = (struct memory_range){base, size};
    uint64_t upper = 0;
    bool has_map = false;
    for (uint32_t at = 8; at + 8 <= size;) {
        unsigned type = boot_u32(info + at), length = boot_u32(info + at + 4);
        if (length < 8 || length > size - at) { return false; }
        if (!type) { return length == 8 && at + 8 == size && (has_map || boot_add_ram(map, 0x100000, upper)); }
        if (type == 4 && length == 16) { upper = (uint64_t)boot_u32(info + at + 12) * 1024; }
        if (type == 6) {
            if (has_map || length < 16) { return false; }
            unsigned stride = boot_u32(info + at + 8);
            if (stride < 24 || (length - 16) % stride || boot_u32(info + at + 12) ||
                !boot_e820(map, (struct memory_range){base + at + 16, length - 16}, stride)) {
                return false;
            }
            has_map = true;
        }
        at += (length + 7) & ~7u;
    }
    return false;
}

static bool timer_probe(void)
{
    uint64_t start = x86_now_us(), initial = x86_now_ticks();
    x86_lapic[0x320 / 4] = X86_TIMER_VECTOR;
    x86_lapic[0x380 / 4] = x86_timer_reload;
    while (x86_now_ticks() == initial && x86_now_us() - start < 500000) {
        __asm__ volatile("sti; pause; cli" ::: "memory");
    }
    x86_stop_all_timers();
    return x86_now_ticks() != initial;
}

static bool allocate_probe_table(struct user_table_page *page)
{
    if (!page_alloc(&page->physical)) { return false; }
    page->entries = (uint64_t *)(uintptr_t)page->physical;
    return true;
}

static bool shared_page_tables_probe(void)
{
    const uint64_t kernel = arch_address_space_current();
    const uint64_t free_before = pages_stats().free_pages;
    uint64_t code, stack;
    if (!page_alloc(&code)) { return false; }
    if (!page_alloc(&stack)) {
        (void)page_free(code);
        return false;
    }
    const struct user_table_ops ops = {allocate_probe_table, page_free};
    const struct user_mapping maps[] = {
        {USER_VA_BASE, code, USER_PAGE_RX}, {USER_STACK_TOP - PAGE, stack, USER_PAGE_RW}};
    struct user_tables tables = {0};
    bool ok = user_mmu_build(&tables, (const uint64_t *)(uintptr_t)kernel, maps, 2, (struct memory_range){0}, &ops) ==
        USER_MMU_OK;
    if (ok) {
        uint64_t flags = x86_irq_save();
        mmu_switch_context(tables.root.physical);
        ok = arch_address_space_current() == tables.root.physical && arch_user_page_accessible(USER_VA_BASE, false) &&
            !arch_user_page_accessible(USER_VA_BASE, true) && arch_user_page_accessible(USER_STACK_TOP - PAGE, true) &&
            !arch_user_page_accessible(USER_STACK_TOP, false) && !arch_user_page_accessible(code, false);
        if (ok) {
            arch_user_store64(USER_STACK_TOP - PAGE, UINT64_C(0xfedcba9876543210));
            ok = x86_user_entry_probe(code, stack);
        }
        mmu_switch_context(kernel);
        x86_irq_restore(flags);
        struct user_translation row;
        struct user_mmu_audit audit;
        user_mmu_audit(tables.root.physical, USER_VA_BASE, USER_STACK_TOP, &audit);
        ok = ok && *(const uint64_t *)(uintptr_t)stack == UINT64_C(0xfedcba9876543210) &&
            user_mmu_lookup(&tables, USER_STACK_TOP - PAGE, &row) && row.physical == stack &&
            row.kind == USER_PAGE_RW && audit.el0_pages == 2 && audit.kernel_pages && !audit.el0_outside &&
            !audit.el0_wx;
    }
    bool clean = user_mmu_release(&tables, &ops);
    clean = page_free(stack) && clean;
    clean = page_free(code) && clean;
    if (!ok || !clean || pages_stats().free_pages != free_before) { return false; }
    x86_console_print("PASS: x86_64 private four-level user tables preserve kernel mappings and release all pages.\n");
    x86_console_print("PASS: x86_64 shared user entry preserved RSP and FS base and returned to the kernel caller.\n");
    return true;
}

static struct task_context probe_caller, probe_task;
static _Alignas(16) unsigned char probe_stack[4096];
static unsigned probe_switches;

static void context_probe_entry(void)
{
    for (unsigned i = 1;; ++i) {
        probe_switches = i;
        task_context_switch(&probe_task, &probe_caller);
    }
}

uint64_t task_context_selftest(unsigned rounds)
{
    uint64_t flags = x86_irq_save();
    probe_task = (struct task_context){.sp = (uintptr_t)probe_stack + sizeof(probe_stack)};
    arch_task_context_entry(&probe_task, (uintptr_t)context_probe_entry);
    probe_switches = 0;
    uint64_t result = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        task_context_switch(&probe_caller, &probe_task);
        if (probe_switches != i + 1) {
            result = i + 1;
            break;
        }
    }
    x86_irq_restore(flags);
    return result;
}

static bool permissions_probe(void)
{
    struct addr_space *mm = x86_mm_alloc_new();
    if (!mm) { return false; }
    struct x86_lock_guard guard = x86_lock(&x86_vm_lock);
    bool ok = x86_map_user_page_locked(mm, 0, 0) && x86_map_user_page_locked(mm, 1, WRITABLE | NOEXEC) &&
        !(mm->pt[0] & (WRITABLE | NOEXEC)) && (mm->pt[1] & (WRITABLE | NOEXEC)) == (WRITABLE | NOEXEC) && !mm->pt[2];
    x86_unlock(guard);
    x86_mm_release(mm);
    if (!ok || !shared_page_tables_probe() || task_context_selftest(1000)) { return false; }
    x86_console_print("PASS: x86_64 shared architecture context switched 1000 times.\n");
    return true;
}

static enum platform_result ipi_probe(void)
{
    if (!(x86_cpu_online_mask() & (x86_cpu_online_mask() - 1))) { return PLATFORM_SKIP; }
    x86_verify_tlb_shootdown();
    return PLATFORM_PASS;
}

static void shutdown_request(void *context)
{
    (void)context;
    x86_usb_keyboard_shutdown();
    struct x86_lock_guard guard = x86_lock(&power_event_lock);
    for (unsigned i = 0; i < 2; ++i) {
        const struct power_event_bank *bank = &power_events[i];
        if (bank->port && !bank->enabled_before) {
            uint16_t enable = bank->port + 2;
            out16(enable, in16(enable) & ~POWER_BUTTON);
        }
    }
    x86_unlock(guard);
    x86_console_print("X86_CONSOLE_IDLE_V1 waits=");
    x86_print_hex64(x86_console_idle_count());
    x86_console_print("\n");
    x86_out8(0xf4, 0x10);
}
const struct platform_ops x86_ops = {x86_now_us, timer_probe, permissions_probe, ipi_probe, shutdown_request};

static bool efi_memory_valid(const struct x86_efi_handoff *boot)
{
    uint64_t stride = boot->descriptor_bytes;
    bool arena = false, trampoline = false;
    for (uint64_t at = 0; at < boot->map_bytes; at += stride) {
        struct efi_descriptor row;
        memcpy(&row, (const void *)(uintptr_t)(boot->map + at), sizeof(row));
        if ((row.physical & (PAGE - 1)) || !row.pages || row.pages > (UINT64_MAX - row.physical) / PAGE) {
            return false;
        }
        uint64_t end = row.physical + row.pages * PAGE;
        for (uint64_t prior = 0; prior < at; prior += stride) {
            struct efi_descriptor other;
            memcpy(&other, (const void *)(uintptr_t)(boot->map + prior), sizeof(other));
            if (other.physical < end && row.physical < other.physical + other.pages * PAGE) { return false; }
        }
        if (row.type != 2) { continue; }
        arena |= row.physical <= boot->arena && boot->arena + ARENA_BYTES <= end;
        trampoline |= row.physical <= 0x8000 && end >= 0x8000 + PAGE;
    }
    return arena && trampoline;
}

static void acpi_power_inventory(const struct acpi_pc *platform)
{
    uint16_t event_a = acpi_pc_io_port(&platform->pm1_event, 4, 2);
    uint16_t event_b = acpi_pc_io_port(&platform->pm1b_event, 4, 2);
    if (event_a && event_b && event_a < event_b + 4u && event_b < event_a + 4u) { event_b = 0; }
    if (platform->fixed_power_button && !platform->hardware_reduced) {
        configure_power_event(&power_events[0], event_a);
        configure_power_event(&power_events[1], event_b);
    }
    x86_console_print("ACPI_PC_POWER_V1 fixed_button=");
    x86_console_print(power_events[0].port || power_events[1].port ? "available" : "unavailable");
    x86_console_print(" battery=unavailable ac=unavailable lid=unavailable suspend=unavailable\n");

    uint16_t control = acpi_pc_io_port(&platform->pm1a, 2, 2);
    x86_console_print("ACPI_PC_POWER_CAPS_V1 sci=");
    x86_print_hex64(platform->sci_irq);
    x86_console_print(" hardware_reduced=");
    x86_console_print(platform->hardware_reduced ? "yes" : "no");
    x86_console_print(" low_power_s0=");
    x86_console_print(platform->low_power_s0 ? "advertised" : "unadvertised");
    x86_console_print(" acpi_mode=");
    x86_console_print(control ? (in16(control) & 1 ? "enabled" : "disabled") : "unavailable");
    x86_console_print("\n");

    uint16_t timer = acpi_pc_io_port(&platform->pm_timer, 4, 3);
    unsigned bits = platform->pm_timer_bits;
    uint32_t delta = 0;
    if (timer && (bits == 24 || bits == 32)) {
        uint32_t first = x86_in32(timer);
        for (unsigned i = 0; i < 1024 && !delta; ++i) { delta = acpi_pc_timer_delta(first, x86_in32(timer), bits); }
    }
    x86_console_print("ACPI_PC_PM_TIMER_V1 state=");
    x86_console_print(!timer ? "unavailable" : delta ? "ticking" : "unverified");
    x86_console_print(" port=");
    x86_print_hex64(timer);
    x86_console_print(" bits=");
    x86_print_hex64(bits);
    x86_console_print(" delta=");
    x86_print_hex64(delta);
    x86_console_print("\n");
}

static void efi_inventory(const struct x86_efi_handoff *boot)
{
    static const char hex[] = "0123456789abcdef";
    const struct acpi_pc *p = &boot->platform;
    x86_console_print("UEFI_HANDOFF_V1 map_bytes=");
    x86_print_hex64(boot->map_bytes);
    x86_console_print(" descriptor_bytes=");
    x86_print_hex64(boot->descriptor_bytes);
    x86_console_print(" device_path=");
    if (!boot->device_path_bytes) { x86_console_print("unavailable"); }
    for (unsigned i = 0; i < boot->device_path_bytes; ++i) {
        unsigned b = boot->device_path[i];
        const char digits[] = {hex[b >> 4], hex[b & 15], 0};
        x86_console_print(digits);
    }
    x86_console_print("\nUEFI_SECURE_BOOT_V1 state=");
    x86_console_print(
        boot->secure_boot == EFI_SECURE_ENABLED        ? "enabled\n"
            : boot->secure_boot == EFI_SECURE_DISABLED ? "disabled\n"
                                                       : "unknown\n");
    x86_console_print("ACPI_PC_V1 cpus=");
    x86_print_hex64(p->cpu_count);
    x86_console_print(" lapic=");
    x86_print_hex64(p->lapic);
    x86_console_print(" ioapics=");
    x86_print_hex64(p->ioapic_count);
    x86_console_print(" com1_gsi=");
    x86_print_hex64(p->com1_gsi);
    x86_console_print(" pci_roots=");
    x86_print_hex64(p->pci_count);
    x86_console_print(" spcr=");
    x86_print_hex64(p->serial.address);
    x86_console_print(" pm1a=");
    x86_print_hex64(p->pm1a.address);
    x86_console_print(" reset=");
    x86_print_hex64(p->reset.address);
    x86_console_print("\n");
    acpi_power_inventory(p);
    for (unsigned i = 0; i < p->cpu_count; ++i) {
        x86_console_print("ACPI_PC_CPU_V1 apic_id=");
        x86_print_hex64(p->cpu[i]);
        x86_console_print("\n");
    }
    for (unsigned i = 0; i < p->ioapic_count; ++i) {
        x86_console_print("ACPI_PC_IOAPIC_V1 address=");
        x86_print_hex64(p->ioapic[i].address);
        x86_console_print(" gsi_base=");
        x86_print_hex64(p->ioapic[i].gsi);
        x86_console_print("\n");
    }
    for (unsigned i = 0; i < p->pci_count; ++i) {
        const struct acpi_pc_pci *r = &p->pci[i];
        x86_console_print("ACPI_PC_ROOT_V1 segment=");
        x86_print_hex64(r->segment);
        x86_console_print(" ecam=");
        x86_print_hex64(r->base);
        x86_console_print(" first_bus=");
        x86_print_hex64(r->first);
        x86_console_print(" last_bus=");
        x86_print_hex64(r->last);
        x86_console_print("\n");
    }
}

static _Noreturn void start_first_user(const char *name)
{
    x86_smp_enter_user_mode();
    struct addr_space *mm = x86_mm_alloc_new();
    struct app_args args;
    struct process *p = &x86_processes[0];
    memset(p, 0, sizeof(*p));
    memcpy(p->fpu, x86_fpu_default, sizeof(x86_fpu_default));
    if (!mm || !app_args_parse(name, &args) || !x86_load_user(mm, &args, &p->args, &p->frame)) { x86_fault(); }
    p->mm = mm;
    p->pid = __atomic_fetch_add(&x86_next_pid, 1, __ATOMIC_RELAXED);
    p->affinity = p->cpuset = x86_cpu_online_mask();
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    p->state = PROC_RUNNABLE;
    x86_wakeup_idle_cpu_locked(p->affinity);
    x86_unlock(sg);
    x86_cpu_idle();
}

void x86_main(uint32_t boot_magic, const struct x86_efi_handoff *boot)
{
    struct memory_range arena = {ARENA_BASE, ARENA_BYTES};
    struct memory_map map = {0};
    struct platform_boot context = {
        .profile = "x86-64-qemu-pc",
        .console_bus = "ioport",
        .console_address = COM,
        .media = "virtio-pci",
        .memory = &map};
    const struct acpi_pc *platform = NULL;
    x86_uart_init();
    if (boot_magic == 0x36d76289 || boot_magic == 0x2badb002) {
        context.firmware = boot_magic == 0x36d76289 ? "multiboot2" : "multiboot1";
        context.table_kind = "multiboot";
        if (!multiboot_map(boot_magic, (const void *)boot, &context, &map)) { x86_fault(); }
        x86_console_print(boot_magic == 0x36d76289 ? "x86_64 Multiboot2 handoff.\n" : "x86_64 Multiboot1 handoff.\n");
    } else if (boot_magic == X86_EFI_MAGIC) {
        if (!boot_window((uintptr_t)boot, sizeof(*boot)) || boot->descriptor_bytes < sizeof(struct efi_descriptor) ||
            !boot->map_bytes || boot->map_bytes % boot->descriptor_bytes || boot->map_bytes > 65536 ||
            !boot_window(boot->map, boot->map_bytes) || !boot->arena || boot->arena % PAGE ||
            boot->arena > UINT64_C(0xc0000000) - ARENA_BYTES || boot->device_path_bytes > sizeof(boot->device_path) ||
            !efi_memory_valid(boot)) {
            x86_fault();
        }
        platform = &boot->platform;
        x86_console_keyboard(
            platform->i8042_known ? platform->i8042_present : platform->legacy_pic && !platform->hardware_reduced);
        if (!platform->cpu_count || platform->cpu_count > ACPI_CPU_LIMIT || !platform->ioapic_count ||
            platform->ioapic_count > ACPI_PC_IOAPIC_LIMIT || platform->pci_count > ACPI_PC_PCI_LIMIT ||
            platform->lapic != (uintptr_t)x86_lapic) {
            x86_fault_msg("FAIL: unsupported ACPI CPU or interrupt controller layout.\n");
        }
        arena.base = boot->arena;
        context.firmware = "uefi";
        context.table_kind = "efi-memory-map";
        context.table = (struct memory_range){boot->map, boot->map_bytes};
        /* Only the loader-owned arena is mapped for allocator use. */
        if (!boot_add_ram(&map, arena.base, arena.size) ||
            !memory_reserve(&map, (uintptr_t)boot, sizeof(*boot), "UEFI handoff")) {
            x86_fault();
        }
        x86_console_print("x86_64 UEFI handoff: ExitBootServices and memory map verified.\n");
        efi_inventory(boot);
        x86_console_print(
            !x86_console_keyboard_present() ? "X86_INPUT_V1 i8042=unavailable serial=available\n"
                : platform->i8042_known     ? "X86_INPUT_V1 i8042=present serial=available\n"
                                            : "X86_INPUT_V1 i8042=legacy-probe serial=available\n");
        if (boot->framebuffer && boot->framebuffer_bytes && boot->width && boot->height &&
            boot->stride >= boot->width) {
            x86_console_print("x86_64 UEFI GOP framebuffer handed off.\n");
        }
    } else {
        x86_fault();
    }

    extern unsigned char x86_memory_end[];
    if (!memory_reserve(&map, X86_LOAD_BASE, (uintptr_t)x86_memory_end - X86_LOAD_BASE, "kernel/BSS/stack") ||
        !memory_reserve(&map, 0x8000, PAGE, "AP trampoline") || !platform_boot_arena(&context, arena)) {
        x86_fault();
    }
    platform_boot_report(x86_console_print, &context);
    platform_device_report(x86_console_print, "ioport", COM, 0, 0x16550, "ns16550");
    x86_console_print("OurOS: x86_64 kernel booted with four-level paging.\n");
    x86_console_print("Build commit=" OUROS_BUILD_COMMIT "\n");
    unsigned bsp_lapic = x86_lapic[0x20 / 4] >> 24;
    uint64_t cpu_mask = 0;
    if (platform) {
        for (unsigned i = 0; i < platform->cpu_count; ++i) {
            if (platform->cpu[i] >= X86_AP_LIMIT) { x86_fault_msg("FAIL: unsupported ACPI APIC ID.\n"); }
            cpu_mask |= UINT64_C(1) << platform->cpu[i];
        }
        if (bsp_lapic >= X86_AP_LIMIT || !(cpu_mask & (UINT64_C(1) << bsp_lapic))) {
            x86_fault_msg("FAIL: BSP missing from ACPI MADT.\n");
        }
    }
    x86_cpu_bsp_init(bsp_lapic);
    __asm__ volatile("fxsave64 %0" : "=m"(x86_fpu_default)::"memory");
    x86_interrupt_init(bsp_lapic, platform);
    bool storage_required = false;
    bool native = platform && x86_pc_storage_attach(boot, x86_now_us, &boot_device, &storage_required);
    x86_smp_boot_init(bsp_lapic, cpu_mask);
    shared_kernel_init(arena);
    if (platform && boot->framebuffer) {
        if (x86_gop_init(boot)) {
            x86_console_print("PASS: UEFI GOP shared framebuffer renderer and pixel readback.\n");
            x86_console_print("GOP console width=");
            x86_print_hex64(boot->width);
            x86_console_print(" height=");
            x86_print_hex64(boot->height);
            x86_console_print(" stride_pixels=");
            x86_print_hex64(boot->stride);
            x86_console_print("; live output and scroll enabled.\n");
        } else {
            x86_console_print("UEFI GOP renderer unavailable; serial console retained.\n");
        }
    }
    if (!platform_bringup(x86_console_print, &x86_ops)) { x86_fault(); }
    if (platform) { (void)x86_usb_keyboard_init(boot); }
    if (!native && (storage_required || !x86_virtio_blk_attach(&boot_device))) {
        x86_pci_inventory(x86_console_print);
        x86_fault_msg("FAIL: no supported EFI SATA/NVMe or legacy VirtIO PCI boot disk.\n");
    }
    struct partition_id boot_id = {0};
    if (platform) {
        for (unsigned at = 0; at + 4 <= boot->device_path_bytes;) {
            const unsigned char *node = boot->device_path + at;
            unsigned size = node[2] | (unsigned)node[3] << 8;
            if (size < 4 || size > boot->device_path_bytes - at) { break; }
            if (node[0] == 4 && node[1] == 1 && size == 42 && node[41] == 2) {
                boot_id.scheme = PARTITION_GPT;
                memcpy(boot_id.bytes, node + 24, 16);
                break;
            }
            at += size;
        }
    }
#ifdef OUROS_X86_SHARED_CORE
    x86_shared_boot(&boot_device, &boot_id, &arena);
    platform_shutdown(x86_console_print, x86_ops.shutdown, NULL);
    return;
#endif
    enum fs_result mounted = boot_id.scheme ? fat32_mount_id(&x86_boot_volume, &boot_device, &boot_id)
                                            : fat32_mount(&x86_boot_volume, &boot_device);
    if (mounted != FS_OK) { x86_fault_msg("FAIL: could not mount the FAT32 boot volume.\n"); }
    if (native) {
        x86_console_print("PASS: x86_64 EFI ");
        x86_console_print(boot_device.name);
        x86_console_print(" and shared FAT32 mounted.\n");
    } else {
        x86_console_print("PASS: x86_64 VirtIO block and shared FAT32 mounted.\n");
    }
    enum fs_result v7 = mount_data_v7();
    if (v7 == FS_OK) {
        x86_console_print(
            v7_writable() ? "x86_64 persistent /data: OurFS v7 writable\n"
                          : "x86_64 persistent /data: OurFS v7 read-only\n");
    } else if (v7 == FS_UNSUPPORTED && persist_mount(&x86_data_volume, &boot_device) == FS_OK) {
        x86_console_print("x86_64 persistent /data: writable\n");
    } else {
        x86_console_print("x86_64 persistent /data: unavailable\n");
    }
    const char *nic = x86_network_start();
    if (nic) {
        x86_console_print("x86_64 ");
        x86_console_print(nic);
        x86_console_print(" ready at 192.0.2.2/24\n");
    }
    x86_pci_inventory(x86_console_print);
    x86_free_pages = x86_pmm_free_pages();
    platform_memory_report(x86_console_print);
    start_first_user("/HELLO.ELF");
}
