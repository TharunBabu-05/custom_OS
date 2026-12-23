#include "hv_devices.h"
#include "ourhv_abi.h"
#include <string.h>

enum { VQ_NEXT = 1, VQ_WRITE = 2, DRIVER_READY = 15, NEEDS_RESET = 64, DRIVER_FAILED = 128 };
struct descriptor {
    uint64_t address;
    uint32_t bytes;
    uint16_t flags, next;
};
struct used_entry {
    uint32_t head, bytes;
};
_Static_assert(sizeof(struct descriptor) == 16, "virtqueue descriptor size");

static bool queue_valid(const struct rv_virtqueue *q, const struct rv_hv_device_io *io)
{
    unsigned n = q->count;
    return n && n <= RV_VIRTIO_QUEUE && !(n & (n - 1)) && !(q->desc & 15) && !(q->avail & 1) && !(q->used & 3) &&
        io->range(io->context, q->desc, 16 * n, false) && io->range(io->context, q->avail, 4 + 2 * n, false) &&
        io->range(io->context, q->used, 4 + 8 * n, true);
}

bool rv_devices_valid(const struct rv_hv_devices *devices, const struct rv_hv_device_io *io)
{
    if (devices->disk_bytes > sizeof(devices->disk) || devices->disk_bytes % 512) { return false; }
    for (unsigned id = 0; id < 2; ++id) {
        const struct rv_virtio_device *d = id ? &devices->console : &devices->block;
        if (d->status & ~(DRIVER_READY | NEEDS_RESET | DRIVER_FAILED) || d->interrupt & ~3u) { return false; }
        for (unsigned i = 0; i < 2; ++i) {
            const struct rv_virtqueue *q = &d->queue[i];
            if (q->ready > 1 || q->count > RV_VIRTIO_QUEUE ||
                (q->ready && ((!id && (i || !devices->disk_bytes)) || !queue_valid(q, io)))) {
                return false;
            }
        }
    }
    return true;
}

static bool read_chain(
    const struct rv_virtqueue *q, const struct rv_hv_device_io *io, unsigned head,
    struct descriptor entries[RV_VIRTIO_QUEUE], unsigned *count)
{
    unsigned seen = 0;
    for (unsigned i = 0; i < q->count; ++i) {
        if (head >= q->count || (seen & (1u << head))) { return false; }
        seen |= 1u << head;
        struct descriptor *d = &entries[i];
        if (!io->copy(io->context, q->desc + 16 * head, d, sizeof(*d), false) || d->flags & ~(VQ_NEXT | VQ_WRITE) ||
            d->bytes > 8192 || !io->range(io->context, d->address, d->bytes, (d->flags & VQ_WRITE) != 0)) {
            return false;
        }
        if (!(d->flags & VQ_NEXT)) {
            *count = i + 1;
            return true;
        }
        head = d->next;
    }
    return false;
}

/* A bounded, immutable disk image is attached by the host. The read-only
 * feature is advertised and writes are rejected with a VirtIO I/O status. */
static bool block_io(
    struct rv_hv_devices *devices, const struct rv_hv_device_io *io, const struct descriptor *d, unsigned n,
    unsigned *written)
{
    struct {
        uint32_t type, reserved;
        uint64_t sector;
    } header;
    if (n < 2 || d[0].bytes != sizeof(header) || d[0].flags & VQ_WRITE || !(d[n - 1].flags & VQ_WRITE) ||
        !d[n - 1].bytes || !io->copy(io->context, d[0].address, &header, sizeof(header), false)) {
        return false;
    }
    uint8_t status = header.type == 0 ? 0 : header.type == 1 ? 1 : 2;
    if (!status) {
        uint64_t total = 0;
        for (unsigned i = 1; i + 1 < n; ++i) {
            if (!(d[i].flags & VQ_WRITE) || d[i].bytes % 512) { return false; }
            total += d[i].bytes;
        }
        if (!total || header.sector >= devices->disk_bytes / 512 || total > devices->disk_bytes - header.sector * 512) {
            status = 1;
        }
        uint64_t offset = header.sector * 512;
        for (unsigned i = 1; !status && i + 1 < n; ++i) {
            if (!io->copy(io->context, d[i].address, devices->disk + offset, d[i].bytes, true)) { return false; }
            offset += d[i].bytes;
            *written += d[i].bytes;
        }
    }
    ++*written;
    return io->copy(io->context, d[n - 1].address, &status, 1, true);
}

static int
console_io(const struct rv_hv_device_io *io, unsigned queue, const struct descriptor *d, unsigned n, unsigned *written)
{
    if (!queue && !io->available(io->context)) { return 0; }
    for (unsigned i = 0; i < n; ++i) {
        if (!!(d[i].flags & VQ_WRITE) != (!queue)) { return -1; }
    }
    for (unsigned i = 0; i < n; ++i) {
        for (unsigned j = 0; j < d[i].bytes; ++j) {
            uint8_t byte;
            if (queue) {
                if (!io->copy(io->context, d[i].address + j, &byte, 1, false)) { return -1; }
                io->send(io->context, byte);
            } else {
                int ch = io->receive(io->context);
                if (ch < 0) { return 1; }
                byte = (uint8_t)ch;
                if (!io->copy(io->context, d[i].address + j, &byte, 1, true)) { return -1; }
                ++*written;
            }
        }
    }
    return 1;
}

