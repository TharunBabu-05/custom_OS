#include "virtio_mmio.h"
#include "qemu_pci.h"
#include "pci_ecam.h"
#include "smmuv3.h"
#include "console.h"
#include "crypto.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "qemu_peripherals.h"

struct region {
    uint32_t offset, length, multiplier;
    unsigned bar;
};
struct endpoint {
    struct qemu_pci pci;
    struct smmu_domain domain;
    struct virtio_queue *queue;
    uintptr_t common, notify;
    unsigned ticket, pages;
};
static struct endpoint rng;

static uint8_t reg8(unsigned offset) { return *(volatile uint8_t *)(rng.common + offset); }
static uint16_t reg16(unsigned offset) { return *(volatile uint16_t *)(rng.common + offset); }
static uint32_t reg32(unsigned offset) { return pci_config_read(rng.common, offset); }
static void set8(unsigned offset, uint8_t value)
{
    *(volatile uint8_t *)(rng.common + offset) = value;
    virtio_barrier();
}
static void set16(unsigned offset, uint16_t value) { pci_config_write16(rng.common, offset, value); }
static void set32(unsigned offset, uint32_t value) { pci_config_write(rng.common, offset, value); }
static void address(unsigned offset, const volatile void *pointer)
{
    uintptr_t value = (uintptr_t)pointer;
    set32(offset, (uint32_t)value);
    set32(offset + 4, (uint32_t)(value >> 32));
}

static bool caps(uintptr_t config, struct region *common, struct region *notify)
{
    uint64_t seen = 0;
    unsigned offset = pci_config_read(config, 0x34) & 255;
    while (offset) {
        if (offset < 0x40 || offset > 0xfc || (offset & 3) || (seen & (1ULL << (offset / 4)))) { return false; }
        seen |= 1ULL << (offset / 4);
        uint32_t header = pci_config_read(config, offset);
        if ((header & 255) == 9) {
            unsigned length = header >> 16 & 255, type = header >> 24;
            if (length < 16 || length > 256 - offset) { return false; }
            struct region *r = type == 1 ? common : type == 2 ? notify : NULL;
            if (r) {
                if (r->length || (type == 2 && length < 20)) { return false; }
                r->bar = pci_config_read(config, offset + 4) & 255;
                r->offset = pci_config_read(config, offset + 8);
                r->length = pci_config_read(config, offset + 12);
                if (type == 2) { r->multiplier = pci_config_read(config, offset + 16); }
            }
        }
        offset = header >> 8 & 255;
    }
    return common->length >= 56 && notify->length >= 2 && common->bar == notify->bar && !(common->offset & 3) &&
        !(notify->offset & 1);
}

static bool reset(void)
{
    if (!rng.common) { return true; }
    set8(20, 0);
    uint64_t start = timer_ticks(), limit = timer_frequency() / 5;
    do {
        if (!reg8(20)) { return true; }
    } while (timer_ticks() - start < limit);
    return false;
}

static bool close_rng(void)
{
    if (!reset() || !smmu_unbind(&rng.domain) || !qemu_pci_close(&rng.pci)) { return false; }
    if (rng.ticket && !resource_release(rng.ticket)) { return false; }
    if (rng.queue && !page_free_run((uintptr_t)rng.queue, rng.pages)) { return false; }
    rng = (struct endpoint){0};
    return true;
}

static bool start(uintptr_t dtb)
{
    uintptr_t config;
    struct region c = {0}, n = {0};
    struct pci_bar bar;
    if (rng.pci.ticket || !mmu_ensure_enabled() || !timer_frequency() || !qemu_pci_find_id(dtb, 0x10441af4, &config) ||
        !caps(config, &c, &n) || !pci_probe_bar(config, c.bar, &bar) || bar.size < 4096 || bar.size > 0x100000 ||
        c.offset > bar.size || n.offset > bar.size || c.length > bar.size - c.offset ||
        n.length > bar.size - n.offset ||
        !qemu_pci_open_bar(&rng.pci, "virtio-pci-rng", config, 0, (size_t)bar.size, c.bar)) {
        return false;
    }
    rng.common = rng.pci.mmio + c.offset;
    if (!reset()) { return false; }
    rng.pages = (sizeof(*rng.queue) + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t physical;
    if (!page_pool_alloc(PAGE_POOL_DMA, rng.pages, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical)) {
        return false;
    }
    rng.queue = (void *)(uintptr_t)physical;
    size_t bytes = rng.pages * PAGE_SIZE;
    struct resource_range dma = {RESOURCE_DMA_MEMORY, 0, physical, bytes};
    if (!mmu_dma_buffer(physical, bytes) || !(rng.ticket = resource_acquire("virtio-pci-rng-dma", &dma, 1)) ||
        !smmu_bind(&rng.domain, qemu_pci_requester(config), physical, bytes)) {
        return false;
    }
    crypto_wipe(rng.queue, bytes);
    set8(20, 3);
    set32(0, 1);
    unsigned required = smmu_enabled() ? 3 : 1; /* VERSION_1 and, with translation, ACCESS_PLATFORM. */
    if ((reg32(4) & required) != required) { return false; }
    set32(8, 0);
    set32(12, 0);
    set32(8, 1);
    set32(12, required);
    set8(20, 11);
    if (!(reg8(20) & 8)) { return false; }
    set16(22, 0);
    if (reg16(24) < VIRTIO_QUEUE_SIZE || reg16(28)) { return false; }
    uint64_t doorbell = (uint64_t)reg16(30) * n.multiplier;
    if (doorbell > n.length - 2 || (doorbell & 1)) { return false; }
    rng.notify = rng.pci.mmio + n.offset + doorbell;
    rng.queue->available.flags = 1;
    set16(24, VIRTIO_QUEUE_SIZE);
    address(32, rng.queue->descriptors);
    address(40, &rng.queue->available);
    address(48, &rng.queue->used);
    set16(28, 1);
    set8(20, 15);
    return true;
}

static bool sample(uint16_t *index, unsigned char out[32])
{
    struct virtio_mmio rings = {.queues = rng.queue};
    for (unsigned copied = 0; copied < 32;) {
        virtio_mmio_submit(&rings, 0, 0, 32 - copied, true);
        pci_config_write16(rng.notify, 0, 0);
        uint64_t start = timer_ticks(), limit = timer_frequency() / 2;
        unsigned length;
        int ret;
        do {
            ret = virtio_queue_pop(rng.queue, index, &length);
        } while (ret == -1 && timer_ticks() - start < limit);
        if (ret != 0 || !length || length > 32 - copied) { return false; }
        for (unsigned i = 0; i < length; ++i) { out[copied + i] = rng.queue->buffers[0][i]; }
        copied += length;
    }
    return true;
}

bool virtio_pci_rng_command(const char *line, uintptr_t dtb)
{
    if (!qemu_command_is(line, "rngpcitest")) { return false; }
    unsigned char first[32], second[32];
    uint16_t position = 0;
    bool ok = start(dtb) && sample(&position, first) && sample(&position, second) &&
        !crypto_equal(first, second, sizeof(first));
    bool closed = close_rng();
    crypto_wipe(first, sizeof(first));
    crypto_wipe(second, sizeof(second));
    console_write(
        ok && closed ? "PASS: PCI VirtIO RNG DMA and cleanup.\n" : "PCI VirtIO RNG unavailable or transfer failed.\n");
    return true;
}
