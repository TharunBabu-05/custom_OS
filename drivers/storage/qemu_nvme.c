/* Polled NVMe NVM queues. Each transfer owns one PRP page. */
#include "qemu_peripherals.h"
#include "qemu_pci.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "smmuv3.h"
#include "smp.h"
#include <string.h>

enum { DEPTH=16,DMA_PAGES=5,APERTURE=0x4000 };
struct queue { uint32_t *submission;volatile uint32_t *completion;unsigned tail,head,phase; };
struct nvme {
    struct qemu_pci pci;
    struct smmu_domain domain;
    struct pci_msix msix;
    struct queue queues[2];
    uint64_t physical,dma,sectors;
    uint32_t namespace_id;
    unsigned ticket,step,commands,timeout_ms,sectors_per_lba;
    bool ready,fail_next_read;
};
static struct nvme controller[2];

static uint32_t read_reg(struct nvme *nv,unsigned offset) { return *(volatile uint32_t *)(uintptr_t)(nv->pci.mmio+offset); }
static void write_reg(struct nvme *nv,unsigned offset,uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(nv->pci.mmio+offset)=value;
}
static void write_address(struct nvme *nv,unsigned offset,uint64_t value)
{ write_reg(nv,offset,(uint32_t)value);write_reg(nv,offset+4,(uint32_t)(value>>32)); }

static bool ready(struct nvme *nv,bool want)
{
    uint64_t start=timer_ticks(),limit=timer_frequency()/1000*nv->timeout_ms;
    do {
        uint32_t status=read_reg(nv,0x1c);
        if ((bool)(status&1)==want) { return !want || !(status&2); }
        if (want && (status&2)) { return false; }
    } while (timer_ticks()-start<limit);
    return false;
}

static enum block_result submit(struct nvme *nv,unsigned id,unsigned opcode,uint32_t ns,uint64_t prp,uint32_t a,uint32_t b,uint32_t c)
{
    struct queue *q=&nv->queues[id];
    unsigned cid=(++nv->commands)&0xffffu;
    uint32_t *sq=q->submission+16*q->tail;
    memset(sq,0,64);sq[0]=opcode|(cid<<16);sq[1]=ns;
    sq[6]=(uint32_t)prp;sq[7]=(uint32_t)(prp>>32);sq[10]=a;sq[11]=b;sq[12]=c;
    q->tail=(q->tail+1)%DEPTH;
    write_reg(nv,0x1000+2*id*nv->step,q->tail);
    volatile uint32_t *cq=q->completion+4*q->head;
    uint64_t start=timer_ticks(),limit=timer_frequency()/1000*nv->timeout_ms;
    while (((cq[3]>>16)&1)!=q->phase) {
        if (read_reg(nv,0x1c)&2) { nv->ready=false;return BLOCK_IO; }
        if (timer_ticks()-start>=limit) { nv->ready=false;return BLOCK_TIMEOUT; }
    }
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t status=cq[3],info=cq[2];
    q->head=(q->head+1)%DEPTH;
    if (!q->head) { q->phase^=1; }
    write_reg(nv,0x1000+(2*id+1)*nv->step,q->head);
    if ((status&0xffff)!=cid || (info>>16)!=id || (info&0xffff)!=q->tail) {
        nv->ready=false;return BLOCK_IO;
    }
    return (status&0x0ffe0000u) ? BLOCK_IO : BLOCK_OK;
}

static void *buffer(struct nvme *nv) { return (void *)(uintptr_t)(nv->physical+4*PAGE_SIZE); }
static uint64_t buffer_dma(struct nvme *nv) { return nv->dma+4*PAGE_SIZE; }

static bool shutdown(struct nvme *nv)
{
    nv->ready=false;
    if (nv->pci.mmio) {
        write_reg(nv,0x14,0);
        if (!ready(nv,false) || !qemu_pci_msix_close(&nv->msix,true) || !smmu_unbind(&nv->domain) ||
            !qemu_pci_close(&nv->pci)) { return false; }
    }
    if (nv->ticket && !resource_release(nv->ticket)) { return false; }
    if (nv->physical && !page_free_run(nv->physical,DMA_PAGES)) { return false; }
    *nv=(struct nvme){0};return true;
}

