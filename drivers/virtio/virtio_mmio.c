#include "virtio_mmio.h"
#include "crypto.h"
#include "cpu.h"
#include "memory.h"
#include "platform_boot.h"
#include "mmu.h"
#include "resources.h"

#if defined(__riscv)
#define VIRTIO_MMIO_BASE 0x10001000UL
enum { MMIO_STRIDE = 4096, MMIO_SLOTS = 8 };
void virtio_barrier(void) { __asm__ volatile("fence iorw,iorw" ::: "memory"); }
#else
#define VIRTIO_MMIO_BASE 0x0a000000UL
enum { MMIO_STRIDE = 512, MMIO_SLOTS = 32 };
void virtio_barrier(void) { __asm__ volatile("dmb sy" ::: "memory"); }
#endif
uint32_t virtio_mmio_read(uintptr_t base, unsigned off)
{
    uint32_t result = *(volatile uint32_t *)(base + off);
    virtio_barrier();
    return result;
}
void virtio_mmio_write(uintptr_t base, unsigned off, uint32_t value)
{
    virtio_barrier();
    *(volatile uint32_t *)(base + off) = value;
}
void virtio_mmio_inventory(void (*emit)(const char *))
{
    for (unsigned i = 0; i < MMIO_SLOTS; ++i) {
        uintptr_t base = VIRTIO_MMIO_BASE + i * MMIO_STRIDE;
        if (virtio_mmio_read(base, VMMIO_MAGIC) != 0x74726976) { continue; }
        unsigned id = virtio_mmio_read(base, VMMIO_DEVICE);
        if (!id) { continue; }
        unsigned status = virtio_mmio_read(base, VMMIO_STATUS);
        const char *driver = NULL;
        if (virtio_mmio_read(base, VMMIO_VERSION) == 2 && (status & 4) && !(status & 0xc0)) {
            switch (id) {
                case 1: driver = "virtio-net"; break;
                case 2: driver = "virtio-blk"; break;
                case 4: driver = "virtio-rng"; break;
                case 5: driver = "virtio-balloon"; break;
                case 16: driver = "virtio-gpu"; break;
                case 18: driver = "virtio-input"; break;
                case 25: driver = "virtio-snd"; break;
            }
        }
        platform_device_report(emit, "virtio-mmio", base, virtio_mmio_read(base, 12), id, driver);
    }
}

