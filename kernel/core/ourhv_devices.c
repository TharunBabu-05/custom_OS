#include "ourhv.h"
#include "ourhv_internal.h"
#include "rng200.h"
#include "hv_nat.h"
#include "cpu.h"
#include "crypto.h"
#include "heap.h"
#include "kfile.h"
#include "local_socket.h"
#include "sha256.h"
#include "vfs.h"
#include <string.h>

static struct hv_nat nat_engine;
static bool nat_initialized;

static struct hv_nat *nat_state(void)
{
    if (!nat_initialized) {
        hv_nat_reset(&nat_engine);
        nat_initialized = true;
    }
    return &nat_engine;
}

static uint64_t hv_now_ms(void)
{
    uint64_t hz = timer_frequency(), now = timer_ticks();
    return hz ? (now / hz) * 1000 + ((now % hz) * 1000) / hz : 0;
}

static unsigned hv_vm_index(const struct hv_vm *vm) { return (unsigned)(UINT64_MAX - 64 - hv_domain_owner(vm)); }

static bool rx_fifo_push(struct hv_network *net, const uint8_t *frame, size_t bytes)
{
    if (!net->enabled || bytes < 14 || bytes > HV_FRAME_MAX || net->rx_fifo_count >= HV_NET_RX_FIFO) { return false; }
    unsigned tail = (net->rx_fifo_head + net->rx_fifo_count) % HV_NET_RX_FIFO;
    memcpy(net->rx_fifo[tail], frame, bytes);
    net->rx_fifo_sizes[tail] = (unsigned)bytes;
    ++net->rx_fifo_count;
    return true;
}

static void rx_fifo_pump(struct hv_network *net)
{
    if (net->rx_size || !net->rx_fifo_count) { return; }
    unsigned head = net->rx_fifo_head, size = net->rx_fifo_sizes[head];
    memcpy(net->rx, net->rx_fifo[head], size);
    net->rx_copied = net->rx_size = size;
    net->rx_fifo_head = (head + 1) % HV_NET_RX_FIFO;
    --net->rx_fifo_count;
}

#define AVAILABLE_IRQS \
    (0xffffULL | (1ULL << HV_IRQ_TIMER) | (1ULL << HV_IRQ_BLOCK) | (1ULL << HV_IRQ_CONSOLE) | (1ULL << HV_IRQ_NET) | \
     (1ULL << HV_IRQ_RNG))
#define VIRTIO_MMIO_WINDOW (32u * 0x200u)

bool hv_mmio_reserved(uint64_t first, uint64_t end)
{
    return (first < HV_GICC + 4096 && end > HV_GICD) || (first < HV_UART + 4096 && end > HV_UART) ||
        (first < HV_BLK + VIRTIO_MMIO_WINDOW && end > HV_BLK);
}

unsigned hv_gic_irq(const struct hv_gic *g)
{
    if (!g->distributor || !g->interface || g->active) { return 1023; }
    uint64_t bits = g->pending & g->enabled & AVAILABLE_IRQS;
    unsigned best = 1023, priority = g->priority_mask;
    while (bits) {
        unsigned id = (unsigned)__builtin_ctzll(bits);
        bits &= bits - 1;
        if (g->priority[id] < priority) {
            priority = g->priority[id];
            best = id;
        }
    }
    return best;
}

static uint32_t load32(const uint8_t *b)
{ return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static void store32(uint8_t *b, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) { b[i] = (uint8_t)(n >> (i * 8)); }
}
static uint64_t load64(const uint8_t *b) { return load32(b) | (uint64_t)load32(b + 4) << 32; }
static unsigned load16(const uint8_t *b) { return b[0] | (unsigned)b[1] << 8; }

bool hv_gic_mmio(struct hv_gic *g, uint64_t ipa, bool write, uint32_t *v)
{
    if (ipa >= HV_GICC && ipa < HV_GICC + 4096) {
        switch (ipa - HV_GICC) {
            case 0:
                if (write) {
                    g->interface = *v & 1;
                } else {
                    *v = g->interface;
                }
                return true;
            case 4:
                if (write) {
                    g->priority_mask = *v & 255;
                } else {
                    *v = g->priority_mask;
                }
                return true;
            case 8:
                if (!write) { *v = 0; }
                return true;
            case 12:
                if (write) { return false; }
                *v = hv_gic_irq(g);
                if (*v < 64) { g->active = 1ULL << *v; }
                return true;
            case 16:
                if (write && (*v & 1023) < 64 && g->active == (1ULL << (*v & 1023))) { g->active = 0; }
                return write;
            case 24:
                if (!write) {
                    *v = hv_gic_irq(g);
                    return true;
                }
                return false;
            default: return false;
        }
    }
    if (ipa < HV_GICD || ipa >= HV_GICD + 4096) { return false; }
    unsigned at = (unsigned)(ipa - HV_GICD);
    if (at == 0) {
        if (write) {
            g->distributor = *v & 1;
        } else {
            *v = g->distributor;
        }
        return true;
    }
    if (at == 4 || at == 8 || at == 0xfe8) {
        if (!write) { *v = at == 4 ? 1 : at == 0xfe8 ? 0x20 : 0; }
        return true;
    }
    if (at >= 0x400 && at < 0x440) {
        if (write) {
            store32(g->priority + at - 0x400, *v);
        } else {
            *v = load32(g->priority + at - 0x400);
        }
        return true;
    }
    if (at >= 0x800 && at < 0x840) {
        if (!write) { *v = 0x01010101; }
        return true;
    }
    if (at >= 0xc00 && at < 0xc10) {
        if (!write) { *v = 0; }
        return true;
    }
    unsigned bank = (at & 4) * 8;
    uint64_t bits = (uint64_t)*v << bank & AVAILABLE_IRQS;
    switch (at & ~4u) {
        case 0x100:
            if (write) {
                g->enabled |= bits;
            } else {
                *v = (uint32_t)(g->enabled >> bank);
            }
            return true;
        case 0x180:
            if (write) {
                g->enabled &= ~bits;
            } else {
                *v = (uint32_t)(g->enabled >> bank);
            }
            return true;
        case 0x200:
            if (write) {
                g->pending |= bits;
            } else {
                *v = (uint32_t)(g->pending >> bank);
            }
            return true;
        case 0x280:
            if (write) {
                g->pending &= ~bits;
            } else {
                *v = (uint32_t)(g->pending >> bank);
            }
            return true;
        case 0x300:
            if (!write) {
                *v = (uint32_t)(g->active >> bank);
                return true;
            }
            return false;
        default: return false;
    }
}