static bool signal_ack(void *context) { (void)context;return true; }
static bool start(struct nvme *nv,uintptr_t dtb,unsigned index,const char *irq_cpu)
{
    uintptr_t config;
    if (!mmu_enabled() || !timer_frequency() || nv->pci.ticket ||
        !qemu_pci_find_nth(dtb,0x010802,index,&config) ||
        !qemu_pci_open(&nv->pci,"qemu-nvme",config,0,APERTURE)) {
        console_write("NVMe ECAM or BAR unavailable.\n");return false;
    }
    uint32_t cap=read_reg(nv,0),high=read_reg(nv,4);
    nv->timeout_ms=((cap>>24)+1)*500;
    if (nv->timeout_ms>5000) { nv->timeout_ms=5000; }
    nv->step=4u<<(high&15u);
    if ((read_reg(nv,0x14)&1) || !ready(nv,false)) { (void)qemu_pci_close(&nv->pci);return false; }
    if ((cap&65535)<DEPTH-1 || !(high&32) || (high&0xf0000) || nv->step>1024 ||
        !page_pool_alloc(PAGE_POOL_DMA,DMA_PAGES,(struct memory_range){0,PMM_ADDRESS_LIMIT},&nv->physical)) { goto fail; }
    uint64_t base=nv->physical;
    nv->dma=base;
    const struct resource_range range={RESOURCE_DMA_MEMORY,0,base,DMA_PAGES*PAGE_SIZE};
    nv->ticket=resource_acquire("qemu-nvme-dma",&range,1);
    if (!nv->ticket || !mmu_dma_buffer(base,DMA_PAGES*PAGE_SIZE)) { goto fail; }
    if (!smmu_bind(&nv->domain,qemu_pci_requester(config),base,DMA_PAGES*PAGE_SIZE) ||
        (irq_cpu && (smmu_enabled() || !qemu_pci_msix_open(&nv->msix,&nv->pci,0,irq_cpu,signal_ack,nv)))) { goto fail; }
    memset((void *)(uintptr_t)base,0,DMA_PAGES*PAGE_SIZE);
    for (unsigned i=0;i<2;++i) {
        nv->queues[i]=(struct queue){(void *)(uintptr_t)(base+2*i*PAGE_SIZE),
            (void *)(uintptr_t)(base+(2*i+1)*PAGE_SIZE),0,0,1};
    }
    write_reg(nv,0x24,(DEPTH-1)<<16|(DEPTH-1));
    write_address(nv,0x28,nv->dma);write_address(nv,0x30,nv->dma+PAGE_SIZE);
    write_reg(nv,0x14,1|(6u<<16)|(4u<<20));
    if (!ready(nv,true) || submit(nv,0,6,0,buffer_dma(nv),1,0,0)!=BLOCK_OK) {
        console_write("NVMe controller enable or Identify failed, CSTS=");console_hex(read_reg(nv,0x1c));console_write("\n");
        goto fail;
    }
    const unsigned char *data=buffer(nv);
    if (!data[0] && !data[1]) { goto fail; }
    if (submit(nv,0,6,0,buffer_dma(nv),2,0,0)!=BLOCK_OK) { goto fail; }
    memcpy(&nv->namespace_id,data,sizeof(nv->namespace_id));
    if (!nv->namespace_id || submit(nv,0,6,nv->namespace_id,buffer_dma(nv),0,0,0)!=BLOCK_OK) { goto fail; }
    memcpy(&nv->sectors,data,sizeof(nv->sectors));
    unsigned format=data[26]&15;
    const unsigned char *lba=data+128+4*format;
    if (!nv->sectors || format>data[25] || (data[26]&0x70) || lba[0] || lba[1] ||
        lba[2]<9 || lba[2]>12) { goto fail; }
    nv->sectors_per_lba=1u<<(lba[2]-9);
    if (nv->sectors>UINT64_MAX/nv->sectors_per_lba) { goto fail; }
    nv->sectors*=nv->sectors_per_lba;
    if (submit(nv,0,5,0,nv->dma+3*PAGE_SIZE,(DEPTH-1)<<16|1,1u|(nv->msix.irq ? 2u : 0u),0)!=BLOCK_OK ||
        submit(nv,0,1,0,nv->dma+2*PAGE_SIZE,(DEPTH-1)<<16|1,(1u<<16)|1,0)!=BLOCK_OK) { goto fail; }
    nv->ready=true;return true;
fail:
    (void)shutdown(nv);return false;
}

