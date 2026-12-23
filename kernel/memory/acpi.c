#include "acpi.h"

static unsigned u16(const unsigned char *p) { return p[0] | (unsigned)p[1] << 8; }

static uint32_t u32(const unsigned char *p) { return u16(p) | (uint32_t)u16(p + 2) << 16; }

static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static bool signature(const unsigned char *p, const char *s, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] != (unsigned char)s[i]) { return false; }
    }
    return true;
}

static bool checksum(const unsigned char *p, size_t n)
{
    unsigned char sum = 0;
    for (size_t i = 0; i < n; ++i) { sum += p[i]; }
    return sum == 0;
}

static const unsigned char *table(acpi_map_fn map, void *ctx, uint64_t address, unsigned *n)
{
    const unsigned char *p = map(ctx, address, 36);
    if (!p) { return 0; }
    *n = u32(p + 4);
    if (*n < 36 || *n > 1048576) { return 0; }
    p = map(ctx, address, *n);
    return p && checksum(p, *n) ? p : 0;
}

static bool madt(const unsigned char *p, unsigned n, struct acpi_platform *info)
{
    if (n < 44) { return false; }
    for (unsigned off = 44; off < n;) {
        const unsigned char *e = p + off;
        if (n - off < 2 || e[1] < 2 || e[1] > n - off) { return false; }
        switch (e[0]) {
            case 11:
                if (e[1] < 76) { return false; }
                if (u32(e + 12) & 1) {
                    uint64_t affinity = u64(e + 68), interface = u64(e + 32);
                    if (affinity & ~UINT64_C(0xff00ffffff) || info->cpu_count == ACPI_CPU_LIMIT ||
                        (info->gicc && info->gicc != interface)) {
                        return false;
                    }
                    for (unsigned i = 0; i < info->cpu_count; ++i) {
                        if (info->cpu[i] == affinity) { return false; }
                    }
                    info->cpu[info->cpu_count++] = affinity;
                    info->gicc = interface;
                }
                break;
            case 12:
                if (e[1] < 24 || info->gicd) { return false; }
                info->gicd = u64(e + 8);
                info->gic_version = e[20];
                break;
            case 13:
                if (e[1] < 24) { return false; }
                if (!info->gic_msi) { info->gic_msi = u64(e + 8); }
                break;
        }
        off += e[1];
    }
    return info->cpu_count && info->gicd && info->gicc && info->gic_version == 2 && !(info->gicd & 4095) &&
        !(info->gicc & 4095);
}

static bool mcfg(const unsigned char *p, unsigned n, struct acpi_platform *info)
{
    if (n < 60 || (n - 44) % 16) { return false; }
    for (unsigned off = 44; off < n; off += 16) {
        if (u16(p + off + 8)) { continue; }
        if (info->ecam) { return false; }
        info->ecam = u64(p + off);
        info->first_bus = p[off + 10];
        info->last_bus = p[off + 11];
        if (info->first_bus > info->last_bus || (info->ecam & 0xfffff) ||
            info->ecam > UINT64_MAX - ((uint64_t)(info->last_bus + 1) << 20)) {
            return false;
        }
    }
    return info->ecam != 0;
}

static const unsigned char *root_table(uint64_t address, acpi_map_fn map, void *ctx, unsigned *width, unsigned *length)
{
    const unsigned char *p = map(ctx, address, 20);
    if (!p || !signature(p, "RSD PTR ", 8) || !checksum(p, 20)) { return 0; }
    uint64_t base = u32(p + 16);
    unsigned n;
    *width = 4;
    if (p[15] >= 2) {
        p = map(ctx, address, 36);
        if (!p) { return 0; }
        n = u32(p + 20);
        if (n < 36 || n > 4096) { return 0; }
        p = map(ctx, address, n);
        if (!p || !checksum(p, 20) || !checksum(p, n)) { return 0; }
        if (u64(p + 24)) {
            base = u64(p + 24);
            *width = 8;
        }
    }
    p = table(map, ctx, base, &n);
    if (!p || !signature(p, *width == 8 ? "XSDT" : "RSDT", 4) || (n - 36) % *width) { return 0; }
    *length = n;
    return p;
}