enum { OVERLAY_LEGACY = 256, OVERLAY_SECTORS = 8192, OVERLAY_INITIAL = 16 };
struct overlay_sector {
    uint64_t number;
    unsigned char bytes[512];
};
struct hv_overlay {
    unsigned char magic[8], digest[32], base[32];
    uint64_t disk_bytes, count;
    struct overlay_sector sectors[];
};

static bool attach_disk(struct hv_vm *vm, const char *path, bool base)
{
    if (vm->disk_bytes || vm->device_limit < 2u + vm->network.enabled + vm->rng_enabled) { return false; }
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    uint64_t handle, owner = hv_domain_owner(vm);
    if (vfs_resolve("/", path, absolute, &directory) != FS_OK || directory) { return false; }
    bool readonly = vfs_on_boot(absolute);
    if (readonly) {
        if (vfs_boot_extent(absolute, &vm->disk_extent) != FS_OK) { return false; }
        vm->disk_bytes = (uint64_t)vm->disk_extent.sectors * 512;
    } else {
        if (!hv_data_path(absolute) ||
            kfile_open(owner, "/", absolute, base ? KFILE_READ : KFILE_READ | KFILE_WRITE, &handle) != FS_OK) {
            return false;
        }
        struct kfile_status info;
        if (kfile_stat(owner, handle, &info) != FS_OK || !info.bytes || info.bytes % 512) {
            (void)kfile_close(owner, handle);
            return false;
        }
        vm->disk = handle;
        vm->disk_bytes = info.bytes;
    }
    vm->disk_read_only = readonly;
    unsigned i = 0;
    do {
        vm->disk_path[i] = absolute[i];
    } while (absolute[i++]);
    return true;
}

bool hv_attach_disk(struct hv_vm *vm, const char *path) { return attach_disk(vm, path, false); }

static bool base_read(struct hv_vm *vm, uint64_t sector, unsigned char *out)
{
    if (sector >= vm->disk_bytes / 512) { return false; }
    if (vm->disk_read_only) { return fat32_extent_read(&vm->disk_extent, (uint32_t)sector, out) == FS_OK; }
    size_t done;
    return kfile_pread(hv_domain_owner(vm), vm->disk, out, 512, sector * 512, &done) == FS_OK && done == 512;
}

static unsigned sector_index(const struct hv_overlay *overlay, uint64_t sector)
{
    unsigned first = 0, end = (unsigned)overlay->count;
    while (first < end) {
        unsigned mid = first + (end - first) / 2;
        if (overlay->sectors[mid].number < sector) {
            first = mid + 1;
        } else {
            end = mid;
        }
    }
    return first;
}

static struct overlay_sector *find_sector(struct hv_overlay *overlay, uint64_t sector)
{
    unsigned i = sector_index(overlay, sector);
    return i < overlay->count && overlay->sectors[i].number == sector ? &overlay->sectors[i] : NULL;
}

static size_t overlay_bytes(unsigned count)
{ return sizeof(struct hv_overlay) + count * sizeof(struct overlay_sector); }

static bool overlay_reserve(struct hv_vm *vm, unsigned needed)
{
    if (needed > OVERLAY_SECTORS) { return false; }
    if (needed <= vm->overlay_capacity) { return true; }
    unsigned capacity = vm->overlay_capacity;
    if (!capacity) { capacity = OVERLAY_INITIAL; }
    while (capacity < needed) { capacity *= 2; }
    struct hv_overlay *next = kvmalloc(overlay_bytes(capacity));
    if (!next) { return false; }
    if (vm->overlay) {
        memcpy(next, vm->overlay, overlay_bytes((unsigned)vm->overlay->count));
        (void)kfree(vm->overlay);
    }
    vm->overlay = next;
    vm->overlay_capacity = capacity;
    return true;
}

bool hv_disk_read(struct hv_vm *vm, uint64_t sector, unsigned char *out)
{
    struct overlay_sector *saved = vm->overlay ? find_sector(vm->overlay, sector) : NULL;
    if (!saved) { return base_read(vm, sector, out); }
    memcpy(out, saved->bytes, 512);
    return true;
}

