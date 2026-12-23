#include "gic.h"
#include "dt_property.h"
#include "irq_probe.h"
static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const unsigned char *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static bool same(const char *a, const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool string_list(const unsigned char *p, uint32_t n, const char *wanted)
{
    bool found = false;
    for (uint32_t at = 0; at < n;) {
        uint32_t end = at;
        while (end < n && p[end]) { ++end; }
        if (end == n || end == at) { return false; }
        if (same((const char *)p + at, wanted)) { found = true; }
        at = end + 1;
    }
    return found;
}
static bool scalar(const void *d, size_t n, const char *node, const char *property, uint32_t expected)
{
    const unsigned char *p;
    uint32_t bytes;
    return dt_property(d, n, node, property, &p, &bytes) && bytes == 4 && be32(p) == expected;
}
bool gic_discover(const char *board, const void *dtb, size_t bytes, struct gic_description *out)
{
    if (!out) { return false; }
    bool pi = same(board, "rpi5-header") || same(board, "rpi5");
    if (!pi && !same(board, "qemu_virt")) { return false; }
    const unsigned char *p;
    uint32_t n;
    bool nested = !pi && dt_property(dtb, bytes, "/", "compatible", &p, &n) && string_list(p, n, "ouros,ourhv-virt");
    const char *node = pi ? "/soc@107c000000/interrupt-controller@7fff9000"
        : nested          ? "/interrupt-controller@8000000"
                          : "/intc@8000000";
    if (!dt_property(dtb, bytes, node, "compatible", &p, &n) ||
        !string_list(p, n, pi ? "arm,gic-400" : "arm,cortex-a15-gic") ||
        !scalar(dtb, bytes, node, "#interrupt-cells", 3) ||
        !dt_property(dtb, bytes, node, "interrupt-controller", &p, &n) || n) {
        return false;
    }
    if (!scalar(dtb, bytes, "/", "#address-cells", 2) || !scalar(dtb, bytes, "/", "#size-cells", 2) ||
        !dt_property(dtb, bytes, node, "phandle", &p, &n) || n != 4 || !be32(p)) {
        return false;
    }
    uint32_t parent = be32(p);
    if (dt_property(dtb, bytes, "/timer", "interrupt-parent", &p, &n)) {
        if (n != 4 || be32(p) != parent) { return false; }
    } else if (!scalar(dtb, bytes, "/", "interrupt-parent", parent)) {
        return false;
    }
    if (dt_property(dtb, bytes, node, "status", &p, &n) &&
        !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay")))) {
        return false;
    }
    struct gic_description result = {.timer_irq = nested ? 27 : 30};
    if (!dt_property(dtb, bytes, node, "reg", &p, &n)) { return false; }
    if (pi) {
        if (n != 32 || be32(p) != 0x7fff9000 || be32(p + 4) != 0x1000 || be32(p + 8) != 0x7fffa000 ||
            be32(p + 12) != 0x2000) {
            return false;
        }
        result.distributor = 0x107fff9000ULL;
        result.cpu = 0x107fffa000ULL;
        result.distributor_span = 0x1000;
        result.cpu_span = 0x2000;
        if (!dt_property(dtb, bytes, "/soc@107c000000", "ranges", &p, &n) || n != 16 || be32(p) != 0 ||
            be32(p + 4) != 16 || be32(p + 8) != 0 || be32(p + 12) != 0x80000000) {
            return false;
        }
    } else if (nested) {
        if (n != 32 || be64(p) != 0x08000000 || be64(p + 8) != 0x1000 || be64(p + 16) != 0x08010000 ||
            be64(p + 24) != 0x1000) {
            return false;
        }
        result.distributor = 0x08000000;
        result.cpu = 0x08010000;
        result.distributor_span = result.cpu_span = 0x1000;
    } else {
        if ((n != 32 && n != 64) || be64(p) != 0x08000000 || be64(p + 8) != 0x10000 || be64(p + 16) != 0x08010000 ||
            be64(p + 24) != 0x10000) {
            return false;
        }
        /* QEMU virtualization=on additionally describes GICH/GICV. They are
         * validated as this known profile but never accessed by our EL1 IRQ
         * driver; physical timer/CPU interface selection is unchanged. */
        if (n == 64 &&
            (be64(p + 32) != 0x08030000 || be64(p + 40) != 0x10000 || be64(p + 48) != 0x08040000 ||
             be64(p + 56) != 0x10000)) {
            return false;
        }
        result.distributor = 0x08000000;
        result.cpu = 0x08010000;
        result.distributor_span = result.cpu_span = 0x10000;
    }
    if (!dt_property(dtb, bytes, "/timer", "compatible", &p, &n) || !string_list(p, n, "arm,armv8-timer") ||
        !dt_property(dtb, bytes, "/timer", "interrupts", &p, &n) || (nested ? n != 12 : n != 48 && (pi || n != 60))) {
        return false;
    }
    const unsigned char *timer = p + (nested ? 0 : 12);
    if (be32(timer) != 1 || be32(timer + 4) != (nested ? 11u : 14u)) { return false; }
    uint32_t flags = be32(timer + 8);
    if ((flags & 15) != 4 && (flags & 15) != 8) { return false; }
    if (flags & ~0xff0fu) { return false; }
    if (!(flags & 0x100)) { return false; } /* CPU0 wired according to DT PPI mask. */
    /* QEMU uses the same CPU target mask for the optional EL2 virtual PPI. */
    if (n == 60 && (be32(p + 48) != 1 || be32(p + 52) != 12 || be32(p + 56) != ((flags & 0xff00u) | 4u))) {
        return false;
    }
    if (dt_property(dtb, bytes, "/timer", "status", &p, &n) &&
        !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay")))) {
        return false;
    }
    *out = result;
    return true;
}
unsigned gic_virt_uart_irq(const void *dtb, size_t bytes)
{
    const char *uart = "/pl011@9000000";
    const unsigned char *p;
    uint32_t n;
    if (!dt_property(dtb, bytes, "/intc@8000000", "phandle", &p, &n) || n != 4 || !be32(p)) { return 0; }
    uint32_t parent = be32(p);
    enum dt_lookup explicit_parent = dt_optional_property(dtb, bytes, uart, "interrupt-parent", &p, &n);
    if (explicit_parent == DT_MISSING) {
        if (!scalar(dtb, bytes, "/", "interrupt-parent", parent)) { return 0; }
    } else if (explicit_parent != DT_FOUND || n != 4 || be32(p) != parent) {
        return 0;
    }
    if (dt_property(dtb, bytes, uart, "status", &p, &n) &&
        !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay")))) {
        return 0;
    }
    if (!dt_property(dtb, bytes, uart, "compatible", &p, &n) || !string_list(p, n, "arm,pl011") ||
        !dt_property(dtb, bytes, uart, "reg", &p, &n) || n != 16 || be64(p) != 0x09000000 || be64(p + 8) != 0x1000 ||
        dt_optional_property(dtb, bytes, uart, "interrupts-extended", &p, &n) != DT_MISSING ||
        !dt_property(dtb, bytes, uart, "interrupts", &p, &n) || n != 12 || be32(p) != 0 || be32(p + 4) != 1 ||
        be32(p + 8) != 4) {
        return 0;
    }
    return 33;
}
unsigned gic_virt_pci_irq(const void *dtb, size_t bytes, unsigned slot, unsigned pin)
{
    const char *pci = "/pcie@10000000", *gic = "/intc@8000000";
    const unsigned char *p;
    uint32_t n;
    if (slot >= 32 || pin < 1 || pin > 4 || !dt_property(dtb, bytes, pci, "compatible", &p, &n) ||
        !string_list(p, n, "pci-host-ecam-generic") || !scalar(dtb, bytes, pci, "#address-cells", 3) ||
        !scalar(dtb, bytes, pci, "#interrupt-cells", 1) || !scalar(dtb, bytes, gic, "#address-cells", 2) ||
        !scalar(dtb, bytes, gic, "#interrupt-cells", 3) || !dt_property(dtb, bytes, gic, "phandle", &p, &n) || n != 4 ||
        !be32(p)) {
        return 0;
    }
    uint32_t parent = be32(p);
    if (!dt_property(dtb, bytes, pci, "interrupt-map-mask", &p, &n) || n != 16 || be32(p) != 0x1800 || be32(p + 4) ||
        be32(p + 8) || be32(p + 12) != 7 || !dt_property(dtb, bytes, pci, "interrupt-map", &p, &n) || n != 16 * 40) {
        return 0;
    }
    unsigned seen = 0, irq = 0;
    for (unsigned i = 0; i < n; i += 40) {
        const unsigned char *row = p + i;
        unsigned key = be32(row), line = be32(row + 12), spi = be32(row + 32);
        if ((key & ~0x1800u) || line < 1 || line > 4 || be32(row + 4) || be32(row + 8) || be32(row + 16) != parent ||
            be32(row + 20) || be32(row + 24) || be32(row + 28) || spi != 3 + (((key >> 11) + line - 1) & 3) ||
            be32(row + 36) != 4) {
            return 0;
        }
        unsigned entry = 1u << ((key >> 11) * 4 + line - 1);
        if (seen & entry) { return 0; }
        seen |= entry;
        if (key == ((slot & 3) << 11) && line == pin) { irq = 32 + spi; }
    }
    return irq;
}
bool gic_virt_msi_frame(const void *dtb, size_t bytes)
{
    const char *pci = "/pcie@10000000", *frame = "/intc@8000000/v2m@8020000";
    const unsigned char *p;
    uint32_t n;
    struct gic_description gic;
    if (!gic_discover("qemu_virt", dtb, bytes, &gic) || !dt_property(dtb, bytes, pci, "compatible", &p, &n) ||
        !string_list(p, n, "pci-host-ecam-generic") ||
        dt_optional_property(dtb, bytes, pci, "iommu-map", &p, &n) != DT_MISSING ||
        dt_optional_property(dtb, bytes, pci, "msi-map-mask", &p, &n) != DT_MISSING ||
        !dt_property(dtb, bytes, pci, "msi-map", &p, &n) || n != 16 || be32(p) || !be32(p + 4) || be32(p + 8) ||
        be32(p + 12) != 0x10000) {
        return false;
    }
    uint32_t parent = be32(p + 4);
    struct dt_node node;
    char path[DT_PATH_CAPACITY];
    if (dt_find_phandle(dtb, bytes, parent, &node, path) != DT_FOUND || !same(path, frame)) { return false; }
    enum dt_lookup status = dt_node_property(&node, "status", &p, &n);
    if (status != DT_MISSING &&
        (status != DT_FOUND ||
         !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay"))))) {
        return false;
    }
    return dt_node_property(&node, "compatible", &p, &n) == DT_FOUND && string_list(p, n, "arm,gic-v2m-frame") &&
        dt_node_property(&node, "msi-controller", &p, &n) == DT_FOUND && !n &&
        dt_node_property(&node, "reg", &p, &n) == DT_FOUND && n == 16 && be64(p) == GIC_VIRT_MSI_FRAME &&
        be64(p + 8) == 0x1000;
}

unsigned gic_debug_uart_irq(const void *dtb, size_t bytes)
{
    const char *uart = "/soc@107c000000/serial@7d001000", *soc = "/soc@107c000000";
    const char *gic = "/soc@107c000000/interrupt-controller@7fff9000";
    struct gic_description description;
    const unsigned char *p;
    uint32_t n;
    if (!gic_discover("rpi5", dtb, bytes, &description) || !scalar(dtb, bytes, soc, "#address-cells", 1) ||
        !scalar(dtb, bytes, soc, "#size-cells", 1) || !dt_property(dtb, bytes, gic, "phandle", &p, &n) || n != 4) {
        return 0;
    }
    uint32_t parent = be32(p);
    enum dt_lookup state = dt_optional_property(dtb, bytes, uart, "interrupt-parent", &p, &n);
    if (state == DT_MISSING) { state = dt_optional_property(dtb, bytes, soc, "interrupt-parent", &p, &n); }
    if (state == DT_MISSING) {
        if (!scalar(dtb, bytes, "/", "interrupt-parent", parent)) { return 0; }
    } else if (state != DT_FOUND || n != 4 || be32(p) != parent) {
        return 0;
    }
    state = dt_optional_property(dtb, bytes, uart, "status", &p, &n);
    if (state != DT_MISSING &&
        (state != DT_FOUND ||
         !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay"))))) {
        return 0;
    }
    if (!dt_property(dtb, bytes, uart, "compatible", &p, &n) || !string_list(p, n, "arm,pl011") ||
        !dt_property(dtb, bytes, uart, "reg", &p, &n) || n != 8 || be32(p) != 0x7d001000 || be32(p + 4) != 0x200 ||
        dt_optional_property(dtb, bytes, uart, "interrupts-extended", &p, &n) != DT_MISSING ||
        !dt_property(dtb, bytes, uart, "interrupts", &p, &n) || n != 12 || be32(p) != 0 || be32(p + 4) != 121 ||
        be32(p + 8) != 4) {
        return 0;
    }
    return 153;
}
bool irq_probe_discover(const char *board, const void *dtb, size_t bytes, struct irq_probe *out)
{
    struct gic_description gic;
    if (!out || !gic_discover(board, dtb, bytes, &gic)) { return false; }
    bool pi = gic.distributor == 0x107fff9000ULL;
    const char *soc = "/soc@107c000000";
    const char *gic_node = pi ? "/soc@107c000000/interrupt-controller@7fff9000" : "/intc@8000000";
    const char *node = pi ? "/soc@107c000000/timer@7c003000" : "/pl031@9010000";
    const unsigned char *p;
    uint32_t n;
    if (!dt_property(dtb, bytes, gic_node, "phandle", &p, &n) || n != 4) { return false; }
    uint32_t gic_parent = be32(p);
    if (dt_property(dtb, bytes, node, "interrupt-parent", &p, &n) ||
        (pi && dt_property(dtb, bytes, soc, "interrupt-parent", &p, &n))) {
        if (n != 4 || be32(p) != gic_parent) { return false; }
    } else if (!scalar(dtb, bytes, "/", "interrupt-parent", gic_parent)) {
        return false;
    }
    if (dt_property(dtb, bytes, node, "status", &p, &n) &&
        !((n == 3 && same((const char *)p, "ok")) || (n == 5 && same((const char *)p, "okay")))) {
        return false;
    }
    if (!dt_property(dtb, bytes, node, "compatible", &p, &n) ||
        !string_list(p, n, pi ? "brcm,bcm2835-system-timer" : "arm,pl031") ||
        !dt_property(dtb, bytes, node, "reg", &p, &n)) {
        return false;
    }
    if (pi) {
        if (n != 8 || be32(p) != 0x7c003000 || be32(p + 4) != 0x1000 || !scalar(dtb, bytes, soc, "#address-cells", 1) ||
            !scalar(dtb, bytes, soc, "#size-cells", 1) || !scalar(dtb, bytes, node, "clock-frequency", 1000000)) {
            return false;
        }
    } else if (n != 16 || be64(p) != 0x09010000 || be64(p + 8) != 0x1000) {
        return false;
    }
    if (!dt_property(dtb, bytes, node, "interrupts", &p, &n) || n != (pi ? 48u : 12u)) { return false; }
    if (pi) { p += 36; }
    unsigned spi = pi ? 67 : 2;
    if (be32(p) != 0 || be32(p + 4) != spi || be32(p + 8) != 4) { return false; }
    *out = (struct irq_probe){
        .base = pi ? 0x107c003000ULL : 0x09010000,
        .intid = 32 + spi,
        .kind = pi ? IRQ_PROBE_BCM_TIMER : IRQ_PROBE_PL031};
    return true;
}
