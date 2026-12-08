#include "ourhv.h"
#include "ourhv_internal.h"
#include "console.h"
#include "cpu.h"
#include "heap.h"
#include "irq.h"
#include "kfile.h"
#include "memory.h"
#include "process.h"
#include "sha256.h"
#include "crypto.h"
#include "smp.h"
#include "vfs.h"
#include <string.h>

extern int ourhv_run(void);
static bool available;
static struct hv_vm guests[HV_VMS];
static uint64_t serial;
extern int ourhv_enter(struct hv_context *,uint64_t deadline,bool interrupt,uint64_t root,unsigned cpu,struct fp_state *);

void ourhv_init(unsigned long boot_el) { available=boot_el==2; }
bool ourhv_available(void) { return available; }
static bool hv_same(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }
bool hv_data_path(const char *path)
{
    const char *prefix="/data/";
    while (*prefix && *prefix==*path) { ++prefix;++path; }
    return !*prefix && *path;
}
static bool terminated(const char *text,size_t size)
{
    for (size_t i=0;i<size;++i) { if (!text[i]) { return true; } }
    return false;
}

bool ourhv_command(const char *line)
{
    if (hv_same(line,"hvinfo")) {
        unsigned live=0,pages=0;
        for (unsigned i=0;i<HV_VMS;++i) {
            if (guests[i].token) { ++live;pages+=guests[i].mem.used; }
        }
        console_write("OurHV v2 VMs=");console_u64(live);console_write(" pages=");console_u64(pages);
        console_write(available ? " EL2 ready\n" : " EL2 unavailable\n");return true;
    }
    const char *name="hvtest";
    while (*name && *line==*name) { ++line;++name; }
    if (*line || *name) { return false; }
    if (!available) {
        console_write("OurHV requires QEMU virtualization=on and an EL2 boot.\n");
        return true;
    }
    uint64_t flags=irq_save();
    int result=ourhv_run();
    irq_restore(flags);
    console_write(result==1 ? "PASS: OurHV guest boot, stage-2 RAM, HVC, trapped MMIO and unmapped IPA.\n" :
                             "FAIL: OurHV guest stopped before completing its probe.\n");
    return true;
}

uint64_t hv_domain_owner(const struct hv_vm *vm)
{ return UINT64_MAX-64-(uint64_t)(vm-guests); }

static struct hv_vm *lookup(uint64_t owner,uint64_t token)
{
    unsigned at=token&255;
    if (!at || at>HV_VMS) { return NULL; }
    struct hv_vm *vm=&guests[at-1];
    return vm->token==token && vm->owner==owner && !vm->running ? vm : NULL;
}

static void network_deliver(struct hv_vm *from,struct hv_vm *to)
{
    struct hv_network *src=&from->network,*dst=&to->network;
    if (!src->tx_size || src->tx_copied || dst->rx_size) { return; }
    memcpy(dst->rx,src->tx,src->tx_size);
    dst->rx_copied=dst->rx_size=src->tx_size;
    src->tx_size=0;
    hv_devices_poll(to);
}

static void network_forward(struct hv_vm *vm)
{
    if (!vm->network_peer) { return; }
    struct hv_vm *peer=lookup(vm->owner,vm->network_peer);
    if (peer && peer->network_peer==vm->token) {
        network_deliver(vm,peer);
        network_deliver(peer,vm);
    }
}

static enum fs_result network_link(struct hv_vm *vm,uint64_t token)
{
    if (!token) {
        struct hv_vm *peer=lookup(vm->owner,vm->network_peer);
        if (peer) { peer->network_peer=0; }
        vm->network_peer=0;
        return FS_OK;
    }
    struct hv_vm *peer=lookup(vm->owner,token);
    if (!peer || peer==vm) { return FS_BAD_HANDLE; }
    if (!vm->network.enabled || !peer->network.enabled) { return FS_NOT_READY; }
    if (vm->network_peer || peer->network_peer || vm->network.tx_copied || peer->network.tx_copied) {
        return FS_BUSY;
    }
    vm->network_peer=peer->token;
    peer->network_peer=vm->token;
    network_forward(vm);
    return FS_OK;
}

static void destroy(struct hv_vm *vm)
{
    (void)network_link(vm,0);
    hv_console_close(vm);
    hv_detach_disk(vm);
    hv_memory_destroy(&vm->mem);
    memset(vm,0,sizeof(*vm));
}