bool acpi_read_platform(uint64_t address, acpi_map_fn map, void *ctx, struct acpi_platform *out)
{
    if (!map || !out) { return false; }
    unsigned width, n;
    const unsigned char *p = root_table(address, map, ctx, &width, &n);
    if (!p) { return false; }
    struct acpi_platform info = {.timer_irq = 30, .uart = 0x9000000};
    bool have_madt = false, have_mcfg = false, have_fadt = false;
    for (unsigned off = 36; off < n; off += width) {
        unsigned length;
        const unsigned char *child = table(map, ctx, width == 8 ? u64(p + off) : u32(p + off), &length);
        if (!child) { return false; }
        if (signature(child, "APIC", 4)) {
            if (have_madt || !madt(child, length, &info)) { return false; }
            have_madt = true;
        } else if (signature(child, "MCFG", 4)) {
            if (have_mcfg || !mcfg(child, length, &info)) { return false; }
            have_mcfg = true;
        } else if (signature(child, "FACP", 4)) {
            if (have_fadt || length < 131) { return false; }
            unsigned flags = u16(child + 129);
            info.psci = (flags & 1) != 0;
            info.hvc = (flags & 2) != 0;
            have_fadt = true;
        } else if (signature(child, "GTDT", 4) && length >= 64) {
            info.timer_irq = u32(child + 56);
            info.timer_flags = u32(child + 60);
        } else if (signature(child, "SPCR", 4) && length >= 52 && child[40] == 0) {
            info.uart = u64(child + 44);
        }
    }
    if (!have_madt || !have_fadt || !have_mcfg || !info.psci || !info.uart || info.timer_irq < 16 ||
        info.timer_irq > 31) {
        return false;
    }
    *out = info;
    return true;
}

static bool pc_cpu(struct acpi_pc *info, uint32_t id)
{
    if (info->cpu_count == ACPI_CPU_LIMIT) { return false; }
    for (unsigned i = 0; i < info->cpu_count; ++i) {
        if (info->cpu[i] == id) { return false; }
    }
    info->cpu[info->cpu_count++] = id;
    return true;
}

static bool pc_madt(const unsigned char *p, unsigned n, struct acpi_pc *info)
{
    if (n < 44) { return false; }
    info->lapic = u32(p + 36);
    info->legacy_pic = (u32(p + 40) & 1) != 0;
    bool lapic_override = false, com1_override = false;
    for (unsigned off = 44; off < n;) {
        const unsigned char *e = p + off;
        if (n - off < 2 || e[1] < 2 || e[1] > n - off) { return false; }
        switch (e[0]) {
            case 0:
                if (e[1] < 8 || ((u32(e + 4) & 1) && !pc_cpu(info, e[3]))) { return false; }
                break;
            case 1: {
                if (e[1] < 12 || info->ioapic_count == ACPI_PC_IOAPIC_LIMIT) { return false; }
                struct acpi_pc_ioapic io = {u32(e + 4), u32(e + 8), e[2]};
                if (!io.address || (io.address & 4095)) { return false; }
                for (unsigned i = 0; i < info->ioapic_count; ++i) {
                    const struct acpi_pc_ioapic *other = &info->ioapic[i];
                    if (io.id == other->id || io.address == other->address || io.gsi == other->gsi) { return false; }
                }
                info->ioapic[info->ioapic_count++] = io;
                break;
            }
            case 2:
                if (e[1] < 10) { return false; }
                if (!e[2] && e[3] == 4) {
                    unsigned flags = u16(e + 8);
                    if (com1_override || flags > 15 || (flags & 3) == 2 || (flags & 12) == 8) { return false; }
                    info->com1_gsi = u32(e + 4);
                    info->com1_flags = flags;
                    com1_override = true;
                }
                break;
            case 5:
                if (e[1] < 12 || lapic_override) { return false; }
                info->lapic = u64(e + 4);
                lapic_override = true;
                break;
            case 9:
                if (e[1] < 16 || ((u32(e + 8) & 1) && !pc_cpu(info, u32(e + 4)))) { return false; }
                break;
        }
        off += e[1];
    }
    return info->cpu_count && info->ioapic_count && info->lapic && !(info->lapic & 4095);
}

static bool pc_mcfg(const unsigned char *p, unsigned n, struct acpi_pc *info)
{
    if (n < 60 || (n - 44) % 16 || (n - 44) / 16 > ACPI_PC_PCI_LIMIT) { return false; }
    for (unsigned off = 44; off < n; off += 16) {
        struct acpi_pc_pci root = {u64(p + off), u16(p + off + 8), p[off + 10], p[off + 11]};
        if (!root.base || (root.base & 0xfffff) || root.first > root.last ||
            root.base > UINT64_MAX - ((uint64_t)(root.last + 1) << 20)) {
            return false;
        }
        uint64_t start = root.base + ((uint64_t)root.first << 20);
        uint64_t end = root.base + ((uint64_t)(root.last + 1) << 20);
        for (unsigned i = 0; i < info->pci_count; ++i) {
            const struct acpi_pc_pci *other = &info->pci[i];
            if ((root.segment == other->segment && root.first <= other->last && other->first <= root.last) ||
                (start < other->base + ((uint64_t)(other->last + 1) << 20) &&
                 other->base + ((uint64_t)other->first << 20) < end)) {
                return false;
            }
        }
        info->pci[info->pci_count++] = root;
    }
    return true;
}

