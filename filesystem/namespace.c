#include "fb_desktop.h"
#include "namespace.h"
#include "kcov.h"
#include "cpu_idle.h"
#include "run_queue.h"
#include "arm_platform.h"
#include "console.h"
#include "cpu.h"
#include "framebuffer.h"
#include "fuse.h"
#include "heap.h"
#include "kfile.h"
#include "memory.h"
#include "process.h"
#include "package.h"
#include "package_format.h"
#include "sdk_version.h"
#include "sdk_caps.h"
#include "rcu.h"
#include "smp.h"
#include "tcp.h"
#include "user_abi.h"
#include "desktop_canvas.h"
#include "gpio.h"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "qemu_peripherals.h"
#include "ourhv.h"
#include "tunnel.h"
#endif
#include <string.h>

static const char *board_name;
static struct block_device virtio;
static struct rcu_domain mount_rcu;
static unsigned mount_masks[RCU_SLOTS];
static const char *const devices[] = {
    "null",
    "zero",
    "random",
    "tty",
    "console",
    "fb0",
    "vda",
    "ptmx",
    "canvas",
    "gpio"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    ,
    "audio",
    "ourhv",
    "tun0",
    "md0"
#endif
    ,
    "fuse"};
enum {
    NULL_DEVICE,
    ZERO_DEVICE,
    RANDOM_DEVICE,
    TTY_DEVICE,
    CONSOLE_DEVICE,
    FB_DEVICE,
    VDA_DEVICE,
    PTMX_DEVICE,
    CANVAS_DEVICE,
    GPIO_DEVICE,
    AUDIO_DEVICE,
    HV_DEVICE,
    TUN_DEVICE,
    MD_DEVICE
};
#define FUSE_DEVICE (sizeof(devices) / sizeof(*devices) - 1)
static const char *const proc_files[] = {"uptime",         "meminfo", "cpuinfo",      "mounts", "processes",
                                         "processes-long", "net",     "desktop-apps", "abi",    "storage",
                                         "vmstat",         "kcov",    "cpuidle"};