static struct hv_vm *create(uint64_t owner)
{
    for (unsigned i=0;i<HV_VMS;++i) {
        struct hv_vm *vm=&guests[i];
        if (vm->token) { continue; }
        if (serial==UINT64_MAX>>8) { return NULL; }
        vm->token=(++serial<<8)|(i+1);
        vm->owner=owner;
        if (!hv_memory_init(&vm->mem) || !hv_console_open(vm)) { destroy(vm);return NULL; }
        vm->regs.sctlr=0x30d00800;
        vm->regs.pstate=0x3c5;
        vm->gic.enabled=0xffff;
        vm->clock_base=timer_ticks();
        return vm;
    }
    return NULL;
}

void ourhv_close_owner(uint64_t owner)
{
    for (unsigned i=0;i<HV_VMS;++i) {
        if (guests[i].token && guests[i].owner==owner && !guests[i].running) { destroy(&guests[i]); }
    }
}

static void record(struct hv_vm *vm,const struct hv_context *regs,unsigned reason,uint64_t ipa,uint64_t value)
{
    if (vm->event_count==HV_EVENTS) {
        vm->event_at=(vm->event_at+1)%HV_EVENTS;
        --vm->event_count;
        ++vm->lost;
    }
    unsigned at=(vm->event_at+vm->event_count++)%HV_EVENTS;
    vm->events[at]=(struct uos_hv_event){reason,regs->pc,regs->esr,ipa,value};
}

static bool valid_pstate(uint64_t pstate)
{
    uint64_t mode=pstate&15;
    return !(pstate&~UINT64_C(0xf00003cf)) && (mode==5 || mode==4 || mode==0);
}

static bool valid_entry(struct hv_vm *vm,uint64_t pc)
{
    unsigned rights;
    return !(pc&3) && hv_page_at(&vm->mem,pc,&rights) && (rights&HV_RAM_EXEC);
}

static struct hv_gic *cpu_gic(struct hv_vm *vm,unsigned cpu)
{
    return cpu ? &vm->secondary_gic : &vm->gic;
}

static bool psci(struct hv_vm *vm,struct hv_context *r,unsigned cpu)
{
    int64_t result=0;
    switch ((uint32_t)r->x[0]) {
    case 0x84000000:result=0x00010000;break;
    case 0x84000002:
        if (cpu) { vm->secondary_online=false; }
        else { result=-3; }
        break;
    case 0x84000003:
    case 0xc4000003:
        if (r->x[1]>1) { result=-2;break; }
        if (!r->x[1] || vm->secondary_online) { result=-4;break; }
        uint64_t entry=r->x[0]==0x84000003 ? (uint32_t)r->x[2] : r->x[2];
        if (!valid_entry(vm,entry)) { result=-9;break; }
        vm->secondary_regs=(struct hv_context){.pc=entry,.pstate=0x3c5,.sctlr=0x30d00800};
        memset(&vm->fp[1],0,sizeof(vm->fp[1]));
        vm->fp_used[1]=false;
        vm->secondary_regs.x[0]=r->x[0]==0x84000003 ? (uint32_t)r->x[3] : r->x[3];
        vm->secondary_gic=(struct hv_gic){.enabled=0xffff};
        memset(vm->sgi_sources[1],0,sizeof(vm->sgi_sources[1]));
        vm->secondary_online=true;
        break;
    case 0x84000004:
    case 0xc4000004:
        result=r->x[1]>1 || r->x[2] ? -2 : r->x[1] && !vm->secondary_online;
        break;
    case 0x84000008:vm->halted=true;break;
    case 0x8400000a:
        switch (r->x[1]) {
        case 0x84000000:case 0x84000002:case 0x84000003:case 0xc4000003:
        case 0x84000004:case 0xc4000004:case 0x84000008:case 0x8400000a:break;
        default:result=-1;break;
        }
        break;
    default:return false;
    }
    r->x[0]=(uint64_t)result;
    return true;
}

static bool guest_gic(struct hv_vm *vm,unsigned cpu,uint64_t ipa,bool write,uint32_t *value)
{
    struct hv_gic *g=cpu_gic(vm,cpu);
    if (ipa==HV_GICD+0xf00 && write) {
        unsigned filter=(*value>>24)&3,targets=(*value>>16)&255,id=*value&15;
        if (filter==1) { targets=3u^(1u<<cpu); }
        if (filter==2) { targets=1u<<cpu; }
        if (filter==3) { targets=0; }
        for (unsigned peer=0;peer<2;++peer) {
            if (!(targets&(1u<<peer)) || (peer && !vm->secondary_online)) { continue; }
            vm->sgi_sources[peer][id]|=1u<<cpu;
            cpu_gic(vm,peer)->pending|=1ULL<<id;
        }
        return true;
    }
    if (ipa==HV_GICD+4 && !write) { *value=1|(1u<<5);return true; }
    if (ipa>=HV_GICD+0x800 && ipa<HV_GICD+0x820 && !write) {
        *value=0x01010101u<<cpu;
        return true;
    }
    if (!hv_gic_mmio(g,ipa,write,value)) { return false; }
    if (ipa==HV_GICD && write) { vm->gic.distributor=g->distributor; }
    if (ipa==HV_GICC+12 && *value<16) {
        unsigned id=*value;
        uint8_t *sources=&vm->sgi_sources[cpu][id];
        if (*sources) {
            unsigned source=(unsigned)__builtin_ctz((unsigned)*sources);
            *sources&=~(1u<<source);
            *value|=source<<10;
        }
        if (!*sources) { g->pending&=~(1ULL<<id); }
    }
    return true;
}