bool hv_disk_digest(struct hv_vm *vm, bool base, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    unsigned char data[8 * 512];
    uint64_t sectors = vm->disk_bytes / 512;
    for (uint64_t sector = 0; sector < sectors;) {
        unsigned count = sectors - sector < 8 ? (unsigned)(sectors - sector) : 8;
        if (vm->disk_read_only) {
            if (fat32_extent_read_window(&vm->disk_extent, (uint32_t)sector, data, count) != FS_OK) { return false; }
        } else {
            size_t done;
            if (kfile_pread(hv_domain_owner(vm), vm->disk, data, count * 512, sector * 512, &done) != FS_OK ||
                done != count * 512) {
                return false;
            }
        }
        if (!base && vm->overlay) {
            unsigned index = sector_index(vm->overlay, sector);
            while (index < vm->overlay->count && vm->overlay->sectors[index].number < sector + count) {
                const struct overlay_sector *entry = &vm->overlay->sectors[index++];
                memcpy(data + (entry->number - sector) * 512, entry->bytes, 512);
            }
        }
        sha256_update(&sum, data, count * 512);
        sector += count;
    }
    sha256_final(&sum, out);
    return true;
}

static void overlay_digest(const struct hv_overlay *overlay, size_t bytes, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    const size_t start = offsetof(struct hv_overlay, base);
    sha256_update(&sum, (const unsigned char *)overlay + start, bytes - start);
    sha256_final(&sum, out);
}

bool hv_attach_overlay(struct hv_vm *vm, const char *base, const char *path)
{
    if (!attach_disk(vm, base, true)) { return false; }
    size_t i = 0;
    while (path[i] && path[i] == vm->disk_path[i]) { ++i; }
    if (path[i] == vm->disk_path[i]) {
        hv_detach_disk(vm);
        return false;
    }
    uint32_t bytes = 0;
    enum fs_result status = vfs_file_size(path, &bytes);
    unsigned char current_base[32];
    unsigned count = 0;
    bool ok = hv_disk_digest(vm, true, current_base);
    if (status != FS_NOT_FOUND) {
        ok = ok && status == FS_OK && bytes >= overlay_bytes(0) && bytes <= overlay_bytes(OVERLAY_SECTORS) &&
            (bytes - overlay_bytes(0)) % sizeof(struct overlay_sector) == 0;
        if (ok) { count = (unsigned)((bytes - overlay_bytes(0)) / sizeof(struct overlay_sector)); }
    }
    if (ok) { ok = overlay_reserve(vm, count ? count : OVERLAY_INITIAL); }
    struct hv_overlay *overlay = vm->overlay;
    if (ok && status == FS_NOT_FOUND) {
        memset(overlay, 0, sizeof(*overlay));
        memcpy(overlay->magic, "OUROVW2", 8);
        memcpy(overlay->base, current_base, 32);
        overlay->disk_bytes = vm->disk_bytes;
    } else if (ok) {
        size_t done;
        ok = vfs_read(path, 0, overlay, bytes, &done) == FS_OK && done == bytes;
        bool legacy = ok && crypto_equal(overlay->magic, "OUROVW1", 8);
        ok = ok && (legacy ? count <= OVERLAY_LEGACY : crypto_equal(overlay->magic, "OUROVW2", 8)) &&
            crypto_equal(overlay->base, current_base, 32) && overlay->disk_bytes == vm->disk_bytes &&
            overlay->count == count;
        if (ok) {
            unsigned char digest[32];
            overlay_digest(overlay, bytes, digest);
            ok = crypto_equal(digest, overlay->digest, 32);
        }
        if (ok && legacy) {
            for (unsigned j = 1; j < count; ++j) {
                struct overlay_sector entry = overlay->sectors[j];
                unsigned at = j;
                while (at && overlay->sectors[at - 1].number > entry.number) {
                    overlay->sectors[at] = overlay->sectors[at - 1];
                    --at;
                }
                overlay->sectors[at] = entry;
            }
            memcpy(overlay->magic, "OUROVW2", 8);
        }
        for (unsigned j = 0; ok && j < count; ++j) {
            ok = overlay->sectors[j].number < vm->disk_bytes / 512 &&
                (!j || overlay->sectors[j - 1].number < overlay->sectors[j].number);
        }
    }
    if (!ok) {
        hv_detach_disk(vm);
        return false;
    }
    i = 0;
    do {
        vm->overlay_path[i] = path[i];
    } while (path[i++]);
    return true;
}

bool hv_disk_flush(struct hv_vm *vm)
{
    if (vm->overlay) {
        struct hv_overlay *overlay = vm->overlay;
        size_t bytes = overlay_bytes((unsigned)overlay->count);
        overlay_digest(overlay, bytes, overlay->digest);
        /* OurFS replaces the file through a single committed metadata update. */
        if (vfs_write(vm->overlay_path, overlay, bytes) != FS_OK) { return false; }
    } else if (!vm->disk_bytes || vm->disk_read_only) {
        return true;
    }
    return vfs_data_sync() == FS_OK;
}

static bool disk_write(struct hv_vm *vm, uint64_t owner, uint64_t sector, const unsigned char bytes[512])
{
    if (vm->overlay) {
        struct hv_overlay *overlay = vm->overlay;
        struct overlay_sector *saved = find_sector(overlay, sector);
        if (!saved) {
            if (overlay->count == vm->overlay_capacity) { return false; }
            unsigned index = sector_index(overlay, sector);
            for (unsigned i = (unsigned)overlay->count; i > index; --i) {
                overlay->sectors[i] = overlay->sectors[i - 1];
            }
            ++overlay->count;
            saved = &overlay->sectors[index];
            saved->number = sector;
        }
        memcpy(saved->bytes, bytes, 512);
        return true;
    }
    size_t done;
    return kfile_pwrite(owner, vm->disk, bytes, 512, sector * 512, &done) == FS_OK && done == 512;
}

