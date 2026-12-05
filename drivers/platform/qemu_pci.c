#include "qemu_pci.h"
#include "dt_property.h"
#include "resources.h"

static uint64_t be64(const unsigned char *data)
{
    uint64_t n=0;
    for (unsigned i=0;i<8;++i) { n=n<<8|data[i]; }
    return n;
}
static uint32_t get(uintptr_t address,unsigned reg)
{ return *(volatile uint32_t *)(address+reg); }
static void set(uintptr_t address,unsigned reg,uint32_t value)
{
    *(volatile uint32_t *)(address+reg)=value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void command(uintptr_t address,uint16_t value)
{
    *(volatile uint16_t *)(address+4)=value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool find(uintptr_t dtb,uint32_t key,bool by_id,unsigned index,uintptr_t *config)
{
    const unsigned char *p;
    uint32_t bytes;
    if (!config || !dt_property((const void *)dtb,0x200000,"/pcie@10000000","reg",&p,&bytes) ||
        bytes!=16 || be64(p)!=0x4010000000ULL || be64(p+8)!=0x10000000) { return false; }
    for (unsigned slot=1;slot<32;++slot) {
        uintptr_t device=0x4010000000ULL+((uintptr_t)slot<<15);
        if ((get(device,0)&0xffff)==0xffff) { continue; }
        unsigned count=get(device,0x0c)&0x00800000 ? 8 : 1;
        for (unsigned function=0;function<count;++function) {
            uintptr_t candidate=device+((uintptr_t)function<<12);
            uint32_t id=get(candidate,0);
            if ((id&0xffff)!=0xffff && (by_id ? id : get(candidate,8)>>8)==key) {
                if (!index--) { *config=candidate;return true; }
            }
        }
    }
    return false;
}
bool qemu_pci_find(uintptr_t dtb,uint32_t class_code,uintptr_t *config)
{ return find(dtb,class_code,false,0,config); }
bool qemu_pci_find_nth(uintptr_t dtb,uint32_t class_code,unsigned index,uintptr_t *config)
{ return find(dtb,class_code,false,index,config); }
bool qemu_pci_find_id(uintptr_t dtb,uint32_t id,uintptr_t *config)
{ return find(dtb,id,true,0,config); }

bool qemu_pci_open_bar(struct qemu_pci *pci,const char *owner,uintptr_t config,uintptr_t mmio,size_t aperture,unsigned index)
{
    if (pci->ticket || index>=6 || !config || !aperture || (aperture&(aperture-1)) || (mmio&(aperture-1))) { return false; }
    unsigned reg=0x10+index*4;
    uint32_t bar=get(config,reg);
    unsigned type=bar&7;
    uint16_t old=(uint16_t)get(config,4);
    if ((type!=0 && type!=4) || (type==4 && index==5) || (old&6)) { return false; }
    const struct resource_range ranges[]={{RESOURCE_MMIO,0,config,4096},{RESOURCE_MMIO,0,mmio,aperture}};
    unsigned ticket=resource_acquire(owner,ranges,2);
    if (!ticket) { return false; }
    uint32_t high=type==4 ? get(config,reg+4) : 0;
    *pci=(struct qemu_pci){.config=config,.mmio=mmio,.ticket=ticket,.bar_index=index,
        .bar=bar,.high=high,.command=old,.wide=type==4};
    set(config,reg,UINT32_MAX);
    if (pci->wide) { set(config,reg+4,UINT32_MAX); }
    uint64_t mask=get(config,reg)&~15u;
    mask|=(uint64_t)(pci->wide ? get(config,reg+4) : UINT32_MAX)<<32;
    uint64_t size=0-mask;
    if (!size || (size&(size-1)) || size>aperture) { (void)qemu_pci_close(pci);return false; }
    pci->bar_size=(size_t)size;
    if (pci->wide) { set(config,reg+4,0); }
    set(config,reg,(uint32_t)mmio|(bar&15u));
    command(config,old|6|0x400);
    if ((get(config,reg)&~15u)==mmio && (get(config,4)&0x406)==0x406) { return true; }
    (void)qemu_pci_close(pci);return false;
}
bool qemu_pci_open(struct qemu_pci *pci,const char *owner,uintptr_t config,uintptr_t mmio,size_t aperture)
{ return qemu_pci_open_bar(pci,owner,config,mmio,aperture,0); }

bool qemu_pci_close(struct qemu_pci *pci)
{
    if (!pci->ticket) { return true; }
    unsigned reg=0x10+pci->bar_index*4;
    command(pci->config,pci->command&~6u);
    set(pci->config,reg,pci->bar);
    if (pci->wide) { set(pci->config,reg+4,pci->high); }
    command(pci->config,pci->command);
    if (get(pci->config,reg)!=pci->bar || (pci->wide && get(pci->config,reg+4)!=pci->high) ||
        (uint16_t)get(pci->config,4)!=pci->command ||
        !resource_release(pci->ticket)) { return false; }
    *pci=(struct qemu_pci){0};return true;
}