/* Hardware omits ISV for writeback addressing. Decode the single-register
 * word forms for a flat guest and publish writeback only after MMIO succeeds. */
static bool writeback_mmio(struct hv_vm *vm,struct hv_context *r,unsigned cpu,uint64_t ipa,bool write)
{
    unsigned rights;
    uint8_t bytes[4];
    if ((r->sctlr&1) || (r->pc&3) || !hv_page_at(&vm->mem,r->pc,&rights) || !(rights&HV_RAM_EXEC) ||
        !hv_memory_copy(&vm->mem,r->pc,bytes,sizeof(bytes),false,false)) { return false; }
    uint32_t insn=(uint32_t)bytes[0]|(uint32_t)bytes[1]<<8|(uint32_t)bytes[2]<<16|(uint32_t)bytes[3]<<24;
    unsigned mode=(insn>>10)&3u;
    if ((insn&0xffe00000u)!=(write ? 0xb8000000u : 0xb8400000u) || (mode!=1 && mode!=3)) { return false; }
    unsigned reg=insn&31u,base=(insn>>5)&31u;
    if (reg==base && base!=31) { return false; }
    uint64_t *address=base==31 ? ((r->pstate&1) ? &r->sp1 : &r->sp0) : &r->x[base];
    unsigned immediate=(insn>>12)&511u;
    uint64_t next=*address+(uint64_t)(immediate>=256 ? (int)immediate-512 : (int)immediate);
    if ((mode==3 ? next : *address)!=ipa || (ipa&3)) { return false; }
    uint32_t value=reg<31 ? (uint32_t)r->x[reg] : 0;
    if (!guest_gic(vm,cpu,ipa,write,&value) && !hv_device_mmio(vm,ipa,write,&value)) { return false; }
    *address=next;
    if (!write && reg<31) { r->x[reg]=value; }
    record(vm,r,HV_EXIT_MMIO,ipa,value);r->pc+=4;
    return true;
}