void hv_detach_disk(struct hv_vm *vm)
{
    if (vm->overlay) {
        (void)kfree(vm->overlay);
        vm->overlay = NULL;
    }
    if (vm->disk) { (void)kfile_close(hv_domain_owner(vm), vm->disk); }
    vm->disk = vm->disk_bytes = 0;
    vm->overlay_capacity = 0;
}

bool hv_console_open(struct hv_vm *vm)
{
    if (local_socket_pty(hv_domain_owner(vm), vm->pty)) { return false; }
    if (local_socket_pty_mode(vm->pty[0], 0, true)) {
        hv_console_close(vm);
        return false;
    }
    return true;
}

void hv_console_close(struct hv_vm *vm)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (vm->pty[i]) {
            local_socket_close(vm->pty[i]);
            vm->pty[i] = 0;
        }
    }
}

int64_t hv_console_in(struct hv_vm *vm, const void *data, unsigned size)
{
    struct local_packet packet = {.data = data, .bytes = size};
    return local_socket_send(vm->pty[0], &packet);
}

int64_t hv_console_out(struct hv_vm *vm, void *data, unsigned size)
{ return local_socket_pty_read(vm->pty[0], data, size); }

enum {
    VQ_NEXT = 1,
    VQ_WRITE = 2,
    VIRTIO_BLOCK = 0,
    VIRTIO_TERMINAL = 1,
    VIRTIO_NETWORK = 2,
    VIRTIO_ENTROPY = 3,
    NET_HEADER = 12,
    COMPLETED_IRQ = 1,
    CONFIG_IRQ = 2,
    DRIVER_READY = 15,
    NEEDS_RESET = 64,
    DRIVER_FAILED = 128
};
struct buffer {
    uint64_t address;
    unsigned bytes, flags;
};

static struct hv_virtio *device_at(struct hv_vm *vm, unsigned device)
{ return device == VIRTIO_ENTROPY ? &vm->rng : device == VIRTIO_NETWORK ? &vm->network.device : &vm->dev[device]; }

enum fs_result hv_network_call(struct hv_vm *vm, struct uos_hv_call *io)
{
    struct hv_network *net = &vm->network;
    if (io->op == HV_NET_ENABLE) {
        if (vm->started || (io->a != 1 && io->a != 2)) { return FS_BAD_ARGUMENT; }
        if (vm->device_limit < 2u + vm->rng_enabled + (vm->disk_bytes != 0)) { return FS_NO_SPACE; }
        net->enabled = true;
        net->uplink = io->a == 2;
        if (net->uplink) { hv_nat_set_vm_active(nat_state(), hv_vm_index(vm), true); }
        return FS_OK;
    }
    if (!net->enabled) { return FS_NOT_READY; }
    if (net->uplink) { return FS_BUSY; }
    if (io->op == HV_NET_PUSH) {
        if (io->a < 14 || io->a > HV_FRAME_MAX || !io->c || io->c > sizeof(io->data.raw) || io->b >= io->a ||
            io->c > io->a - io->b) {
            return FS_BAD_ARGUMENT;
        }
        if (net->rx_size && net->rx_copied == net->rx_size) { return FS_AGAIN; }
        if (io->b != net->rx_copied || (io->b && io->a != net->rx_size)) { return FS_BAD_ARGUMENT; }
        net->rx_size = (unsigned)io->a;
        memcpy(net->rx + net->rx_copied, io->data.raw, (size_t)io->c);
        net->rx_copied += (unsigned)io->c;
    } else {
        if (!net->tx_size) { return FS_AGAIN; }
        if (io->a != net->tx_copied || !io->b || io->b > sizeof(io->data.raw)) { return FS_BAD_ARGUMENT; }
        unsigned bytes = net->tx_size - net->tx_copied;
        if (bytes > io->b) { bytes = (unsigned)io->b; }
        memcpy(io->data.raw, net->tx + net->tx_copied, bytes);
        io->b = bytes;
        io->c = net->tx_size;
        net->tx_copied += bytes;
        if (net->tx_copied == net->tx_size) { net->tx_size = net->tx_copied = 0; }
    }
    hv_devices_poll(vm);
    return FS_OK;
}

static bool
chain(struct hv_vm *vm, const struct hv_queue *q, unsigned head, struct buffer entries[HV_QUEUE_MAX], unsigned *count)
{
    uint32_t visited = 0;
    for (unsigned i = 0; i < q->count; ++i) {
        uint8_t raw[16];
        if (head >= q->count || (visited & (1u << head)) ||
            !hv_memory_copy(&vm->mem, q->desc + 16 * head, raw, sizeof(raw), false, false)) {
            return false;
        }
        visited |= 1u << head;
        struct buffer buffer = {load64(raw), load32(raw + 8), load16(raw + 12)};
        if (buffer.flags & ~(VQ_NEXT | VQ_WRITE) || buffer.bytes > 8192 ||
            !hv_guest_range(&vm->mem, buffer.address, buffer.bytes, (buffer.flags & VQ_WRITE) != 0)) {
            return false;
        }
        entries[i] = buffer;
        if (!(buffer.flags & VQ_NEXT)) {
            *count = i + 1;
            return true;
        }
        head = load16(raw + 14);
    }
    return false;
}

