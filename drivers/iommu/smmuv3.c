#include "smmuv3.h"
#include "qemu_pci.h"
#include "dt_property.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include <string.h>

/* Arm IHI 0070. The QEMU profile uses a linear STE array, a single
 * Stage-1 context per requester, and non-cacheable 4 KiB tables. */
enum {
    IDR0 = 0,
    IDR1 = 4,
    IDR5 = 0x14,
    CR0 = 0x20,
    CR0_ACK = 0x24,
    CR1 = 0x28,
    CR2 = 0x2c,
    GBPA = 0x44,
    IRQ_CONTROL = 0x50,
    GERROR = 0x60,
    GERROR_ACK = 0x64,
    STREAM_BASE = 0x80,
    STREAM_CONFIG = 0x88,
    COMMAND_BASE = 0x90,
    COMMAND_PROD = 0x98,
    COMMAND_CONS = 0x9c,
    EVENT_BASE = 0xa0,
    EVENT_PROD = 0xa8,
    EVENT_CONS = 0xac,
    CR_ENABLE = 1,
    CR_EVENT = 4,
    CR_COMMAND = 8,
    CONFIG_ALL = 4,
    TLBI_NSNH_ALL = 0x30,
    CMD_SYNC = 0x46,
    CONFIG_STE = 3,
    TLBI_NH_ASID = 0x11,
    Q_SHIFT = 4,
    Q_SIZE = 1 << Q_SHIFT,
    Q_MASK = 2 * Q_SIZE - 1,
    SMMU_PAGES = 2,
    DOMAIN_PAGES = 6
};
#define ADDRESS_MASK 0x0000fffffffff000ULL
#define GBPA_UPDATE (1u << 31)
#define GBPA_ABORT (1u << 20)
static struct {
    uintptr_t base;
    uint64_t stream, queues;
    unsigned stream_pages, sids, ticket, attached, oas;
    unsigned command_tail, event_head;
    uint64_t commands, events;
    bool active, poisoned;
} smmu;