static unsigned emulate(struct hv_vm *vm,struct hv_context *r,unsigned cpu)
{
    if (r->exit_kind==2) { record(vm,r,HV_EXIT_BUDGET,0,0);return HV_EXIT_BUDGET; }
    if (r->exit_kind!=1) {
        vm->halted=true;
        record(vm,r,HV_EXIT_FAULT,0,0);
        return HV_EXIT_FAULT;
    }
    unsigned ec=(r->esr>>26)&63u;
    if (ec==7 && !vm->fp_used[cpu]) { vm->fp_used[cpu]=true;return 0; }
    if (ec==0x16) {
        unsigned call=r->esr&65535u;
        if (!call && psci(vm,r,cpu)) {
            if (!vm->halted) { return 0; }
            record(vm,r,HV_EXIT_HALT,0,0);return HV_EXIT_HALT;
        }
        unsigned reason=call==0x82 ? HV_EXIT_HALT : HV_EXIT_HVC;
        if (reason==HV_EXIT_HALT) { vm->halted=true; }
        record(vm,r,reason,call,r->x[0]);
        return reason;
    }
    if (ec==1) {
        record(vm,r,HV_EXIT_WAIT,0,0);r->pc+=4;return HV_EXIT_WAIT;
    }
    /* Preserve the guest counter epoch without exposing the host counter. */
    if (ec==0x18 && (r->esr&UINT64_C(0x1fffc1f))==UINT64_C(0x32f801)) {
        unsigned reg=(r->esr>>5)&31u;
        if (reg<31) { r->x[reg]=timer_ticks()-vm->clock_base; }
        r->pc+=4;
        return 0;
    }
    uint64_t ipa=(r->sctlr&1) ? ((r->hpfar&UINT64_C(0xfffffffff0))<<8)|(r->far&4095) : r->far;
    if ((ec==0x24 || ec==0x25) && !(r->esr&((1u<<10)|(1u<<7)))) {
        bool write=(r->esr&(1u<<6))!=0;
        unsigned dfsc=r->esr&63u;
        if (write && (dfsc>=13 && dfsc<=15) && hv_write_fault(&vm->mem,ipa)) { return 0; }
        if (dfsc>=4 && dfsc<=7 && !(r->esr&(1u<<24)) && writeback_mmio(vm,r,cpu,ipa,write)) { return 0; }
        unsigned access=(r->esr>>22)&3u;
        bool narrow=access<2 && ipa>=HV_GICD+0x400 && ipa<HV_GICD+0x440;
        if (dfsc>=4 && dfsc<=7 && (r->esr&(1u<<24)) && !(r->esr&(1u<<21)) &&
            (narrow || access==2) && !(ipa&((1u<<access)-1))) {
            unsigned reg=(r->esr>>16)&31u;
            uint32_t value=reg<31 ? (uint32_t)r->x[reg] : 0;
            bool handled;
            if (narrow) {
                uint32_t word=0;
                uint64_t aligned=ipa&~UINT64_C(3);
                unsigned shift=(ipa&3)*8,mask=access ? 0xffffu : 0xffu;
                handled=guest_gic(vm,cpu,aligned,false,&word);
                if (handled && write) {
                    word=(word&~(mask<<shift))|((value&mask)<<shift);
                    handled=guest_gic(vm,cpu,aligned,true,&word);
                } else { value=(word>>shift)&mask; }
            } else { handled=guest_gic(vm,cpu,ipa,write,&value) || hv_device_mmio(vm,ipa,write,&value); }
            if (handled) {
                if (!write && reg<31) { r->x[reg]=value; }
                record(vm,r,HV_EXIT_MMIO,ipa,value);r->pc+=4;return 0;
            }
        }
    }
    vm->halted=true;
    record(vm,r,HV_EXIT_FAULT,ipa,r->far);
    return HV_EXIT_FAULT;
}

static unsigned run(struct hv_vm *vm,unsigned usec)
{
    if (vm->halted || (!vm->started && !valid_entry(vm,vm->regs.pc))) { return 0; }
    uint64_t budget=(timer_frequency()*usec+999999)/1000000;
    uint64_t end=timer_ticks()+budget;
    vm->running=vm->started=true;
    unsigned cpu=vm->secondary_online ? vm->next_cpu : 0;
    vm->next_cpu=cpu^1;
    struct hv_context *regs=cpu ? &vm->secondary_regs : &vm->regs;
    struct hv_gic *gic=cpu_gic(vm,cpu);
    unsigned reason=0;
    for (unsigned i=0;i<128 && !reason;++i) {
        hv_devices_poll(vm);
        uint64_t now=timer_ticks();
        if ((int64_t)(now-end)>=0) { reason=HV_EXIT_BUDGET;break; }
        uint64_t timer=1ULL<<HV_IRQ_TIMER,deadline=end;
        int64_t remaining=(int64_t)(regs->cntv_cval-(now-vm->clock_base));
        if ((regs->cntv_ctl&3u)==1 && remaining<=0) {
            gic->pending|=timer;
        } else { gic->pending&=~timer; }
        if ((regs->cntv_ctl&3u)==1 && remaining>0 && (uint64_t)remaining<end-now) {
            deadline=now+(uint64_t)remaining;
        }
        gic->distributor=vm->gic.distributor;
        regs->cnt_offset=vm->clock_base;
        uint64_t flags=irq_save();
        int ok=ourhv_enter(regs,deadline,hv_gic_irq(gic)<64,vm->mem.tables[0]|
            ((uint64_t)(vm-guests+2)<<48),cpu,vm->fp_used[cpu] ? &vm->fp[cpu] : NULL);
        irq_restore(flags);
        if (ok) { vm->halted=true;reason=HV_EXIT_FAULT; }
        else if (!(regs->exit_kind==2 && deadline!=end && (int64_t)(timer_ticks()-deadline)>=0)) {
            reason=emulate(vm,regs,cpu);
        }
        if (cpu && !vm->secondary_online && !reason) { reason=HV_EXIT_WAIT; }
    }
    vm->running=false;
    return reason ? reason : HV_EXIT_BUDGET;
}

