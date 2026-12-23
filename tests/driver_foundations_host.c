#include "device_binding.h"
#include "dma_mapping.h"
#include "pci_ecam.h"
#include "host_assert.h"
#include <stdio.h>
#include <string.h>

struct lifecycle {
    unsigned log[32], count;
    bool probe_fails, stop_fails, surprised;
};
static bool provider_on(void *p)
{
    struct lifecycle *state = p;
    state->log[state->count++] = 1;
    return true;
}
static bool provider_off(void *p, enum device_remove mode)
{
    struct lifecycle *state = p;
    state->log[state->count++] = 4;
    state->surprised = mode == DEVICE_SURPRISE;
    return true;
}
static bool hardware_on(void *p)
{
    struct lifecycle *state = p;
    state->log[state->count++] = 2;
    return !state->probe_fails;
}
static bool hardware_off(void *p, enum device_remove mode)
{
    (void)mode;
    struct lifecycle *state = p;
    state->log[state->count++] = 3;
    return !state->stop_fails;
}
static void lifecycle_test(void)
{
    const struct device_step steps[] = {{provider_on, provider_off}, {hardware_on, hardware_off}};
    struct lifecycle state = {.probe_fails = true};
    struct device_binding binding = {0};
    assert(!device_attach(&binding, steps, 2, &state));
    const unsigned expected[] = {1, 2, 3, 4};
    assert(binding.state == DEVICE_DETACHED && state.count == 4 && !memcmp(state.log, expected, sizeof(expected)));
    state.probe_fails = false;
    assert(device_attach(&binding, steps, 2, &state));
    state.stop_fails = true;
    assert(!device_detach(&binding, DEVICE_SURPRISE) && binding.state == DEVICE_RETAINED && state.count == 7);
    assert(!device_attach(&binding, steps, 2, &state));
    state.stop_fails = false;
    assert(device_detach(&binding, DEVICE_ORDERLY) && state.surprised && state.log[8] == 4);
    assert(device_attach(&binding, steps, 2, &state) && device_detach(&binding, DEVICE_ORDERLY));
}

struct sync_log {
    unsigned device, cpu, barriers;
};
static void cache(void *p, void *buffer, size_t bytes, enum dma_direction direction, bool for_cpu)
{
    struct sync_log *state = p;
    assert(!((uintptr_t)buffer & 63) && bytes == 64 && direction == DMA_BIDIRECTIONAL);
    if (for_cpu) {
        ++state->cpu;
    } else {
        ++state->device;
    }
}
static void barrier(void *p) { ++((struct sync_log *)p)->barriers; }

static void dma_test(void)
{
    _Alignas(64) unsigned char input[64] = {0x12}, output[64] = {0x23}, scratch[128] = {0};
    struct sync_log sync = {0};
    struct dma_policy policy = {
        .window = {0x1000, 0x2000, 0x10000},
        .address_mask = 0xffff,
        .alignment = 64,
        .cache_line = 64,
        .context = &sync,
        .cache_sync = cache,
        .barrier = barrier};
    struct dma_buffer sg[] = {{input, 0x2000, sizeof(input)}, {output + 1, 0x100001, 17}};
    const struct dma_buffer bounce = {scratch, 0x3001, sizeof(scratch)};
    struct dma_mapping map = {0};
    assert(!dma_map_sg(&map, &policy, sg, 2, NULL, DMA_BIDIRECTIONAL) && !sync.device && !map.count);
    output[1] = 0x45;
    assert(dma_map_sg(&map, &policy, sg, 2, &bounce, DMA_BIDIRECTIONAL));
    assert(sync.device == 1 && sync.barriers == 1 && !map.segment[0].bounce && map.segment[0].bus == 0x3000);
    assert(map.segment[1].bounce == scratch + 63 && map.segment[1].bus == 0x4040 && scratch[63] == 0x45);
    memset(scratch + 63, 0x6a, 17);
    assert(!dma_unmap_sg(&map, false, 72) && output[1] == 0x45);
    assert(!dma_unmap_sg(&map, true, 82) && map.count == 2);
    assert(dma_unmap_sg(&map, true, 72) && !map.count && sync.cpu == 1 && sync.barriers == 2);
    assert(output[0] == 0x23 && output[1] == 0x6a && output[8] == 0x6a && output[9] == 0);
    policy.coherent = true;
    assert(dma_map_sg(&map, &policy, sg, 1, NULL, DMA_TO_DEVICE) && dma_unmap_sg(&map, true, 64) && sync.cpu == 1);
    uint64_t addr;
    assert(!dma_bus_address(&policy.window, UINT64_MAX, 2, UINT64_MAX, 1, &addr));
}