static uint32_t read32(unsigned reg) { return *(volatile uint32_t *)(smmu.base + reg); }
static void write32(unsigned reg, uint32_t value)
{
    *(volatile uint32_t *)(smmu.base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void write64(unsigned reg, uint64_t value)
{
    *(volatile uint64_t *)(smmu.base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static bool wait(unsigned reg, uint32_t mask, uint32_t want)
{
    uint64_t start = timer_ticks(), budget = timer_frequency() / 4 + 1;
    do {
        if ((read32(reg) & mask) == want) { return true; }
    } while (timer_ticks() - start < budget);
    return false;
}
static bool control(uint32_t value)
{
    write32(CR0, value);
    return wait(CR0_ACK, 0x1f, value);
}

static bool post(uint64_t opcode, uint64_t word)
{
    volatile uint64_t *ring = (void *)(uintptr_t)smmu.queues;
    unsigned next = (smmu.command_tail + 1) & Q_MASK;
    if (!wait(COMMAND_CONS, Q_MASK, smmu.command_tail) || (read32(COMMAND_CONS) & 0x7f000000)) { return false; }
    unsigned index = (smmu.command_tail & (Q_SIZE - 1)) * 2;
    ring[index] = opcode;
    ring[index + 1] = word;
    __asm__ volatile("dsb sy" ::: "memory");
    write32(COMMAND_PROD, next);
    smmu.command_tail = next;
    ++smmu.commands;
    return true;
}
static bool sync_commands(void)
{ return post(CMD_SYNC, 0) && wait(COMMAND_CONS, Q_MASK, smmu.command_tail) && !(read32(COMMAND_CONS) & 0x7f000000); }
static bool invalidate(unsigned sid)
{
    bool posted = sid < smmu.sids
        ? post(CONFIG_STE | ((uint64_t)sid << 32), 1) && post(TLBI_NH_ASID | ((uint64_t)sid << 48), 0)
        : post(CONFIG_ALL, 31) && post(TLBI_NSNH_ALL, 0);
    if (posted && sync_commands()) { return true; }
    smmu.poisoned = true;
    return false;
}
static bool identify(uintptr_t dtb)
{
    static const char node[] = "/smmuv3@9050000";
    const unsigned char *p;
    uint32_t n;
    if (!dt_property((const void *)dtb, 0x200000, node, "compatible", &p, &n) || n != 12 ||
        !crypto_equal(p, "arm,smmu-v3", 12) || !dt_property((const void *)dtb, 0x200000, node, "reg", &p, &n) ||
        n != 16 || be32(p) || be32(p + 4) != 0x09050000 || be32(p + 8) || be32(p + 12) != 0x20000 ||
        !dt_property((const void *)dtb, 0x200000, node, "phandle", &p, &n) || n != 4) {
        return false;
    }
    uint32_t phandle = be32(p);
    if (!dt_property((const void *)dtb, 0x200000, "/pcie@10000000", "iommu-map", &p, &n) || n != 16 || be32(p) ||
        be32(p + 4) != phandle || be32(p + 8) || be32(p + 12) != 65536) {
        return false;
    }
    smmu.base = 0x09050000;
    return true;
}
static bool start(uintptr_t dtb)
{
    if (smmu.base || qemu_pci_users() || !mmu_ensure_enabled() || !timer_frequency() || !identify(dtb)) {
        return false;
    }
    uint32_t caps = read32(IDR1), id5 = read32(IDR5);
    unsigned log = caps & 63;
    if (log < 8 || log > 16 || (caps >> 21 & 31) < Q_SHIFT || (caps >> 16 & 31) < Q_SHIFT ||
        (read32(IDR0) & 0x1002) != 0x1002 || !(id5 & 0x10) || (id5 & 7) < 1 || read32(CR0_ACK)) {
        goto fail;
    }
    smmu.oas = id5 & 7;
    if (smmu.oas > 5) { smmu.oas = 5; }
    smmu.sids = 1u << log;
    smmu.stream_pages = smmu.sids * 64 / PAGE_SIZE;
    if (!page_alloc_aligned(smmu.stream_pages, smmu.stream_pages, &smmu.stream) ||
        !mmu_dma_buffer(smmu.stream, smmu.stream_pages * PAGE_SIZE) || !page_alloc_run(SMMU_PAGES, &smmu.queues) ||
        !mmu_dma_buffer(smmu.queues, SMMU_PAGES * PAGE_SIZE)) {
        goto fail;
    }
    const struct resource_range ranges[] = {
        {RESOURCE_MMIO, 0, smmu.base, 0x20000},
        {RESOURCE_DMA_MEMORY, 0, smmu.stream, smmu.stream_pages * PAGE_SIZE},
        {RESOURCE_DMA_MEMORY, 0, smmu.queues, SMMU_PAGES * PAGE_SIZE}};
    smmu.ticket = resource_acquire("qemu-smmuv3", ranges, 3);
    if (!smmu.ticket) { goto fail; }
    memset((void *)(uintptr_t)smmu.stream, 0, smmu.stream_pages * PAGE_SIZE);
    memset((void *)(uintptr_t)smmu.queues, 0, SMMU_PAGES * PAGE_SIZE);
    write32(IRQ_CONTROL, 0);
    write32(GERROR_ACK, read32(GERROR));
    if (!wait(GBPA, GBPA_UPDATE, 0)) { goto fail; }
    uint32_t previous_gbpa = read32(GBPA) & ~GBPA_UPDATE;
    write32(GBPA, GBPA_UPDATE | GBPA_ABORT);
    if (!wait(GBPA, GBPA_UPDATE, 0)) {
        smmu.poisoned = true;
        return false;
    }
    write32(CR1, 0);
    write32(CR2, 2);
    write64(STREAM_BASE, smmu.stream);
    write32(STREAM_CONFIG, log);
    write64(COMMAND_BASE, smmu.queues | Q_SHIFT);
    write32(COMMAND_PROD, 0);
    write32(COMMAND_CONS, 0);
    write64(EVENT_BASE, (smmu.queues + PAGE_SIZE) | Q_SHIFT);
    write32(EVENT_CONS, 0);
    if (!control(CR_COMMAND | CR_EVENT) || !invalidate(smmu.sids) || !control(CR_ENABLE | CR_COMMAND | CR_EVENT)) {
        if (!control(0)) {
            smmu.poisoned = true;
            return false;
        }
        write32(GBPA, GBPA_UPDATE | previous_gbpa);
        if (!wait(GBPA, GBPA_UPDATE, 0) || (read32(GBPA) & GBPA_ABORT) != (previous_gbpa & GBPA_ABORT)) {
            smmu.poisoned = true;
            return false;
        }
        goto fail;
    }
    smmu.active = true;
    return true;
fail:
    if (smmu.ticket) { (void)resource_release(smmu.ticket); }
    if (smmu.queues) { (void)page_free_run(smmu.queues, SMMU_PAGES); }
    if (smmu.stream) { (void)page_free_run(smmu.stream, smmu.stream_pages); }
    memset(&smmu, 0, sizeof(smmu));
    return false;
}
bool smmu_enabled(void) { return smmu.active; }

static bool map_page(uint64_t memory, unsigned *used, uint64_t address)
{
    uint64_t *table = (void *)(uintptr_t)(memory + PAGE_SIZE);
    for (unsigned shift = 30; shift >= 21; shift -= 9) {
        uint64_t *entry = &table[(address >> shift) & 511];
        if (!*entry) {
            if (*used == DOMAIN_PAGES) { return false; }
            *entry = (memory + (uint64_t)(*used)++ * PAGE_SIZE) | 3;
        }
        table = (void *)(uintptr_t)(*entry & ADDRESS_MASK);
    }
    /* EL0-accessible, non-global, AF, XN. STE uses the incoming privilege. */
    uint64_t *entry = &table[(address >> 12) & 511];
    if (*entry) { return false; }
    *entry = address | 3 | (1ULL << 6) | (1ULL << 10) | (1ULL << 11) | (3ULL << 53);
    return true;
}
bool smmu_bind_regions(struct smmu_domain *d, unsigned sid, const struct smmu_region *region, size_t count)
{
    if (!d || d->memory || !region || !count || count > 16) { return false; }
    for (size_t i = 0; i < count; ++i) {
        uint64_t physical = region[i].physical;
        size_t bytes = region[i].bytes;
        if (!bytes || physical % PAGE_SIZE || bytes % PAGE_SIZE || physical >= PMM_ADDRESS_LIMIT ||
            bytes > PMM_ADDRESS_LIMIT - physical || !mmu_dma_buffer(physical, bytes)) {
            return false;
        }
    }
    if (!smmu.active) { return !smmu.poisoned; }
    if (smmu.poisoned || sid >= smmu.sids) { return false; }
    volatile uint64_t *ste = (void *)(uintptr_t)(smmu.stream + sid * 64ULL);
    uint64_t pages = 0;
    if (*ste || !page_alloc_run(DOMAIN_PAGES, &pages)) { return false; }
    if (!mmu_dma_buffer(pages, DOMAIN_PAGES * PAGE_SIZE)) {
        (void)page_free_run(pages, DOMAIN_PAGES);
        return false;
    }
    uint64_t *cd = (void *)(uintptr_t)pages;
    memset(cd, 0, DOMAIN_PAGES * PAGE_SIZE);
    unsigned used = 2;
    for (size_t i = 0; i < count; ++i) {
        for (size_t offset = 0; offset < region[i].bytes; offset += PAGE_SIZE) {
            if (!map_page(pages, &used, region[i].physical + offset)) {
                (void)page_free_run(pages, DOMAIN_PAGES);
                return false;
            }
        }
    }
    /* ASID separation prevents a cached translation from crossing requesters. */
    cd[0] = 25 | (1ULL << 30) | (1ULL << 31) | ((uint64_t)smmu.oas << 32) | (1ULL << 41) | (1ULL << 45) | (1ULL << 46) |
        ((uint64_t)sid << 48);
    cd[1] = pages + PAGE_SIZE;
    cd[3] = 0x44;
    ste[1] = 2;
    __asm__ volatile("dsb sy" ::: "memory");
    ste[0] = pages | (5ULL << 1) | 1;
    *d = (struct smmu_domain){pages, sid};
    ++smmu.attached;
    return invalidate(sid);
}
bool smmu_bind(struct smmu_domain *d, unsigned sid, uint64_t physical, size_t bytes)
{
    const struct smmu_region region = {physical, bytes};
    return smmu_bind_regions(d, sid, &region, 1);
}
bool smmu_unbind(struct smmu_domain *d)
{
    if (!d) { return false; }
    if (!d->memory) { return true; }
    if (smmu.poisoned) { return false; }
    volatile uint64_t *ste = (void *)(uintptr_t)(smmu.stream + d->sid * 64ULL);
    ste[0] = 0;
    if (!invalidate(d->sid) || !page_free_run(d->memory, DOMAIN_PAGES)) { return false; }
    *d = (struct smmu_domain){0};
    --smmu.attached;
    return true;
}
bool smmu_write_fault(unsigned sid, uint64_t address)
{
    if (!smmu.active || smmu.poisoned) { return false; }
    volatile uint64_t *events = (void *)(uintptr_t)(smmu.queues + PAGE_SIZE);
    uint32_t tail = read32(EVENT_PROD), head = read32(EVENT_CONS);
    if ((tail ^ head) & (1u << 31)) { return false; }
    bool found = false;
    while ((tail & Q_MASK) != smmu.event_head) {
        unsigned i = (smmu.event_head & (Q_SIZE - 1)) * 4;
        __asm__ volatile("dmb sy" ::: "memory");
        uint64_t first = events[i], second = events[i + 1], iova = events[i + 2];
        unsigned type = first & 255;
        found |= (unsigned)(first >> 32) == sid && address == iova && !(second & (1ULL << 35)) &&
            (type == 0x10 || type == 0x11 || type == 0x13);
        smmu.event_head = (smmu.event_head + 1) & Q_MASK;
        ++smmu.events;
        write32(EVENT_CONS, smmu.event_head);
    }
    return found;
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool smmu_command(const char *line, uintptr_t dtb)
{
    if (same(line, "smmu on")) {
        console_write(
            start(dtb) ? "SMMUv3 Stage-1 enabled. Unmapped streams are blocked.\n"
                       : "SMMUv3 setup unavailable or unsafe.\n");
        return true;
    }
    if (!same(line, "smmu") && !same(line, "smmu info")) { return false; }
    console_write("SMMUv3 state=");
    console_write(smmu.poisoned ? "failed" : smmu.active ? "on" : "off");
    console_write(" domains=");
    console_u64(smmu.attached);
    console_write(" commands=");
    console_u64(smmu.commands);
    console_write(" events=");
    console_u64(smmu.events);
    console_write(" dma=");
    console_write(smmu.poisoned ? "retained" : smmu.active ? "translated" : "direct");
    console_write("\n");
    return true;
}
