#include "console.h"
#include "pi5_pcie.h"
#include "mmu.h"
#include "resources.h"
#include "exception.h"
#include "nvme.h"
#include "cpu.h"
#include "memory.h"
#include "storage_cut.h"
#include "vfs.h"
#include <string.h>

#ifdef OUROS_PI5
struct nvme_probe {
    uint32_t identity, class, bar_low, bar_high, cmd;
    unsigned bus;
    bool readable;
};

static void read_bus(uintptr_t window, void *context)
{
    struct nvme_probe *info = context;
    uint32_t header, buses;
    if (exception_mmio_read32(window + 0x0c, &header) && ((header >> 16) & 127) == 1 &&
        exception_mmio_read32(window + 0x18, &buses) && !(buses & 255)) {
        unsigned secondary = (buses >> 8) & 255, subordinate = (buses >> 16) & 255;
        if (secondary && secondary <= subordinate) { info->bus = secondary; }
    }
}

static void read_endpoint(uintptr_t window, void *context)
{
    struct nvme_probe *info = context;
    uint32_t saved;
    if (!exception_mmio_read32(window + PAGE_SIZE, &saved)) { return; }
    volatile uint32_t *select = (volatile uint32_t *)(window + PAGE_SIZE);
    *select = info->bus << 20;
    __asm__ volatile("dsb sy" ::: "memory");
    info->readable = exception_mmio_read32(window, &info->identity) &&
        exception_mmio_read32(window + 8, &info->class) && exception_mmio_read32(window + 4, &info->cmd);
    if (info->readable && info->class >> 8 == 0x010802) {
        info->readable = exception_mmio_read32(window + 0x10, &info->bar_low);
        if (info->readable && (info->bar_low & 7) == 4) {
            info->readable = exception_mmio_read32(window + 0x14, &info->bar_high);
        }
    }
    *select = saved;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct pi5_ep_cmd {
    unsigned bus;
    uint32_t set_cmd, old_cmd;
    bool restore, ok;
};

static void set_endpoint_cmd(uintptr_t window, void *context)
{
    struct pi5_ep_cmd *c = context;
    uint32_t saved = 0;
    if (!exception_mmio_read32(window + PAGE_SIZE, &saved)) { return; }
    volatile uint32_t *select = (volatile uint32_t *)(window + PAGE_SIZE);
    *select = c->bus << 20;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t cur = 0;
    if (exception_mmio_read32(window + 4, &cur)) {
        if (!c->restore) { c->old_cmd = cur; }
        uint32_t next = (cur & ~0xffffu) | (c->set_cmd & 0xffffu);
        if (exception_mmio_write32(window + 4, next)) {
            uint32_t rb = 0;
            c->ok = exception_mmio_read32(window + 4, &rb) && (rb & 0xffffu) == (c->set_cmd & 0xffffu);
        }
    }
    *select = saved;
    __asm__ volatile("dsb sy" ::: "memory");
}

static struct {
    struct nvme_controller core;
    struct pi5_pcie_bridge bridge;
    uint64_t bar_cpu, phys_dma, bus_dma;
    uint32_t old_cmd;
    unsigned bus, ticket;
    bool attached;
} pi5_nvme;

struct pi5_bar_op {
    unsigned offset;
    uint32_t value;
    bool write;
};
static void bar_op(uintptr_t window, void *context)
{
    struct pi5_bar_op *op = context;
    if (op->write) {
        __asm__ volatile("dsb sy" ::: "memory");
        *(volatile uint32_t *)(window + op->offset) = op->value;
        __asm__ volatile("dsb sy" ::: "memory");
    } else {
        op->value = *(volatile uint32_t *)(window + op->offset);
        __asm__ volatile("dmb sy" ::: "memory");
    }
}

static uint32_t pi5_nv_read32(void *context, unsigned offset)
{
    uint64_t bar = *(const uint64_t *)context;
    struct pi5_bar_op op = {.offset = offset, .write = false};
    if (offset >= NVME_BAR_APERTURE || !mmu_device_window(bar, NVME_BAR_APERTURE, bar_op, &op)) { return UINT32_MAX; }
    return op.value;
}

static void pi5_nv_write32(void *context, unsigned offset, uint32_t value)
{
    uint64_t bar = *(const uint64_t *)context;
    struct pi5_bar_op op = {.offset = offset, .value = value, .write = true};
    if (offset < NVME_BAR_APERTURE) { (void)mmu_device_window(bar, NVME_BAR_APERTURE, bar_op, &op); }
}

static uint64_t pi5_nv_ticks(void *context)
{
    (void)context;
    return timer_ticks();
}

static bool pi5_nvme_detach_internal(void)
{
    if (!pi5_nvme.attached && !pi5_nvme.ticket) { return true; }
    bool ok = nvme_core_shutdown(&pi5_nvme.core);
    struct pi5_ep_cmd cmd = {.bus = pi5_nvme.bus, .set_cmd = pi5_nvme.old_cmd, .restore = true};
    ok &= mmu_device_window(pi5_nvme.bridge.registers + 0x8000, 2 * PAGE_SIZE, set_endpoint_cmd, &cmd) && cmd.ok;
    if (ok && pi5_nvme.phys_dma) { ok &= page_free_run(pi5_nvme.phys_dma, NVME_DMA_PAGES); }
    if (ok && pi5_nvme.ticket) { ok &= resource_release(pi5_nvme.ticket); }
    if (ok) { memset(&pi5_nvme, 0, sizeof(pi5_nvme)); }
    return ok;
}

static void read_link(uintptr_t window, void *context) { *(uint32_t *)context = *(volatile uint32_t *)(window + 0x68); }
#endif

void pi5_pcie_nvme_command(const void *dtb)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (!pi5_pcie_describe(dtb, 0x200000, PI5_PCIE_EXTERNAL, &bridge) || bridge.state != DT_ENABLED) {
        console_write("PCIe NVMe probe requires a firmware-enabled external controller.\n");
        return;
    }
    const struct resource_range registers = {RESOURCE_MMIO, 0, bridge.registers, 10 * PAGE_SIZE};
    unsigned ticket = resource_acquire("pi5-nvme-probe", &registers, 1);
    if (!ticket) {
        console_write("PCIe external controller is already claimed.\n");
        return;
    }
    struct nvme_probe info = {0};
    uint32_t link = 0;
    bool ok = mmu_ensure_enabled() && mmu_device_window(bridge.registers + 0x4000, PAGE_SIZE, read_link, &link) &&
        (link & 0x30) == 0x30 && mmu_device_window(bridge.registers, PAGE_SIZE, read_bus, &info) && info.bus &&
        mmu_device_window(bridge.registers + 0x8000, 2 * PAGE_SIZE, read_endpoint, &info) && info.readable;
    if (!resource_release(ticket) || !ok || !(info.identity & 65535) || (info.identity & 65535) == 65535) {
        console_write("PCIe endpoint unavailable on the firmware-configured downstream bus.\n");
        return;
    }
    console_write("PCIe endpoint bus=");
    console_u64(info.bus);
    console_write(" device=0 function=0 id=");
    console_hex(info.identity);
    console_write(" class=");
    console_hex(info.class >> 8);
    console_write("\n");
    if (info.class >> 8 != 0x010802) { return; }
    uint64_t bar = (uint64_t)info.bar_high << 32 | (info.bar_low & ~15u), cpu;
    struct pi5_pcie_window windows[PI5_PCIE_MAX_WINDOWS];
    unsigned count = pi5_pcie_windows(dtb, 0x200000, &bridge, false, windows);
    if ((info.bar_low & 1) || !bar || !pi5_pcie_translate(windows, count, false, bar, 0x1000, &cpu)) {
        console_write("NVMe BAR0 is unavailable in the described outbound windows.\n");
        return;
    }
    console_write("NVMe BAR0 bus=");
    console_hex(bar);
    console_write(" cpu=");
    console_hex(cpu);
    console_write("\n");
#else
    (void)dtb;
    console_write("PCIe external NVMe inspection requires a Raspberry Pi 5.\n");
#endif
}