static enum block_result io(struct nvme *nv,uint64_t sector,void *data,bool write)
{
    if (!nv->ready) { return BLOCK_NOT_READY; }
    if (sector>=nv->sectors) { return BLOCK_RANGE; }
    uint64_t lba=sector/nv->sectors_per_lba;
    unsigned offset=(unsigned)(sector%nv->sectors_per_lba)*512;
    unsigned char *bounce=buffer(nv);
    enum block_result status=BLOCK_OK;
    if (!write || nv->sectors_per_lba>1) {
        status=submit(nv,1,2,nv->namespace_id,buffer_dma(nv),(uint32_t)lba,(uint32_t)(lba>>32),0);
    }
    if (status!=BLOCK_OK) { return status; }
    if (!write) {
        memcpy(data,bounce+offset,512);
        return BLOCK_OK;
    }
    memcpy(bounce+offset,data,512);
    return submit(nv,1,1,nv->namespace_id,buffer_dma(nv),(uint32_t)lba,(uint32_t)(lba>>32),0);
}

static enum block_result device_read(void *context,uint64_t lba,unsigned char *data)
{
    struct nvme *nv=context;
    if (nv->fail_next_read) { nv->fail_next_read=false;return BLOCK_IO; }
    return io(nv,lba,data,false);
}
bool qemu_nvme_fault(unsigned index)
{
    if (index>=2 || !controller[index].ready) { return false; }
    controller[index].fail_next_read=true;return true;
}
static enum block_result device_write(void *context,uint64_t lba,const unsigned char *data)
{ return io(context,lba,(void *)data,true); }
static enum block_result device_flush(void *context)
{
    struct nvme *nv=context;
    return nv->ready ? submit(nv,1,0,nv->namespace_id,0,0,0,0) : BLOCK_NOT_READY;
}
bool qemu_nvme_attach(uintptr_t dtb,unsigned index,struct block_device *device)
{
    if (index>=2 || !device || !start(&controller[index],dtb,index,NULL)) { return false; }
    *device=(struct block_device){.name="nvme",.sectors=controller[index].sectors,.capacity_known=true,
        .context=&controller[index],.read=device_read,.write=device_write,.flush=device_flush};
    return true;
}
bool qemu_nvme_detach(unsigned index)
{ return index<2 && shutdown(&controller[index]); }

static bool write_fixture(struct nvme *nv)
{
    unsigned char original[512],test[512],observed[512],neighbor[512];
    static const char marker[]="OUROS NVME SCRATCH";
    if (nv->sectors<2 || io(nv,0,original,false)!=BLOCK_OK || !crypto_equal(original,marker,sizeof(marker)-1)) { return false; }
    uint64_t last=nv->sectors-1;
    if (io(nv,last,original,false)!=BLOCK_OK || io(nv,last-1,neighbor,false)!=BLOCK_OK) { return false; }
    for (unsigned i=0;i<sizeof(test);++i) { test[i]=(unsigned char)(i*53+17); }
    bool good=io(nv,last,test,true)==BLOCK_OK && submit(nv,1,0,nv->namespace_id,0,0,0,0)==BLOCK_OK &&
        io(nv,last,observed,false)==BLOCK_OK && crypto_equal(test,observed,sizeof(test)) &&
        io(nv,last-1,observed,false)==BLOCK_OK && crypto_equal(neighbor,observed,sizeof(neighbor));
    bool restored=io(nv,last,original,true)==BLOCK_OK && submit(nv,1,0,nv->namespace_id,0,0,0,0)==BLOCK_OK &&
        io(nv,last,observed,false)==BLOCK_OK && crypto_equal(original,observed,sizeof(original));
    return good && restored;
}