#define SNAPSHOT_VERSION 3u
struct snapshot {
    uint8_t tag[8],digest[32],disk_digest[32];
    uint64_t version,clock,slot_count,dirty,flags;
    struct hv_context regs;
    struct hv_gic gic;
    struct hv_virtio devices[2];
    char disk[RAMFS_PATH_MAX];
    struct hv_slot slots[HV_SLOTS];
};
struct snapshot_cpus {
    struct hv_context secondary;
    struct hv_gic gic;
    uint64_t online,next;
    uint8_t sources[2][16];
};
struct snapshot_runtime {
    uint32_t fp_mask,network;
    uint32_t rx_size,rx_copied,tx_size,tx_copied;
    struct hv_virtio net_device;
    unsigned char fp[2][sizeof(struct fp_state)];
    uint8_t rx[HV_FRAME_MAX],tx[HV_FRAME_MAX];
};

static size_t snapshot_extra(uint64_t version)
{
    switch (version) {
    case 2: return sizeof(struct snapshot_cpus);
    case SNAPSHOT_VERSION: return sizeof(struct snapshot_cpus)+sizeof(struct snapshot_runtime);
    default: return 0;
    }
}
static const unsigned char tag[8]={'O','U','R','H','V','C','P',0};

static bool hash_disk(struct hv_vm *vm,unsigned char out[32])
{
    struct sha256 sum;sha256_init(&sum);
    uint8_t data[512];
    for (uint64_t off=0;off<vm->disk_bytes;off+=512) {
        if (!hv_disk_read(vm,off/512,data)) { return false; }
        sha256_update(&sum,data,512);
    }
    sha256_final(&sum,out);
    return true;
}

static void hash_snapshot(const void *bytes,size_t length,unsigned char out[32])
{
    struct sha256 sum;sha256_init(&sum);
    size_t at=offsetof(struct snapshot,disk_digest);
    sha256_update(&sum,(const uint8_t *)bytes+at,length-at);sha256_final(&sum,out);
}

static enum fs_result save(struct hv_vm *vm,const char *path)
{
    if (!hv_network_valid(vm)) { return FS_CORRUPT; }
    unsigned version=vm->network.enabled || vm->fp_used[0] || vm->fp_used[1] ? SNAPSHOT_VERSION : 2;
    unsigned dirty=0;
    for (unsigned i=0;i<vm->mem.used;++i) { dirty+=vm->mem.pages[i].dirty; }
    size_t bytes=sizeof(struct snapshot)+snapshot_extra(version)+dirty*(sizeof(uint64_t)+PAGE_SIZE);
    if (bytes>vfs_write_limit(path)) { return FS_FILE_TOO_LARGE; }
    struct snapshot *header=kvmalloc(bytes);
    if (!header) { return FS_NO_MEMORY; }
    memset(header,0,sizeof(*header));
    memcpy(header->tag,tag,sizeof(tag));
    header->version=version;
    header->clock=timer_ticks()-vm->clock_base;
    header->slot_count=vm->mem.slot_count;header->dirty=dirty;
    header->flags=vm->started|(vm->halted<<1);
    header->regs=vm->regs;header->gic=vm->gic;
    memcpy(header->devices,vm->dev,sizeof(vm->dev));
    memcpy(header->disk,vm->disk_path,sizeof(header->disk));
    memcpy(header->slots,vm->mem.slots,sizeof(header->slots));
    struct snapshot_cpus *cpus=(void *)(header+1);
    memset(cpus,0,sizeof(*cpus));
    cpus->secondary=vm->secondary_regs;cpus->gic=vm->secondary_gic;
    cpus->online=vm->secondary_online;cpus->next=vm->next_cpu;
    memcpy(cpus->sources,vm->sgi_sources,sizeof(cpus->sources));
    if (version==SNAPSHOT_VERSION) {
        struct snapshot_runtime *runtime=(void *)(cpus+1);
        memset(runtime,0,sizeof(*runtime));
        for (unsigned cpu=0;cpu<2;++cpu) {
            if (!vm->fp_used[cpu]) { continue; }
            runtime->fp_mask|=1u<<cpu;
            memcpy(runtime->fp[cpu],&vm->fp[cpu],sizeof(vm->fp[cpu]));
        }
        if (vm->network.enabled) {
            runtime->network=1;
            runtime->net_device=vm->network.device;
            runtime->rx_size=vm->network.rx_size;runtime->rx_copied=vm->network.rx_copied;
            runtime->tx_size=vm->network.tx_size;runtime->tx_copied=vm->network.tx_copied;
            memcpy(runtime->rx,vm->network.rx,runtime->rx_copied);
            memcpy(runtime->tx,vm->network.tx,runtime->tx_size);
        }
    }
    enum fs_result result=FS_IO;
    if (hash_disk(vm,header->disk_digest)) {
        uint8_t *raw=(uint8_t *)(header+1)+snapshot_extra(version);
        for (unsigned i=0;i<vm->mem.used;++i) {
            struct hv_page *p=&vm->mem.pages[i];
            if (!p->dirty) { continue; }
            uint64_t index=i;
            memcpy(raw,&index,sizeof(index));
            memcpy(raw+sizeof(index),(void *)(uintptr_t)p->physical,PAGE_SIZE);
            raw+=sizeof(index)+PAGE_SIZE;
        }
        hash_snapshot(header,bytes,header->digest);
        result=vfs_write(path,header,bytes);
        if (result==FS_OK) { result=vfs_data_sync(); }
    }
    (void)kfree(header);
    return result;
}

