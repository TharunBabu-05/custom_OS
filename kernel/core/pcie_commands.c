#include "console.h"
#include "pi5_pcie.h"
#include "mmu.h"
#include "resources.h"

#ifdef OUROS_PI5
static void read_link(uintptr_t window,void *context)
{
    *(uint32_t *)context=*(volatile uint32_t *)(window+0x68);
}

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