static bool disk_io(struct hv_vm *vm, const struct buffer *entry, unsigned n, unsigned *written)
{
    if (n < 2 || (entry[0].flags & VQ_WRITE) || entry[0].bytes != 16 || !(entry[n - 1].flags & VQ_WRITE) ||
        !entry[n - 1].bytes) {
        return false;
    }
    uint8_t header[16], status = 0, bounce[512];
    if (!hv_memory_copy(&vm->mem, entry[0].address, header, sizeof(header), false, false)) { return false; }
    unsigned type = load32(header);
    uint64_t sector = load64(header + 8), owner = hv_domain_owner(vm);
    if (type == 4 && n == 2) {
        if (!hv_disk_flush(vm)) { status = 1; }
    } else if (type > 1) {
        status = 2;
    } else {
        uint64_t total = 0;
        for (unsigned i = 1; i + 1 < n; ++i) {
            if (!!(entry[i].flags & VQ_WRITE) != (type == 0) || entry[i].bytes % 512) { return false; }
            total += entry[i].bytes;
        }
        if ((type == 1 && vm->disk_read_only && !vm->overlay) || sector >= vm->disk_bytes / 512 ||
            total > vm->disk_bytes - sector * 512 || total > 8192) {
            status = 1;
        }
        if (!status && type == 1 && vm->overlay) {
            unsigned needed = 0;
            for (uint64_t i = 0; i < total / 512; ++i) { needed += !find_sector(vm->overlay, sector + i); }
            unsigned count = (unsigned)vm->overlay->count + needed;
            if (overlay_bytes(count) > vfs_write_limit(vm->overlay_path) || !overlay_reserve(vm, count)) { status = 1; }
        }
        for (unsigned i = 1; !status && i + 1 < n; ++i) {
            for (unsigned off = 0; !status && off < entry[i].bytes; off += 512, ++sector) {
                uint64_t address = entry[i].address + off;
                if (type == 0) {
                    if (!hv_disk_read(vm, sector, bounce) ||
                        !hv_memory_copy(&vm->mem, address, bounce, 512, true, false)) {
                        status = 1;
                    } else {
                        *written += 512;
                    }
                } else if (!hv_memory_copy(&vm->mem, address, bounce, 512, false, false) ||
                           !disk_write(vm, owner, sector, bounce)) {
                    status = 1;
                }
            }
        }
    }
    ++*written;
    return hv_memory_copy(&vm->mem, entry[n - 1].address, &status, 1, true, false);
}

static int console_io(struct hv_vm *vm, unsigned queue, const struct buffer *entry, unsigned count, unsigned *written)
{
    if (count != 1 || !entry->bytes || !!(entry->flags & VQ_WRITE) != (queue == 0) ||
        entry->bytes > UOS_LOCAL_MSG_MAX) {
        return -1;
    }
    uint8_t data[UOS_LOCAL_MSG_MAX];
    if (queue) {
        if (!hv_memory_copy(&vm->mem, entry->address, data, entry->bytes, false, false)) { return -1; }
        struct local_packet packet = {.data = data, .bytes = entry->bytes};
        int64_t n = local_socket_send(vm->pty[1], &packet);
        return n == UOS_EAGAIN ? 0 : n != (int64_t)entry->bytes ? -1 : 1;
    }
    int64_t n = local_socket_pty_read(vm->pty[1], data, entry->bytes);
    if (n == UOS_EAGAIN || !n) { return 0; }
    if (n < 0 || !hv_memory_copy(&vm->mem, entry->address, data, (size_t)n, true, false)) { return -1; }
    *written = (unsigned)n;
    return 1;
}

static int network_io(struct hv_vm *vm, unsigned queue, const struct buffer *entry, unsigned count, unsigned *written)
{
    struct hv_network *net = &vm->network;
    if (!net->enabled) { return -1; }
    bool receive = queue == 0;
    if (receive ? !net->rx_size || net->rx_copied != net->rx_size : net->tx_size != 0) { return 0; }
    unsigned capacity = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!!(entry[i].flags & VQ_WRITE) != receive) { return -1; }
        capacity += entry[i].bytes;
    }
    unsigned size = receive ? net->rx_size + NET_HEADER : capacity;
    if (size < NET_HEADER + 14 || size > NET_HEADER + HV_FRAME_MAX || capacity < size) { return -1; }
    uint8_t packet[NET_HEADER + HV_FRAME_MAX] = {0};
    if (receive) { memcpy(packet + NET_HEADER, net->rx, net->rx_size); }
    for (unsigned i = 0, offset = 0; i < count && offset < size; ++i) {
        unsigned bytes = entry[i].bytes;
        if (bytes > size - offset) { bytes = size - offset; }
        if (bytes && !hv_memory_copy(&vm->mem, entry[i].address, packet + offset, bytes, receive, false)) { return -1; }
        offset += bytes;
    }
    if (receive) {
        *written = size;
        net->rx_size = net->rx_copied = 0;
    } else {
        if (packet[0] || packet[1]) { return -1; }
        net->tx_size = size - NET_HEADER;
        memcpy(net->tx, packet + NET_HEADER, net->tx_size);
    }
    return 1;
}

static bool queue_span(struct hv_vm *vm, const struct hv_queue *q)
{
    unsigned n = q->count;
    return n && n <= HV_QUEUE_MAX && !(n & (n - 1)) && !(q->desc & 15) && !(q->avail & 1) && !(q->used & 3) &&
        hv_guest_range(&vm->mem, q->desc, 16 * n, false) && hv_guest_range(&vm->mem, q->avail, 4 + 2 * n, false) &&
        hv_guest_range(&vm->mem, q->used, 4 + 8 * n, true);
}

