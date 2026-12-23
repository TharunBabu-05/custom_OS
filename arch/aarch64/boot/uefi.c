/* Adapter from UEFI ACPI and memory descriptors to the kernel boot metadata. */
#include "acpi.h"
#include "uefi_loader.h"

#define RAM_BASE UINT64_C(0x40000000)
#define RAM_LIMIT UINT64_C(0x80000000)
#define KERNEL_BASE UINT64_C(0x40080000)
#define FDT_BASE UINT64_C(0x42000000)

extern const unsigned char efi_kernel[] __attribute__((visibility("hidden")));
extern const unsigned char efi_kernel_end[] __attribute__((visibility("hidden")));
extern void efi_enter_kernel(uint64_t, uint64_t) __attribute__((noreturn, visibility("hidden")));
static uint64_t memmap[4096];
static unsigned char names[4096];
static unsigned char device_path[EFI_DEVICE_PATH_CAPACITY];
static unsigned char tree[131072] __attribute__((aligned(8)));
extern const unsigned char efi_payload_start[] __attribute__((visibility("hidden")));
extern const unsigned char efi_payload_end[] __attribute__((visibility("hidden")));
static size_t names_used;
static unsigned char *cursor;

static uint32_t le32(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (size_t i = 0; i < n; ++i) { d[i] = s[i]; }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    for (size_t i = 0; i < n; ++i) { d[i] = (unsigned char)c; }
    return dst;
}

static uint64_t descriptor_end(const unsigned char *p)
{
    uint64_t start = le64(p + 8), pages = le64(p + 24);
    return pages <= (UINT64_MAX - start) / 4096 ? start + 4096 * pages : 0;
}

static const void *map_acpi(void *context, uint64_t address, size_t bytes)
{
    if (address < RAM_BASE || address >= RAM_LIMIT || bytes > RAM_LIMIT - address) { return NULL; }
    return efi_map_acpi(context, address, bytes);
}

static void be32(unsigned char *p, uint32_t n)
{
    p[0] = n >> 24;
    p[1] = n >> 16;
    p[2] = n >> 8;
    p[3] = n;
}
static void word(uint32_t n)
{
    be32(cursor, n);
    cursor += 4;
}
static void quad(uint64_t n)
{
    word(n >> 32);
    word(n);
}
static void padded(const void *p, size_t n)
{
    memcpy(cursor, p, n);
    cursor += n;
    while ((uintptr_t)cursor & 3) { *cursor++ = 0; }
}
static size_t length(const char *s)
{
    size_t n = 1;
    while (*s++) { ++n; }
    return n;
}
static void node(const char *s)
{
    word(1);
    padded(s, length(s));
}
static void prop(const char *name, size_t n)
{
    size_t size = length(name);
    word(3);
    word(n);
    word(names_used);
    memcpy(names + names_used, name, size);
    names_used += size;
}
static void cells(const char *name, const uint32_t *values, size_t n)
{
    prop(name, n * 4);
    for (size_t i = 0; i < n; ++i) { word(values[i]); }
}
static void scalar(const char *name, uint32_t value) { cells(name, &value, 1); }
static void string(const char *name, const char *value)
{
    size_t n = length(value);
    prop(name, n);
    padded(value, n);
}
static void reg(uint64_t address, uint64_t bytes)
{
    prop("reg", 16);
    quad(address);
    quad(bytes);
}