static bool pcie_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool pi5_pcie_nvme_action(const char *line, const void *dtb)
{
#ifdef OUROS_PI5
    if (pcie_same(line, "removable info")) {
        console_write("External NVMe ");
        if (pi5_nvme.attached) {
            console_write("bus=");
            console_u64(pi5_nvme.bus);
            console_write(" serial=");
            console_write(pi5_nvme.core.serial);
            console_write(" sectors=");
            console_u64(pi5_nvme.core.sectors);
            console_write(vfs_removable_mounted() ? " mount=/removable\n" : " unmounted\n");
        } else {
            console_write("not attached\n");
        }
        return true;
    }
    if (pcie_same(line, "removable mount") || pcie_same(line, "removable mount rw")) {
        if (!pi5_nvme.attached) { (void)pi5_pcie_nvme_action("pcienvme attach", dtb); }
        if (pi5_nvme.attached) {
            struct block_device device;
            nvme_core_block_device(&pi5_nvme.core, "pi5-nvme", true, &device);
            enum fs_result result = vfs_removable_mount(&device, pcie_same(line, "removable mount rw"));
            console_write(result == FS_OK ? "Secondary FAT32 mounted at /removable.\n" : ramfs_error(result));
            if (result != FS_OK) { console_write("\n"); }
        }
        return true;
    }
    if (pcie_same(line, "removable eject")) {
        enum fs_result result = vfs_on_removable(filesystem_cwd()) ? FS_BUSY : vfs_removable_unmount();
        if (result == FS_OK) {
            console_write(
                pi5_nvme_detach_internal() ? "Secondary volume flushed and detached.\n"
                                           : "Controller detach failed; keep media connected.\n");
        } else {
            console_write(
                result == FS_BUSY ? "Secondary volume busy: close files and leave mounted directory.\n"
                                  : ramfs_error(result));
            console_write("\n");
        }
        return true;
    }
    bool recover = pcie_same(line, "nvmecut recover");
    if (recover || pcie_same(line, "nvmecut")) {
        if (vfs_removable_mounted()) {
            console_write("Eject secondary volume first.\n");
            return true;
        }
        bool opened_here = !pi5_nvme.attached;
        if (opened_here) { (void)pi5_pcie_nvme_action("pcienvme attach", dtb); }
        if (pi5_nvme.attached) {
            struct block_device spare;
            nvme_core_block_device(&pi5_nvme.core, "pi5-nvme-cut", true, &spare);
            (void)storage_cut_test(&spare, "nvme", recover);
            if (opened_here && !pi5_nvme_detach_internal()) {
                console_write("FAIL: NVMe cut test detach unverified.\n");
            }
        }
        return true;
    }
    if (pcie_same(line, "pcienvme detach")) {
        if (vfs_removable_mounted()) {
            console_write("Eject secondary volume first.\n");
            return true;
        }
        console_write(
            pi5_nvme_detach_internal() ? "Pi 5 external NVMe detached and claims restored.\n"
                                       : "Pi 5 external NVMe detach/restore failed; claims retained.\n");
        return true;
    }
    if (pcie_same(line, "pcienvme recover")) {
        if (!pi5_nvme.attached || vfs_removable_mounted()) {
            console_write("NVMe recovery requires an attached, unmounted controller.\n");
            return true;
        }
        console_write(
            nvme_core_recover(&pi5_nvme.core) ? "PASS: NVMe queues reset and namespace identity verified.\n"
                                              : "FAIL: NVMe recovery failed; controller claims retained.\n");
        return true;
    }
    if (pcie_same(line, "pcienvme test")) {
        if (vfs_removable_mounted()) {
            console_write("Eject secondary volume first.\n");
            return true;
        }
        if (!pi5_nvme.attached) { (void)pi5_pcie_nvme_action("pcienvme attach", dtb); }
        if (pi5_nvme.attached) {
            struct block_device spare;
            nvme_core_block_device(&pi5_nvme.core, "pi5-nvme-test", true, &spare);
            if (!storage_spare_roundtrip(&spare, "nvme")) { console_write("FAIL: NVMe spare roundtrip.\n"); }
        }
        return true;
    }
    if (!pcie_same(line, "pcienvme attach")) { return false; }
    if (pi5_nvme.attached || pi5_nvme.ticket) {
        console_write("External NVMe already attached.\n");
        return true;
    }
    struct pi5_pcie_bridge bridge;
    if (!pi5_pcie_describe(dtb, 0x200000, PI5_PCIE_EXTERNAL, &bridge) || bridge.state != DT_ENABLED) {
        console_write("PCIe NVMe attach requires an enabled external controller.\n");
        return true;
    }
    struct nvme_probe info = {0};
    uint32_t link = 0;
    const struct resource_range probe_reg = {RESOURCE_MMIO, 0, bridge.registers, 10 * PAGE_SIZE};
    unsigned probe_ticket = resource_acquire("pi5-nvme-probe", &probe_reg, 1);
    if (!probe_ticket) {
        console_write("PCIe external controller busy.\n");
        return true;
    }
    bool probed = mmu_ensure_enabled() && mmu_device_window(bridge.registers + 0x4000, PAGE_SIZE, read_link, &link) &&
        (link & 0x30) == 0x30 && mmu_device_window(bridge.registers, PAGE_SIZE, read_bus, &info) && info.bus &&
        mmu_device_window(bridge.registers + 0x8000, 2 * PAGE_SIZE, read_endpoint, &info) && info.readable;
    (void)resource_release(probe_ticket);
    if (!probed || info.class >> 8 != 0x010802u) {
        console_write("External NVMe endpoint unavailable.\n");
        return true;
    }
    uint64_t bar = (uint64_t)info.bar_high << 32 | (info.bar_low & ~15u), bar_cpu = 0;
    struct pi5_pcie_window windows[PI5_PCIE_MAX_WINDOWS];
    unsigned out_n = pi5_pcie_windows(dtb, 0x200000, &bridge, false, windows);
    if ((info.bar_low & 1) || !bar || !pi5_pcie_translate(windows, out_n, false, bar, NVME_BAR_APERTURE, &bar_cpu)) {
        console_write("External NVMe BAR0 unmapped.\n");
        return true;
    }
    uint64_t phys_dma = 0, bus_dma = 0;
    unsigned in_n = pi5_pcie_windows(dtb, 0x200000, &bridge, true, windows);
    if (!page_pool_alloc(PAGE_POOL_DMA, NVME_DMA_PAGES, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &phys_dma) ||
        !mmu_dma_buffer(phys_dma, NVME_DMA_PAGES * PAGE_SIZE) ||
        !pi5_pcie_translate(windows, in_n, true, phys_dma, NVME_DMA_PAGES * PAGE_SIZE, &bus_dma)) {
        if (phys_dma) { (void)page_free_run(phys_dma, NVME_DMA_PAGES); }
        console_write("External NVMe inbound DMA translation unavailable.\n");
        return true;
    }
    const struct resource_range claims[] = {
        {RESOURCE_MMIO, 0, bridge.registers, 10 * PAGE_SIZE},
        {RESOURCE_MMIO, 0, bar_cpu, NVME_BAR_APERTURE},
        {RESOURCE_DMA_MEMORY, 0, phys_dma, NVME_DMA_PAGES * PAGE_SIZE}};
    unsigned ticket = resource_acquire("pi5-nvme", claims, 3);
    if (!ticket) {
        (void)page_free_run(phys_dma, NVME_DMA_PAGES);
        console_write("External NVMe claim busy.\n");
        return true;
    }
    struct pi5_ep_cmd cmd = {.bus = info.bus, .set_cmd = (info.cmd & 0xffffu) | 0x0406u, .restore = false};
    if (!mmu_device_window(bridge.registers + 0x8000, 2 * PAGE_SIZE, set_endpoint_cmd, &cmd) || !cmd.ok) {
        (void)resource_release(ticket);
        (void)page_free_run(phys_dma, NVME_DMA_PAGES);
        console_write("External NVMe PCI command setup failed.\n");
        return true;
    }
    pi5_nvme.bridge = bridge;
    pi5_nvme.bar_cpu = bar_cpu;
    pi5_nvme.phys_dma = phys_dma;
    pi5_nvme.bus_dma = bus_dma;
    pi5_nvme.old_cmd = cmd.old_cmd;
    pi5_nvme.bus = info.bus;
    pi5_nvme.ticket = ticket;
    const struct nvme_io_ops ops = {
        .context = &pi5_nvme.bar_cpu,
        .read32 = pi5_nv_read32,
        .write32 = pi5_nv_write32,
        .ticks = pi5_nv_ticks,
        .hz = timer_frequency(),
        .dma_base = bus_dma,
        .phys_base = (void *)(uintptr_t)phys_dma};
    unsigned char mbr[512];
    if (!nvme_core_init(&pi5_nvme.core, &ops) || nvme_core_io(&pi5_nvme.core, 0, mbr, false) != BLOCK_OK) {
        (void)pi5_nvme_detach_internal();
        console_write("External NVMe initialization failed; restored.\n");
        return true;
    }
    pi5_nvme.attached = true;
    console_write("PASS: Pi 5 external NVMe attached read-only sectors=");
    console_u64(pi5_nvme.core.sectors);
    console_write(" cpu_bar=");
    console_hex(bar_cpu);
    console_write("\n");
    return true;
#else
    (void)dtb;
    if (pcie_same(line, "pcienvme attach") || pcie_same(line, "pcienvme detach")) {
        console_write("PCIe external NVMe attach requires a Raspberry Pi 5.\n");
        return true;
    }
    return false;
#endif
}