static bool restore_pages(struct hv_vm *vm,const struct snapshot *header)
{
    for (unsigned i=0;i<header->slot_count;++i) {
        const struct hv_slot *s=&header->slots[i];
        if (s->first!=vm->mem.used || !hv_map(&vm->mem,s->ipa,s->count,s->rights)) { return false; }
    }
    const uint8_t *raw=(const uint8_t *)(header+1);
    raw+=snapshot_extra(header->version);
    uint64_t next=0;
    for (unsigned i=0;i<header->dirty;++i) {
        uint64_t page;
        memcpy(&page,raw,sizeof(page));
        if (page<next || page>=vm->mem.used) { return false; }
        unsigned slot=0;
        while (slot+1<vm->mem.slot_count && vm->mem.slots[slot+1].first<=page) { ++slot; }
        const struct hv_slot *s=&vm->mem.slots[slot];
        if (!hv_memory_copy(&vm->mem,s->ipa+(page-s->first)*PAGE_SIZE,(void *)(raw+sizeof(page)),PAGE_SIZE,true,true)) {
            return false;
        }
        next=page+1;raw+=sizeof(page)+PAGE_SIZE;
    }
    return true;
}

static bool restore_state(struct hv_vm *vm,const struct snapshot *header)
{
    if (!valid_pstate(header->regs.pstate) || header->flags>3 ||
        (header->regs.cntv_ctl&~7ULL) || (header->regs.sctlr&(1ULL<<25)) ||
        !terminated(header->disk,sizeof(header->disk))) { return false; }
    if (!restore_pages(vm,header)) { return false; }
    if (*header->disk && !hv_attach_disk(vm,header->disk)) { return false; }
    uint8_t disk_digest[32];
    if (!hash_disk(vm,disk_digest) || !crypto_equal(disk_digest,header->disk_digest,sizeof(disk_digest))) {
        return false;
    }
    vm->regs=header->regs;
    vm->clock_base=timer_ticks()-header->clock;
    vm->gic=header->gic;
    memcpy(vm->dev,header->devices,sizeof(vm->dev));
    vm->started=(header->flags&1)!=0;
    vm->halted=(header->flags&2)!=0;
    if (header->version>=2) {
        const struct snapshot_cpus *cpus=(const void *)(header+1);
        if (cpus->online>1 || cpus->next>1 || (cpus->online && (!valid_pstate(cpus->secondary.pstate) ||
            (cpus->secondary.cntv_ctl&~7ULL) || (cpus->secondary.sctlr&(1ULL<<25))))) { return false; }
        for (unsigned cpu=0;cpu<2;++cpu) {
            for (unsigned id=0;id<16;++id) { if (cpus->sources[cpu][id]&~3u) { return false; } }
        }
        vm->secondary_regs=cpus->secondary;vm->secondary_gic=cpus->gic;
        vm->secondary_online=cpus->online!=0;vm->next_cpu=(unsigned)cpus->next;
        memcpy(vm->sgi_sources,cpus->sources,sizeof(vm->sgi_sources));
        if (header->version==SNAPSHOT_VERSION) {
            const struct snapshot_runtime *runtime=(const void *)(cpus+1);
            if (runtime->network>1 || (runtime->fp_mask&~3u)) { return false; }
            for (unsigned cpu=0;cpu<2;++cpu) {
                if (!(runtime->fp_mask&(1u<<cpu))) { continue; }
                vm->fp_used[cpu]=true;
                memcpy(&vm->fp[cpu],runtime->fp[cpu],sizeof(vm->fp[cpu]));
            }
            if (runtime->network) {
                vm->network.enabled=true;
                vm->network.device=runtime->net_device;
                vm->network.rx_size=runtime->rx_size;vm->network.rx_copied=runtime->rx_copied;
                vm->network.tx_size=runtime->tx_size;vm->network.tx_copied=runtime->tx_copied;
                if (!hv_network_valid(vm)) { return false; }
                memcpy(vm->network.rx,runtime->rx,runtime->rx_copied);
                memcpy(vm->network.tx,runtime->tx,runtime->tx_size);
            }
        }
    }
    return true;
}