static void store_address(uintptr_t base, unsigned off, const void *address)
{
    uintptr_t a = (uintptr_t)address;
    virtio_mmio_write(base, off, (uint32_t)a);
    virtio_mmio_write(base, off + 4, (uint32_t)(a >> 32));
}
void virtio_mmio_interrupts(struct virtio_mmio *t, unsigned queue, bool enabled)
{
    /* VIRTQ_AVAIL_F_NO_INTERRUPT: queues start with device interrupts off. */
    t->queues[queue].available.flags = enabled ? 0 : 1;
    virtio_barrier();
}
unsigned virtio_mmio_intid(const struct virtio_mmio *t)
{
#if defined(__aarch64__)
    /* QEMU virt wires the transport at VIRTIO_MMIO_BASE + N * MMIO_STRIDE to
     * SPI 16 + N, the same fixed layout this driver probes. */
    if (!t || t->base < VIRTIO_MMIO_BASE || (t->base - VIRTIO_MMIO_BASE) % MMIO_STRIDE) { return 0; }
    uintptr_t slot = (t->base - VIRTIO_MMIO_BASE) / MMIO_STRIDE;
    return slot < MMIO_SLOTS ? 32 + 16 + (unsigned)slot : 0;
#else
    (void)t;
    return 0;
#endif
}
void virtio_mmio_ack(uintptr_t base)
{
    uint32_t irq = virtio_mmio_read(base, VMMIO_IRQ_STATUS);
    if (irq) { virtio_mmio_write(base, VMMIO_IRQ_ACK, irq); }
}
static bool reset(uintptr_t base)
{
    virtio_mmio_write(base, VMMIO_STATUS, 0);
    uint64_t start = timer_ticks(), limit = timer_frequency() / 5;
    do {
        if (!virtio_mmio_read(base, VMMIO_STATUS)) { return true; }
    } while (timer_ticks() - start < limit);
    return false;
}
bool virtio_mmio_release(struct virtio_mmio *t)
{
    if (!t->base) { return true; }
    if (!reset(t->base)) { return false; }
#if !defined(__riscv)
    if (!resource_release(t->ticket)) { return false; }
#endif
    if (!page_free_run((uintptr_t)t->queues, t->pages)) { return false; }
    *t = (struct virtio_mmio){0};
    return true;
}
static bool queue_start(uintptr_t base, unsigned port, struct virtio_queue *q)
{
    virtio_mmio_write(base, VMMIO_QUEUE_SEL, port);
    if (virtio_mmio_read(base, VMMIO_QUEUE_READY) || virtio_mmio_read(base, VMMIO_QUEUE_MAX) < VIRTIO_QUEUE_SIZE) {
        return false;
    }
    q->available.flags = 1;
    virtio_mmio_write(base, VMMIO_QUEUE_NUM, VIRTIO_QUEUE_SIZE);
    store_address(base, VMMIO_DESC_ADDR, q->descriptors);
    store_address(base, VMMIO_AVAIL_ADDR, &q->available);
    store_address(base, VMMIO_USED_ADDR, (const void *)&q->used);
    virtio_mmio_write(base, VMMIO_QUEUE_READY, 1);
    return virtio_mmio_read(base, VMMIO_QUEUE_READY) == 1;
}
bool virtio_mmio_attach_after(
    struct virtio_mmio *t, unsigned device, unsigned queues, uint32_t required, uint32_t optional, const char *owner,
    uintptr_t previous)
{
    if (!queues || queues > 4 || t->base || !timer_frequency()) { return false; }
#if !defined(__riscv)
    if (!mmu_enabled()) { return false; }
#endif
    uintptr_t base = 0;
    for (unsigned i = 0; i < MMIO_SLOTS; ++i) {
        uintptr_t candidate = VIRTIO_MMIO_BASE + i * MMIO_STRIDE;
        if (candidate <= previous) { continue; }
        if (virtio_mmio_read(candidate, VMMIO_MAGIC) == 0x74726976 && virtio_mmio_read(candidate, VMMIO_VERSION) == 2 &&
            virtio_mmio_read(candidate, VMMIO_DEVICE) == device) {
            base = candidate;
            break;
        }
    }
    if (!base) { return false; }
    unsigned pages = (unsigned)((queues * sizeof(struct virtio_queue) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint64_t physical;
#if defined(__riscv)
    (void)owner;
    if (!page_alloc_run(pages, &physical)) { return false; }
    unsigned ticket = 0; /* The RV64 board binds a single owner per MMIO device. */
#else
    if (!page_pool_alloc(PAGE_POOL_DMA, pages, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical)) {
        if (page_pool_range(PAGE_POOL_DMA).size || !page_alloc_run(pages, &physical)) { return false; }
    }
    const struct resource_range ranges[] = {
        {RESOURCE_MMIO, 0, base, 0x200}, {RESOURCE_DMA_MEMORY, 0, physical, pages * PAGE_SIZE}};
    unsigned ticket = mmu_dma_buffer(physical, pages * PAGE_SIZE) ? resource_acquire(owner, ranges, 2) : 0;
    if (!ticket) {
        (void)page_free_run(physical, pages);
        return false;
    }
#endif
    *t = (struct virtio_mmio){.base = base, .queues = (void *)(uintptr_t)physical, .pages = pages, .ticket = ticket};
    crypto_wipe(t->queues, pages * PAGE_SIZE);
    if (!reset(base)) { return false; }
    virtio_mmio_write(base, VMMIO_STATUS, 3);
    virtio_mmio_write(base, VMMIO_FEATURE_SEL, 1);
    bool modern = (virtio_mmio_read(base, VMMIO_FEATURES) & 1) != 0;
    virtio_mmio_write(base, VMMIO_FEATURE_SEL, 0);
    uint32_t offered = virtio_mmio_read(base, VMMIO_FEATURES);
    if (!modern || (offered & required) != required) { goto fail; }
    uint32_t features = required | (offered & optional);
    t->features = features;
    virtio_mmio_write(base, VMMIO_DRIVER_FEATURE_SEL, 0);
    virtio_mmio_write(base, VMMIO_DRIVER_FEATURES, features);
    virtio_mmio_write(base, VMMIO_DRIVER_FEATURE_SEL, 1);
    virtio_mmio_write(base, VMMIO_DRIVER_FEATURES, 1);
    virtio_mmio_write(base, VMMIO_STATUS, 11);
    if (!(virtio_mmio_read(base, VMMIO_STATUS) & 8)) { goto fail; }
    for (unsigned i = 0; i < queues; ++i) {
        if (!queue_start(base, i, &t->queues[i])) { goto fail; }
    }
    virtio_mmio_write(base, VMMIO_STATUS, 15);
    return true;
fail:
    (void)virtio_mmio_release(t);
    return false;
}
bool virtio_mmio_attach(
    struct virtio_mmio *t, unsigned device, unsigned queues, uint32_t required, uint32_t optional, const char *owner)
{ return virtio_mmio_attach_after(t, device, queues, required, optional, owner, 0); }
void virtio_mmio_submit(struct virtio_mmio *t, unsigned port, unsigned id, unsigned length, bool input)
{
    struct virtio_queue *q = &t->queues[port];
    q->descriptors[id] = (struct virtio_descriptor){(uintptr_t)q->buffers[id], length, input ? 2 : 0, 0};
    uint16_t index = q->available.index;
    q->available.ring[index % VIRTIO_QUEUE_SIZE] = (uint16_t)id;
    virtio_barrier();
    q->available.index = (uint16_t)(index + 1);
}
void virtio_mmio_submit_chain(
    struct virtio_mmio *t, unsigned port, unsigned first, const struct virtio_part *parts, unsigned count)
{
    struct virtio_queue *q = &t->queues[port];
    for (unsigned i = 0; i < count; ++i) {
        uint16_t flags = (uint16_t)((parts[i].device_writes ? 2 : 0) | (i + 1 < count ? 1 : 0));
        q->descriptors[first + i] =
            (struct virtio_descriptor){parts[i].address, parts[i].length, flags, (uint16_t)(first + i + 1)};
    }
    uint16_t index = q->available.index;
    q->available.ring[index % VIRTIO_QUEUE_SIZE] = (uint16_t)first;
    virtio_barrier();
    q->available.index = (uint16_t)(index + 1);
}
int virtio_queue_pop(struct virtio_queue *q, uint16_t *index, unsigned *length)
{
    uint16_t delta = (uint16_t)(q->used.index - *index);
    if (!delta) { return -1; }
    virtio_barrier();
    unsigned slot = (*index)++ % VIRTIO_QUEUE_SIZE;
    uint32_t id = q->used.ring[slot].id;
    *length = q->used.ring[slot].length;
    return delta <= VIRTIO_QUEUE_SIZE && id < VIRTIO_QUEUE_SIZE ? (int)id : -2;
}
