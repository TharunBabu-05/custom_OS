/* Polled NVMe NVM queues. Each transfer owns one PRP page. */
#include "qemu_peripherals.h"
#include "qemu_pci.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include <string.h>

enum { DEPTH=16,DMA_PAGES=5,BAR=0x10010000,APERTURE=0x4000 };
struct queue { uint32_t *submission;volatile uint32_t *completion;unsigned tail,head,phase; };
struct nvme {
    struct qemu_pci pci;
    struct queue queues[2];
    uint64_t physical,sectors;
    uint32_t namespace_id;
    unsigned ticket,step,commands,timeout_ms;
    bool ready;
};
static struct nvme controller;

static uint32_t read_reg(unsigned offset) { return *(volatile uint32_t *)(uintptr_t)(BAR+offset); }
static void write_reg(unsigned offset,uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(BAR+offset)=value;
}
static void write_address(unsigned offset,uint64_t value)
{ write_reg(offset,(uint32_t)value);write_reg(offset+4,(uint32_t)(value>>32)); }

static bool ready(bool want)
{
    uint64_t start=timer_ticks(),limit=timer_frequency()/1000*controller.timeout_ms;
    do {
        uint32_t status=read_reg(0x1c);
        if ((bool)(status&1)==want) { return !want || !(status&2); }
        if (want && (status&2)) { return false; }
    } while (timer_ticks()-start<limit);
    return false;
}

static enum block_result submit(unsigned id,unsigned opcode,uint32_t ns,uint64_t prp,uint32_t a,uint32_t b,uint32_t c)
{
    struct queue *q=&controller.queues[id];
    unsigned cid=(++controller.commands)&0xffffu;
    uint32_t *sq=q->submission+16*q->tail;
    memset(sq,0,64);sq[0]=opcode|(cid<<16);sq[1]=ns;
    sq[6]=(uint32_t)prp;sq[7]=(uint32_t)(prp>>32);sq[10]=a;sq[11]=b;sq[12]=c;
    q->tail=(q->tail+1)%DEPTH;
    write_reg(0x1000+2*id*controller.step,q->tail);
    volatile uint32_t *cq=q->completion+4*q->head;
    uint64_t start=timer_ticks(),limit=timer_frequency()/1000*controller.timeout_ms;
    while (((cq[3]>>16)&1)!=q->phase) {
        if (read_reg(0x1c)&2) { controller.ready=false;return BLOCK_IO; }
        if (timer_ticks()-start>=limit) { controller.ready=false;return BLOCK_TIMEOUT; }
    }
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t status=cq[3],info=cq[2];
    q->head=(q->head+1)%DEPTH;
    if (!q->head) { q->phase^=1; }
    write_reg(0x1000+(2*id+1)*controller.step,q->head);
    if ((status&0xffff)!=cid || (info>>16)!=id || (info&0xffff)!=q->tail) {
        controller.ready=false;return BLOCK_IO;
    }
    return (status&0x0ffe0000u) ? BLOCK_IO : BLOCK_OK;
}

static uint64_t buffer(void) { return controller.physical+4*PAGE_SIZE; }

static bool shutdown(void)
{
    controller.ready=false;
    if (controller.pci.mmio) {
        write_reg(0x14,0);
        if (!ready(false) || !qemu_pci_close(&controller.pci)) { return false; }
    }
    if (controller.ticket && !resource_release(controller.ticket)) { return false; }
    if (controller.physical && !page_free_run(controller.physical,DMA_PAGES)) { return false; }
    controller=(struct nvme){0};return true;
}