static bool drain(struct rv_hv_devices *devices, const struct rv_hv_device_io *io, unsigned id, unsigned queue)
{
    struct rv_virtio_device *d = id ? &devices->console : &devices->block;
    struct rv_virtqueue *q = &d->queue[queue];
    if (!q->ready || (d->status & DRIVER_READY) != DRIVER_READY || (d->status & (NEEDS_RESET | DRIVER_FAILED))) {
        return true;
    }
    uint16_t avail[2];
    if (!queue_valid(q, io) || !io->copy(io->context, q->avail, avail, sizeof(avail), false) ||
        (uint16_t)(avail[1] - q->cursor) > q->count) {
        return false;
    }
    while (q->cursor != avail[1]) {
        uint16_t head;
        struct descriptor entries[RV_VIRTIO_QUEUE];
        unsigned count = 0, written = 0;
        if (!io->copy(io->context, q->avail + 4 + 2 * (q->cursor % q->count), &head, 2, false) ||
            !read_chain(q, io, head, entries, &count)) {
            return false;
        }
        int result = id                                       ? console_io(io, queue, entries, count, &written)
            : block_io(devices, io, entries, count, &written) ? 1
                                                              : -1;
        if (result <= 0) { return result == 0; }
        struct used_entry used = {head, written};
        if (!io->copy(io->context, q->used + 4 + 8 * (q->completed % q->count), &used, sizeof(used), true)) {
            return false;
        }
        ++q->cursor;
        ++q->completed;
        if (!io->copy(io->context, q->used + 2, &q->completed, 2, true)) { return false; }
        if (!(avail[0] & 1)) { d->interrupt |= 1; }
    }
    return true;
}

void rv_devices_poll(struct rv_hv_devices *devices, const struct rv_hv_device_io *io)
{
    if (!drain(devices, io, 1, 0)) {
        devices->console.status |= NEEDS_RESET;
        devices->console.interrupt |= 2;
    }
}

bool rv_devices_mmio(
    struct rv_hv_devices *devices, const struct rv_hv_device_io *io, uint64_t address, bool write, uint32_t *value)
{
    if (address < HV_BLK || address >= HV_CONSOLE + 0x200 || address & 3) { return false; }
    unsigned id = address >= HV_CONSOLE, at = (unsigned)(address & 0x1ff), queues = id ? 2 : 1;
    struct rv_virtio_device *d = id ? &devices->console : &devices->block;
    struct rv_virtqueue *q = d->selector < queues ? &d->queue[d->selector] : NULL;
    unsigned low = id ? 0 : 1u << 5;
    if (!write) {
        switch (at) {
            case 0: *value = 0x74726976; break;
            case 4: *value = 2; break;
            case 8: *value = id ? 3 : devices->disk_bytes ? 2 : 0; break;
            case 12: *value = 0x4f55524f; break;
            case 0x10: *value = d->feature_select == 0 ? low : d->feature_select == 1 ? 1 : 0; break;
            case 0x34: *value = q ? RV_VIRTIO_QUEUE : 0; break;
            case 0x44: *value = q && q->ready; break;
            case 0x60: *value = d->interrupt; break;
            case 0x70: *value = d->status; break;
            case 0x100: *value = id ? 0 : devices->disk_bytes / 512; break;
            default: *value = 0; break;
        }
        return true;
    }
    uint32_t data = *value;
    switch (at) {
        case 0x14: d->feature_select = data; return true;
        case 0x24: d->driver_select = data; return true;
        case 0x20:
            if (d->status & 8) { return false; }
            if (d->driver_select < 2) { d->features[d->driver_select] = data; }
            return true;
        case 0x30: d->selector = data; return true;
        case 0x38:
            if (!q || q->ready || data > RV_VIRTIO_QUEUE) { return false; }
            q->count = (uint16_t)data;
            return true;
        case 0x44:
            if (!q || q->ready || data != 1 || (!id && !devices->disk_bytes) || !queue_valid(q, io)) { return false; }
            q->ready = 1;
            return true;
        case 0x50:
            if (data >= queues || !drain(devices, io, id, data)) {
                d->status |= NEEDS_RESET;
                d->interrupt |= 2;
            }
            return true;
        case 0x64: d->interrupt &= ~data; return true;
        case 0x70:
            if (!data) {
                memset(d, 0, sizeof(*d));
                return true;
            }
            d->status = (d->status & NEEDS_RESET) | (data & (DRIVER_READY | DRIVER_FAILED));
            if ((data & 8) && (d->features[1] != 1 || (d->features[0] & ~low))) { d->status &= ~8u; }
            return true;
        case 0x80:
        case 0x84:
        case 0x90:
        case 0x94:
        case 0xa0:
        case 0xa4: {
            if (!q || q->ready) { return false; }
            uint64_t *part = at < 0x90 ? &q->desc : at < 0xa0 ? &q->avail : &q->used;
            *part = at & 4 ? (*part & UINT32_MAX) | ((uint64_t)data << 32) : (*part & ~(uint64_t)UINT32_MAX) | data;
            return true;
        }
        default: return false;
    }
}
