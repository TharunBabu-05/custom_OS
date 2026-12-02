#include "rp1_msix.h"
#include "rp1_probe.h"

enum {
    HEADER=0x0c, BUS_NUMBERS=0x18,
    BUS_NUMBERS_MASK=0xffffff, PROBE_SECONDARY_BUS=1,
    BRIDGE_MSI_LO=0x4044, BRIDGE_MSI_HI=0x4048,
    OUTBOUND_COUNT=4, INBOUND_COUNT=10, EXTENDED_BAR_FIRST=4, RP1_BAR0_BYTES=0x4000,
    INBOUND_SIZE_MASK=31, INBOUND_4K=28, REMAP_ENABLE=1, MSIX_ENABLE=1u<<15
};

bool rp1_pci_description(const void *dtb,size_t bytes)
{
    const unsigned char *p;
    uint32_t n;
    static const char path[]="/axi/pcie@1000120000",type[]="brcm,bcm2712-pcie";
    if (!dt_property(dtb,bytes,path,"compatible",&p,&n) || n!=sizeof(type)) { return false; }
    for (unsigned i=0;i<n;++i) {
        if (p[i]!=(unsigned char)type[i]) { return false; }
    }
    return dt_property(dtb,bytes,path,"reg",&p,&n) && n==16 &&
           dt_cell(p)==0x10 && dt_cell(p+4)==0x00120000 &&
           !dt_cell(p+8) && dt_cell(p+12)==RP1_PCIE_SPAN;
}

static bool read(const struct xhci_observer *io,uint32_t offset,uint32_t *value)
{
    return io && io->read32 && io->span>=4 && offset<=io->span-4 &&
           io->read32(io->context,offset,value) && *value!=UINT32_MAX;
}

static bool write_verify(const struct xhci_observer *io,rp1_pci_write write,unsigned offset,uint32_t value)
{
    uint32_t observed;
    return write(io->context,offset,value) && read(io,offset,&observed) && observed==value;
}

static bool capability(const struct xhci_observer *io,struct rp1_msix *out)
{
    uint32_t pointer;
    if (!read(io,RP1_PCI_CONFIG_DATA+0x34,&pointer)) { return false; }
    uint64_t visited=0;
    unsigned offset=pointer&255;
    while (offset) {
        if (offset<0x40 || offset>0xfc || (offset&3) || (visited>>(offset/4)&1)) { return false; }
        visited|=1ULL<<(offset/4);
        uint32_t header;
        if (!read(io,RP1_PCI_CONFIG_DATA+offset,&header)) { return false; }
        if ((header&255)==5 && (header&(1u<<16))) { out->msi_enabled=true; }
        if ((header&255)==0x11) {
            uint32_t table,pba;
            if (offset>0xf4 || out->capability ||
                !read(io,RP1_PCI_CONFIG_DATA+offset+4,&table) || !read(io,RP1_PCI_CONFIG_DATA+offset+8,&pba)) { return false; }
            unsigned entries=((header>>16)&0x7ff)+1;
            /* The C0 BAR0 is 16 KiB and its PBA is outside the table's page. */
            unsigned table_offset=table&~7u,pba_offset=pba&~7u;
            unsigned pba_bytes=((entries+63)/64)*8;
            if ((table|pba)&7 || table_offset>=RP1_BAR0_BYTES || entries*16>RP1_BAR0_BYTES-table_offset ||
                pba_offset>=RP1_BAR0_BYTES || pba_bytes>RP1_BAR0_BYTES-pba_offset ||
                (table_offset<pba_offset+pba_bytes && pba_offset<table_offset+entries*16)) { return false; }
            out->capability=offset;
            out->control=header>>16;
            out->entries=entries;
            out->table_bus+=table_offset;
            out->pba_bus+=pba_offset;
        }
        offset=(header>>8)&255;
    }
    return out->capability!=0;
}

static bool root_header(const struct xhci_observer *io,struct rp1_pci_header *root)
{
    return read(io,RP1_PCI_LINK_STATUS,&root->link) && read(io,HEADER,&root->header) && read(io,BUS_NUMBERS,&root->buses);
}

