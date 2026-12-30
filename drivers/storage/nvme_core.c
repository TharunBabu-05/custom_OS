/* Shared polled NVMe Admin/I/O engine for QEMU ECAM and Pi 5 PCIe. */
#include "nvme.h"
#include <string.h>

static uint32_t rd(struct nvme_controller *nv, unsigned offset) { return nv->ops.read32(nv->ops.context, offset); }

static void wr(struct nvme_controller *nv, unsigned offset, uint32_t value)
{ nv->ops.write32(nv->ops.context, offset, value); }

static void wr64(struct nvme_controller *nv, unsigned offset, uint64_t value)
{
    wr(nv, offset, (uint32_t)value);
    wr(nv, offset + 4, (uint32_t)(value >> 32));
}

static bool wait_ready(struct nvme_controller *nv, bool want)
{
    uint64_t start = nv->ops.ticks(nv->ops.context);
    uint64_t limit = (nv->ops.hz / 1000u) * nv->timeout_ms;
    if (!limit) { limit = 1000000u; }
    for (unsigned spins = 0; spins < 10000000u; ++spins) {
        uint32_t status = rd(nv, 0x1c);
        if ((bool)(status & 1u) == want) { return !want || !(status & 2u); }
        if (want && (status & 2u)) { return false; }
        if (nv->ops.ticks(nv->ops.context) - start >= limit) { break; }
    }
    return false;
}

static unsigned char *bounce_ptr(struct nvme_controller *nv) { return (unsigned char *)nv->ops.phys_base + 4u * 4096u; }

static uint64_t bounce_dma(const struct nvme_controller *nv) { return nv->ops.dma_base + 4u * 4096u; }

enum block_result nvme_core_submit(
    struct nvme_controller *nv, unsigned id, unsigned opcode, uint32_t ns, uint64_t prp, uint32_t a, uint32_t b,
    uint32_t c)
{
    if (!nv || id >= 2u || (id == 1u && !nv->ready) || !nv->queues[id].submission || !nv->queues[id].completion) {
        return BLOCK_NOT_READY;
    }
    struct nvme_queue *q = &nv->queues[id];
    unsigned cid = (++nv->commands) & 0xffffu;
    uint32_t *sq = q->submission + 16u * q->tail;
    memset(sq, 0, 64u);
    sq[0] = opcode | (cid << 16);
    sq[1] = ns;
    sq[6] = (uint32_t)prp;
    sq[7] = (uint32_t)(prp >> 32);
    sq[10] = a;
    sq[11] = b;
    sq[12] = c;
    q->tail = (q->tail + 1u) % NVME_QUEUE_DEPTH;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    wr(nv, 0x1000u + 2u * id * nv->step, q->tail);

    volatile uint32_t *cq = q->completion + 4u * q->head;
    uint64_t start = nv->ops.ticks(nv->ops.context);
    uint64_t limit = (nv->ops.hz / 1000u) * nv->timeout_ms;
    if (!limit) { limit = 1000000u; }
    for (unsigned spins = 0;; ++spins) {
        if (((cq[3] >> 16) & 1u) == q->phase) { break; }
        if (rd(nv, 0x1c) & 2u) {
            nv->ready = false;
            return BLOCK_IO;
        }
        if (spins >= 10000000u || nv->ops.ticks(nv->ops.context) - start >= limit) {
            nv->ready = false;
            return BLOCK_TIMEOUT;
        }
        if (id == 1u && nv->ops.wait_completion) { nv->ops.wait_completion(cq + 3, q->phase, start + limit); }
    }
#ifdef __aarch64__
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
    uint32_t status = cq[3], info = cq[2];
    q->head = (q->head + 1u) % NVME_QUEUE_DEPTH;
    if (!q->head) { q->phase ^= 1u; }
    wr(nv, 0x1000u + (2u * id + 1u) * nv->step, q->head);
    if ((status & 0xffffu) != cid || (info >> 16) != id || (info & 0xffffu) != q->tail) {
        nv->ready = false;
        return BLOCK_IO;
    }
    return (status & 0x0ffe0000u) ? BLOCK_IO : BLOCK_OK;
}

