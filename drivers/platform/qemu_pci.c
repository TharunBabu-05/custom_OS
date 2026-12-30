#include "qemu_pci.h"
#include "pci_ecam.h"
#include "console.h"
#include "dt_property.h"
#include "irq.h"
#include "mmu.h"
#include "qemu_peripherals.h"
#include "resources.h"

static struct pci_ecam_roots hosts;
static unsigned users;
static uintptr_t firmware_tree;
unsigned qemu_pci_users(void) { return users; }
static const struct pci_ecam *root_for(uintptr_t config)
{
    for (size_t i = 0; i < hosts.count; ++i) {
        if (pci_ecam_requester(&hosts.root[i], config) <= UINT16_MAX) { return &hosts.root[i]; }
    }
    return NULL;
}
unsigned qemu_pci_requester(uintptr_t config)
{
    const struct pci_ecam *host = root_for(config);
    return host && !host->segment ? pci_ecam_requester(host, config) : UINT16_MAX + 1u;
}

static bool discover_hosts(uintptr_t dtb)
{
    struct pci_ecam_roots found;
    if (!pci_ecam_roots_dt(dtb, &found)) { return false; }
    for (size_t i = 0; i < found.count; ++i) {
        const struct pci_ecam *root = &found.root[i];
        if (!mmu_device_mapped(root->base, ((size_t)root->last - root->first + 1) << 20)) { return false; }
    }
    hosts = found;
    firmware_tree = dtb;
    return true;
}

struct search {
    uintptr_t address;
    uint32_t key;
    unsigned index;
    bool by_id;
};
static bool scan_find(const struct pci_function *fn, void *context)
{
    struct search *search = context;
    uint32_t value = search->by_id ? (uint32_t)fn->id << 16 | fn->vendor : fn->class_code;
    if (!search->address && value == search->key && !search->index--) { search->address = fn->config; }
    return true;
}
static bool find(uintptr_t dtb, uint32_t key, bool by_id, unsigned index, uintptr_t *config)
{
    struct search search = {.key = key, .index = index, .by_id = by_id};
    if (!config || !discover_hosts(dtb)) { return false; }
    for (size_t i = 0; i < hosts.count && !search.address; ++i) {
        if (!pci_ecam_walk(&hosts.root[i], true, scan_find, &search)) { return false; }
    }
    if (!search.address) { return false; }
    *config = search.address;
    return true;
}
bool qemu_pci_find(uintptr_t dtb, uint32_t class_code, uintptr_t *config)
{ return find(dtb, class_code, false, 0, config); }
bool qemu_pci_find_nth(uintptr_t dtb, uint32_t class_code, unsigned index, uintptr_t *config)
{ return find(dtb, class_code, false, index, config); }
bool qemu_pci_find_id(uintptr_t dtb, uint32_t id, uintptr_t *config) { return find(dtb, id, true, 0, config); }

static unsigned
claim_bar(const struct pci_ecam *host, const char *owner, uintptr_t config, bool high, size_t aperture, uintptr_t *mmio)
{
    uint64_t base, bytes;
    if (!pci_ecam_window(host, config, high, &base, &bytes) || aperture > bytes || base > UINT64_MAX - (aperture - 1) ||
        !mmu_device_mapped(base, bytes)) {
        return 0;
    }
    uint64_t limit = base + bytes;
    for (uint64_t at = (base + aperture - 1) & ~(aperture - 1); at < limit && aperture <= limit - at; at += aperture) {
        const struct resource_range ranges[] = {{RESOURCE_MMIO, 0, config, 4096}, {RESOURCE_MMIO, 0, at, aperture}};
        unsigned ticket = resource_acquire(owner, ranges, 2);
        if (ticket) {
            *mmio = (uintptr_t)at;
            return ticket;
        }
    }
    return 0;
}