static size_t
make_fdt(const struct efi_map *view, const struct acpi_platform *a, size_t path_bytes, enum efi_secure_boot secure_boot)
{
    unsigned char *fdt = tree;
    uint64_t top = 0;
    cursor = fdt + 40;
    names_used = 0;
    for (size_t i = 0; i < view->bytes; i += view->stride) {
        const unsigned char *p = (const unsigned char *)memmap + i;
        uint64_t start = le64(p + 8), end = descriptor_end(p);
        unsigned type = le32(p);
        if (start < RAM_BASE || end <= start || end > RAM_LIMIT || type >= 11) { continue; }
        if (end > top) { top = end; }
        if (type == 0 || type == 5 || type == 6 || type == 8 || type == 9 || type == 10) {
            quad(start);
            quad(end - start);
        }
    }
    if (top < RAM_BASE + 0x4000000 || a->gicd != 0x8000000 || a->gicc != 0x8010000 || a->uart != 0x9000000 ||
        a->timer_irq != 30 || a->cpu_count > 8) {
        return 0;
    }
    quad(0);
    quad(0);
    unsigned char *structure = cursor;
    node("");
    scalar("#address-cells", 2);
    scalar("#size-cells", 2);
    scalar("interrupt-parent", 1);
    node("chosen");
    string("bootargs", "ouros.startup=monitor");
    scalar("ouros,acpi-handoff", a->cpu_count);
    scalar("ouros,uefi-descriptor-bytes", view->stride);
    scalar("ouros,uefi-descriptor-version", view->revision);
    scalar("ouros,uefi-secure-boot", secure_boot);
    prop("ouros,uefi-memory-map", view->bytes);
    padded(view->data, view->bytes);
    if (path_bytes) {
        prop("ouros,uefi-device-path", path_bytes);
        padded(device_path, path_bytes);
    }
    word(2);
    node("memory@40000000");
    string("device_type", "memory");
    reg(RAM_BASE, top - RAM_BASE);
    word(2);
    node("clock");
    string("compatible", "fixed-clock");
    scalar("phandle", 2);
    scalar("clock-frequency", 24000000);
    word(2);
    node("pl011@9000000");
    string("compatible", "arm,pl011");
    reg(a->uart, 0x1000);
    scalar("clocks", 2);
    cells("interrupts", (uint32_t[]){0, 1, 4}, 3);
    word(2);
    node("intc@8000000");
    string("compatible", "arm,cortex-a15-gic");
    scalar("#address-cells", 2);
    scalar("#size-cells", 2);
    scalar("#interrupt-cells", 3);
    scalar("phandle", 1);
    prop("interrupt-controller", 0);
    prop("reg", 32);
    quad(a->gicd);
    quad(0x10000);
    quad(a->gicc);
    quad(0x10000);
    if (a->gic_msi == 0x8020000) {
        node("v2m@8020000");
        string("compatible", "arm,gic-v2m-frame");
        scalar("phandle", 3);
        prop("msi-controller", 0);
        reg(a->gic_msi, 4096);
        word(2);
    }
    word(2);
    node("timer");
    string("compatible", "arm,armv8-timer");
    unsigned mask = ((1u << a->cpu_count) - 1) << 8;
    cells(
        "interrupts",
        (uint32_t[]){
            1, 13, mask | 4, 1, a->timer_irq - 16, mask | ((a->timer_flags & 2) ? 8 : 4), 1, 11, mask | 4, 1, 10,
            mask | 4},
        12);
    word(2);
    node("psci");
    string("compatible", "arm,psci-0.2");
    string("method", a->hvc ? "hvc" : "smc");
    word(2);
    node("cpus");
    scalar("#address-cells", 2);
    scalar("#size-cells", 0);
    for (unsigned i = 0; i < a->cpu_count; ++i) {
        char name[] = "cpu@0";
        name[4] += (char)i;
        node(name);
        string("device_type", "cpu");
        string("enable-method", "psci");
        prop("reg", 8);
        quad(a->cpu[i]);
        word(2);
    }
    word(2);
    node("pcie@10000000");
    string("compatible", "pci-host-ecam-generic");
    scalar("#address-cells", 3);
    scalar("#size-cells", 2);
    reg(a->ecam + ((uint64_t)a->first_bus << 20), ((uint64_t)(a->last_bus - a->first_bus + 1) << 20));
    cells("bus-range", (uint32_t[]){a->first_bus, a->last_bus}, 2);
    cells("ranges", (uint32_t[]){0x02000000, 0, 0x10000000, 0, 0x10000000, 0, 0x2eff0000}, 7);
    if (a->gic_msi == 0x8020000) { cells("msi-map", (uint32_t[]){0, 3, 0, 0x10000}, 4); }
    word(2);
    word(2);
    word(9);
    unsigned char *strings = cursor;
    memcpy(strings, names, names_used);
    size_t total = strings - fdt + names_used;
    const uint32_t header[] = {0xd00dfeed, total, structure - fdt, strings - fdt,      40, 17,
                               16,         0,     names_used,      strings - structure};
    for (unsigned i = 0; i < sizeof(header) / sizeof(*header); ++i) { be32(fdt + 4 * i, header[i]); }
    return total;
}