static enum rp1_pci_result read_endpoint(const struct xhci_observer *io,rp1_pci_write write,
                                         unsigned secondary,struct rp1_msix *out)
{
    uint32_t selector;
    if (!read(io,RP1_PCI_CONFIG_INDEX,&selector)) { return RP1_PCI_SELECTOR; }

    struct rp1_msix result={.bus=secondary};
    enum rp1_pci_result status=RP1_PCI_SELECTOR;
    if (write_verify(io,write,RP1_PCI_CONFIG_INDEX,(uint32_t)result.bus<<20)) {
        status=RP1_PCI_ENDPOINT;
        uint32_t id,command,header,bar0,bar1;
        if (read(io,RP1_PCI_CONFIG_DATA,&id) && id==0x00011de4 &&
            read(io,RP1_PCI_CONFIG_DATA+4,&command) && (command&0x00100002)==0x00100002 &&
            read(io,RP1_PCI_CONFIG_DATA+HEADER,&header) && !(header&0x00ff0000) &&
            read(io,RP1_PCI_CONFIG_DATA+0x10,&bar0) && !(bar0&7) &&
            read(io,RP1_PCI_CONFIG_DATA+0x14,&bar1) && !(bar1&7)) {
            result.table_bus=result.pba_bus=bar0&~15u;
            result.peripheral_bus=bar1&~15u;
            status=capability(io,&result) ? RP1_PCI_OK : RP1_PCI_CAPABILITY;
        }
    }
    if (!write_verify(io,write,RP1_PCI_CONFIG_INDEX,selector)) { return RP1_PCI_RESTORE; }
    if (status==RP1_PCI_OK) { *out=result; }
    return status;
}

enum rp1_pci_result rp1_msix_read(const struct xhci_observer *io,rp1_pci_write write,
                                  struct rp1_pci_header *bridge,struct rp1_msix *out)
{
    struct rp1_pci_header root;
    if (!write || !out || !bridge || !root_header(io,&root)) { return RP1_PCI_BRIDGE; }
    *bridge=root;
    if ((root.link&0x70)!=0x30 || (!(root.link&0x80) && (root.header>>16&0x7f)!=1)) { return RP1_PCI_LINK; }
    unsigned primary=root.buses&255,secondary=root.buses>>8&255,subordinate=root.buses>>16&255;
    if (!secondary || primary==secondary || subordinate<secondary) { return RP1_PCI_BUS; }
    return read_endpoint(io,write,secondary,out);
}

enum rp1_pci_result rp1_msix_read_unnumbered(const struct xhci_observer *io,rp1_pci_write write,
                                           uint64_t uart,struct rp1_msix *out)
{
    struct rp1_pci_header root;
    if (!write || !uart || !out || !root_header(io,&root)) { return RP1_PCI_BRIDGE; }
    if ((root.link&0xf0)!=0xb0 || (root.header>>16&0x7f)!=1) { return RP1_PCI_LINK; }
    if (root.buses&BUS_NUMBERS_MASK) { return RP1_PCI_BUS; }

    uint32_t buses=root.buses | (PROBE_SECONDARY_BUS<<8) | (PROBE_SECONDARY_BUS<<16);
    enum rp1_pci_result status=RP1_PCI_BUS_SETUP;
    struct rp1_msix result;
    if (write_verify(io,write,BUS_NUMBERS,buses)) {
        uint32_t link;
        status=read(io,RP1_PCI_LINK_STATUS,&link) && (link&0xf0)==0xb0 ?
            read_endpoint(io,write,PROBE_SECONDARY_BUS,&result) : RP1_PCI_LINK;
    }
    /* A reported write failure can still change the register. Restore it on every attempted setup. */
    if (!write_verify(io,write,BUS_NUMBERS,root.buses)) { return RP1_PCI_BUS_RESTORE; }
    if (status!=RP1_PCI_OK) { return status; }

    uint64_t live_uart;
    if (!rp1_pci_cpu_address(io,result.peripheral_bus+0x30000,0x100,&live_uart) || live_uart!=uart) {
        return RP1_PCI_UART;
    }
    *out=result;
    return RP1_PCI_OK;
}

bool rp1_pci_cpu_address(const struct xhci_observer *io,uint64_t bus,uint32_t bytes,uint64_t *cpu)
{
    if (!bytes || !cpu) { return false; }
    uint64_t result=0;
    bool found=false;
    for (unsigned i=0;i<OUTBOUND_COUNT;++i) {
        uint32_t low,high,base_limit,base_high,limit_high;
        if (!read(io,0x400c+8*i,&low) || !read(io,0x4010+8*i,&high) ||
            !read(io,0x4070+4*i,&base_limit) || !read(io,0x4080+8*i,&base_high) ||
            !read(io,0x4084+8*i,&limit_high)) { return false; }
        uint64_t start=(uint64_t)((base_high&255)<<12 | (base_limit>>4&0xfff))<<20;
        uint64_t limit=(uint64_t)((limit_high&255)<<12 | (base_limit>>20))<<20;
        uint64_t pci=(uint64_t)high<<32|low;
        if (!(start|limit|pci) || start>limit || bus<pci) { continue; }
        uint64_t span=limit-start+(1u<<20),delta=bus-pci;
        if (bytes>span || delta>span-bytes) { continue; }
        if (found) { return false; }
        found=true;
        result=start+delta;
    }
    if (found) { *cpu=result; }
    return found;
}