bool qemu_pci_open_bar(
    struct qemu_pci *pci, const char *owner, uintptr_t config, uintptr_t mmio, size_t aperture, unsigned index)
{
    if (pci->ticket || !config || !aperture || (aperture & (aperture - 1)) || (mmio & (aperture - 1))) { return false; }
    uint16_t old = (uint16_t)pci_config_read(config, 4);
    struct pci_bar bar;
    if (!pci_probe_bar(config, index, &bar) || bar.io || bar.size > aperture) { return false; }
    unsigned ticket = 0;
    if (mmio) {
        if ((!bar.wide && mmio > UINT32_MAX) || !mmu_device_mapped(mmio, aperture)) { return false; }
        const struct resource_range ranges[] = {{RESOURCE_MMIO, 0, config, 4096}, {RESOURCE_MMIO, 0, mmio, aperture}};
        ticket = resource_acquire(owner, ranges, 2);
    } else {
        const struct pci_ecam *host = root_for(config);
        if (!host) { return false; }
        if (bar.wide) { ticket = claim_bar(host, owner, config, true, aperture, &mmio); }
        if (!ticket) { ticket = claim_bar(host, owner, config, false, aperture, &mmio); }
    }
    if (!ticket) { return false; }
    *pci = (struct qemu_pci){
        .config = config,
        .mmio = mmio,
        .ticket = ticket,
        .bar_index = index,
        .bar = bar.low,
        .high = bar.high,
        .command = old,
        .wide = bar.wide,
        .bar_size = (size_t)bar.size};
    ++users;
    unsigned reg = 0x10 + index * 4;
    if (bar.wide) { pci_config_write(config, reg + 4, (uint32_t)((uint64_t)mmio >> 32)); }
    pci_config_write(config, reg, (uint32_t)mmio | (bar.low & 15u));
    pci_config_write16(config, 4, old | 6 | 0x400);
    if ((pci_config_read(config, reg) & ~15u) == (uint32_t)mmio &&
        (!bar.wide || pci_config_read(config, reg + 4) == (uint32_t)((uint64_t)mmio >> 32)) &&
        (pci_config_read(config, 4) & 0x406) == 0x406) {
        return true;
    }
    (void)qemu_pci_close(pci);
    return false;
}

bool qemu_pci_removed(const struct qemu_pci *pci)
{ return pci->ticket && pci_config_read(pci->config, 0) == UINT32_MAX; }

bool qemu_pci_forget(struct qemu_pci *pci)
{
    if (!pci->ticket) { return true; }
    if (!qemu_pci_removed(pci) || !resource_release(pci->ticket)) { return false; }
    *pci = (struct qemu_pci){0};
    --users;
    return true;
}
bool qemu_pci_open(struct qemu_pci *pci, const char *owner, uintptr_t config, uintptr_t mmio, size_t aperture)
{ return qemu_pci_open_bar(pci, owner, config, mmio, aperture, 0); }

bool qemu_pci_close(struct qemu_pci *pci)
{
    if (!pci->ticket) { return true; }
    unsigned reg = 0x10 + pci->bar_index * 4;
    pci_config_write16(pci->config, 4, pci->command & ~6u);
    pci_config_write(pci->config, reg, pci->bar);
    if (pci->wide) { pci_config_write(pci->config, reg + 4, pci->high); }
    pci_config_write16(pci->config, 4, pci->command);
    if (pci_config_read(pci->config, reg) != pci->bar ||
        (pci->wide && pci_config_read(pci->config, reg + 4) != pci->high) ||
        (uint16_t)pci_config_read(pci->config, 4) != pci->command || !resource_release(pci->ticket)) {
        return false;
    }
    *pci = (struct qemu_pci){0};
    --users;
    return true;
}

static unsigned be32(const unsigned char *p)
{ return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3]; }

static uintptr_t v2m_frame(void)
{
    const unsigned char *p;
    uint32_t bytes;
    if (!dt_property((const void *)firmware_tree, 0x200000, "/intc@8000000/v2m@8020000", "reg", &p, &bytes) ||
        bytes != 16 || be32(p) || be32(p + 4) != 0x08020000 || be32(p + 8) || be32(p + 12) != 4096) {
        return 0;
    }
    return 0x08020000;
}