bool hv_devices_valid(struct hv_vm *vm)
{
    for (unsigned d = 0; d < 2; ++d) {
        const struct hv_virtio *dev = &vm->dev[d];
        if (dev->status & ~(DRIVER_READY | NEEDS_RESET | DRIVER_FAILED) || dev->interrupt & ~3u) { return false; }
        for (unsigned i = 0; i < 2; ++i) {
            const struct hv_queue *q = &dev->queue[i];
            if (q->ready && (q->ready != 1 || (d == 0 && (i || !vm->disk_bytes)) || !queue_span(vm, q))) {
                return false;
            }
        }
    }
    const struct hv_virtio *rng = &vm->rng;
    if (vm->rng_enabled &&
        ((rng->status & ~(DRIVER_READY | NEEDS_RESET | DRIVER_FAILED)) || rng->interrupt & ~3u ||
         rng->queue[0].ready > 1 || rng->queue[1].ready || (rng->queue[0].ready && !queue_span(vm, &rng->queue[0])))) {
        return false;
    }
    return hv_network_valid(vm);
}

bool hv_network_valid(struct hv_vm *vm)
{
    const struct hv_network *net = &vm->network;
    if (!net->enabled) { return true; }
    if (net->rx_size > HV_FRAME_MAX || (net->rx_size && net->rx_size < 14) || net->rx_copied > net->rx_size ||
        (net->rx_size && !net->rx_copied) || net->tx_size > HV_FRAME_MAX || (net->tx_size && net->tx_size < 14) ||
        net->tx_copied > net->tx_size || (net->tx_size && net->tx_copied == net->tx_size)) {
        return false;
    }
    const struct hv_virtio *device = &net->device;
    if ((device->status & ~(DRIVER_READY | NEEDS_RESET | DRIVER_FAILED)) ||
        (device->interrupt & ~(COMPLETED_IRQ | CONFIG_IRQ))) {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        const struct hv_queue *q = &device->queue[i];
        if (q->ready > 1 || q->count > HV_QUEUE_MAX || (q->ready && !queue_span(vm, q))) { return false; }
    }
    return true;
}

static int entropy_io(struct hv_vm *vm, const struct buffer *entry, unsigned count, unsigned *written)
{
    uint8_t bytes[256];
    if (count != 1 || !(entry->flags & VQ_WRITE) || !entry->bytes) { return -1; }
    unsigned n = entry->bytes < sizeof(bytes) ? entry->bytes : sizeof(bytes);
    if (platform_random_bytes(bytes, n) != BLOCK_OK) { return -1; }
    bool ok = hv_memory_copy(&vm->mem, entry->address, bytes, n, true, false);
    crypto_wipe(bytes, sizeof(bytes));
    *written = n;
    return ok ? 1 : -1;
}

static bool drain(struct hv_vm *vm, unsigned device, unsigned id)
{
    struct hv_virtio *dev = device_at(vm, device);
    struct hv_queue *q = &dev->queue[id];
    if (!q->ready || (dev->status & DRIVER_READY) != DRIVER_READY || (dev->status & (NEEDS_RESET | DRIVER_FAILED))) {
        return true;
    }
    uint8_t state[4];
    if (!queue_span(vm, q) || !hv_memory_copy(&vm->mem, q->avail, state, sizeof(state), false, false)) { return false; }
    unsigned tail = load16(state + 2);
    if ((uint16_t)(tail - q->available) > q->count) { return false; }
    while (q->available != tail) {
        uint8_t slot[2], used[8], index[2];
        if (!hv_memory_copy(&vm->mem, q->avail + 4 + 2 * (q->available % q->count), slot, 2, false, false)) {
            return false;
        }
        unsigned head = load16(slot), length = 0, written = 0;
        struct buffer entries[HV_QUEUE_MAX];
        if (!chain(vm, q, head, entries, &length)) { return false; }
        int status = device == VIRTIO_BLOCK ? (disk_io(vm, entries, length, &written) ? 1 : -1)
            : device == VIRTIO_TERMINAL     ? console_io(vm, id, entries, length, &written)
            : device == VIRTIO_ENTROPY      ? entropy_io(vm, entries, length, &written)
                                            : network_io(vm, id, entries, length, &written);
        if (status <= 0) { return status == 0; }
        store32(used, head);
        store32(used + 4, written);
        if (!hv_memory_copy(&vm->mem, q->used + 4 + 8 * (q->completed % q->count), used, 8, true, false)) {
            return false;
        }
        ++q->completed;
        ++q->available;
        index[0] = (uint8_t)q->completed;
        index[1] = (uint8_t)(q->completed >> 8);
        if (!hv_memory_copy(&vm->mem, q->used + 2, index, 2, true, false)) { return false; }
        if (!(load16(state) & 1)) { dev->interrupt |= COMPLETED_IRQ; }
    }
    return true;
}