bool nvme_core_init_namespace(struct nvme_controller *nv, const struct nvme_io_ops *ops, uint32_t requested)
{
    if (!nv || !ops || !ops->read32 || !ops->write32 || !ops->ticks || !ops->hz || !ops->phys_base || !ops->dma_base ||
        requested == UINT32_MAX) {
        return false;
    }
    *nv = (struct nvme_controller){.ops = *ops};

    uint32_t cap = rd(nv, 0), high = rd(nv, 4);
    nv->timeout_ms = ((cap >> 24) + 1u) * 500u;
    if (nv->timeout_ms > 5000u) { nv->timeout_ms = 5000u; }
    nv->step = 4u << (high & 15u);
    if ((rd(nv, 0x14) & 1u) || !wait_ready(nv, false)) { return false; }
    if ((cap & 65535u) < NVME_QUEUE_DEPTH - 1u || !(high & 32u) || (high & 0xf0000u) || nv->step > 1024u) {
        return false;
    }

    memset(ops->phys_base, 0, NVME_DMA_PAGES * 4096u);
    unsigned char *phys = ops->phys_base;
    for (unsigned i = 0; i < 2u; ++i) {
        nv->queues[i] = (struct nvme_queue){
            (uint32_t *)(phys + 2u * i * 4096u), (volatile uint32_t *)(phys + (2u * i + 1u) * 4096u), 0, 0, 1};
    }
    wr(nv, 0x24, (NVME_QUEUE_DEPTH - 1u) << 16 | (NVME_QUEUE_DEPTH - 1u));
    wr64(nv, 0x28, ops->dma_base);
    wr64(nv, 0x30, ops->dma_base + 4096u);
    wr(nv, 0x14, 1u | (6u << 16) | (4u << 20));
    if (!wait_ready(nv, true) || nvme_core_submit(nv, 0, 6, 0, bounce_dma(nv), 1, 0, 0) != BLOCK_OK) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    const unsigned char *data = bounce_ptr(nv);
    if (!data[0] && !data[1]) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    for (unsigned i = 0; i < 20; ++i) {
        unsigned char ch = data[4 + i];
        nv->serial[i] = (ch >= 32 && ch < 127) ? (char)ch : ' ';
    }
    memcpy(nv->serial_raw, data + 4, sizeof(nv->serial_raw));
    nv->serial[20] = 0;
    nv->deallocate = (data[520] & 4u) != 0; /* Identify Controller ONCS: Dataset Management. */
    if (nvme_core_submit(nv, 0, 6, 0, bounce_dma(nv), 2, 0, 0) != BLOCK_OK) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    for (unsigned i = 0; i < 1024; ++i) {
        uint32_t id;
        memcpy(&id, data + 4 * i, sizeof(id));
        if (!id || (!requested || id == requested)) {
            nv->namespace_id = id;
            break;
        }
    }
    if (!nv->namespace_id || nvme_core_submit(nv, 0, 6, nv->namespace_id, bounce_dma(nv), 0, 0, 0) != BLOCK_OK) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    memcpy(&nv->sectors, data, sizeof(nv->sectors));
    unsigned format = data[26] & 15u;
    const unsigned char *lba = data + 128 + 4u * format;
    memcpy(nv->nguid, data + 104, sizeof(nv->nguid));
    memcpy(nv->eui64, data + 120, sizeof(nv->eui64));
    if (!nv->sectors || format > data[25] || (data[26] & 0x70u) || lba[0] || lba[1] || lba[2] < 9u || lba[2] > 12u) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    nv->sectors_per_lba = 1u << (lba[2] - 9u);
    if (nv->sectors > UINT64_MAX / nv->sectors_per_lba) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    nv->sectors *= nv->sectors_per_lba;
    if (nvme_core_submit(
            nv, 0, 5, 0, ops->dma_base + 3u * 4096u, (NVME_QUEUE_DEPTH - 1u) << 16 | 1u, 1u | (ops->msix_irq ? 2u : 0u),
            0) != BLOCK_OK ||
        nvme_core_submit(
            nv, 0, 1, 0, ops->dma_base + 2u * 4096u, (NVME_QUEUE_DEPTH - 1u) << 16 | 1u, (1u << 16) | 1u, 0) !=
            BLOCK_OK) {
        (void)nvme_core_shutdown(nv);
        return false;
    }
    nv->ready = true;
    return true;
}