static enum fs_result load(uint64_t owner,const char *path,uint64_t *handle)
{
    uint32_t bytes;
    enum fs_result result=vfs_file_size(path,&bytes);
    if (result!=FS_OK) { return result; }
    if (bytes<sizeof(struct snapshot) ||
        bytes>sizeof(struct snapshot)+snapshot_extra(SNAPSHOT_VERSION)+HV_PAGES*(sizeof(uint64_t)+PAGE_SIZE)) {
        return FS_CORRUPT;
    }
    struct snapshot *header=kvmalloc(bytes);
    if (!header) { return FS_NO_MEMORY; }
    size_t count;
    uint8_t hash[32];
    result=vfs_read(path,0,header,bytes,&count);
    if (result==FS_OK && count==bytes) {
        hash_snapshot(header,bytes,hash);
        size_t extra=snapshot_extra(header->version);
        if (crypto_equal(header->tag,tag,sizeof(tag)) && header->version>=1 && header->version<=SNAPSHOT_VERSION &&
            crypto_equal(hash,header->digest,32) && header->slot_count<=HV_SLOTS && header->dirty<=HV_PAGES &&
            sizeof(*header)+extra+header->dirty*(sizeof(uint64_t)+PAGE_SIZE)==bytes) {
            struct hv_vm *vm=create(owner);
            if (!vm) { result=FS_NO_MEMORY; }
            else if (restore_state(vm,header)) { *handle=vm->token;result=FS_OK; }
            else { destroy(vm);result=FS_CORRUPT; }
        } else { result=FS_CORRUPT; }
    } else if (result==FS_OK) { result=FS_IO; }
    (void)kfree(header);
    return result;
}

static bool path_of(const struct uos_hv_call *io,char path[RAMFS_PATH_MAX],bool create_path)
{
    const char *raw=(const char *)io->data.raw;
    if (!hv_data_path(raw) || !terminated(raw,RAMFS_PATH_MAX)) { return false; }
    bool directory;
    enum fs_result r=create_path ? vfs_prepare_write("/",raw,path) : vfs_resolve("/",raw,path,&directory);
    return r==FS_OK && (create_path || !directory) && hv_data_path(path);
}

static enum fs_result load_segment(struct hv_vm *vm,uint64_t owner,const struct uos_hv_call *io)
{
    uint64_t address;
    memcpy(&address,io->data.raw,sizeof(address));
    struct kfile_status status;
    if (vm->started || !io->c || io->c>2*1024*1024 || !kfile_regular(owner,io->a) ||
        kfile_stat(owner,io->a,&status)!=FS_OK || io->b>status.bytes || io->c>status.bytes-io->b ||
        !hv_guest_range(&vm->mem,address,(size_t)io->c,false)) { return FS_BAD_ARGUMENT; }
    unsigned char *data=kmalloc(PAGE_SIZE);
    if (!data) { return FS_NO_MEMORY; }
    enum fs_result result=FS_OK;
    for (uint64_t at=0;at<io->c;) {
        size_t bytes=io->c-at>PAGE_SIZE ? PAGE_SIZE : (size_t)(io->c-at),done;
        result=kfile_pread(owner,io->a,data,bytes,io->b+at,&done);
        if (result!=FS_OK || done!=bytes || !hv_memory_copy(&vm->mem,address+at,data,bytes,true,true)) {
            if (result==FS_OK) { result=FS_IO; }
            break;
        }
        at+=bytes;
    }
    (void)kfree(data);
    return result;
}