static struct acpi_pc_register gas(const unsigned char *p)
{ return (struct acpi_pc_register){u64(p + 4), p[0], p[1], p[2], p[3]}; }

static struct acpi_pc_register fixed_register(
    const unsigned char *p, unsigned n, unsigned extended, unsigned legacy, unsigned length, unsigned bytes,
    unsigned access)
{
    struct acpi_pc_register reg = {0};
    /* Preserve a populated extended GAS even when the consumer cannot access it. */
    if (n >= extended + 12) { reg = gas(p + extended); }
    if (!reg.address && p[length] == bytes && u32(p + legacy)) {
        reg = (struct acpi_pc_register){u32(p + legacy), 1, bytes * 8, 0, access};
    }
    return reg;
}

static void pc_fadt(const unsigned char *p, unsigned n, struct acpi_pc *info)
{
    unsigned flags = u32(p + 112);
    info->i8042_known = p[8] >= 3;
    info->i8042_present = info->i8042_known && (u16(p + 109) & 2) != 0;
    info->sci_irq = (uint16_t)u16(p + 46);
    info->hardware_reduced = (flags & (1u << 20)) != 0;
    info->low_power_s0 = (flags & (1u << 21)) != 0;
    if (!info->hardware_reduced) {
        info->pm1_event = fixed_register(p, n, 148, 56, 88, 4, 2);
        info->pm1b_event = fixed_register(p, n, 160, 60, 88, 4, 2);
        info->pm1a = fixed_register(p, n, 172, 64, 89, 2, 2);
        info->pm1b = fixed_register(p, n, 184, 68, 89, 2, 2);
        info->pm_timer = fixed_register(p, n, 208, 76, 91, 4, 3);
        if (info->pm_timer.address) { info->pm_timer_bits = flags & (1u << 8) ? 32 : 24; }
        info->fixed_power_button = !(flags & (1u << 4));
    }
    if ((flags & (1u << 10)) && n >= 129) {
        info->reset = gas(p + 116);
        info->reset_value = p[128];
    }
}

uint16_t acpi_pc_io_port(const struct acpi_pc_register *reg, unsigned bytes, unsigned access)
{
    if (!reg || access < 1 || access > 3) { return 0; }
    unsigned alignment = 1u << (access - 1);
    if (!bytes || bytes > 8 || bytes % alignment || !reg->address || reg->address > 0x10000u - bytes ||
        reg->address % alignment || reg->space != 1 || reg->width != bytes * 8 || reg->offset ||
        (reg->access && reg->access != access)) {
        return 0;
    }
    return (uint16_t)reg->address;
}

uint32_t acpi_pc_timer_delta(uint32_t first, uint32_t last, unsigned bits)
{
    if (bits == 32) { return last - first; }
    if (bits == 24) { return (last - first) & 0xffffff; }
    return 0;
}

bool acpi_read_pc(uint64_t address, acpi_map_fn map, void *ctx, struct acpi_pc *out)
{
    if (!map || !out) { return false; }
    unsigned width, n;
    const unsigned char *p = root_table(address, map, ctx, &width, &n);
    if (!p) { return false; }
    struct acpi_pc info = {.com1_gsi = 4};
    unsigned seen = 0;
    for (unsigned off = 36; off < n; off += width) {
        unsigned length;
        const unsigned char *child = table(map, ctx, width == 8 ? u64(p + off) : u32(p + off), &length);
        if (!child) { return false; }
        if (signature(child, "APIC", 4)) {
            if ((seen & 1) || !pc_madt(child, length, &info)) { return false; }
            seen |= 1;
        } else if (signature(child, "MCFG", 4)) {
            if ((seen & 2) || !pc_mcfg(child, length, &info)) { return false; }
            seen |= 2;
        } else if (signature(child, "FACP", 4)) {
            if ((seen & 4) || length < 116) { return false; }
            pc_fadt(child, length, &info);
            seen |= 4;
        } else if (signature(child, "SPCR", 4)) {
            if ((seen & 8) || length < 52) { return false; }
            if (child[36] == 0 || child[36] == 1 || child[36] == 0x12) { info.serial = gas(child + 40); }
            seen |= 8;
        }
    }
    if (!(seen & 1)) { return false; }
    *out = info;
    return true;
}