bool nvme_core_init(struct nvme_controller *nv, const struct nvme_io_ops *ops)
{ return nvme_core_init_namespace(nv, ops, 0); }

static bool same_id(const unsigned char *a, const unsigned char *b, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

bool nvme_core_shutdown(struct nvme_controller *nv)
{
    if (!nv) { return false; }
    nv->ready = false;
    if (!nv->ops.read32 || !nv->ops.write32 || !nv->ops.ticks || !nv->ops.hz) { return true; }
    wr(nv, 0x14, 0);
    return wait_ready(nv, false);
}

bool nvme_core_recover(struct nvme_controller *nv)
{
    if (!nv || !nv->sectors || !nv->namespace_id) { return false; }
    struct nvme_controller previous = *nv;
    if (!nvme_core_shutdown(nv)) { return false; }
    bool initialized = nvme_core_init_namespace(nv, &previous.ops, previous.namespace_id);
    if (!initialized || nv->namespace_id != previous.namespace_id || nv->sectors != previous.sectors ||
        nv->sectors_per_lba != previous.sectors_per_lba ||
        !same_id(nv->serial_raw, previous.serial_raw, sizeof(nv->serial_raw)) ||
        !same_id(nv->nguid, previous.nguid, sizeof(nv->nguid)) ||
        !same_id(nv->eui64, previous.eui64, sizeof(nv->eui64))) {
        (void)nvme_core_shutdown(nv);
        previous.ready = false;
        *nv = previous;
        return false;
    }
    return true;
}

enum block_result nvme_core_io(struct nvme_controller *nv, uint64_t sector, void *data, bool write)
{
    if (!nv || !nv->ready) { return BLOCK_NOT_READY; }
    if (!data || sector >= nv->sectors) { return data ? BLOCK_RANGE : BLOCK_ARGUMENT; }
    uint64_t lba = sector / nv->sectors_per_lba;
    unsigned offset = (unsigned)(sector % nv->sectors_per_lba) * 512u;
    unsigned char *bounce = bounce_ptr(nv);
    enum block_result status = BLOCK_OK;
    if (!write || nv->sectors_per_lba > 1u) {
        status = nvme_core_submit(nv, 1, 2, nv->namespace_id, bounce_dma(nv), (uint32_t)lba, (uint32_t)(lba >> 32), 0);
    }
    if (status != BLOCK_OK) { return status; }
    if (!write) {
        memcpy(data, bounce + offset, 512u);
        return BLOCK_OK;
    }
    memcpy(bounce + offset, data, 512u);
    return nvme_core_submit(nv, 1, 1, nv->namespace_id, bounce_dma(nv), (uint32_t)lba, (uint32_t)(lba >> 32), 0);
}

enum block_result nvme_core_flush(struct nvme_controller *nv)
{
    if (!nv || !nv->ready) { return BLOCK_NOT_READY; }
    return nvme_core_submit(nv, 1, 0, nv->namespace_id, 0, 0, 0, 0);
}

static enum block_result block_read_cb(void *context, uint64_t lba, unsigned char *sector)
{
    struct nvme_controller *nv = context;
    if (nv->fail_next_read) {
        nv->fail_next_read = false;
        return BLOCK_IO;
    }
    return nvme_core_io(nv, lba, sector, false);
}

static enum block_result block_write_cb(void *context, uint64_t lba, const unsigned char *sector)
{ return nvme_core_io(context, lba, (void *)sector, true); }

static enum block_result block_flush_cb(void *context) { return nvme_core_flush(context); }
static enum block_result block_discard_cb(void *context, uint64_t sector, unsigned sectors)
{
    struct nvme_controller *nv = context;
    if (!nv->ready) { return BLOCK_NOT_READY; }
    unsigned unit = nv->sectors_per_lba;
    if (!nv->deallocate || !unit || sector % unit || sectors % unit) { return BLOCK_UNSUPPORTED; }
    if (!sectors || sector >= nv->sectors || sectors > nv->sectors - sector) { return BLOCK_RANGE; }
    uint32_t range[4] = {0, sectors / unit, (uint32_t)(sector / unit), (uint32_t)((sector / unit) >> 32)};
    memcpy(bounce_ptr(nv), range, sizeof(range));
    return nvme_core_submit(nv, 1, 9, nv->namespace_id, bounce_dma(nv), 0, 4, 0);
}

static enum block_result
block_batch(struct nvme_controller *nv, uint64_t sector, void *data, unsigned count, bool write)
{
    if (!nv->ready) { return BLOCK_NOT_READY; }
    if (!count || sector >= nv->sectors || count > nv->sectors - sector) { return BLOCK_RANGE; }
    unsigned unit = nv->sectors_per_lba;
    unsigned char *bytes = data, *bounce = bounce_ptr(nv);
    while (count) {
        unsigned batch = 8;
        if (count < batch) { batch = count; }
        batch -= batch % unit;
        if (sector % unit || !batch) {
            enum block_result r = nvme_core_io(nv, sector++, bytes, write);
            if (r != BLOCK_OK) { return r; }
            bytes += 512;
            --count;
            continue;
        }
        uint64_t lba = sector / unit;
        if (write) { memcpy(bounce, bytes, batch * 512u); }
        enum block_result r = nvme_core_submit(
            nv, 1, write ? 1 : 2, nv->namespace_id, bounce_dma(nv), (uint32_t)lba, (uint32_t)(lba >> 32),
            batch / unit - 1);
        if (r != BLOCK_OK) { return r; }
        if (!write) { memcpy(bytes, bounce, batch * 512u); }
        sector += batch;
        bytes += batch * 512u;
        count -= batch;
    }
    return BLOCK_OK;
}

static enum block_result block_read_batch_cb(void *context, uint64_t sector, unsigned char *data, unsigned count)
{
    struct nvme_controller *nv = context;
    if (nv->fail_next_read) {
        nv->fail_next_read = false;
        return BLOCK_IO;
    }
    return block_batch(nv, sector, data, count, false);
}
static enum block_result block_write_batch_cb(void *context, uint64_t sector, const unsigned char *data, unsigned count)
{ return block_batch(context, sector, (void *)data, count, true); }

static enum block_result block_check_cb(void *context)
{
    struct nvme_controller *nv = context;
    return nv->ready && (rd(nv, 0x1c) & 3) == 1 ? BLOCK_OK : BLOCK_NOT_READY;
}

void nvme_core_block_device(struct nvme_controller *nv, const char *name, bool writable, struct block_device *out)
{
    if (!nv || !out) { return; }
    *out = (struct block_device){
        .name = name,
        .sectors = nv->sectors,
        .capacity_known = true,
        .context = nv,
        .read = block_read_cb,
        .write = writable ? block_write_cb : NULL,
        .flush = writable ? block_flush_cb : NULL,
        .check_media = block_check_cb,
        .discard = writable && nv->deallocate ? block_discard_cb : NULL,
        .read_batch = block_read_batch_cb,
        .write_batch = writable ? block_write_batch_cb : NULL,
        .batch_sectors = 8};
}
