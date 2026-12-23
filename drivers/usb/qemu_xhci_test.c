/* QEMU-only PCI bootstrap for the optional qemu-xhci validation device. */
#include "xhci_test.h"
#include "console.h"
#include "cpu.h"
#include "dt_property.h"
#include "irq.h"
#include "mmu.h"
#include "pci_ecam.h"
#include "resources.h"
#include "smp.h"
static struct xhci_test_memory memory;
static struct xhci_test_state state;
static unsigned ticket;
static uintptr_t storage_pci;
static uint32_t storage_bar, storage_high, storage_pci_command;
static uint64_t storage_dma;
enum { DMA_PAGES = (sizeof(struct xhci_test_memory) + PAGE_SIZE - 1) / PAGE_SIZE };
static struct irq_worker_route irq_route;
static struct xhci_irq_probe irq_probe;
enum {
    XHCI_BAR = 0x10000000,
    MSIX_TABLE = 0x3000,
    MSIX_PBA = 0x3800,
    MSIX_ENTRY = 16,
    MSIX_VECTOR_MASK = 1,
    MSIX_FUNCTION_MASK = 1u << 30,
    PCI_INTX_DISABLE = 1u << 10,
    GICV2M_TYPER = 8,
    GICV2M_DOORBELL = 0x40,
    GICV2M_FIRST_INTID = 80,
    GICV2M_COUNT = 64
};
#define MSIX_ENABLE (1u << 31)
struct xhci_msix {
    unsigned offset, count;
    uint32_t control, entry[4];
};
static uint64_t be64(const unsigned char *p)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) { value = value << 8 | p[i]; }
    return value;
}
static bool rd(void *context, uint32_t offset, uint32_t *value)
{
    __asm__ volatile("dmb sy" ::: "memory");
    *value = *(volatile uint32_t *)((uintptr_t)context + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return true;
}
static bool wr(void *context, uint32_t offset, uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)((uintptr_t)context + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
static bool dma(void *context, const void *address, size_t length, uint64_t *bus)
{
    (void)context;
    uintptr_t physical = (uintptr_t)address;
    if (!bus || !resource_contains(ticket, RESOURCE_DMA_MEMORY, 0, physical, length) ||
        !mmu_dma_buffer(physical, length)) {
        return false;
    }
    *bus = physical;
    return true;
}
static void barrier(void *context)
{
    (void)context;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t ticks(void *context)
{
    (void)context;
    return timer_ticks();
}
static bool wait_irq(void *context, unsigned count)
{
    const struct irq_worker_route *route = context;
    uint64_t start = timer_ticks(), limit = timer_frequency();
    do {
        struct smp_spi_result result = smp_spi_read(route->worker);
        if (result.errors || result.received > count) { return false; }
        if (result.received == count) { return true; }
        __asm__ volatile("yield");
    } while (timer_ticks() - start < limit);
    return false;
}
static bool irq_capabilities(void *pci, uint32_t command, struct xhci_msix *msix)
{
    if (!(command & (1u << 20))) { return true; }
    uint32_t value;
    rd(pci, 0x34, &value);
    unsigned at = value & 255;
    uint64_t seen = 0;
    while (at) {
        if (at < 0x40 || at > 0xfc || (at & 3) || ((seen >> (at / 4)) & 1)) { return false; }
        seen |= 1ULL << (at / 4);
        rd(pci, at, &value);
        unsigned type = value & 255;
        if (type == 5 && (value & (1u << 16))) { return false; }
        if (type == 0x11) {
            if ((value & MSIX_ENABLE) || msix->offset || at > 0xf4) { return false; }
            msix->offset = at;
            msix->control = value;
            msix->count = ((value >> 16) & 0x7ff) + 1;
        }
        at = (value >> 8) & 255;
    }
    return true;
}

static bool msix_available(void *pci, const struct xhci_msix *msix, const void *dtb)
{
    uint32_t table, pba, typer;
    return msix->offset && msix->count <= (MSIX_PBA - MSIX_TABLE) / MSIX_ENTRY && rd(pci, msix->offset + 4, &table) &&
        table == MSIX_TABLE && rd(pci, msix->offset + 8, &pba) && pba == MSIX_PBA &&
        gic_virt_msi_frame(dtb, 0x200000) && rd((void *)GIC_VIRT_MSI_FRAME, GICV2M_TYPER, &typer) &&
        typer == ((GICV2M_FIRST_INTID << 16) | GICV2M_COUNT);
}

static bool write_verify(void *base, unsigned offset, uint32_t value)
{
    uint32_t readback;
    return wr(base, offset, value) && rd(base, offset, &readback) && readback == value;
}

static bool msix_idle(const struct xhci_msix *msix)
{
    void *bar = (void *)XHCI_BAR;
    for (unsigned i = 0; i < (msix->count + 63) / 64 * 2; ++i) {
        uint32_t pending;
        if (!rd(bar, MSIX_PBA + i * 4, &pending) || pending) { return false; }
    }
    return true;
}

static bool msix_save(struct xhci_msix *msix)
{
    void *bar = (void *)XHCI_BAR;
    if (!msix_idle(msix)) { return false; }
    for (unsigned i = 0; i < msix->count; ++i) {
        uint32_t control;
        if (!rd(bar, MSIX_TABLE + i * MSIX_ENTRY + 12, &control) || control != MSIX_VECTOR_MASK) { return false; }
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (!rd(bar, MSIX_TABLE + i * 4, &msix->entry[i])) { return false; }
    }
    return true;
}

static bool msix_enable(void *pci, const struct xhci_msix *msix)
{
    void *bar = (void *)XHCI_BAR;
    uint32_t enabled = msix->control | MSIX_ENABLE;
    return write_verify(bar, MSIX_TABLE, GIC_VIRT_MSI_FRAME + GICV2M_DOORBELL) &&
        write_verify(bar, MSIX_TABLE + 4, 0) && write_verify(bar, MSIX_TABLE + 8, GICV2M_FIRST_INTID) &&
        write_verify(pci, msix->offset, enabled | MSIX_FUNCTION_MASK) && write_verify(bar, MSIX_TABLE + 12, 0) &&
        write_verify(pci, msix->offset, enabled & ~MSIX_FUNCTION_MASK);
}

static bool msix_restore(void *pci, const struct xhci_msix *msix)
{
    void *bar = (void *)XHCI_BAR;
    if (!write_verify(pci, msix->offset, msix->control) || !write_verify(bar, MSIX_TABLE + 12, msix->entry[3])) {
        return false;
    }
    bool clean = true;
    for (unsigned i = 0; i < 3; ++i) { clean &= write_verify(bar, MSIX_TABLE + i * 4, msix->entry[i]); }
    return clean && msix_idle(msix);
}

static bool pci_matches(void *pci, uint32_t bar, uint32_t high, uint32_t command)
{
    uint32_t low_now, high_now, command_now;
    rd(pci, 0x10, &low_now);
    rd(pci, 0x14, &high_now);
    rd(pci, 4, &command_now);
    return low_now == bar && high_now == high && ((command_now ^ command) & 0xffffu) == 0;
}

static bool restore_pci(void *pci, uint32_t bar, uint32_t high, uint32_t command)
{
    wr(pci, 4, command & 0xffffu & ~6u);
    wr(pci, 0x10, bar);
    wr(pci, 0x14, high);
    wr(pci, 4, command & 0xffffu);
    return pci_matches(pci, bar, high, command);
}
static bool
run(uintptr_t dtb, bool enumerate, struct block_device *storage, const char *affinity, enum xhci_irq_mode mode)
{
    if (state.attempted || ticket) {
        xhci_test_report(XHCI_TEST_USED, &state);
        return false;
    }
    const unsigned char *p;
    uint32_t n;
    if (!dt_property((const void *)dtb, 0x200000, "/pcie@10000000", "reg", &p, &n) || n != 16 ||
        be64(p) != 0x4010000000ULL || be64(p + 8) != 0x10000000) {
        console_write("QEMU xHCI test unavailable: unsupported ECAM layout.\n");
        return false;
    }
    uintptr_t pci = 0;
    unsigned slot;
    for (slot = 1; slot < 32; ++slot) {
        uintptr_t candidate = 0x4010000000ULL + (slot << 15);
        uint32_t id, class;
        rd((void *)candidate, 0, &id);
        rd((void *)candidate, 8, &class);
        if (id == 0x000d1b36 && (class >> 8) == 0x0c0330) {
            pci = candidate;
            break;
        }
    }
    if (!pci) {
        console_write("No qemu-xhci attached; use scripts/test-usb-qemu.ps1.\n");
        return false;
    }
    uint32_t bar, high, command;
    rd((void *)pci, 0x10, &bar);
    rd((void *)pci, 0x14, &high);
    rd((void *)pci, 4, &command);
    if ((bar & 15) != 4) {
        console_write("QEMU xHCI BAR is not supported 64-bit memory.\n");
        return false;
    }
    unsigned intid = 0;
    bool use_msi = mode == XHCI_IRQ_MSI, drain = mode == XHCI_IRQ_DRAIN;
    bool use_msix = mode == XHCI_IRQ_MSIX || drain, message = use_msi || use_msix;
    struct pci_msi msi;
    struct xhci_msix msix = {0};
    if (affinity) {
        if (!irq_capabilities((void *)pci, command, &msix)) {
            console_write("QEMU xHCI PCI interrupt capability is busy or malformed.\n");
            return false;
        }
        if (use_msix) {
            if (msix_available((void *)pci, &msix, (const void *)dtb)) { intid = GICV2M_FIRST_INTID; }
        } else if (use_msi) {
            uint32_t typer;
            if (pci_msi_prepare(pci, &msi) && gic_virt_msi_frame((const void *)dtb, 0x200000) &&
                rd((void *)GIC_VIRT_MSI_FRAME, GICV2M_TYPER, &typer) &&
                typer == ((GICV2M_FIRST_INTID << 16) | GICV2M_COUNT)) {
                intid = GICV2M_FIRST_INTID;
            }
        } else {
            uint32_t pin;
            rd((void *)pci, 0x3c, &pin);
            intid = gic_virt_pci_irq((const void *)dtb, 0x200000, slot, (pin >> 8) & 255);
        }
        if (!intid) {
            console_write(
                use_msix      ? "QEMU xHCI MSI-X route unverified.\n"
                    : use_msi ? "QEMU xHCI MSI route unverified.\n"
                              : "QEMU xHCI INTx route unverified.\n");
            return false;
        }
    }
    uint64_t physical = 0;
    struct xhci_test_memory *workspace = &memory;
    if (page_pool_range(PAGE_POOL_DMA).size) {
        if (!page_pool_alloc(PAGE_POOL_DMA, DMA_PAGES, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical)) {
            console_write("QEMU xHCI test refused: DMA pool exhausted.\n");
            return false;
        }
        workspace = (void *)(uintptr_t)physical;
    }
    const struct resource_range claims[] = {
        {RESOURCE_MMIO, 0, pci, 0x1000},
        {RESOURCE_MMIO, 0, XHCI_BAR, 0x4000},
        {RESOURCE_DMA_MEMORY, 0, (uintptr_t)workspace, sizeof(*workspace)}};
    ticket = resource_acquire("qemu-xhci", claims, 3);
    if (!ticket) {
        if (physical) { (void)page_free_run(physical, DMA_PAGES); }
        console_write("QEMU xHCI test refused: resource claim unavailable.\n");
        return false;
    }
    /* Only this known emulator device is configured. No bridge reset. */
    wr((void *)pci, 4, command & 0xffffu & ~6u);
    wr((void *)pci, 0x10, XHCI_BAR | 4u);
    wr((void *)pci, 0x14, 0);
    uint32_t enabled = (command & 0xffffu) | 6u;
    if (message) {
        enabled |= PCI_INTX_DISABLE;
    } else if (affinity) {
        enabled &= ~PCI_INTX_DISABLE;
    }
    wr((void *)pci, 4, enabled);
    console_write("QEMU qemu-xhci BAR0=0x10000000; command/event DMA test.\n");
    struct xhci_test_io io = {{rd, (void *)XHCI_BAR, 0x4000}, wr, dma, barrier, ticks, timer_frequency()};
    struct usb_device_info info;
    bool routed = false, route_clean = true;
    struct smp_spi_result deliveries = {0};
    enum xhci_test_result r;
    if (affinity) {
        routed = pci_matches((void *)pci, XHCI_BAR | 4u, 0, enabled) &&
            xhci_irq_prepare(&irq_probe, &io, mode, wait_irq, &irq_route) && (!use_msix || msix_save(&msix)) &&
            irq_worker_open(
                     &irq_route,
                     use_msix      ? "xhci-msix-test"
                         : use_msi ? "xhci-msi-test"
                                   : "xhci-intx-test",
                     intid, affinity, message, xhci_irq_ack, &irq_probe);
        if (routed) {
            bool configured = !use_msix || msix_enable((void *)pci, &msix);
            if (use_msi) { configured = pci_msi_enable(&msi, GIC_VIRT_MSI_FRAME + GICV2M_DOORBELL, (uint16_t)intid); }
            r = configured ? xhci_ring_irq_test(&irq_probe, workspace, &state) : XHCI_TEST_IRQ;
            unsigned worker = irq_route.worker;
            bool quiet = !state.attempted || state.halted;
            if (use_msix && quiet) { quiet = msix_restore((void *)pci, &msix); }
            if (use_msi && quiet) { quiet = pci_msi_restore(&msi); }
            route_clean = irq_worker_close(&irq_route, quiet);
            deliveries = smp_spi_read(worker);
        } else {
            route_clean = !irq_route.ticket;
            r = XHCI_TEST_IRQ;
        }
    } else {
        r = storage     ? xhci_storage_start(&io, workspace, &state, &info, storage)
            : enumerate ? xhci_device_test(&io, workspace, &state, &info)
                        : xhci_ring_test(&io, workspace, &state);
    }
    bool restored = false;
    if (route_clean && (!state.attempted || ((affinity || (storage && r != XHCI_TEST_OK)) && state.halted))) {
        if (restore_pci((void *)pci, bar, high, command) && resource_release(ticket)) {
            ticket = 0;
            restored = !physical || page_free_run(physical, DMA_PAGES);
        }
    }
    if (affinity) {
        if (!routed) {
            console_write(
                restored ? "QEMU xHCI worker IRQ route unavailable. Resources restored.\n"
                         : "FAIL: QEMU xHCI worker IRQ setup or restoration.\n");
            return false;
        }
        console_write(use_msix ? "QEMU xHCI MSI-X cpu=" : use_msi ? "QEMU xHCI MSI cpu=" : "QEMU xHCI INTx cpu=");
        console_write(affinity);
        console_write(" intid=");
        console_u64(intid);
        console_write(" received=");
        console_u64(deliveries.received);
        console_write(" errors=");
        console_u64(deliveries.errors);
        console_write("\n");
        unsigned expected = drain ? XHCI_DRAIN_NOOPS : 4;
        if (drain) {
            console_write("xHCI worker completions=");
            console_u64(state.worker_completed);
            console_write(" command_wraps=");
            console_u64(state.worker_completed / (XHCI_RING_TRBS - 1));
            console_write(" event_wraps=");
            console_u64(state.worker_completed / XHCI_RING_TRBS);
            console_write("\n");
        }
        if (r == XHCI_TEST_OK && deliveries.received == expected && !deliveries.errors && restored &&
            (!drain || state.worker_completed == expected)) {
            if (drain) {
                console_write(
                    "PASS: xHCI worker drained the event ring across wraparound; controller halted and resources restored.\n");
                return true;
            }
            xhci_test_report(r, &state);
            console_write(
                use_msix
                    ? "PASS: xHCI worker acknowledged four MSI-X events; vector, route, PCI config and DMA restored.\n"
                    : use_msi
                    ? "PASS: xHCI worker acknowledged four MSI events; route, PCI config and DMA restored.\n"
                    : "PASS: xHCI worker acknowledged four INTx events; route, PCI config and DMA restored.\n");
            return true;
        }
        console_write("FAIL: QEMU xHCI worker IRQ delivery, completion or restoration.\n");
        if (r != XHCI_TEST_OK) { xhci_test_report(r, &state); }
        return false;
    }
    if (!storage || r != XHCI_TEST_OK) { xhci_test_report(r, &state); }
    if (enumerate && r == XHCI_TEST_OK) { usb_device_report(&info); }
    if (storage) {
        if (r == XHCI_TEST_OK) {
            storage_pci = pci;
            storage_bar = bar;
            storage_high = high;
            storage_pci_command = command;
            storage_dma = physical;
        }
        xhci_storage_info();
        if (r != XHCI_TEST_OK && restored) {
            xhci_storage_forget();
            state = (struct xhci_test_state){0};
        }
    }
    return r == XHCI_TEST_OK;
}
void platform_usb_test(uintptr_t dtb, uintptr_t uart_base)
{
    (void)uart_base;
    (void)run(dtb, false, NULL, NULL, XHCI_IRQ_INTX);
}
void platform_usb_irq_test(uintptr_t dtb, const char *affinity, enum xhci_irq_mode mode)
{ (void)run(dtb, false, NULL, affinity, mode); }
void platform_usb_enumerate(uintptr_t dtb, uintptr_t uart_base)
{
    (void)uart_base;
    (void)run(dtb, true, NULL, NULL, XHCI_IRQ_INTX);
}
bool platform_usb_storage_attach(uintptr_t dtb, uintptr_t uart_base, struct block_device *device)
{
    (void)uart_base;
    return run(dtb, true, device, NULL, XHCI_IRQ_INTX);
}

bool qemu_usb_storage_detach(void)
{
    if (!storage_pci || irq_route.ticket) { return false; }
    if (ticket) {
        if (xhci_storage_quiesce() != BLOCK_OK ||
            !restore_pci((void *)storage_pci, storage_bar, storage_high, storage_pci_command) ||
            !resource_release(ticket)) {
            return false;
        }
        ticket = 0;
    }
    if (storage_dma && !page_free_run(storage_dma, DMA_PAGES)) { return false; }
    xhci_storage_forget();
    state = (struct xhci_test_state){0};
    storage_pci = 0;
    storage_dma = 0;
    return true;
}

void platform_usb_storage_irq_check(uintptr_t dtb, const char *affinity)
{
    void *pci = (void *)storage_pci;
    uint32_t command;
    struct xhci_msix msix = {0};
    if (irq_route.ticket || !storage_pci || !resource_contains(ticket, RESOURCE_MMIO, 0, storage_pci, 0x1000) ||
        !resource_contains(ticket, RESOURCE_MMIO, 0, XHCI_BAR, 0x4000) || !rd(pci, 4, &command) || (command & 6) != 6 ||
        !pci_matches(pci, XHCI_BAR | 4u, 0, command) || !irq_capabilities(pci, command, &msix) ||
        !msix_available(pci, &msix, (const void *)dtb) || !msix_save(&msix) || !xhci_storage_irq_prepare(XHCI_BAR) ||
        !irq_worker_open(
            &irq_route, "xhci-storage-check", GICV2M_FIRST_INTID, affinity, true, xhci_storage_irq_ack, NULL)) {
        console_write(
            irq_route.ticket
                ? "FAIL: USB storage worker IRQ route held.\n"
                : "USB storage worker unavailable. Check storageinit, MSI-X, secondary SGIs and worker affinity.\n");
        return;
    }
    unsigned worker = irq_route.worker, events = 0;
    uint32_t routed_command = (command & 0xffffu) | PCI_INTX_DISABLE;
    bool checked = wr(pci, 4, routed_command) && pci_matches(pci, XHCI_BAR | 4u, 0, routed_command) &&
        msix_enable(pci, &msix) && xhci_storage_irq_enable() && xhci_storage_check();
    bool quiet = xhci_storage_irq_disable();
    bool vector_restored = msix_restore(pci, &msix);
    bool route_restored = irq_worker_close(&irq_route, quiet && vector_restored);
    bool config_restored =
        vector_restored && wr(pci, 4, command & 0xffffu) && pci_matches(pci, XHCI_BAR | 4u, 0, command);
    bool ring_restored = !irq_route.bound && xhci_storage_irq_finish(&events);
    struct smp_spi_result deliveries = smp_spi_read(worker);
    console_write("USB storage worker cpu=");
    console_write(affinity);
    console_write(" irqs=");
    console_u64(deliveries.received);
    console_write(" events=");
    console_u64(events);
    console_write(" errors=");
    console_u64(deliveries.errors);
    console_write("\n");
    if (checked && ring_restored && route_restored && config_restored && !deliveries.errors && deliveries.received &&
        deliveries.received <= events) {
        console_write("PASS: USB storage completions delivered on worker; polling and PCI/IRQ settings restored.\n");
        return;
    }
    if (!ring_restored || !route_restored || !config_restored || deliveries.errors) { (void)xhci_storage_quiesce(); }
    console_write("FAIL: USB storage worker check or restoration.\n");
}