static bool start(uintptr_t dtb)
{
    uintptr_t config;
    if (!mmu_enabled() || !timer_frequency() || controller.pci.ticket ||
        !qemu_pci_find(dtb,0x010802,&config) ||
        !qemu_pci_open(&controller.pci,"qemu-nvme",config,BAR,APERTURE)) { return false; }
    uint32_t cap=read_reg(0),high=read_reg(4);
    controller.timeout_ms=((cap>>24)+1)*500;
    if (controller.timeout_ms>5000) { controller.timeout_ms=5000; }
    controller.step=4u<<(high&15u);
    if ((read_reg(0x14)&1) || !ready(false)) { (void)qemu_pci_close(&controller.pci);return false; }
    if ((cap&65535)<DEPTH-1 || !(high&32) || (high&0xf0000) || controller.step>1024 ||
        !page_pool_alloc(PAGE_POOL_DMA,DMA_PAGES,(struct memory_range){0,PMM_ADDRESS_LIMIT},&controller.physical)) { goto fail; }
    uint64_t base=controller.physical;
    const struct resource_range range={RESOURCE_DMA_MEMORY,0,base,DMA_PAGES*PAGE_SIZE};
    controller.ticket=resource_acquire("qemu-nvme-dma",&range,1);
    if (!controller.ticket || !mmu_dma_buffer(base,DMA_PAGES*PAGE_SIZE)) { goto fail; }
    memset((void *)(uintptr_t)base,0,DMA_PAGES*PAGE_SIZE);
    for (unsigned i=0;i<2;++i) {
        controller.queues[i]=(struct queue){(void *)(uintptr_t)(base+2*i*PAGE_SIZE),
            (void *)(uintptr_t)(base+(2*i+1)*PAGE_SIZE),0,0,1};
    }
    write_reg(0x24,(DEPTH-1)<<16|(DEPTH-1));
    write_address(0x28,base);write_address(0x30,base+PAGE_SIZE);
    write_reg(0x14,1|(6u<<16)|(4u<<20));
    if (!ready(true) || submit(0,6,0,buffer(),1,0,0)!=BLOCK_OK) { goto fail; }
    const unsigned char *data=(const void *)(uintptr_t)buffer();
    if (!data[0] && !data[1]) { goto fail; }
    if (submit(0,6,0,buffer(),2,0,0)!=BLOCK_OK) { goto fail; }
    memcpy(&controller.namespace_id,data,sizeof(controller.namespace_id));
    if (!controller.namespace_id || submit(0,6,controller.namespace_id,buffer(),0,0,0)!=BLOCK_OK) { goto fail; }
    memcpy(&controller.sectors,data,sizeof(controller.sectors));
    unsigned format=data[26]&15;
    const unsigned char *lba=data+128+4*format;
    if (!controller.sectors || format>data[25] || (data[26]&0x70) || lba[0] || lba[1] || lba[2]!=9) { goto fail; }
    if (submit(0,5,0,base+3*PAGE_SIZE,(DEPTH-1)<<16|1,1,0)!=BLOCK_OK ||
        submit(0,1,0,base+2*PAGE_SIZE,(DEPTH-1)<<16|1,(1u<<16)|1,0)!=BLOCK_OK) { goto fail; }
    controller.ready=true;return true;
fail:
    (void)shutdown();return false;
}

static enum block_result io(uint64_t sector,void *data,bool write)
{
    if (!controller.ready) { return BLOCK_NOT_READY; }
    if (sector>=controller.sectors) { return BLOCK_RANGE; }
    void *bounce=(void *)(uintptr_t)buffer();
    if (write) { memcpy(bounce,data,512); }
    enum block_result status=submit(1,write ? 1 : 2,controller.namespace_id,buffer(),(uint32_t)sector,(uint32_t)(sector>>32),0);
    if (!write && status==BLOCK_OK) { memcpy(data,bounce,512); }
    return status;
}

static bool write_fixture(void)
{
    unsigned char original[512],test[512],observed[512];
    static const char marker[]="OUROS NVME SCRATCH";
    if (controller.sectors<2 || io(0,original,false)!=BLOCK_OK || !crypto_equal(original,marker,sizeof(marker)-1)) { return false; }
    uint64_t last=controller.sectors-1;
    if (io(last,original,false)!=BLOCK_OK) { return false; }
    for (unsigned i=0;i<sizeof(test);++i) { test[i]=(unsigned char)(i*53+17); }
    bool good=io(last,test,true)==BLOCK_OK && submit(1,0,controller.namespace_id,0,0,0,0)==BLOCK_OK &&
        io(last,observed,false)==BLOCK_OK && crypto_equal(test,observed,sizeof(test));
    bool restored=io(last,original,true)==BLOCK_OK && submit(1,0,controller.namespace_id,0,0,0,0)==BLOCK_OK &&
        io(last,observed,false)==BLOCK_OK && crypto_equal(original,observed,sizeof(original));
    return good && restored;
}

bool qemu_nvme_command(const char *line,uintptr_t dtb)
{
    bool write=qemu_command_is(line,"nvmetest write");
    if (!write && !qemu_command_is(line,"nvmetest")) { return false; }
    if (!start(dtb)) { console_write("NVMe initialization failed.\n");return true; }
    console_write("NVMe namespace=");console_u64(controller.namespace_id);
    console_write(" sectors=");console_u64(controller.sectors);console_write("\n");
    unsigned char first[512],again[512];
    bool good=io(0,first,false)==BLOCK_OK;
    for (unsigned i=0;good && i<2*DEPTH;++i) {
        good=io(0,again,false)==BLOCK_OK && crypto_equal(first,again,sizeof(first));
    }
    good=good && io(controller.sectors,again,false)==BLOCK_RANGE && (!write || write_fixture());
    bool restored=shutdown();
    console_write(good && restored ? (write ? "PASS: NVMe write, flush, readback, restore and queue wrap.\n" :
        "PASS: NVMe namespace reads, bounds and queue wrap.\n") : "NVMe test failed or scratch marker missing.\n");
    return true;
}
