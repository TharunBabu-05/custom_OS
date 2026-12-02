/* QEMU-only PCI bootstrap for the optional qemu-xhci validation device. */
#include "xhci_test.h"
#include "console.h"
#include "cpu.h"
#include "dt_property.h"
#include "irq.h"
#include "mmu.h"
#include "resources.h"
#include "smp.h"
static struct xhci_test_memory memory;
static struct xhci_test_state state;
static unsigned ticket;
static struct irq_worker_route irq_route;
static struct xhci_irq_probe irq_probe;
static uint64_t be64(const unsigned char *p)
{ uint64_t value=0; for (unsigned i=0;i<8;++i) { value=value<<8|p[i]; } return value; }
static bool rd(void *context,uint32_t offset,uint32_t *value)
{
    __asm__ volatile("dmb sy" ::: "memory"); *value=*(volatile uint32_t *)((uintptr_t)context+offset);
    __asm__ volatile("dmb sy" ::: "memory"); return true;
}
static bool wr(void *context,uint32_t offset,uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory"); *(volatile uint32_t *)((uintptr_t)context+offset)=value;
    __asm__ volatile("dsb sy" ::: "memory"); return true;
}
static bool dma(void *context,const void *address,size_t length,uint64_t *bus)
{
    (void)context;
    uintptr_t physical=(uintptr_t)address;
    if (!bus || !resource_contains(ticket,RESOURCE_DMA_MEMORY,0,physical,length) ||
        !mmu_dma_buffer(physical,length)) { return false; }
    *bus=physical;
    return true;
}
static void barrier(void *context) { (void)context; __asm__ volatile("dsb sy" ::: "memory"); }
static uint64_t ticks(void *context) { (void)context; return timer_ticks(); }
static bool wait_irq(void *context,unsigned count)
{
    const struct irq_worker_route *route=context;
    uint64_t start=timer_ticks(),limit=timer_frequency();
    do {
        struct smp_spi_result result=smp_spi_read(route->worker);
        if (result.errors || result.received>count) { return false; }
        if (result.received==count) { return true; }
        __asm__ volatile("yield");
    } while (timer_ticks()-start<limit);
    return false;
}
static bool legacy_irq_available(void *pci,uint32_t command)
{
    if (!(command&(1u<<20))) { return true; }
    uint32_t value;
    rd(pci,0x34,&value);
    unsigned at=value&255;
    uint64_t seen=0;
    while (at) {
        if (at<0x40 || at>0xfc || (at&3) || ((seen>>(at/4))&1)) { return false; }
        seen|=1ULL<<(at/4);
        rd(pci,at,&value);
        unsigned type=value&255;
        if ((type==5 && (value&(1u<<16))) || (type==0x11 && (value&(1u<<31)))) { return false; }
        at=(value>>8)&255;
    }
    return true;
}
static bool restore_pci(void *pci,uint32_t bar,uint32_t high,uint32_t command)
{
    wr(pci,4,command&0xffffu&~6u);
    wr(pci,0x10,bar);wr(pci,0x14,high);wr(pci,4,command&0xffffu);
    uint32_t low_now,high_now,command_now;
    rd(pci,0x10,&low_now);rd(pci,0x14,&high_now);rd(pci,4,&command_now);
    return low_now==bar && high_now==high && ((command_now^command)&0xffffu)==0;
}
static bool run(uintptr_t dtb,uintptr_t uart_base,bool enumerate,struct block_device *storage,const char *affinity)
{
    (void)uart_base;
    if (state.attempted || ticket) { xhci_test_report(XHCI_TEST_USED,&state); return false; }
    const unsigned char *p; uint32_t n;
    if (!dt_property((const void *)dtb,0x200000,"/pcie@10000000","reg",&p,&n) ||
        n!=16 || be64(p)!=0x4010000000ULL || be64(p+8)!=0x10000000) {
        console_write("QEMU xHCI test unavailable: unsupported ECAM layout.\n"); return false;
    }
    uintptr_t pci=0;
    unsigned slot;
    for (slot=1;slot<32;++slot) {
        uintptr_t candidate=0x4010000000ULL+(slot<<15); uint32_t id,class;
        rd((void *)candidate,0,&id); rd((void *)candidate,8,&class);
        if (id==0x000d1b36 && (class>>8)==0x0c0330) { pci=candidate; break; }
    }
    if (!pci) { console_write("No qemu-xhci attached; use scripts/test-usb-qemu.ps1.\n"); return false; }
    uint32_t bar,high,command;
    rd((void *)pci,0x10,&bar); rd((void *)pci,0x14,&high); rd((void *)pci,4,&command);
    if ((bar&15)!=4) { console_write("QEMU xHCI BAR is not supported 64-bit memory.\n"); return false; }
    unsigned intid=0;
    if (affinity) {
        uint32_t pin;
        rd((void *)pci,0x3c,&pin);
        intid=gic_virt_pci_irq((const void *)dtb,0x200000,slot,(pin>>8)&255);
        if (!intid || !legacy_irq_available((void *)pci,command)) {
            console_write("QEMU xHCI INTx route unverified.\n");return false;
        }
    }
    enum { DMA_PAGES=(sizeof(memory)+PAGE_SIZE-1)/PAGE_SIZE };
    uint64_t physical=0;
    struct xhci_test_memory *workspace=&memory;
    if (page_pool_range(PAGE_POOL_DMA).size) {
        if (!page_pool_alloc(PAGE_POOL_DMA,DMA_PAGES,(struct memory_range){0,PMM_ADDRESS_LIMIT},&physical)) {
            console_write("QEMU xHCI test refused: DMA pool exhausted.\n");return false;
        }
        workspace=(void *)(uintptr_t)physical;
    }
    const struct resource_range claims[]={
        {RESOURCE_MMIO,0,pci,0x1000},{RESOURCE_MMIO,0,0x10000000,0x4000},
        {RESOURCE_DMA_MEMORY,0,(uintptr_t)workspace,sizeof(*workspace)}
    };
    ticket=resource_acquire("qemu-xhci",claims,3);
    if (!ticket) {
        if (physical) { (void)page_free_run(physical,DMA_PAGES); }
        console_write("QEMU xHCI test refused: resource claim unavailable.\n");return false;
    }
    /* Only this known emulator device is configured. No bridge reset. */
    wr((void *)pci,4,command&0xffffu&~6u);
    wr((void *)pci,0x10,0x10000004); wr((void *)pci,0x14,0);
    uint32_t enabled=(command&0xffffu)|6u;
    if (affinity) { enabled&=~(1u<<10); }
    wr((void *)pci,4,enabled);
    console_write("QEMU qemu-xhci BAR0=0x10000000; command/event DMA test.\n");
    struct xhci_test_io io={{rd,(void *)0x10000000,0x4000},wr,dma,barrier,ticks,timer_frequency()};
    struct usb_device_info info;
    bool routed=false,route_clean=true;
    struct smp_spi_result deliveries={0};
    enum xhci_test_result r;
    if (affinity) {
        routed=xhci_irq_prepare(&irq_probe,&io,wait_irq,&irq_route) &&
            irq_worker_open(&irq_route,"xhci-intx-test",intid,affinity,xhci_irq_ack,&irq_probe);
        if (routed) {
            r=xhci_ring_irq_test(&irq_probe,workspace,&state);
            unsigned worker=irq_route.worker;
            route_clean=irq_worker_close(&irq_route,!state.attempted || state.halted);
            deliveries=smp_spi_read(worker);
        } else {
            route_clean=!irq_route.ticket;
            r=XHCI_TEST_IRQ;
        }
    } else {
        r=storage ? xhci_storage_start(&io,workspace,&state,&info,storage) :
            enumerate ? xhci_device_test(&io,workspace,&state,&info) : xhci_ring_test(&io,workspace,&state);
    }
    bool restored=false;
    if (route_clean && (!state.attempted || (affinity && state.halted))) {
        if (restore_pci((void *)pci,bar,high,command) && resource_release(ticket)) {
            ticket=0;
            restored=!physical || page_free_run(physical,DMA_PAGES);
        }
    }
    if (affinity) {
        if (!routed) {
            console_write(restored ? "QEMU xHCI worker IRQ route unavailable. Resources restored.\n" :
                "FAIL: QEMU xHCI worker IRQ setup or restoration.\n");
            return false;
        }
        console_write("QEMU xHCI INTx cpu=");console_write(affinity);
        console_write(" intid=");console_u64(intid);
        console_write(" received=");console_u64(deliveries.received);
        console_write(" errors=");console_u64(deliveries.errors);console_write("\n");
        if (r==XHCI_TEST_OK && deliveries.received==4 && !deliveries.errors && restored) {
            xhci_test_report(r,&state);
            console_write("PASS: xHCI worker acknowledged four INTx events; route, PCI config and DMA restored.\n");
            return true;
        }
        console_write("FAIL: QEMU xHCI worker IRQ delivery, completion or restoration.\n");
        if (r!=XHCI_TEST_OK) { xhci_test_report(r,&state); }
        return false;
    }
    if (!storage || r!=XHCI_TEST_OK) { xhci_test_report(r,&state); }
    if (enumerate && r==XHCI_TEST_OK) { usb_device_report(&info); }
    if (storage) { xhci_storage_info(); }
    return r==XHCI_TEST_OK;
}
void platform_usb_test(uintptr_t dtb,uintptr_t uart_base) { (void)run(dtb,uart_base,false,NULL,NULL); }
void platform_usb_irq_test(uintptr_t dtb,const char *affinity) { (void)run(dtb,0,false,NULL,affinity); }
void platform_usb_enumerate(uintptr_t dtb,uintptr_t uart_base) { (void)run(dtb,uart_base,true,NULL,NULL); }
bool platform_usb_storage_attach(uintptr_t dtb,uintptr_t uart_base,struct block_device *device)
{ return run(dtb,uart_base,true,device,NULL); }
