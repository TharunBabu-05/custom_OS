#include "console.h"
#include "pi5_pcie.h"
#include "mmu.h"
#include "resources.h"
#include "exception.h"

#ifdef OUROS_PI5
struct nvme_probe { uint32_t identity,class,bar_low,bar_high;unsigned bus;bool readable; };

static void read_bus(uintptr_t window,void *context)
{
    struct nvme_probe *info=context;
    uint32_t header,buses;
    if (exception_mmio_read32(window+0x0c,&header) && ((header>>16)&127)==1 &&
        exception_mmio_read32(window+0x18,&buses) && !(buses&255)) {
        unsigned secondary=(buses>>8)&255,subordinate=(buses>>16)&255;
        if (secondary && secondary<=subordinate) { info->bus=secondary; }
    }
}

static void read_endpoint(uintptr_t window,void *context)
{
    struct nvme_probe *info=context;
    uint32_t saved;
    if (!exception_mmio_read32(window+PAGE_SIZE,&saved)) { return; }
    volatile uint32_t *select=(volatile uint32_t *)(window+PAGE_SIZE);
    *select=info->bus<<20;
    __asm__ volatile("dsb sy" ::: "memory");
    info->readable=exception_mmio_read32(window,&info->identity) &&
        exception_mmio_read32(window+8,&info->class);
    if (info->readable && info->class>>8==0x010802) {
        info->readable=exception_mmio_read32(window+0x10,&info->bar_low);
        if (info->readable && (info->bar_low&7)==4) {
            info->readable=exception_mmio_read32(window+0x14,&info->bar_high);
        }
    }
    *select=saved;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void read_link(uintptr_t window,void *context)
{
    *(uint32_t *)context=*(volatile uint32_t *)(window+0x68);
}
#endif

void pi5_pcie_nvme_command(const void *dtb)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (!pi5_pcie_describe(dtb,0x200000,PI5_PCIE_EXTERNAL,&bridge) || bridge.state!=DT_ENABLED) {
        console_write("PCIe NVMe probe requires a firmware-enabled external controller.\n");return;
    }
    const struct resource_range registers={RESOURCE_MMIO,0,bridge.registers,10*PAGE_SIZE};
    unsigned ticket=resource_acquire("pi5-nvme-probe",&registers,1);
    if (!ticket) { console_write("PCIe external controller is already claimed.\n");return; }
    struct nvme_probe info={0};
    uint32_t link=0;
    bool ok=mmu_ensure_enabled() &&
        mmu_device_window(bridge.registers+0x4000,PAGE_SIZE,read_link,&link) && (link&0x30)==0x30 &&
        mmu_device_window(bridge.registers,PAGE_SIZE,read_bus,&info) && info.bus &&
        mmu_device_window(bridge.registers+0x8000,2*PAGE_SIZE,read_endpoint,&info) && info.readable;
    if (!resource_release(ticket) || !ok || !(info.identity&65535) || (info.identity&65535)==65535) {
        console_write("PCIe endpoint unavailable on the firmware-configured downstream bus.\n");return;
    }
    console_write("PCIe endpoint bus=");console_u64(info.bus);
    console_write(" device=0 function=0 id=");console_hex(info.identity);
    console_write(" class=");console_hex(info.class>>8);console_write("\n");
    if (info.class>>8!=0x010802) { return; }
    uint64_t bar=(uint64_t)info.bar_high<<32|(info.bar_low&~15u),cpu;
    struct pi5_pcie_window windows[PI5_PCIE_MAX_WINDOWS];
    unsigned count=pi5_pcie_windows(dtb,0x200000,&bridge,false,windows);
    if ((info.bar_low&1) || !bar || !pi5_pcie_translate(windows,count,false,bar,0x1000,&cpu)) {
        console_write("NVMe BAR0 is unavailable in the described outbound windows.\n");return;
    }
    console_write("NVMe BAR0 bus=");console_hex(bar);console_write(" cpu=");console_hex(cpu);console_write("\n");
#else
    (void)dtb;
    console_write("PCIe external NVMe inspection requires a Raspberry Pi 5.\n");
#endif
}

#ifdef OUROS_PI5
static void report_link(const struct pi5_pcie_bridge *bridge)
{
    if (bridge->state!=DT_ENABLED) { console_write("PCIe controller disabled by firmware.\n");return; }
    struct resource_range range={RESOURCE_MMIO,0,bridge->registers+0x4000,PAGE_SIZE};
    unsigned claim=resource_acquire("pi5-pcie-link",&range,1);
    if (!claim) { console_write("PCIe link registers are already claimed.\n");return; }
    uint32_t status=0;
    bool ok=mmu_ensure_enabled() && mmu_device_window(range.start,PAGE_SIZE,read_link,&status);
    bool released=resource_release(claim);
    if (!ok || !released) { console_write("PCIe link register unavailable.\n");return; }
    console_write("PCIe external link status=");console_hex(status);
    console_write(!(status&0x80) ? " mode=endpoint\n" :
        (status&0x30)==0x30 ? " mode=root-complex link=up\n" : " mode=root-complex link=down\n");
}

static void report_windows(const void *dtb,const struct pi5_pcie_bridge *bridge,bool inbound)
{
    struct pi5_pcie_window windows[PI5_PCIE_MAX_WINDOWS];
    unsigned count=pi5_pcie_windows(dtb,0x200000,bridge,inbound,windows);
    const char *label=inbound ? "  inbound" : "  outbound";
    if (!count) {
        console_write(label);
        console_write(" windows unavailable\n");
    }
    for (unsigned i=0;i<count;++i) {
        const struct pi5_pcie_window *w=&windows[i];
        console_write(label);
        console_write(w->wide ? " mem64" : " mem32");
        if (w->prefetch) { console_write(" prefetch"); }
        console_write(" pci="); console_hex(w->pci);
        console_write(" cpu="); console_hex(w->cpu);
        console_write(" bytes="); console_hex(w->bytes);
        console_write("\n");
    }
}
#endif

void pi5_pcie_command(const void *dtb,enum pi5_pcie_port port,bool windows)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (!pi5_pcie_describe(dtb,0x200000,port,&bridge)) {
        console_write("PCIe bridge device-tree binding unavailable.\n");
        return;
    }
    console_write(port==PI5_PCIE_EXTERNAL ? "PCIe external" : "PCIe RP1");
    console_write(bridge.state==DT_DISABLED ? " dt=disabled" : " dt=enabled");
    console_write(" domain="); console_u64(bridge.domain);
    console_write(" registers="); console_hex(bridge.registers);
    console_write(" lanes="); console_u64(bridge.lanes);
    console_write(" max_gen="); console_u64(bridge.generation);
    console_write("\n");
    if (windows) {
        report_windows(dtb,&bridge,false);
        report_windows(dtb,&bridge,true);
    }
#else
    (void)dtb; (void)port; (void)windows;
    console_write("PCIe inventory requires a Raspberry Pi 5.\n");
#endif
}

void pi5_pcie_link_command(const void *dtb)
{
#ifdef OUROS_PI5
    struct pi5_pcie_bridge bridge;
    if (pi5_pcie_describe(dtb,0x200000,PI5_PCIE_EXTERNAL,&bridge)) { report_link(&bridge); }
    else { console_write("PCIe external bridge device tree unavailable.\n"); }
#else
    (void)dtb;
    console_write("PCIe external link inspection requires a Raspberry Pi 5.\n");
#endif
}