#ifdef OUROS_PI5
static void report_link(const struct pi5_pcie_bridge *bridge)
{
    if (bridge->state != DT_ENABLED) {
        console_write("PCIe controller disabled by firmware.\n");
        return;
    }
    struct resource_range range = {RESOURCE_MMIO, 0, bridge->registers + 0x4000, PAGE_SIZE};
    unsigned claim = resource_acquire("pi5-pcie-link", &range, 1);
    if (!claim) {
        console_write("PCIe link registers are already claimed.\n");
        return;
    }
    uint32_t status = 0;
    bool ok = mmu_ensure_enabled() && mmu_device_window(range.start, PAGE_SIZE, read_link, &status);
    bool released = resource_release(claim);
    if (!ok || !released) {
        console_write("PCIe link register unavailable.\n");
        return;
    }
    console_write("PCIe external link status=");
    console_hex(status);
    console_write(
        !(status & 0x80)              ? " mode=endpoint\n"
            : (status & 0x30) == 0x30 ? " mode=root-complex link=up\n"
                                      : " mode=root-complex link=down\n");
}

static void report_windows(const void *dtb, const struct pi5_pcie_bridge *bridge, bool inbound)
{
    struct pi5_pcie_window windows[PI5_PCIE_MAX_WINDOWS];
    unsigned count = pi5_pcie_windows(dtb, 0x200000, bridge, inbound, windows);
    const char *label = inbound ? "  inbound" : "  outbound";
    if (!count) {
        console_write(label);
        console_write(" windows unavailable\n");
    }
    for (unsigned i = 0; i < count; ++i) {
        const struct pi5_pcie_window *w = &windows[i];
        console_write(label);
        console_write(w->wide ? " mem64" : " mem32");
        if (w->prefetch) { console_write(" prefetch"); }
        console_write(" pci=");
        console_hex(w->pci);
        console_write(" cpu=");
        console_hex(w->cpu);
        console_write(" bytes=");
        console_hex(w->bytes);
        console_write("\n");
    }
}
#endif