bool qemu_nvme_command(const char *line,uintptr_t dtb)
{
    bool write=qemu_command_is(line,"nvmetest write"),isolation=qemu_command_is(line,"nvmetest smmu");
    bool msix=true;
    const char prefix[]="nvmetest msix ";
    for (unsigned i=0;prefix[i];++i) { if (line[i]!=prefix[i]) { msix=false;break; } }
    if (!write && !isolation && !msix && !qemu_command_is(line,"nvmetest")) { return false; }
    if (isolation && !smmu_enabled()) { console_write("Run smmu on first.\n");return true; }
    struct nvme *nv=&controller[0];
    if (!start(nv,dtb,0,msix ? line+sizeof(prefix)-1 : NULL)) { console_write("NVMe initialization failed.\n");return true; }
    console_write("NVMe namespace=");console_u64(nv->namespace_id);
    console_write(" sectors=");console_u64(nv->sectors);console_write("\n");
    unsigned char first[512],again[512];
    bool good=io(nv,0,first,false)==BLOCK_OK;
    for (unsigned i=0;good && i<2*DEPTH;++i) {
        good=io(nv,0,again,false)==BLOCK_OK && crypto_equal(first,again,sizeof(first));
    }
    good=good && io(nv,nv->sectors,again,false)==BLOCK_RANGE && (!write || write_fixture(nv));
    if (msix) {
        uint64_t start_ticks=timer_ticks();
        struct smp_spi_result result;
        do { result=smp_spi_read(nv->msix.route.worker); }
        while (!result.received && timer_ticks()-start_ticks<timer_frequency()/4);
        good=good && result.received && !result.errors;
        console_write("MSI-X SPI=");console_u64(nv->msix.irq);
        console_write(" delivered=");console_u64(result.received);
        console_write(" cpu=");console_u64(nv->msix.route.worker+1);console_write("\n");
    }
    if (isolation) {
        uint64_t guard=0;
        good=good && page_pool_alloc(PAGE_POOL_DMA,1,(struct memory_range){0,PMM_ADDRESS_LIMIT},&guard);
        if (guard) {
            unsigned char *bytes=(void *)(uintptr_t)guard;
            memset(bytes,0x5a,PAGE_SIZE);
            unsigned sid=nv->domain.sid;
            enum block_result r=submit(nv,1,2,nv->namespace_id,guard,0,0,0);
            bool fault=smmu_write_fault(sid,guard);
            console_write("NVMe DMA denied event=");console_u64(fault);
            console_write(" completion=");console_u64(r);console_write("\n");
            /* The controller can complete the command even when the
             * interconnect discarded the memory write. Verify both outcomes
             * at the SMMU and in the destination page. */
            good=fault && good;
            for (unsigned i=0;i<PAGE_SIZE;++i) { if (bytes[i]!=0x5a) { good=false;break; } }
        }
        bool stopped=shutdown(nv);
        if (guard && stopped) { stopped=page_free(guard); }
        console_write(good && stopped ? "PASS: mapped NVMe DMA worked; SMMUv3 blocked an unmapped DMA write.\n" :
            "FAIL: SMMUv3 DMA test or cleanup.\n");
        return true;
    }
    bool restored=shutdown(nv);
    console_write(good && restored ? (write ? "PASS: NVMe write, flush, readback, restore and queue wrap.\n" :
        msix ? "PASS: NVMe MSI-X routed and restored.\n" : "PASS: NVMe namespace reads, bounds and queue wrap.\n") : "NVMe test failed or scratch marker missing.\n");
    return true;
}