static void nat_process_tx(struct hv_vm *vm)
{
    struct hv_network *net = &vm->network;
    if (!net->uplink || !net->tx_size || net->tx_copied) { return; }
    uint8_t out[HV_FRAME_MAX];
    size_t out_bytes = 0;
    unsigned peer_vm = 0;
    enum hv_nat_result res = hv_nat_from_guest(
        nat_state(), hv_vm_index(vm), net->tx, net->tx_size, hv_now_ms(), out, sizeof(out), &out_bytes, &peer_vm);
    net->tx_size = net->tx_copied = 0;
    if (res == HV_NAT_GUEST_REPLY) {
        (void)rx_fifo_push(net, out, out_bytes);
        rx_fifo_pump(net);
    } else if (res == HV_NAT_PEER_FORWARD) {
        struct hv_vm *peer = hv_nat_guest_slot(peer_vm);
        if (peer) {
            (void)rx_fifo_push(&peer->network, out, out_bytes);
            rx_fifo_pump(&peer->network);
        }
    }
}

void hv_devices_poll(struct hv_vm *vm)
{
    if (vm->network.uplink) { rx_fifo_pump(&vm->network); }
    for (unsigned device = VIRTIO_TERMINAL; device <= VIRTIO_NETWORK; ++device) {
        for (unsigned i = 0; i < 2; ++i) {
            if (drain(vm, device, i)) { continue; }
            struct hv_virtio *dev = device_at(vm, device);
            dev->status |= NEEDS_RESET;
            dev->interrupt |= CONFIG_IRQ;
        }
    }
    if (vm->network.uplink) {
        nat_process_tx(vm);
        rx_fifo_pump(&vm->network);
        if (vm->network.rx_size && !drain(vm, VIRTIO_NETWORK, 0)) {
            vm->network.device.status |= NEEDS_RESET;
            vm->network.device.interrupt |= CONFIG_IRQ;
        }
    }
    unsigned slot = smp_current_slot();
    uint64_t mask = (1ULL << HV_IRQ_BLOCK) | (1ULL << HV_IRQ_CONSOLE) | (1ULL << HV_IRQ_NET) | (1ULL << HV_IRQ_RNG);
    bool locked = smp_lock_acquire(&vm->lock, slot, timer_ticks(), timer_frequency() / 20 + 1);
    vm->gic.pending = (vm->gic.pending & ~mask) | (vm->dev[VIRTIO_BLOCK].interrupt ? 1ULL << HV_IRQ_BLOCK : 0) |
        (vm->dev[VIRTIO_TERMINAL].interrupt ? 1ULL << HV_IRQ_CONSOLE : 0) |
        (vm->network.device.interrupt ? 1ULL << HV_IRQ_NET : 0) | (vm->rng.interrupt ? 1ULL << HV_IRQ_RNG : 0);
    if (locked) { smp_lock_release(&vm->lock, slot); }
}

void hv_nat_activate_vm(unsigned vm_index, bool active) { hv_nat_set_vm_active(nat_state(), vm_index, active); }

void hv_nat_release_vm(unsigned vm_index) { hv_nat_clear_vm(nat_state(), vm_index); }

unsigned hv_nat_stats_flows(void) { return hv_nat_active_flows(nat_state(), hv_now_ms()); }

void ourhv_nat_uplink(
    bool active, const uint8_t mac[6], const uint8_t ip[4], const uint8_t mask[4], const uint8_t gateway[4],
    const uint8_t dns[4])
{ hv_nat_set_uplink(nat_state(), active, mac, ip, mask, gateway, dns); }

void ourhv_nat_observe(const uint8_t *frame, size_t bytes, uint64_t now_ms)
{ hv_nat_observe_uplink(nat_state(), frame, bytes, now_ms); }

bool ourhv_nat_rx(const uint8_t *frame, size_t bytes, uint64_t now_ms)
{
    uint8_t out[HV_FRAME_MAX];
    size_t out_bytes = 0;
    unsigned vm_index = 0;
    if (!hv_nat_to_guest(nat_state(), frame, bytes, now_ms, &vm_index, out, sizeof(out), &out_bytes)) { return false; }
    struct hv_vm *vm = hv_nat_guest_slot(vm_index);
    if (!vm) { return false; }
    if (rx_fifo_push(&vm->network, out, out_bytes)) {
        rx_fifo_pump(&vm->network);
        if (!vm->running) { hv_devices_poll(vm); }
    }
    return true;
}

bool ourhv_nat_tx_next(uint64_t now_ms, uint8_t *frame, size_t capacity, size_t *bytes)
{ return hv_nat_next_uplink(nat_state(), now_ms, frame, capacity, bytes); }

bool ourhv_nat_poll_needed(void)
{
    const struct hv_nat *nat = nat_state();
    for (unsigned i = 0; i < HV_NAT_VMS; ++i) {
        if (nat->guests[i].active) { return true; }
    }
    return nat->queue_count != 0;
}

static void address_part(uint64_t *address, unsigned offset, uint32_t value)
{
    if (offset & 4) {
        *address = (*address & UINT32_MAX) | (uint64_t)value << 32;
    } else {
        *address = (*address & ~(uint64_t)UINT32_MAX) | value;
    }
}

static bool uart_mmio(struct hv_vm *vm, unsigned offset, bool write, uint32_t *value)
{
    uint32_t *reg;
    switch (offset) {
        case 0: {
            if (write) {
                uint8_t byte = (uint8_t)*value;
                struct local_packet packet = {.data = &byte, .bytes = 1};
                return local_socket_send(vm->pty[1], &packet) == 1;
            }
            *value = vm->uart_pending ? vm->uart_input : 0;
            vm->uart_pending = false;
            return true;
        }
        case 0x18:
            if (write) { return false; }
            if (!vm->uart_pending) { vm->uart_pending = local_socket_pty_read(vm->pty[1], &vm->uart_input, 1) == 1; }
            *value = (1u << 7) | (vm->uart_pending ? 0u : 1u << 4);
            return true;
        case 0x24: reg = &vm->uart_integer; break;
        case 0x28: reg = &vm->uart_fraction; break;
        case 0x2c: reg = &vm->uart_format; break;
        case 0x30: reg = &vm->uart_control; break;
        case 0x38: reg = &vm->uart_mask; break;
        case 4:
        case 0x34:
        case 0x3c:
        case 0x40:
        case 0x44:
            if (!write) { *value = 0; }
            return true;
        default: return false;
    }
    if (write) {
        *reg = *value;
    } else {
        *value = *reg;
    }
    return true;
}