enum {
    UPTIME,
    MEMINFO,
    CPUINFO,
    MOUNTS,
    PROCESSES,
    PROCESSES_LONG,
    NET,
    DESKTOP_APPS,
    ABI,
    STORAGE,
    VMSTAT,
    KCOV,
    CPUIDLE,
    TCP,
    PID_DIR,
    STATUS,
    MAPS,
    FDS
};

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool dev_path(const char *path) { return path[1] == 'd'; }
static int find(const char *name, const char *const *options, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        if (same(name, options[i])) { return (int)i; }
    }
    return -1;
}
static int proc_path(const char *path, uint64_t *pid)
{
    bool restricted = process_proc_restricted();
    if (same(path, "net/tcp")) { return restricted ? -1 : TCP; }
    int index = find(path, proc_files, sizeof(proc_files) / sizeof(*proc_files));
    if (restricted && (index == MEMINFO || index == CPUINFO || index == NET || index == MOUNTS || index == STORAGE)) {
        return -1;
    }
    if (index >= 0) { return index; }
    if (*path < '1' || *path > '9') { return -1; }
    uint64_t id = 0;
    while (*path >= '0' && *path <= '9') {
        unsigned digit = (unsigned)(*path++ - '0');
        if (id > (UINT64_MAX - digit) / 10) { return -1; }
        id = id * 10 + digit;
    }
    if (!process_proc_pid(id)) { return -1; }
    *pid = id;
    if (!*path) { return PID_DIR; }
    if (same(path, "/status")) { return STATUS; }
    if (same(path, "/fd")) { return FDS; }
    return same(path, "/maps") ? MAPS : -1;
}
static enum fs_result lookup(const char *path, struct vfs_virtual_node *node)
{
    bool dev = dev_path(path);
    unsigned prefix = dev ? 4 : 5;
    *node = (struct vfs_virtual_node){.kind = VFS_DIRECTORY, .readonly = true};
    if (!path[prefix]) { return FS_OK; }
    const char *name = path + prefix + 1;
    uint64_t pid;
    if (!dev) {
        int index = proc_path(name, &pid);
        if (index < 0) { return FS_NOT_FOUND; }
        if (index != NET && index != PID_DIR) { node->kind = VFS_SNAPSHOT_FILE; }
        return FS_OK;
    }
    int index = find(name, devices, sizeof(devices) / sizeof(*devices));
    if (index < 0) { return FS_NOT_FOUND; }
    node->kind =
        index == FB_DEVICE || index == VDA_DEVICE || index == CANVAS_DEVICE ? VFS_SEEK_DEVICE : VFS_STREAM_DEVICE;
    node->readonly = index == RANDOM_DEVICE || index == VDA_DEVICE;
    node->block = index == VDA_DEVICE;
    if (index == CANVAS_DEVICE) { node->bytes = CANVAS_BYTES; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (index == MD_DEVICE) {
        const struct block_device *device = qemu_md_device();
        node->kind = VFS_SEEK_DEVICE;
        node->block = true;
        if (device) { node->bytes = device->sectors > UINT32_MAX / 512 ? UINT32_MAX : device->sectors * 512; }
    }
#endif
    if (index == FB_DEVICE) {
        struct fb_mode mode;
        if (framebuffer_device_mode(&mode) && mode.size <= UINT32_MAX) { node->bytes = mode.size; }
    }
    if (index == VDA_DEVICE && virtio.read) {
        node->bytes = virtio.sectors > UINT32_MAX / 512 ? UINT32_MAX : virtio.sectors * 512;
    }
    return FS_OK;
}
static enum fs_result list(const char *path, ramfs_emit emit, void *context)
{
    struct vfs_virtual_node node;
    enum fs_result r = lookup(path, &node);
    if (r != FS_OK) { return r; }
    if (node.kind != VFS_DIRECTORY) {
        const char *leaf = path;
        for (const char *p = path; *p; ++p) {
            if (*p == '/') { leaf = p + 1; }
        }
        emit(leaf, false, (size_t)node.bytes, context);
    } else if (dev_path(path)) {
        for (unsigned i = 0; i < sizeof(devices) / sizeof(*devices); ++i) { emit(devices[i], false, 0, context); }
    } else if (!path[5]) {
        for (unsigned i = 0; i < sizeof(proc_files) / sizeof(*proc_files); ++i) {
            uint64_t ignored;
            if (proc_path(proc_files[i], &ignored) >= 0) { emit(proc_files[i], i == NET, 0, context); }
        }
        process_proc_list(emit, context);
    } else if (same(path + 6, "net")) {
        emit("tcp", false, 0, context);
    } else {
        emit("status", false, 0, context);
        emit("maps", false, 0, context);
        emit("fd", false, 0, context);
    }
    return FS_OK;
}
static void write_text(struct proc_output *out, const char *text, size_t n)
{
    out->total += n;
    if (n <= out->skip) {
        out->skip -= n;
        return;
    }
    text += out->skip;
    n -= out->skip;
    out->skip = 0;
    if (n > out->capacity - out->used) { n = out->capacity - out->used; }
    if (n) {
        memcpy(out->data + out->used, text, n);
        out->used += n;
    }
}
void proc_text(struct proc_output *out, const char *text)
{
    size_t n = 0;
    while (text[n]) { ++n; }
    write_text(out, text, n);
}
void proc_number(struct proc_output *out, uint64_t value, unsigned base, unsigned width)
{
    char digits[32];
    unsigned i = sizeof(digits);
    do {
        digits[--i] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    while (sizeof(digits) - i < width) { digits[--i] = '0'; }
    write_text(out, digits + i, sizeof(digits) - i);
}
static void metric(struct proc_output *out, const char *name, uint64_t value, const char *unit)
{
    proc_text(out, name);
    proc_number(out, value, 10, 0);
    proc_text(out, unit);
}
static void omit_newlines(struct proc_output *out, const char *name)
{
    for (; *name; ++name) {
        char c = *name;
        write_text(out, c >= 32 && c < 127 ? &c : "?", 1);
    }
}
void namespace_publish_mounts(void)
{
    unsigned mask = 1 | (vfs_boot_mounted() ? 2 : 0) | (vfs_data_mounted() ? 4 : 0);
    unsigned slot;
    if (rcu_write_slot(&mount_rcu, &slot)) {
        mount_masks[slot] = mask;
        rcu_publish(&mount_rcu);
    }
}
unsigned namespace_mount_mask(unsigned cpu)
{
    unsigned slot = rcu_read_lock(&mount_rcu, cpu);
    unsigned mask = mount_masks[slot];
    rcu_read_unlock(&mount_rcu, cpu);
    return mask;
}
static void mount_line(void *context, const char *path, unsigned type, unsigned refs)
{
    struct proc_output *out = context;
    struct vfs_volume_info info = {0};
    const char *source, *name;
    switch (type) {
        case VFS_RAM: source = name = same(path, "/tmp") ? "tmpfs" : "ramfs"; break;
        case VFS_FAT:
            source = path + 1;
            name = "vfat";
            break;
        case VFS_SNAPSHOT:
            source = "data";
            name = "ouros";
            break;
        case VFS_9P:
            source = "hostshare";
            name = "9p";
            break;
        case VFS_ISO:
            source = "iso";
            name = "iso9660";
            break;
        case VFS_FUSE:
            source = "userspace";
            name = "fuse";
            break;
        case VFS_PROC: source = name = "proc"; break;
        case VFS_DEV:
            source = "dev";
            name = "devfs";
            break;
        case VFS_OVERLAY:
            source = "boot-overlay";
            name = "overlay";
            break;
        default: return;
    }
    if (type != VFS_OVERLAY && vfs_volume_info(path, &info) != FS_OK) { return; }
    proc_text(out, source);
    proc_text(out, " ");
    proc_text(out, path);
    proc_text(out, " ");
    proc_text(out, name);
    proc_text(out, info.flags & VFS_READONLY ? " ro" : " rw");
    proc_text(out, ",version=");
    proc_number(out, info.version, 10, 0);
    proc_text(out, ",max_file_bytes=");
    proc_number(out, info.max_write_bytes, 10, 0);
    proc_text(out, ",used_nodes=");
    proc_number(out, info.used, 10, 0);
    proc_text(out, ",max_nodes=");
    proc_number(out, info.nodes, 10, 0);
    proc_text(out, ",refs=");
    proc_number(out, refs, 10, 0);
    proc_text(out, " 0 0\n");
}
struct tcp_output {
    struct proc_output *out;
    unsigned row;
};
static void socket_line(
    const unsigned char local[4], uint16_t port, const unsigned char peer[4], uint16_t remote, unsigned state,
    void *context)
{
    struct tcp_output *line = context;
    struct proc_output *out = line->out;
    proc_text(out, " ");
    proc_number(out, line->row++, 10, 0);
    proc_text(out, ": ");
    for (unsigned i = 4; i; --i) { proc_number(out, local[i - 1], 16, 2); }
    proc_text(out, ":");
    proc_number(out, port, 16, 4);
    proc_text(out, " ");
    for (unsigned i = 4; i; --i) { proc_number(out, peer[i - 1], 16, 2); }
    proc_text(out, ":");
    proc_number(out, remote, 16, 4);
    proc_text(out, " ");
    proc_number(out, state, 16, 2);
    proc_text(out, "\n");
}
static enum fs_result generate(const char *path, struct proc_output *out)
{
    uint64_t pid = 0;
    switch (proc_path(path + 6, &pid)) {
        case UPTIME: {
            uint64_t ticks = cpu_uptime_ticks(), hz = timer_frequency();
            if (!hz) { return FS_NOT_READY; }
            proc_number(out, ticks / hz, 10, 0);
            proc_text(out, ".");
            proc_number(out, ticks % hz * 100 / hz, 10, 2);
            proc_text(out, " 0.00\n");
            break;
        }
        case MEMINFO: {
            struct page_stats p = pages_stats();
            metric(out, "MemTotal: ", p.ram_bytes / 1024, " kB\n");
            metric(out, "MemFree: ", (uint64_t)p.free_pages * 4, " kB\n");
            metric(out, "MemAvailable: ", (uint64_t)p.free_pages * 4, " kB\n");
            break;
        }
        case CPUINFO: {
            struct smp_worker_counts workers = smp_count_workers();
            metric(out, "processor\t: ", 0, "\n");
            proc_text(out, "architecture\t: aarch64\nboard\t\t: ");
            omit_newlines(out, board_name);
            proc_text(out, "\n");
            metric(out, "online CPUs\t: ", 1 + workers.ready, "\n");
            break;
        }
        case MOUNTS:
            namespace_publish_mounts();
            vfs_visit_mounts(mount_line, out);
            break;
        case PROCESSES: process_proc_table(false, out); break;
        case VMSTAT: process_proc_vmstat(out); break;
        case KCOV: kcov_proc(out); break;
        case CPUIDLE: /* task 582: per-CPU running and idle time since boot */
            for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
                uint64_t active, idle;
                bool online = cpu_idle_usage(cpu, &active, &idle);
                if (!online && !active) { continue; }
                metric(out, "cpu", cpu, online ? " online" : " offline");
                metric(out, " active_us=", active, "");
                metric(out, " idle_us=", idle, "\n");
            }
            break;
        case PROCESSES_LONG: process_proc_table(true, out); break;
        case DESKTOP_APPS: package_desktop_entries(out); break;
        case STORAGE: {
            const char *paths[] = {"/boot", "/data", "/exchange", "/removable"};
            uint64_t hz = timer_frequency(), seconds = hz ? timer_ticks() / hz : 0;
            for (unsigned i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
                struct block_io_stats row = vfs_mount_io(paths[i]);
                proc_text(out, "mount=");
                proc_text(out, paths[i]);
                proc_text(out, " read_sectors=");
                proc_number(out, row.read_sectors, 10, 0);
                proc_text(out, " write_sectors=");
                proc_number(out, row.write_sectors, 10, 0);
                proc_text(out, " syncs=");
                proc_number(out, row.flushes, 10, 0);
                proc_text(out, " read_sectors_per_second=");
                proc_number(out, seconds ? row.read_sectors / seconds : 0, 10, 0);
                proc_text(out, " write_sectors_per_second=");
                proc_number(out, seconds ? row.write_sectors / seconds : 0, 10, 0);
                proc_text(out, " syncs_per_second=");
                proc_number(out, seconds ? row.flushes / seconds : 0, 10, 0);
                proc_text(out, " dirty_pages=");
                proc_number(out, row.dirty_pages, 10, 0);
                proc_text(out, "\n");
            }
            struct block_cache_stats io = block_cache_stats();
            proc_text(out, "mount=/data deferred_files=");
            proc_number(out, vfs_data_pending_files(), 10, 0);
            proc_text(out, " owned_pages=");
            proc_number(out, vfs_data_owned_pages(), 10, 0);
            proc_text(out, "\nshared_cache read_hits=");
            proc_number(out, io.hits, 10, 0);
            proc_text(out, " read_misses=");
            proc_number(out, io.misses, 10, 0);
            proc_text(out, " read_ahead_sectors=");
            proc_number(out, io.read_ahead_sectors, 10, 0);
            proc_text(out, " write_sectors=");
            proc_number(out, io.write_sectors, 10, 0);
            proc_text(out, " write_batches=");
            proc_number(out, io.write_batches, 10, 0);
            proc_text(out, " syncs=");
            proc_number(out, io.syncs, 10, 0);
            proc_text(out, " dirty_sectors=");
            proc_number(out, io.dirty_sectors, 10, 0);
            proc_text(out, " discard_requests=");
            proc_number(out, io.discard_requests, 10, 0);
            proc_text(out, " discard_sectors=");
            proc_number(out, io.discard_sectors, 10, 0);
            proc_text(out, " discard_errors=");
            proc_number(out, io.discard_errors, 10, 0);
            proc_text(out, "\n");
            break;
        }
        case ABI:
            metric(out, "sdk_version=", OUROS_SDK_VERSION, "\n");
            metric(out, "syscall_abi=", OUROS_SYSCALL_ABI_VERSION, "\n");
            proc_text(out, "arch=");
            proc_text(out, package_arch_name(package_host_arch()));
            proc_text(out, "\n");
            proc_text(out, "features=" SDK_AARCH64_FEATURES);
            if (vfs_data_v7()) { proc_text(out, ",v7"); }
            proc_text(out, "\n");
            break;
        case TCP: {
            struct tcp_output rows = {out, 0};
            proc_text(out, " sl local_address rem_address st\n");
            tcp_visit(socket_line, &rows);
            break;
        }
        case STATUS: return process_proc_write(pid, false, out) ? FS_OK : FS_NOT_FOUND;
        case MAPS: return process_proc_write(pid, true, out) ? FS_OK : FS_NOT_FOUND;
        case FDS: return process_proc_fds(pid, out) ? FS_OK : FS_NOT_FOUND;
        case NET:
        case PID_DIR: return FS_IS_DIR;
        default: return FS_NOT_FOUND;
    }
    return FS_OK;
}
static enum fs_result snapshot(const char *path, void **data, uint32_t *length)
{
    *data = NULL;
    *length = 0;
    struct proc_output measure = {0};
    enum fs_result r = generate(path, &measure);
    if (r != FS_OK) { return r; }
    if (measure.total > 1024 * 1024) { return FS_FILE_TOO_LARGE; }
    char *buffer = measure.total ? kvmalloc(measure.total) : NULL;
    if (!buffer && measure.total) { return FS_NO_MEMORY; }
    struct proc_output out = {.data = buffer, .capacity = measure.total};
    r = generate(path, &out);
    if (r != FS_OK || out.total > measure.total) {
        kfree(buffer);
        return r == FS_OK ? FS_AGAIN : r;
    }
    *data = buffer;
    *length = (uint32_t)out.used;
    return FS_OK;
}
static enum fs_result open_node(const char *path, uint64_t owner, unsigned access)
{
    if (dev_path(path)) {
        int index = find(path + 5, devices, sizeof(devices) / sizeof(*devices));
        if (index == TTY_DEVICE || index == CONSOLE_DEVICE) {
            if (index == CONSOLE_DEVICE && (access & KFILE_READ)) { return FS_NOT_TTY; }
            if (!process_tty_write(owner)) { return FS_NOT_TTY; }
        }
        if (index == FB_DEVICE) {
            struct fb_mode mode;
            if (!framebuffer_device_mode(&mode) || mode.size > UINT32_MAX) { return FS_NOT_READY; }
        }
        if (index == (int)FUSE_DEVICE && (!process_hv_access(owner) || access != (KFILE_READ | KFILE_WRITE))) {
            return FS_ACCESS;
        }
        if (index == VDA_DEVICE) {
            if (!virtio.read) { return FS_NOT_READY; }
            if (!process_proc_access(owner, UOS_POLICY_ALL)) { return FS_ACCESS; }
        }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (index == MD_DEVICE) {
            if (!qemu_md_device()) { return FS_NOT_READY; }
            if (!process_hv_access(owner)) { return FS_ACCESS; }
        }
        if (index == TUN_DEVICE &&
            (!process_hv_access(owner) || (access & (KFILE_READ | KFILE_WRITE)) != (KFILE_READ | KFILE_WRITE))) {
            return FS_ACCESS;
        }
        if (index == HV_DEVICE) {
            if (!ourhv_available()) { return FS_NOT_READY; }
            if (!process_hv_access(owner) || (access & (KFILE_READ | KFILE_WRITE)) != (KFILE_READ | KFILE_WRITE)) {
                return FS_ACCESS;
            }
        }
#endif
        if (index == CANVAS_DEVICE) {
            if (!fb_desktop_active()) { return FS_NOT_READY; }
            if (access != KFILE_WRITE || !process_desktop_client(owner)) { return FS_ACCESS; }
        }
    } else {
        uint64_t pid = 0;
        int index = proc_path(path + 6, &pid);
        if ((index == TCP && !process_proc_access(owner, UOS_ALLOW_NETWORK)) ||
            ((index == MAPS || index == FDS) && !process_proc_maps_access(owner, pid))) {
            return FS_ACCESS;
        }
    }
    return FS_OK;
}
static enum fs_result
block_read_bytes(const struct block_device *device, uint64_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (!device || !device->read) { return FS_NOT_READY; }
    uint64_t size = device->sectors > UINT32_MAX / 512 ? UINT32_MAX : device->sectors * 512;
    if (offset >= size) { return FS_OK; }
    if (capacity > size - offset) { capacity = (size_t)(size - offset); }
    while (*count < capacity) {
        unsigned char sector[512];
        unsigned start = (unsigned)(offset % 512);
        enum block_result r = block_read(device, offset / 512, sector);
        if (r != BLOCK_OK) { return FS_IO; }
        size_t n = 512 - start;
        if (n > capacity - *count) { n = capacity - *count; }
        memcpy((unsigned char *)buffer + *count, sector + start, n);
        *count += n;
        offset += n;
    }
    return FS_OK;
}
static enum fs_result framebuffer_io(uint64_t offset, void *buffer, size_t capacity, size_t *count, bool write)
{
    struct fb_mode mode;
    if (!framebuffer_device_mode(&mode)) { return FS_NOT_READY; }
    if (offset >= mode.size) { return FS_OK; }
    if (capacity > mode.size - offset) { capacity = (size_t)(mode.size - offset); }
    volatile unsigned char *pixels = (volatile unsigned char *)(uintptr_t)(mode.base + offset);
    unsigned char *data = buffer;
    for (size_t i = 0; i < capacity; ++i) {
        if (write) {
            pixels[i] = data[i];
        } else {
            data[i] = pixels[i];
        }
    }
    *count = capacity;
    return FS_OK;
}
static enum fs_result
read_node(const char *path, uint64_t owner, uint64_t offset, void *buffer, size_t capacity, size_t *count)
{
    *count = 0;
    struct vfs_virtual_node node;
    enum fs_result r = lookup(path, &node);
    if (r != FS_OK) { return r; }
    if (node.kind == VFS_DIRECTORY) { return FS_IS_DIR; }
    if (node.kind == VFS_SNAPSHOT_FILE) {
        struct proc_output out = {.data = buffer, .capacity = capacity, .skip = (size_t)offset};
        r = generate(path, &out);
        *count = out.used;
        return r;
    }
    switch (find(path + 5, devices, sizeof(devices) / sizeof(*devices))) {
        case NULL_DEVICE: return FS_OK;
        case ZERO_DEVICE: memset(buffer, 0, capacity); break;
        case RANDOM_DEVICE:
            if (!process_random(buffer, capacity)) { return FS_NOT_READY; }
            break;
        case TTY_DEVICE: return process_tty_read(owner, buffer, capacity, count);
        case FB_DEVICE: return framebuffer_io(offset, buffer, capacity, count, false);
        case VDA_DEVICE: return block_read_bytes(&virtio, offset, buffer, capacity, count);
        case GPIO_DEVICE: {
            struct gpio_status_snapshot s;
            if (!gpio_snapshot(&s)) { return FS_NOT_READY; }
            struct proc_output out = {.data = buffer, .capacity = capacity, .skip = (size_t)offset};
            proc_text(&out, "driver=");
            proc_text(&out, s.driver);
            proc_text(&out, " base=0x");
            proc_number(&out, s.base, 16, 0);
            proc_text(&out, " pins=");
            proc_number(&out, s.pins, 10, 0);
            proc_text(&out, " intid=");
            proc_number(&out, s.intid, 10, 0);
            proc_text(&out, " irqs=");
            proc_number(&out, s.total_irqs, 10, 0);
            proc_text(&out, " deferred=");
            proc_number(&out, s.deferred_irqs, 10, 0);
            proc_text(&out, "\n");
            for (unsigned i = 0; i < s.pins && i < GPIO_DEV_MAX_PINS; ++i) {
                if (!s.lines[i].valid) { continue; }
                proc_text(&out, "pin=");
                proc_number(&out, i, 10, 0);
                proc_text(&out, s.lines[i].output ? " out=" : " in=");
                proc_number(&out, s.lines[i].value, 10, 0);
                proc_text(&out, " irq=");
                proc_number(&out, s.lines[i].irq_enabled, 10, 0);
                proc_text(&out, " events=");
                proc_number(&out, s.lines[i].irq_events, 10, 0);
                proc_text(&out, "\n");
            }
            *count = out.used;
            return FS_OK;
        }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        case MD_DEVICE: return block_read_bytes(qemu_md_device(), offset, buffer, capacity, count);
        case TUN_DEVICE: return tunnel_read(owner, buffer, capacity, count);
        case AUDIO_DEVICE:
            if (!qemu_audio_capturing()) { return FS_NOT_READY; }
            if (!capacity || (capacity % 4)) { return FS_BAD_ARGUMENT; }
            if (qemu_audio_capture_avail() < capacity) { return FS_AGAIN; }
            if (!qemu_audio_read(buffer, capacity)) { return FS_AGAIN; }
            break;
#endif
        default: return FS_NOT_TTY;
    }
    *count = capacity;
    return FS_OK;
}
static enum fs_result
write_node(const char *path, uint64_t owner, uint64_t offset, const void *data, size_t bytes, size_t *count)
{
    *count = 0;
    if (!dev_path(path)) { return FS_READ_ONLY; }
    switch (find(path + 5, devices, sizeof(devices) / sizeof(*devices))) {
        case NULL_DEVICE:
        case ZERO_DEVICE: break;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        case MD_DEVICE: {
            const struct block_device *device = qemu_md_device();
            if (!device) { return FS_NOT_READY; }
            if (vfs_mounted_aux(VFS_ISO)) { return FS_BUSY; }
            if ((offset % 512) || (bytes % 512) || offset / 512 >= device->sectors ||
                bytes / 512 > device->sectors - offset / 512) {
                return FS_BAD_ARGUMENT;
            }
            for (size_t at = 0; at < bytes; at += 512) {
                if (block_write(device, (offset + at) / 512, (const unsigned char *)data + at) != BLOCK_OK) {
                    return FS_IO;
                }
            }
            if (block_flush(device) != BLOCK_OK) { return FS_IO; }
            break;
        }
        case TUN_DEVICE: return tunnel_write(owner, data, bytes, count);
        case AUDIO_DEVICE:
            if (!qemu_audio_streaming()) { return FS_NOT_READY; }
            if (bytes % 4) { return FS_BAD_ARGUMENT; }
            if (!qemu_audio_write(data, bytes)) { return FS_AGAIN; }
            break;
#endif
        case CANVAS_DEVICE: return fb_desktop_canvas_write(owner, offset, data, bytes, count);
        case FB_DEVICE: return framebuffer_io(offset, (void *)data, bytes, count, true);
        case TTY_DEVICE:
        case CONSOLE_DEVICE:
            if (!process_tty_output(owner, data, bytes)) { return FS_NOT_TTY; }
            break;
        default: return FS_READ_ONLY;
    }
    *count = bytes;
    return FS_OK;
}
static enum fs_result ioctl_node(const char *path, uint64_t owner, unsigned request, void *data, size_t bytes)
{
    if (!dev_path(path)) { return FS_NOT_TTY; }
    int index = find(path + 5, devices, sizeof(devices) / sizeof(*devices));
    if (index == (int)FUSE_DEVICE) {
        return process_hv_access(owner) ? fuse_ioctl(owner, request, data, bytes) : FS_ACCESS;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (index == AUDIO_DEVICE) {
        if (request == UOS_IOCTL_AUDIO_INFO) {
            if (bytes != sizeof(struct uos_audio_info)) { return FS_BAD_ARGUMENT; }
            struct uos_audio_info info = {48000, 2, 16, 0, 0, 0, 0};
            (void)qemu_audio_info_snapshot(&info.streaming, &info.capturing, &info.tx_room, &info.rx_available);
            *(struct uos_audio_info *)data = info;
            return FS_OK;
        }
        if (request == UOS_IOCTL_AUDIO_CAPTURE) {
            if (bytes != sizeof(uint32_t)) { return FS_BAD_ARGUMENT; }
            uint32_t enable = *(const uint32_t *)data;
            return (enable ? qemu_audio_capture_start() : qemu_audio_capture_stop()) ? FS_OK : FS_NOT_READY;
        }
    }
    if (index == TUN_DEVICE) {
        if (!process_hv_access(owner)) { return FS_ACCESS; }
        if (request == UOS_IOCTL_TUN_READ || request == UOS_IOCTL_TUN_WRITE) {
            if (bytes != sizeof(struct uos_tun_io)) { return FS_BAD_ARGUMENT; }
            struct uos_tun_io *io = data;
            size_t count = 0;
            enum fs_result result = request == UOS_IOCTL_TUN_READ
                ? tunnel_read(owner, io->packet, sizeof(io->packet), &count)
                : tunnel_write(owner, io->packet, io->bytes, &count);
            io->bytes = (uint32_t)count;
            return result;
        }
        return tunnel_control(owner, request, data, bytes);
    }
    if (index == HV_DEVICE) { return ourhv_ioctl(owner, request, data, bytes); }
#endif
    if (index == CANVAS_DEVICE) { return fb_desktop_canvas_ioctl(owner, request, data, bytes); }
    if (index == GPIO_DEVICE) {
        int rc = gpio_dev_ioctl(request, data, bytes, process_hv_access(owner));
        return rc == 0 ? FS_OK
            : rc == -2 ? FS_NOT_READY
            : rc == -3 ? FS_ACCESS
            : rc == -4 ? FS_BUSY
            : rc == -1 ? FS_BAD_ARGUMENT
                       : FS_NOT_TTY;
    }
    if ((index == TTY_DEVICE || index == CONSOLE_DEVICE) && request == UOS_IOCTL_TTY_SIZE &&
        bytes == sizeof(struct uos_tty_size)) {
        if (!process_tty_write(owner)) { return FS_NOT_TTY; }
        unsigned columns = 80, rows = 24;
        if (index != TTY_DEVICE || !process_pty_size(owner, &columns, &rows)) {
            (void)framebuffer_console_size(&columns, &rows);
        }
        *(struct uos_tty_size *)data = (struct uos_tty_size){columns, rows};
        return FS_OK;
    }
    if (index == FB_DEVICE && request == UOS_IOCTL_FB_MODE && bytes == sizeof(struct uos_fb_mode)) {
        struct fb_mode mode;
        if (!framebuffer_device_mode(&mode)) { return FS_NOT_READY; }
        *(struct uos_fb_mode *)data =
            (struct uos_fb_mode){mode.width, mode.height, mode.stride, mode.format, mode.size};
        return FS_OK;
    }
    if (index == VDA_DEVICE && request == UOS_IOCTL_BLOCK_BYTES && bytes == sizeof(uint64_t) && virtio.read) {
        *(uint64_t *)data = virtio.sectors * 512;
        return FS_OK;
    }
    return FS_NOT_TTY;
}
static unsigned ready(const char *path, uint64_t owner, unsigned access)
{
    unsigned rights = (access & KFILE_READ ? UOS_EVENT_READ : 0) | (access & KFILE_WRITE ? UOS_EVENT_WRITE : 0);
    if (same(path, "/dev/fuse")) { return rights & fuse_ready(owner); }
    if (same(path, "/dev/tty")) { return rights & process_tty_ready(owner); }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (same(path, "/dev/tun0")) { return rights & tunnel_ready(owner); }
    if (same(path, "/dev/audio")) {
        unsigned flags = 0;
        if (qemu_audio_streaming() && qemu_audio_room() >= 512) { flags |= rights & UOS_EVENT_WRITE; }
        if (qemu_audio_capturing() && qemu_audio_capture_avail() >= 512) { flags |= rights & UOS_EVENT_READ; }
        return (qemu_audio_streaming() || qemu_audio_capturing()) ? flags : UOS_EVENT_HANGUP;
    }
#endif
    return rights;
}
void namespace_virtio(const struct block_device *device)
{
    if (device) { virtio = *device; }
}
void namespace_init(const char *board)
{
    static const struct vfs_virtual_ops handlers = {lookup,     list,       open_node, snapshot, read_node,
                                                    write_node, ioctl_node, ready,     NULL};
    board_name = board;
    vfs_register_virtual(&handlers);
}