static enum fs_result command(uint64_t owner,struct uos_hv_call *io)
{
    if (io->op==HV_MERGE_PROCESSES) {
        io->c=process_merge_anonymous(io->a,io->b);
        return FS_OK;
    }
    if (io->op==HV_CREATE) {
        struct hv_vm *vm=create(owner);
        if (!vm) { return FS_NO_MEMORY; }
        io->handle=vm->token;return FS_OK;
    }
    if (io->op==HV_ROUND) {
        if (!io->a || io->a>5000) { return FS_BAD_ARGUMENT; }
        io->b=0;
        for (unsigned i=0;i<HV_VMS;++i) {
            struct hv_vm *vm=&guests[i];
            if (vm->token && vm->owner==owner && !vm->running && run(vm,(unsigned)io->a)) {
                ++io->b;network_forward(vm);
            }
        }
        return FS_OK;
    }
    char path[RAMFS_PATH_MAX];
    if (io->op==HV_LOAD) {
        return path_of(io,path,false) ? load(owner,path,&io->handle) : FS_INVALID_PATH;
    }
    struct hv_vm *vm=lookup(owner,io->handle);
    if (!vm) { return FS_BAD_HANDLE; }
    int64_t n;
    switch (io->op) {
    case HV_DESTROY:destroy(vm);return FS_OK;
    case HV_MAP:return io->b<=HV_PAGES && io->c<=15 && hv_map(&vm->mem,io->a,(unsigned)io->b,(unsigned)io->c) ?
        FS_OK : FS_BAD_ARGUMENT;
    case HV_FDT: {
        unsigned char fdt[2048];
        if (vm->started || (io->a&7) || !io->c || io->c>(uint64_t)HV_PAGES*UOS_HV_PAGE ||
            !hv_guest_range(&vm->mem,io->b,(size_t)io->c,false)) { return FS_BAD_ARGUMENT; }
        size_t bytes=hv_build_fdt(fdt,sizeof(fdt),io->b,io->c,vm->disk_bytes!=0);
        if (!bytes || !hv_memory_copy(&vm->mem,io->a,fdt,bytes,true,false)) { return FS_BAD_ARGUMENT; }
        io->b=bytes;return FS_OK;
    }
    case HV_READ:case HV_WRITE:
        return io->b<=UOS_HV_TRANSFER && hv_memory_copy(&vm->mem,io->a,io->data.raw,(size_t)io->b,
            io->op==HV_WRITE,true) ? FS_OK : FS_BAD_ARGUMENT;
    case HV_GET_REGS:
        memcpy(&io->data.regs,&vm->regs,sizeof(io->data.regs));return FS_OK;
    case HV_SET_REGS:
        if (!valid_pstate(io->data.regs.pstate) || (io->data.regs.pc&3) ||
            (!vm->started && !valid_entry(vm,io->data.regs.pc))) { return FS_BAD_ARGUMENT; }
        memcpy(&vm->regs,&io->data.regs,sizeof(io->data.regs));return FS_OK;
    case HV_RUN:
        if (!io->a || io->a>5000) { return FS_BAD_ARGUMENT; }
        io->b=run(vm,(unsigned)io->a);
        network_forward(vm);
        return io->b ? FS_OK : FS_NOT_READY;
    case HV_EVENT:
        if (!vm->event_count) { return FS_AGAIN; }
        io->data.event=vm->events[vm->event_at];io->a=vm->lost;
        vm->event_at=(vm->event_at+1)%HV_EVENTS;--vm->event_count;return FS_OK;
    case HV_DISK:
        return !vm->started && terminated((const char *)io->data.raw,RAMFS_PATH_MAX) &&
            io->data.raw[0]=='/' && hv_attach_disk(vm,(const char *)io->data.raw) ? FS_OK : FS_INVALID_PATH;
    case HV_CONSOLE_IN:case HV_CONSOLE_OUT:
        if (!io->b || io->b>UOS_HV_TRANSFER) { return FS_BAD_ARGUMENT; }
        n=io->op==HV_CONSOLE_IN ? hv_console_in(vm,io->data.raw,(unsigned)io->b) :
            hv_console_out(vm,io->data.raw,(unsigned)io->b);
        if (n<0) { return FS_AGAIN; }
        io->b=(uint64_t)n;return FS_OK;
    case HV_SAVE:return path_of(io,path,true) ? save(vm,path) : FS_INVALID_PATH;
    case HV_NET_LINK:return network_link(vm,io->a);
    case HV_NET_ENABLE:case HV_NET_PUSH:case HV_NET_POP:
        return vm->network_peer ? FS_BUSY : hv_network_call(vm,io);
    case HV_LOAD_SEGMENT:return load_segment(vm,owner,io);
    case HV_MERGE: {
        struct hv_vm *other=lookup(owner,io->a);
        if (!other || other==vm) { return FS_BAD_HANDLE; }
        io->b=hv_merge_memory(&vm->mem,&other->mem,128);
        return FS_OK;
    }
    default:return FS_BAD_ARGUMENT;
    }
}

enum fs_result ourhv_ioctl(uint64_t owner,unsigned request,void *data,size_t bytes)
{
    if (!available || smp_current_worker()) { return FS_NOT_READY; }
    if (request!=UOS_IOCTL_HV || bytes!=sizeof(struct uos_hv_call)) { return FS_BAD_ARGUMENT; }
    if (!process_hv_access(owner)) { return FS_ACCESS; }
    return command(owner,data);
}