static bool handoff_range(const struct efi_map *view, uint64_t start, uint64_t bytes)
{
    uint64_t stack;
    __asm__ volatile("mov %0, sp" : "=r"(stack));
    uint64_t end = start + bytes;
    if ((end > (uintptr_t)efi_payload_start && start < (uintptr_t)efi_payload_end) ||
        (end > stack - 0x10000 && start < stack + 0x1000)) {
        return false;
    }
    for (uint64_t position = start; position < end;) {
        uint64_t next = position;
        for (size_t i = 0; i < view->bytes; i += view->stride) {
            const unsigned char *p = (const unsigned char *)memmap + i;
            uint64_t limit = descriptor_end(p);
            unsigned type = le32(p);
            /* Boot Services memory and conventional RAM belong to the OS after exit. */
            if ((type == 3 || type == 4 || type == 7) && le64(p + 8) <= position && limit > position) {
                next = limit;
                break;
            }
        }
        if (next == position) { return false; }
        position = next;
    }
    return true;
}

static void clean(const void *p, size_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = 4u << ((ctr >> 16) & 15u), start = (uintptr_t)p;
    for (uintptr_t addr = start & ~(line - 1); addr < start + length; addr += line) {
        __asm__ volatile("dc cvac, %0" ::"r"(addr) : "memory");
    }
}

static efi_status fail(const struct efi_system_table *system, const uint16_t *message)
{
    efi_diagnostic(system, message);
    return EFI_LOAD_ERROR;
}

static void serial_error(const char *message)
{
    volatile uint32_t *uart = (void *)(uintptr_t)0x9000000;
    while (*message) {
        unsigned tries = 100000;
        while ((uart[6] & 32) && --tries) {}
        if (!tries) { return; }
        uart[0] = (unsigned char)*message++;
    }
}

efi_status efi_main(void *image, const struct efi_system_table *system)
{
    const struct efi_boot_services *boot = system->boot;
    size_t bytes = (uintptr_t)efi_kernel_end - (uintptr_t)efi_kernel;
    if (bytes < 64) { return fail(system, u"OurOS: truncated AArch64 kernel.\r\n"); }
    uint64_t span = le64(efi_kernel + 16), root = efi_acpi_root(system);
    if (!root) { return fail(system, u"OurOS: ACPI RSDP missing.\r\n"); }
    if (span < bytes || span > FDT_BASE - KERNEL_BASE) {
        return fail(system, u"OurOS: invalid kernel image span.\r\n");
    }
    size_t path_bytes = efi_boot_path(boot, image, device_path);
    enum efi_secure_boot secure_boot = efi_secure_boot_state(system);
    struct acpi_platform platform;
    efi_status result = EFI_LOAD_ERROR;
    for (unsigned i = 0; i < 3; ++i) {
        struct efi_map map;
        result = efi_get_map(boot, memmap, sizeof(memmap), &map);
        if (result) {
            if (!i) { return fail(system, u"OurOS: invalid or oversized UEFI memory map.\r\n"); }
            serial_error("OurOS: could not refresh UEFI memory map.\r\n");
            return result;
        }
        if (!i && !acpi_read_platform(root, map_acpi, &map, &platform)) {
            return fail(system, u"OurOS: ACPI inventory invalid or incompatible.\r\n");
        }
        size_t size = make_fdt(&map, &platform, path_bytes, secure_boot);
        if (!size || !handoff_range(&map, KERNEL_BASE, span) || !handoff_range(&map, FDT_BASE, size)) {
            if (!i) { return fail(system, u"OurOS: unsupported ACPI layout or occupied kernel/FDT range.\r\n"); }
            serial_error("OurOS: UEFI memory map no longer covers kernel/FDT ranges.\r\n");
            return EFI_LOAD_ERROR;
        }
        result = boot->exit(image, map.key);
        if (!result) {
            memcpy((void *)(uintptr_t)KERNEL_BASE, efi_kernel, bytes);
            memcpy((void *)(uintptr_t)FDT_BASE, tree, size);
            clean((const void *)(uintptr_t)KERNEL_BASE, bytes);
            clean((const void *)(uintptr_t)FDT_BASE, size);
            efi_enter_kernel(FDT_BASE, KERNEL_BASE);
        }
        if (result != EFI_INVALID_PARAMETER) { break; }
    }
    serial_error("OurOS: ExitBootServices failed; firmware did not accept the current map key.\r\n");
    return result;
}