static unsigned char config_space[7 * 0x100000];
static uintptr_t address(unsigned bus, unsigned dev)
{
    uintptr_t aligned = ((uintptr_t)config_space + 0xfffff) & ~(uintptr_t)0xfffff;
    return aligned + bus * 0x100000 + dev * 0x8000;
}

static void function(unsigned bus, unsigned dev, uint32_t id, uint32_t class_code, unsigned header)
{
    uintptr_t config = address(bus, dev);
    memset((void *)config, 0, 4096);
    pci_config_write(config, 0, id);
    pci_config_write(config, 8, class_code << 8);
    pci_config_write(config, 12, header << 16);
}

struct discovery {
    unsigned endpoints, segments;
    bool abort;
};
static bool visit(const struct pci_function *fn, void *context)
{
    struct discovery *found = context;
    found->segments |= 1u << fn->segment;
    if (fn->header == 0) {
        ++found->endpoints;
        return !found->abort || fn->requester < 256;
    }
    return true;
}

static void pci_test(void)
{
    memset(config_space, 255, sizeof(config_space));
    function(0, 0, 0x10011234, 0x060400, 1);
    function(0, 1, 0x10021234, 0x020000, 0);
    function(1, 0, 0x10031234, 0x010802, 0);
    function(4, 0, 0x10041234, 0x020000, 0);
    struct pci_ecam root = {.base = address(0, 0), .mmio = 0x10000000, .mmio_bytes = 0x20000000, .last = 3};
    const struct pci_ecam segment = {
        .base = address(4, 0),
        .first = 0x20,
        .last = 0x21,
        .segment = 2,
        .mmio64 = UINT64_C(0x120000000),
        .mmio64_bytes = 0x100000};
    struct pci_ecam_roots roots = {0};
    assert(pci_ecam_add_root(&roots, &root) && pci_ecam_add_root(&roots, &segment));
    assert(!pci_ecam_add_root(&roots, &root) && roots.count == 2);
    struct discovery found = {.abort = true};
    assert(!pci_ecam_walk(&root, true, visit, &found));
    assert(
        found.endpoints == 2 && !pci_config_read(address(0, 0), 0x18) && !pci_config_read(address(0, 0), 0x20) &&
        !pci_config_read(address(0, 0), 4));
    assert(pci_config_read(address(0, 1), 0) == 0x10021234);
    found = (struct discovery){0};
    assert(pci_ecam_walk(&root, true, visit, &found) && pci_ecam_walk(&segment, false, visit, &found));
    assert(found.endpoints == 3 && found.segments == 5 && pci_config_read(address(0, 0), 0x18) == 0x10100);
    uint64_t base, bytes;
    assert(pci_ecam_window(&segment, address(4, 0), true, &base, &bytes));
    assert(base == segment.mmio64 && bytes == segment.mmio64_bytes);
    assert(!pci_ecam_window(&segment, address(5, 0), true, &base, &bytes));

    uintptr_t cfg = address(0, 1);
    pci_config_write(cfg, 4, 1u << 20);
    pci_config_write(cfg, 0x34, 0x50);
    pci_config_write(cfg, 0x50, 0x01800005);
    pci_config_write(cfg, 0x54, 0x12345678);
    pci_config_write(cfg, 0x58, 7);
    pci_config_write(cfg, 0x5c, 0x3344);
    pci_config_write(cfg, 0x60, 3);
    struct pci_msi msi;
    assert(pci_msi_prepare(cfg, &msi) && pci_msi_enable(&msi, 0x8020040, 80));
    assert(pci_config_read(cfg, 0x54) == 0x8020040 && !pci_config_read(cfg, 0x58) && pci_config_read(cfg, 0x60) == 2);
    assert(pci_msi_restore(&msi) && pci_config_read(cfg, 0x54) == 0x12345678 && pci_config_read(cfg, 0x60) == 3);
}

int main(void)
{
    lifecycle_test();
    dma_test();
    pci_test();
    puts(
        "PASS: device rollback and retained recovery, DMA SG and bounce, PCI segments, bridge rollback and MSI restore.");
    return 0;
}
