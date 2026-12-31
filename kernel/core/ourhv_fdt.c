#include "ourhv_internal.h"
#include <string.h>

enum { FDT_HEADER = 40, FDT_STRUCT = 56, FDT_BEGIN_NODE = 1, FDT_END_NODE = 2, FDT_PROP = 3, FDT_END = 9 };
struct writer {
    unsigned char *out;
    size_t at, capacity;
    bool failed;
};
static const char names[] =
    "#address-cells\0#size-cells\0compatible\0model\0device_type\0reg\0"
    "enable-method\0method\0interrupt-controller\0#interrupt-cells\0phandle\0interrupt-parent\0"
    "interrupts\0interrupt-names\0bootargs\0stdout-path\0clocks\0#clock-cells\0clock-frequency\0";

static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void put(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(value >> (24 - i * 8)); }
}
static void raw(struct writer *w, const void *bytes, size_t size)
{
    if (w->failed || size > w->capacity - w->at) {
        w->failed = true;
        return;
    }
    if (size) { memcpy(w->out + w->at, bytes, size); }
    w->at += size;
}
static void cell(struct writer *w, uint32_t value)
{
    unsigned char bytes[4];
    put(bytes, value);
    raw(w, bytes, 4);
}
static void padded(struct writer *w, const void *bytes, size_t size)
{
    static const unsigned char zero[4];
    raw(w, bytes, size);
    raw(w, zero, (4 - size % 4) % 4);
}
static void node(struct writer *w, const char *name)
{
    cell(w, FDT_BEGIN_NODE);
    padded(w, name, length(name) + 1);
}
static void property(struct writer *w, const char *name, const void *bytes, size_t size)
{
    size_t offset = 0;
    while (offset < sizeof(names) && !equal(names + offset, name)) { offset += length(names + offset) + 1; }
    if (offset >= sizeof(names)) {
        w->failed = true;
        return;
    }
    cell(w, FDT_PROP);
    cell(w, (uint32_t)size);
    cell(w, (uint32_t)offset);
    padded(w, bytes, size);
}
static void text(struct writer *w, const char *key, const char *value) { property(w, key, value, length(value) + 1); }
static void cells(struct writer *w, const char *key, const uint32_t *values, unsigned size)
{
    unsigned char bytes[32];
    for (unsigned i = 0; i < size; ++i) { put(bytes + i * 4, values[i]); }
    property(w, key, bytes, size * 4);
}
static void mmio(struct writer *w, const char *name, uint32_t base, unsigned irq)
{
    node(w, name);
    text(w, "compatible", "virtio,mmio");
    cells(w, "reg", (const uint32_t[]){0, base, 0, 0x200}, 4);
    cells(w, "interrupts", (const uint32_t[]){0, irq - 32, 4}, 3);
    cell(w, FDT_END_NODE);
}
size_t hv_build_fdt(
    void *buffer, size_t capacity, uint64_t memory, uint64_t bytes, bool shell, unsigned cpus, unsigned devices)
{
    if (!buffer || capacity < FDT_STRUCT || !bytes || bytes - 1 > UINT64_MAX - memory || !cpus || cpus > HV_MAX_VCPUS) {
        return 0;
    }
    struct writer w = {buffer, FDT_STRUCT, capacity, false};
    node(&w, "");
    text(&w, "compatible", "ouros,ourhv-virt");
    text(&w, "model", "OurHV guest");
    cells(&w, "#address-cells", (const uint32_t[]){2}, 1);
    cells(&w, "#size-cells", (const uint32_t[]){2}, 1);
    cells(&w, "interrupt-parent", (const uint32_t[]){1}, 1);
    node(&w, "chosen");
    text(&w, "bootargs", shell ? "ouros.startup=shell ouros.cache=nc" : "ouros.startup=monitor ouros.cache=nc");
    text(&w, "stdout-path", "/pl011@9000000");
    cell(&w, FDT_END_NODE);
    node(&w, "clock");
    text(&w, "compatible", "fixed-clock");
    cells(&w, "phandle", (const uint32_t[]){2}, 1);
    cells(&w, "#clock-cells", (const uint32_t[]){0}, 1);
    cells(&w, "clock-frequency", (const uint32_t[]){24000000}, 1);
    cell(&w, FDT_END_NODE);
    node(&w, "pl011@9000000");
    text(&w, "compatible", "arm,pl011");
    cells(&w, "reg", (const uint32_t[]){0, HV_UART, 0, 0x1000}, 4);
    cells(&w, "clocks", (const uint32_t[]){2}, 1);
    cell(&w, FDT_END_NODE);
    node(&w, "memory");
    text(&w, "device_type", "memory");
    cells(
        &w, "reg",
        (const uint32_t[]){(uint32_t)(memory >> 32), (uint32_t)memory, (uint32_t)(bytes >> 32), (uint32_t)bytes}, 4);
    cell(&w, FDT_END_NODE);
    node(&w, "cpus");
    cells(&w, "#address-cells", (const uint32_t[]){1}, 1);
    cells(&w, "#size-cells", (const uint32_t[]){0}, 1);
    for (unsigned i = 0; i < cpus; ++i) {
        char name[] = "cpu@0";
        name[4] += (char)i;
        node(&w, name);
        text(&w, "device_type", "cpu");
        text(&w, "compatible", "arm,armv8");
        cells(&w, "reg", &i, 1);
        text(&w, "enable-method", "psci");
        cell(&w, FDT_END_NODE);
    }
    cell(&w, FDT_END_NODE);
    node(&w, "psci");
    text(&w, "compatible", "arm,psci-0.2");
    text(&w, "method", "hvc");
    cell(&w, FDT_END_NODE);
    node(&w, "interrupt-controller@8000000");
    text(&w, "compatible", "arm,cortex-a15-gic");
    property(&w, "interrupt-controller", NULL, 0);
    cells(&w, "#interrupt-cells", (const uint32_t[]){3}, 1);
    cells(&w, "phandle", (const uint32_t[]){1}, 1);
    cells(&w, "reg", (const uint32_t[]){0, HV_GICD, 0, 0x1000, 0, HV_GICC, 0, 0x1000}, 8);
    cell(&w, FDT_END_NODE);
    node(&w, "timer");
    text(&w, "compatible", "arm,armv8-timer");
    cells(&w, "interrupts", (const uint32_t[]){1, HV_IRQ_TIMER - 16, (((1u << cpus) - 1) << 8) | 4}, 3);
    text(&w, "interrupt-names", "virt");
    cell(&w, FDT_END_NODE);
    if (devices & HV_DEVICE_BLOCK) { mmio(&w, "virtio_mmio@a000000", HV_BLK, HV_IRQ_BLOCK); }
    mmio(&w, "virtio_mmio@a000200", HV_CONSOLE, HV_IRQ_CONSOLE);
    if (devices & HV_DEVICE_NETWORK) { mmio(&w, "virtio_mmio@a000400", HV_NET, HV_IRQ_NET); }
    if (devices & HV_DEVICE_ENTROPY) { mmio(&w, "virtio_mmio@a000600", HV_RNG, HV_IRQ_RNG); }
    cell(&w, FDT_END_NODE);
    cell(&w, FDT_END);
    size_t strings = w.at;
    raw(&w, names, sizeof(names));
    if (w.failed || w.at > UINT32_MAX) { return 0; }
    const uint32_t header[] = {
        0xd00dfeed,
        (uint32_t)w.at,
        FDT_STRUCT,
        (uint32_t)strings,
        FDT_HEADER,
        17,
        16,
        0,
        sizeof(names),
        (uint32_t)(strings - FDT_STRUCT)};
    memset(buffer, 0, FDT_STRUCT);
    for (unsigned i = 0; i < sizeof(header) / sizeof(*header); ++i) { put(w.out + 4 * i, header[i]); }
    return w.at;
}