bool hv_device_mmio(struct hv_vm *vm, uint64_t ipa, bool write, uint32_t *value)
{
    if (ipa >= HV_UART && ipa < HV_UART + 4096) { return uart_mmio(vm, (unsigned)(ipa - HV_UART), write, value); }
    if (ipa < HV_BLK || ipa >= HV_BLK + VIRTIO_MMIO_WINDOW) { return false; }
    /* The stock QEMU virt guest scans the bus for optional devices. */
    if (ipa >= HV_RNG + 0x200 || (ipa >= HV_RNG && !vm->rng_enabled)) {
        if (write) { return false; }
        *value = 0;
        return true;
    }
    unsigned id = (unsigned)((ipa - HV_BLK) / 0x200), at = (unsigned)(ipa & 0x1ff);
    struct hv_virtio *v = device_at(vm, id);
    unsigned queues = id == VIRTIO_BLOCK || id == VIRTIO_ENTROPY ? 1 : 2;
    struct hv_queue *q = v->selector < queues ? &v->queue[v->selector] : NULL;
    uint32_t low = id == VIRTIO_BLOCK ? (vm->disk_read_only && !vm->overlay ? 1u << 5 : 1u << 9)
        : id == VIRTIO_NETWORK        ? 1u << 5
                                      : 0;
    if (!write) {
        if (id == VIRTIO_NETWORK && at >= 0x100 && at < 0x106) {
            const uint8_t mac[6] = {0x02, 0x4f, 0x55, 0x52, 0x10, (uint8_t)hv_vm_index(vm)};
            *value = 0;
            for (unsigned i = 0; i < 4 && at - 0x100 + i < sizeof(mac); ++i) {
                *value |= (uint32_t)mac[at - 0x100 + i] << (i * 8);
            }
            return true;
        }
        switch (at) {
            case 0: *value = 0x74726976; break;
            case 4: *value = 2; break;
            case 8:
                *value = id == VIRTIO_BLOCK ? (vm->disk_bytes ? 2 : 0)
                    : id == VIRTIO_TERMINAL ? 3
                    : id == VIRTIO_ENTROPY  ? 4
                                            : vm->network.enabled;
                break;
            case 12: *value = 0x4f55524f; break;
            case 0x10: *value = v->dev_select == 0 ? low : v->dev_select == 1 ? 1 : 0; break;
            case 0x34: *value = q ? HV_QUEUE_MAX : 0; break;
            case 0x44: *value = q && q->ready; break;
            case 0x60: *value = v->interrupt; break;
            case 0x70: *value = v->status; break;
            case 0x100: *value = id == VIRTIO_BLOCK ? (uint32_t)(vm->disk_bytes / 512) : 0; break;
            case 0x104: *value = id == VIRTIO_BLOCK ? (uint32_t)((vm->disk_bytes / 512) >> 32) : 0; break;
            default: *value = 0; break;
        }
        return true;
    }
    uint32_t data = *value;
    switch (at) {
        case 0x14: v->dev_select = data; return true;
        case 0x24: v->drv_select = data; return true;
        case 0x20:
            if (v->status & 8) { return false; }
            if (v->drv_select < 2) { v->driver_features[v->drv_select] = data; }
            return true;
        case 0x30: v->selector = data; return true;
        case 0x38:
            if (!q || q->ready || data > HV_QUEUE_MAX) { return false; }
            q->count = (uint16_t)data;
            return true;
        case 0x44:
            if (!q || q->ready || data != 1 || !queue_span(vm, q)) { return false; }
            q->ready = true;
            return true;
        case 0x50:
            if (data >= queues || !drain(vm, id, data)) {
                v->status |= NEEDS_RESET;
                v->interrupt |= CONFIG_IRQ;
            }
            hv_devices_poll(vm);
            return true;
        case 0x64:
            v->interrupt &= ~data;
            hv_devices_poll(vm);
            return true;
        case 0x70:
            if (!data) {
                memset(v, 0, sizeof(*v));
                if (id == VIRTIO_NETWORK) {
                    struct hv_network *net = &vm->network;
                    net->rx_size = net->rx_copied = net->tx_size = net->tx_copied = 0;
                    net->rx_fifo_head = net->rx_fifo_count = 0;
                }
                hv_devices_poll(vm);
                return true;
            }
            v->status = (v->status & NEEDS_RESET) | (data & (DRIVER_READY | DRIVER_FAILED));
            if ((data & 8) && (v->driver_features[1] != 1 || (v->driver_features[0] & ~low))) { v->status &= ~8u; }
            return true;
        case 0x80:
        case 0x84:
        case 0x90:
        case 0x94:
        case 0xa0:
        case 0xa4:
            if (!q || q->ready) { return false; }
            address_part(at < 0x90 ? &q->desc : at < 0xa0 ? &q->avail : &q->used, at, data);
            return true;
        default: return false;
    }
}