bool qemu_pci_msix_open(
    struct pci_msix *irq, const struct qemu_pci *pci, unsigned vector, const char *cpu, bool (*ack)(void *),
    void *context)
{
    uintptr_t frame = v2m_frame();
    if (!irq || !pci || !frame || !pci->ticket || irq->route.ticket || irq->boot_route.ticket || !ack) { return false; }
    unsigned cap = pci_find_capability(pci->config, 0x11);
    if (!cap || cap > 0xf4) { return false; }
    uint16_t control = (uint16_t)(pci_config_read(pci->config, cap) >> 16);
    uint32_t table = pci_config_read(pci->config, cap + 4);
    size_t offset = (table & ~7u) + (size_t)vector * 16;
    if ((control & 0x8000) || vector > (control & 2047) || (table & 7) != pci->bar_index || offset >= pci->bar_size ||
        pci->bar_size - offset < 16) {
        return false;
    }
    uint32_t range = pci_config_read(frame, 8);
    unsigned first = (range >> 16) & 1023, count = range & 1023;
    if (first < 32 || !count || count > 1020 - first) { return false; }
    irq->config = pci->config;
    irq->cap = (uint16_t)cap;
    irq->table = pci->mmio + offset;
    irq->control = control;
    for (unsigned i = 0; i < 4; ++i) { irq->saved[i] = pci_config_read(irq->table, i * 4); }
    for (unsigned id = first; id < first + count; ++id) {
        bool opened = cpu ? irq_worker_open(&irq->route, "qemu-msix", id, cpu, true, ack, context)
                          : irq_peripheral_open(&irq->boot_route, "qemu-msix", id, true, ack, NULL, context);
        if (!opened) {
            if (irq->route.ticket || irq->boot_route.ticket) { return false; }
            continue;
        }
        irq->irq = (uint16_t)id;
        pci_config_write16(irq->config, cap + 2, control | 0xc000);
        pci_config_write(irq->table, 12, 1);
        pci_config_write(irq->table, 0, (uint32_t)frame + 0x40);
        pci_config_write(irq->table, 4, 0);
        pci_config_write(irq->table, 8, id);
        pci_config_write(irq->table, 12, 0);
        pci_config_write16(irq->config, cap + 2, (control | 0x8000) & ~0x4000);
        return (pci_config_read(irq->config, cap) & 0xc0000000) == 0x80000000;
    }
    return false;
}
bool qemu_pci_msix_close(struct pci_msix *irq, bool source_quiesced)
{
    if (!irq->route.ticket && !irq->boot_route.ticket) { return true; }
    pci_config_write16(irq->config, irq->cap + 2, irq->control | 0x4000);
    pci_config_write(irq->table, 12, 1);
    if (!irq_worker_close(&irq->route, source_quiesced) || !irq_peripheral_close(&irq->boot_route, source_quiesced)) {
        return false;
    }
    for (unsigned i = 0; i < 4; ++i) { pci_config_write(irq->table, i * 4, irq->saved[i]); }
    pci_config_write16(irq->config, irq->cap + 2, irq->control);
    *irq = (struct pci_msix){0};
    return true;
}
bool qemu_pci_msix_forget(struct pci_msix *irq)
{
    if (!irq->route.ticket && !irq->boot_route.ticket) { return true; }
    if (!irq_worker_close(&irq->route, true) || !irq_peripheral_close(&irq->boot_route, true)) { return false; }
    *irq = (struct pci_msix){0};
    return true;
}
static bool report(const struct pci_function *fn, void *probe)
{
    console_write("PCI segment=");
    console_u64(fn->segment);
    console_write(" requester=");
    console_hex(fn->requester);
    console_write(" vendor=");
    console_hex(fn->vendor);
    console_write(" device=");
    console_hex(fn->id);
    console_write(" class=");
    console_hex(fn->class_code);
    console_write(" msix_cap=");
    console_hex(pci_find_capability(fn->config, 0x11));
    console_write("\n");
    if (probe) {
        for (unsigned i = 0; i < (fn->header == 0 ? 6u : 2u); ++i) {
            struct pci_bar bar;
            if (!pci_probe_bar(fn->config, i, &bar)) { continue; }
            console_write(" BAR ");
            console_u64(i);
            console_write(" size=");
            console_hex(bar.size);
            console_write(" address=");
            console_hex(bar.address);
            console_write(bar.io ? " io\n" : bar.wide ? " memory64\n" : " memory32\n");
            if (bar.wide) { ++i; }
        }
    }
    return true;
}
bool qemu_pci_command(const char *line, uintptr_t dtb)
{
    bool probe = qemu_command_is(line, "pciscan bars");
    if (!probe && !qemu_command_is(line, "pciscan")) { return false; }
    bool ok = mmu_ensure_enabled() && discover_hosts(dtb);
    for (size_t i = 0; ok && i < hosts.count; ++i) {
        ok = pci_ecam_walk(&hosts.root[i], true, report, probe ? &hosts.root[i] : NULL);
    }
    if (!ok) {
        console_write("PCI ECAM unavailable.\n");
    } else {
        console_write("PCI ECAM scan complete.\n");
    }
    return true;
}