void pi5_pcie_command(const void *dtb, enum pi5_pcie_port port, bool windows)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (!pi5_pcie_describe(dtb, 0x200000, port, &bridge)) {
        console_write("PCIe bridge device-tree binding unavailable.\n");
        return;
    }
    console_write(port == PI5_PCIE_EXTERNAL ? "PCIe external" : "PCIe RP1");
    console_write(bridge.state == DT_DISABLED ? " dt=disabled" : " dt=enabled");
    console_write(" domain=");
    console_u64(bridge.domain);
    console_write(" registers=");
    console_hex(bridge.registers);
    console_write(" lanes=");
    console_u64(bridge.lanes);
    console_write(" max_gen=");
    console_u64(bridge.generation);
    console_write("\n");
    if (windows) {
        report_windows(dtb, &bridge, false);
        report_windows(dtb, &bridge, true);
    }
#else
    (void)dtb;
    (void)port;
    (void)windows;
    console_write("PCIe inventory requires a Raspberry Pi 5.\n");
#endif
}

void pi5_pcie_link_command(const void *dtb)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (pi5_pcie_describe(dtb, 0x200000, PI5_PCIE_EXTERNAL, &bridge)) {
        report_link(&bridge);
    } else {
        console_write("PCIe external bridge device tree unavailable.\n");
    }
#else
    (void)dtb;
    console_write("PCIe external link inspection requires a Raspberry Pi 5.\n");
#endif
}