static unsigned bar_offset(unsigned bar)
{ return bar<EXTENDED_BAR_FIRST ? 0x402c+8*(bar-1) : 0x40d4+8*(bar-EXTENDED_BAR_FIRST); }

static unsigned remap_offset(unsigned bar)
{ return bar<EXTENDED_BAR_FIRST ? 0x40ac+8*(bar-1) : 0x410c+8*(bar-EXTENDED_BAR_FIRST); }

enum rp1_mip_aperture rp1_mip_aperture_read(const struct xhci_observer *io,struct rp1_mip_window *out)
{
    struct rp1_mip_window window={0};
    uint32_t msi_low,msi_high;
    if (!read(io,BRIDGE_MSI_LO,&msi_low) || !read(io,BRIDGE_MSI_HI,&msi_high)) { return RP1_MIP_UNAVAILABLE; }
    uint64_t msi_page=(uint64_t)msi_high<<32|(msi_low&~(RP1_MIP_PAGE_BYTES-1));
    unsigned overlaps=(msi_low&1) && msi_page==RP1_MIP_DOORBELL;
    for (unsigned i=1;i<=INBOUND_COUNT;++i) {
        unsigned bar=bar_offset(i),remap=remap_offset(i);
        uint32_t low,high,cpu_low,cpu_high;
        if (!read(io,bar,&low) || !read(io,bar+4,&high) ||
            !read(io,remap,&cpu_low) || !read(io,remap+4,&cpu_high)) { return RP1_MIP_UNAVAILABLE; }
        unsigned size=low&INBOUND_SIZE_MASK;
        if (!size) {
            if (!(low|high|cpu_low|cpu_high) && i>=EXTENDED_BAR_FIRST && !window.vacant_bar) { window.vacant_bar=i; }
            continue;
        }
        if (size>21 && size<INBOUND_4K) { return RP1_MIP_UNAVAILABLE; }
        uint64_t bus=(uint64_t)high<<32|(low&~(uint32_t)INBOUND_SIZE_MASK);
        uint64_t bytes=1ULL<<(size>=INBOUND_4K ? size-16 : size+15);
        if (bus&(bytes-1)) { return RP1_MIP_UNAVAILABLE; }
        if (RP1_MIP_DOORBELL<bus || RP1_MIP_DOORBELL-bus>=bytes) { continue; }
        ++overlaps;
        uint64_t target=(uint64_t)cpu_high<<32|cpu_low;
        if (bytes==RP1_MIP_PAGE_BYTES && target==(RP1_MIP_CPU|REMAP_ENABLE)) { window.mapped_bar=i; }
    }
    enum rp1_mip_aperture result=RP1_MIP_UNMAPPED;
    if (overlaps) {
        result=overlaps==1 && window.mapped_bar ? RP1_MIP_MAPPED : RP1_MIP_CONFLICT;
        window.vacant_bar=0;
        if (result==RP1_MIP_CONFLICT) { window.mapped_bar=0; }
    }
    if (out) { *out=window; }
    return result;
}

enum rp1_mip_test_result rp1_mip_aperture_test(const struct xhci_observer *io,rp1_pci_write write,
                                               const struct rp1_msix *endpoint,unsigned *bar)
{
    struct rp1_mip_window window;
    if (!write || !endpoint || !endpoint->capability || !bar || endpoint->msi_enabled ||
        (endpoint->control&MSIX_ENABLE) || rp1_mip_aperture_read(io,&window)!=RP1_MIP_UNMAPPED ||
        !window.vacant_bar) { return RP1_MIP_TEST_REFUSED; }
    *bar=window.vacant_bar;
    unsigned config=bar_offset(*bar),remap=remap_offset(*bar);
    /* The vacant entry starts at zero. Publish PCI decoding after the target is verified. */
    bool mapped=write_verify(io,write,config+4,RP1_MIP_DOORBELL>>32) &&
        write_verify(io,write,remap+4,RP1_MIP_CPU>>32) &&
        write_verify(io,write,remap,(uint32_t)RP1_MIP_CPU|REMAP_ENABLE) &&
        write_verify(io,write,config,(uint32_t)RP1_MIP_DOORBELL|INBOUND_4K) &&
        rp1_mip_aperture_read(io,&window)==RP1_MIP_MAPPED && window.mapped_bar==*bar;

    /* A failed write can still reach the bridge. Verify decoding is off before clearing the target. */
    if (!write_verify(io,write,config,0)) { return RP1_MIP_TEST_RESTORE; }
    bool restored=write_verify(io,write,remap,0);
    restored&=write_verify(io,write,remap+4,0);
    restored&=write_verify(io,write,config+4,0);
    if (!restored) { return RP1_MIP_TEST_RESTORE; }
    return mapped ? RP1_MIP_TEST_OK : RP1_MIP_TEST_SETUP;
}
