#include "rv_hv.h"
#include "virt.h"
#include "cpu.h"
#include "memory.h"
#include "ourhv_abi.h"
#include "user_abi.h"
#include <string.h>

_Static_assert(offsetof(struct rv_hv_vcpu,sepc)==256,"sepc offset");
_Static_assert(offsetof(struct rv_hv_vcpu,sstatus)==264,"sstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu,hstatus)==272,"hstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu,scause)==280,"scause offset");
_Static_assert(offsetof(struct rv_hv_vcpu,stval)==288,"stval offset");
_Static_assert(offsetof(struct rv_hv_vcpu,htval)==296,"htval offset");
_Static_assert(offsetof(struct rv_hv_vcpu,htinst)==304,"htinst offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vsstatus)==312,"vsstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vsie)==320,"vsie offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vstvec)==328,"vstvec offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vsscratch)==336,"vsscratch offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vsepc)==344,"vsepc offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vscause)==352,"vscause offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vstval)==360,"vstval offset");
_Static_assert(offsetof(struct rv_hv_vcpu,vsatp)==368,"vsatp offset");
_Static_assert(offsetof(struct rv_hv_vcpu,hvip)==376,"hvip offset");
_Static_assert(offsetof(struct rv_hv_vcpu,hedeleg)==384,"hedeleg offset");
_Static_assert(offsetof(struct rv_hv_vcpu,hideleg)==392,"hideleg offset");
_Static_assert(offsetof(struct rv_hv_vcpu,hgatp)==400,"hgatp offset");
_Static_assert(offsetof(struct rv_hv_vcpu,htimedelta)==408,"htimedelta offset");
_Static_assert(offsetof(struct rv_hv_vcpu,timer_deadline)==416,"timer_deadline offset");
_Static_assert(offsetof(struct rv_hv_vcpu,sie)==424,"sie offset");

extern const unsigned char rv_hv_guest[],rv_hv_guest_end[];

enum {
    ST_CODE=0x1000,
    ST_DATA=0x2000,
    ST_HOLE=0x3000,
    ST_VS_L2=0x4000,
    ST_VS_L1=0x5000,
    ST_VS_L0=0x6000,
    ST_VU_PAGE=0x7000
};

static _Alignas(4*RV_PAGE) uint64_t boot_stage2[2048];
static _Alignas(RV_PAGE) uint64_t boot_middle[512],boot_leaves[512];
static _Alignas(RV_PAGE) unsigned char boot_code[RV_PAGE],boot_vs[3*RV_PAGE],boot_vu[RV_PAGE];
static _Alignas(RV_PAGE) uint64_t boot_data[RV_PAGE/sizeof(uint64_t)];

static volatile bool boot_smp_failed;

bool rv_hv_available(void)
{
    static int cached=-1;
    if (cached<0) { cached=rv_hv_probe() ? 1 : 0; }
    return cached>0;
}

static uint64_t stage2_pte(uint64_t address,unsigned rights)
{
    uint64_t bits=RV_HV_PTE_STAGE2;
    if (rights&HV_RAM_READ) { bits|=RV_PTE_READ; }
    if (rights&HV_RAM_WRITE) { bits|=RV_PTE_WRITE|RV_PTE_DIRTY; }
    if (rights&HV_RAM_EXEC) { bits|=RV_PTE_EXEC; }
    return ((address>>12)<<10)|bits;
}

static void init_vcpu_state(struct rv_hv_vcpu *vcpu,unsigned id,uint64_t entry,uint64_t opaque,uint64_t hgatp,uint64_t delta)
{
    memset(vcpu,0,sizeof(*vcpu));
    vcpu->id=id;
    vcpu->x[10]=id;
    vcpu->x[11]=opaque;
    vcpu->sepc=entry;
    vcpu->sstatus=RV_SSTATUS_SPP|RV_SSTATUS_SPIE;
    vcpu->hstatus=RV_HSTATUS_SPV|RV_HSTATUS_VTW;
    vcpu->hedeleg=RV_HEDELEG_GUEST;
    vcpu->hideleg=RV_HIDELEG_GUEST;
    vcpu->hgatp=hgatp;
    vcpu->htimedelta=delta;
    vcpu->timer_deadline=UINT64_MAX;
    vcpu->sie=RV_SIP_SOFT|RV_SIP_TIMER;
    vcpu->online=1;
}

static uint64_t make_hgatp(uint64_t root_phys,unsigned vmid)
{
    return (UINT64_C(8)<<60)|(((uint64_t)(vmid&0x3fffU))<<44)|(root_phys>>12);
}

static uint64_t boot_root_hgatp(void)
{
    memset(boot_stage2,0,sizeof(boot_stage2));
    memset(boot_middle,0,sizeof(boot_middle));
    memset(boot_leaves,0,sizeof(boot_leaves));
    size_t bytes=(uintptr_t)rv_hv_guest_end-(uintptr_t)rv_hv_guest;
    if (!bytes || bytes>sizeof(boot_code)) { return 0; }
    memcpy(boot_code,rv_hv_guest,bytes);
    memset(boot_data,0,sizeof(boot_data));
    memset(boot_vs,0,sizeof(boot_vs));
    memset(boot_vu,0,sizeof(boot_vu));
    boot_data[0]=17;
    boot_stage2[0]=((uintptr_t)boot_middle>>12)<<10|RV_PTE_VALID;
    boot_middle[0]=((uintptr_t)boot_leaves>>12)<<10|RV_PTE_VALID;
    boot_leaves[ST_CODE/RV_PAGE]=stage2_pte((uintptr_t)boot_code,HV_RAM_READ|HV_RAM_EXEC);
    boot_leaves[ST_DATA/RV_PAGE]=stage2_pte((uintptr_t)boot_data,HV_RAM_READ|HV_RAM_WRITE);
    boot_leaves[ST_VS_L2/RV_PAGE]=stage2_pte((uintptr_t)boot_vs,HV_RAM_READ|HV_RAM_WRITE);
    boot_leaves[ST_VS_L1/RV_PAGE]=stage2_pte((uintptr_t)(boot_vs+RV_PAGE),HV_RAM_READ|HV_RAM_WRITE);
    boot_leaves[ST_VS_L0/RV_PAGE]=stage2_pte((uintptr_t)(boot_vs+2*RV_PAGE),HV_RAM_READ|HV_RAM_WRITE);
    boot_leaves[ST_VU_PAGE/RV_PAGE]=stage2_pte((uintptr_t)boot_vu,HV_RAM_READ|HV_RAM_WRITE|HV_RAM_EXEC);
    return make_hgatp((uintptr_t)boot_stage2,1);
}

static void boot_smp_vcpu1_worker(void *context)
{
    struct rv_hv_vcpu *vcpu=context;
    for (unsigned step=0;step<65536;++step) {
        vcpu->hvip|=__atomic_exchange_n(&vcpu->pending_vip,0,__ATOMIC_ACQ_REL);
        rv_hv_vcpu_enter(vcpu);
        if (vcpu->scause==(RV_CAUSE_IRQ|RV_IRQ_SOFT) || vcpu->scause==(RV_CAUSE_IRQ|RV_IRQ_TIMER)) {
            continue;
        }
        if (vcpu->scause==RV_CAUSE_VIRTUAL_INST) {
            vcpu->sepc+=4;
            continue;
        }
        if (vcpu->scause==RV_CAUSE_ECALL_VS && vcpu->x[17]==RV_SBI_EID_HSM && vcpu->x[16]==1) {
            vcpu->x[10]=RV_SBI_OK;
            vcpu->online=0;
            vcpu->halted=1;
            return;
        }
        boot_smp_failed=true;
        vcpu->online=0;
        return;
    }
    boot_smp_failed=true;
    vcpu->online=0;
}

bool rv_hv_check(void)
{
    if (!rv_hv_available()) { return false; }
    uint64_t hgatp=boot_root_hgatp();
    if (!hgatp) { return false; }
    struct rv_hv_vcpu run,read,store,vu;
    init_vcpu_state(&run,0,ST_CODE,0,hgatp,0);
    run.x[10]=0;
    rv_hv_vcpu_enter(&run);

    init_vcpu_state(&read,0,ST_CODE,0,hgatp,0);
    read.x[10]=1;
    rv_hv_vcpu_enter(&read);

    init_vcpu_state(&store,0,ST_CODE,0,hgatp,0);
    store.x[10]=2;
    rv_hv_vcpu_enter(&store);

    init_vcpu_state(&vu,0,ST_CODE,0,hgatp,0);
    vu.x[10]=3;
    rv_hv_vcpu_enter(&vu);

    return run.scause==RV_CAUSE_ECALL_VS && run.x[10]==42 && boot_data[0]==42 &&
        read.scause==RV_CAUSE_LOAD_GUEST_PF && (read.htval<<2)==ST_HOLE &&
        store.scause==RV_CAUSE_STORE_GUEST_PF && (store.htval<<2)==ST_CODE &&
        vu.scause==RV_CAUSE_ECALL_VS && vu.x[10]==77 && boot_data[4]==1;
}

bool rv_hv_smp_check(void)
{
    if (!rv_hv_available() || !rv_smp_ensure_worker(rv_hart())) { return false; }
    uint64_t hgatp=boot_root_hgatp();
    if (!hgatp) { return false; }
    static struct rv_hv_vcpu pair[2];
    boot_smp_failed=false;
    init_vcpu_state(&pair[0],0,ST_CODE,0,hgatp,0);
    pair[0].x[10]=4;
    bool worker_started=false;
    for (unsigned step=0;step<128;++step) {
        rv_hv_vcpu_enter(&pair[0]);
        if (pair[0].scause==(RV_CAUSE_IRQ|RV_IRQ_SOFT)) { continue; }
        if (pair[0].scause!=RV_CAUSE_ECALL_VS) { break; }
        uint64_t eid=pair[0].x[17],fid=pair[0].x[16];
        if (eid==RV_SBI_EID_HSM && fid==0 && pair[0].x[10]==1 && !worker_started) {
            init_vcpu_state(&pair[1],1,pair[0].x[11],pair[0].x[12],hgatp,0);
            worker_started=rv_smp_worker_start(boot_smp_vcpu1_worker,&pair[1]);
            pair[0].x[10]=worker_started ? (uint64_t)RV_SBI_OK : (uint64_t)RV_SBI_ERR_FAILED;
            pair[0].sepc+=4;
            continue;
        }
        if (eid==RV_SBI_EID_IPI && fid==0 && (pair[0].x[10]&2)) {
            __atomic_or_fetch(&pair[1].pending_vip,RV_HVIP_VSSIP,__ATOMIC_RELEASE);
            rv_smp_worker_kick();
            pair[0].x[10]=RV_SBI_OK;
            pair[0].sepc+=4;
            continue;
        }
        break;
    }
    if (worker_started) { rv_smp_worker_join(); }
    return worker_started && !boot_smp_failed && pair[0].scause==RV_CAUSE_ECALL_VS &&
        pair[0].x[10]==100 && boot_data[3]==100 && boot_data[5]==1 && pair[1].halted;
}

/* Dynamic PMM-backed multi-hart & EL0 hypervisor for /dev/ourhv */
struct rv_hv_page {
    uint64_t gpa,hpa;
    unsigned rights;
};

struct rv_hv_vm {
    uint64_t token;
    uintptr_t owner;
    volatile uint32_t lock;
    bool running,started,halted,stop_workers;
    uint64_t root_phys;
    uint64_t time_offset;
    uint64_t table_pages[RV_HV_MAX_PAGES];
    unsigned table_count;
    struct rv_hv_page pages[RV_HV_MAX_PAGES];
    unsigned page_count;
    struct rv_hv_vcpu vcpu[RV_HV_HARTS];
    uint8_t console_out[RV_HV_CONSOLE_CAP],console_in[RV_HV_CONSOLE_CAP];
    unsigned out_head,out_count,in_head,in_count;
    struct uos_hv_event events[RV_HV_EVENTS];
    unsigned event_at,event_count;
    uint64_t lost,smp_rounds,concurrent_pairs,worker_slices;
};

static struct rv_hv_vm vms[RV_HV_VMS];
static uint64_t vm_serial,total_worker_slices;

static void vm_lock(struct rv_hv_vm *vm)
{
    while (__atomic_exchange_n(&vm->lock,1,__ATOMIC_ACQUIRE)) {}
}

static void vm_unlock(struct rv_hv_vm *vm)
{
    __atomic_store_n(&vm->lock,0,__ATOMIC_RELEASE);
}

static struct rv_hv_page *find_page(struct rv_hv_vm *vm,uint64_t gpa)
{
    uint64_t base=gpa&~(uint64_t)(RV_PAGE-1);
    for (unsigned i=0;i<vm->page_count;++i) {
        if (vm->pages[i].gpa==base) { return &vm->pages[i]; }
    }
    return NULL;
}

static bool valid_entry(struct rv_hv_vm *vm,uint64_t pc)
{
    const struct rv_hv_page *page=(pc&3) ? NULL : find_page(vm,pc);
    return page && (page->rights&HV_RAM_EXEC);
}

static bool alloc_table_page(struct rv_hv_vm *vm,uint64_t *phys)
{
    if (vm->table_count>=RV_HV_MAX_PAGES || !page_alloc(phys)) { return false; }
    memset((void *)(uintptr_t)*phys,0,RV_PAGE);
    vm->table_pages[vm->table_count++]=*phys;
    return true;
}

static bool map_stage2_page(struct rv_hv_vm *vm,uint64_t gpa,uint64_t hpa,unsigned rights)
{
    uint64_t l2=(gpa>>30)&2047u,l1=(gpa>>21)&511u,l0=(gpa>>12)&511u;
    uint64_t *root=(uint64_t *)(uintptr_t)vm->root_phys;
    if (!(root[l2]&RV_PTE_VALID)) {
        uint64_t mid=0;
        if (!alloc_table_page(vm,&mid)) { return false; }
        root[l2]=((mid>>12)<<10)|RV_PTE_VALID;
    }
    uint64_t *middle=(uint64_t *)(uintptr_t)(((root[l2]>>10)<<12));
    if (!(middle[l1]&RV_PTE_VALID)) {
        uint64_t leaf=0;
        if (!alloc_table_page(vm,&leaf)) { return false; }
        middle[l1]=((leaf>>12)<<10)|RV_PTE_VALID;
    }
    uint64_t *leaves=(uint64_t *)(uintptr_t)(((middle[l1]>>10)<<12));
    if (leaves[l0]&RV_PTE_VALID) { return false; }
    leaves[l0]=stage2_pte(hpa,rights);
    return true;
}

static void unmap_stage2_page(struct rv_hv_vm *vm,uint64_t gpa)
{
    uint64_t l2=(gpa>>30)&2047u,l1=(gpa>>21)&511u,l0=(gpa>>12)&511u;
    uint64_t *root=(uint64_t *)(uintptr_t)vm->root_phys;
    if (!(root[l2]&RV_PTE_VALID)) { return; }
    uint64_t *middle=(uint64_t *)(uintptr_t)(((root[l2]>>10)<<12));
    if (!(middle[l1]&RV_PTE_VALID)) { return; }
    uint64_t *leaves=(uint64_t *)(uintptr_t)(((middle[l1]>>10)<<12));
    leaves[l0]=0;
}

static bool map_span(struct rv_hv_vm *vm,uint64_t gpa,unsigned pages,unsigned rights)
{
    if (vm->started || (gpa&(RV_PAGE-1)) || gpa>=(1ULL<<39) || !pages ||
        pages>RV_HV_MAX_PAGES-vm->page_count || ((uint64_t)pages*RV_PAGE)>((1ULL<<39)-gpa)) {
        return false;
    }
    unsigned base_pages=vm->page_count;
    for (unsigned i=0;i<pages;++i) {
        uint64_t at=gpa+(uint64_t)i*RV_PAGE,hpa=0;
        if (find_page(vm,at) || !page_alloc(&hpa)) {
            vm->page_count=base_pages;
            if (hpa) { (void)page_free(hpa); }
            for (unsigned j=0;j<i;++j) {
                unmap_stage2_page(vm,vm->pages[base_pages+j].gpa);
                (void)page_free(vm->pages[base_pages+j].hpa);
            }
            return false;
        }
        memset((void *)(uintptr_t)hpa,0,RV_PAGE);
        if (!map_stage2_page(vm,at,hpa,rights)) {
            (void)page_free(hpa);
            for (unsigned j=0;j<i;++j) {
                unmap_stage2_page(vm,vm->pages[base_pages+j].gpa);
                (void)page_free(vm->pages[base_pages+j].hpa);
            }
            vm->page_count=base_pages;
            return false;
        }
        vm->pages[vm->page_count++]=(struct rv_hv_page){at,hpa,rights};
    }
    return true;
}

static bool guest_copy(struct rv_hv_vm *vm,uint64_t gpa,void *buf,size_t bytes,bool to_guest,bool allow_ro)
{
    if (!bytes) { return true; }
    uint8_t *raw=buf;
    for (size_t off=0;off<bytes;) {
        uint64_t at=gpa+off;
        const struct rv_hv_page *page=find_page(vm,at);
        if (!page) { return false; }
        if (to_guest && !allow_ro && !(page->rights&HV_RAM_WRITE)) { return false; }
        if (!to_guest && !(page->rights&HV_RAM_READ)) { return false; }
        size_t in_page=(size_t)(at&(RV_PAGE-1)),chunk=RV_PAGE-in_page;
        if (chunk>bytes-off) { chunk=bytes-off; }
        uint8_t *host=(uint8_t *)(uintptr_t)(page->hpa+in_page);
        if (to_guest) { memcpy(host,raw+off,chunk); }
        else { memcpy(raw+off,host,chunk); }
        off+=chunk;
    }
    if (to_guest) { __asm__ volatile("fence rw,rw; fence.i" ::: "memory"); }
    return true;
}

static void record_event_locked(struct rv_hv_vm *vm,uint64_t reason,uint64_t pc,uint64_t cause,uint64_t gpa,uint64_t val)
{
    if (vm->event_count==RV_HV_EVENTS) {
        vm->event_at=(vm->event_at+1)%RV_HV_EVENTS;
        --vm->event_count;
        ++vm->lost;
    }
    unsigned at=(vm->event_at+vm->event_count++)%RV_HV_EVENTS;
    vm->events[at]=(struct uos_hv_event){reason,pc,cause,gpa,val};
}

static void console_push_out_locked(struct rv_hv_vm *vm,uint8_t ch)
{
    if (vm->out_count==RV_HV_CONSOLE_CAP) {
        vm->out_head=(vm->out_head+1)%RV_HV_CONSOLE_CAP;
        --vm->out_count;
    }
    unsigned tail=(vm->out_head+vm->out_count++)%RV_HV_CONSOLE_CAP;
    vm->console_out[tail]=ch;
}

static int console_pop_in_locked(struct rv_hv_vm *vm)
{
    if (!vm->in_count) { return -1; }
    uint8_t ch=vm->console_in[vm->in_head];
    vm->in_head=(vm->in_head+1)%RV_HV_CONSOLE_CAP;
    --vm->in_count;
    return ch;
}

static void destroy_vm(struct rv_hv_vm *vm)
{
    for (unsigned i=0;i<vm->page_count;++i) { (void)page_free(vm->pages[i].hpa); }
    for (unsigned i=0;i<vm->table_count;++i) { (void)page_free(vm->table_pages[i]); }
    if (vm->root_phys) { (void)page_free_run(vm->root_phys,4); }
    memset(vm,0,sizeof(*vm));
}

static struct rv_hv_vm *create_vm(uintptr_t owner)
{
    for (unsigned i=0;i<RV_HV_VMS;++i) {
        struct rv_hv_vm *vm=&vms[i];
        if (vm->token) { continue; }
        uint64_t root=0;
        if (!page_alloc_aligned(4,4,&root)) { return NULL; }
        memset((void *)(uintptr_t)root,0,4*RV_PAGE);
        vm->root_phys=root;
        vm->token=(++vm_serial<<8)|(i+1);
        vm->owner=owner;
        vm->time_offset=0ULL-rv_time();
        uint64_t hgatp=make_hgatp(root,i+2);
        init_vcpu_state(&vm->vcpu[0],0,0,0,hgatp,vm->time_offset);
        init_vcpu_state(&vm->vcpu[1],1,0,0,hgatp,vm->time_offset);
        vm->vcpu[1].online=0;
        return vm;
    }
    return NULL;
}

static struct rv_hv_vm *lookup_vm(uintptr_t owner,uint64_t token)
{
    unsigned idx=(unsigned)(token&255u);
    if (!idx || idx>RV_HV_VMS) { return NULL; }
    struct rv_hv_vm *vm=&vms[idx-1];
    return vm->token==token && vm->owner==owner && !vm->running ? vm : NULL;
}

static void handle_sbi(struct rv_hv_vm *vm,struct rv_hv_vcpu *vcpu,bool is_worker,unsigned *reason,bool *started_sec)
{
    uint64_t eid=vcpu->x[17],fid=vcpu->x[16];
    int64_t err=RV_SBI_OK,val=0;
    bool advance=true;
    switch (eid) {
    case RV_SBI_EID_BASE:
        switch (fid) {
        case 0:val=0x03000000L;break;
        case 1:val=0x4f5552;break;
        case 2:val=1;break;
        case 3:
            val=(vcpu->x[10]==RV_SBI_EID_BASE || vcpu->x[10]==RV_SBI_EID_TIME ||
                 vcpu->x[10]==RV_SBI_EID_IPI || vcpu->x[10]==RV_SBI_EID_HSM ||
                 vcpu->x[10]==RV_SBI_EID_SRST || vcpu->x[10]==RV_SBI_EID_DBCN ||
                 vcpu->x[10]==RV_SBI_EID_PUTCHAR || vcpu->x[10]==RV_SBI_EID_GETCHAR) ? 1 : 0;
            break;
        default:err=RV_SBI_ERR_NOT_SUPPORTED;break;
        }
        break;
    case RV_SBI_EID_PUTCHAR:
        vm_lock(vm);
        console_push_out_locked(vm,(uint8_t)vcpu->x[10]);
        vm_unlock(vm);
        err=(int64_t)vcpu->x[10];
        vcpu->x[10]=(uint64_t)err;
        vcpu->sepc+=4;
        return;
    case RV_SBI_EID_GETCHAR:
        vm_lock(vm);
        err=console_pop_in_locked(vm);
        vm_unlock(vm);
        vcpu->x[10]=(uint64_t)err;
        vcpu->sepc+=4;
        return;
    case RV_SBI_EID_DBCN:
        if (fid==0 && vcpu->x[10]<=512) {
            uint8_t buf[512];
            uint64_t count=vcpu->x[10],lo=vcpu->x[11],hi=vcpu->x[12];
            if (hi || !guest_copy(vm,lo,buf,(size_t)count,false,true)) { err=RV_SBI_ERR_INVALID_ADDRESS; }
            else {
                vm_lock(vm);
                for (uint64_t i=0;i<count;++i) { console_push_out_locked(vm,buf[i]); }
                vm_unlock(vm);
                val=(int64_t)count;
            }
        } else if (fid==2) {
            vm_lock(vm);
            console_push_out_locked(vm,(uint8_t)vcpu->x[10]);
            vm_unlock(vm);
            val=1;
        } else { err=RV_SBI_ERR_NOT_SUPPORTED; }
        break;
    case RV_SBI_EID_TIME:
        if (!fid) {
            vcpu->timer_deadline=vcpu->x[10];
            vcpu->hvip&=~RV_HVIP_VSTIP;
        } else { err=RV_SBI_ERR_NOT_SUPPORTED; }
        break;
    case RV_SBI_EID_IPI:
        if (!fid) {
            uint64_t mask=vcpu->x[10],base=vcpu->x[11];
            vm_lock(vm);
            for (unsigned t=0;t<RV_HV_HARTS;++t) {
                if (t<base || t-base>=64 || !(mask&(1ULL<<(t-base)))) { continue; }
                if (vm->vcpu[t].online) {
                    if (t==vcpu->id) { vcpu->hvip|=RV_HVIP_VSSIP; }
                    else {
                        __atomic_or_fetch(&vm->vcpu[t].pending_vip,RV_HVIP_VSSIP,__ATOMIC_RELEASE);
                        rv_smp_worker_kick();
                    }
                }
            }
            vm_unlock(vm);
        } else { err=RV_SBI_ERR_NOT_SUPPORTED; }
        break;
    case RV_SBI_EID_HSM:
        if (fid==0) {
            uint64_t hart=vcpu->x[10],addr=vcpu->x[11],opaque=vcpu->x[12];
            if (hart>=RV_HV_HARTS) { err=RV_SBI_ERR_INVALID_PARAM; }
            else if (!valid_entry(vm,addr)) { err=RV_SBI_ERR_INVALID_ADDRESS; }
            else {
                vm_lock(vm);
                if (vm->vcpu[hart].online) { err=RV_SBI_ERR_ALREADY_AVAILABLE; }
                else {
                    init_vcpu_state(&vm->vcpu[hart],(unsigned)hart,addr,opaque,vm->vcpu[0].hgatp,vm->time_offset);
                    if (hart==1 && !is_worker && started_sec) { *started_sec=true; }
                }
                vm_unlock(vm);
            }
        } else if (fid==1) {
            vm_lock(vm);
            vcpu->online=0;
            vcpu->halted=1;
            vm_unlock(vm);
            *reason=HV_EXIT_WAIT;
            advance=false;
        } else if (fid==2) {
            uint64_t hart=vcpu->x[10];
            if (hart>=RV_HV_HARTS) { err=RV_SBI_ERR_INVALID_PARAM; }
            else {
                vm_lock(vm);
                val=vm->vcpu[hart].online ? 0 : 1;
                vm_unlock(vm);
            }
        } else { err=RV_SBI_ERR_NOT_SUPPORTED; }
        break;
    case RV_SBI_EID_SRST:
        vm_lock(vm);
        vm->halted=true;
        __atomic_store_n(&vm->stop_workers,true,__ATOMIC_RELEASE);
        record_event_locked(vm,HV_EXIT_HALT,vcpu->sepc,vcpu->scause,0,vcpu->x[11]);
        vm_unlock(vm);
        rv_smp_worker_kick();
        *reason=HV_EXIT_HALT;
        advance=false;
        break;
    default:
        err=RV_SBI_ERR_NOT_SUPPORTED;
        break;
    }
    if (advance) {
        vcpu->x[10]=(uint64_t)err;
        vcpu->x[11]=(uint64_t)val;
        vcpu->sepc+=4;
    }
}

struct rv_hv_lane {
    struct rv_hv_vm *vm;
    struct rv_hv_vcpu *vcpu;
    uint64_t end;
    unsigned reason;
    bool is_worker;
    bool started_secondary;
};

static void run_vcpu_lane(struct rv_hv_lane *lane)
{
    struct rv_hv_vm *vm=lane->vm;
    struct rv_hv_vcpu *vcpu=lane->vcpu;
    uint64_t hz=timer_frequency();
    uint64_t slice=hz/2000+1;
    for (unsigned step=0;step<256 && !lane->reason;++step) {
        if (__atomic_load_n(&vm->halted,__ATOMIC_ACQUIRE) ||
            (lane->is_worker && __atomic_load_n(&vm->stop_workers,__ATOMIC_ACQUIRE))) {
            lane->reason=vm->halted ? HV_EXIT_HALT : HV_EXIT_BUDGET;break;
        }
        uint64_t now=rv_time();
        if ((int64_t)(now-lane->end)>=0) { lane->reason=HV_EXIT_BUDGET;break; }
        if (vcpu->timer_deadline!=UINT64_MAX) {
            uint64_t gnow=now+vm->time_offset;
            if ((int64_t)(gnow-vcpu->timer_deadline)>=0) {
                vcpu->hvip|=RV_HVIP_VSTIP;
                vcpu->timer_deadline=UINT64_MAX;
            }
        }
        uint64_t deadline=lane->end;
        if (vcpu->timer_deadline!=UINT64_MAX) {
            uint64_t gnow=now+vm->time_offset;
            int64_t rem=(int64_t)(vcpu->timer_deadline-gnow);
            if (rem>0 && (uint64_t)rem<deadline-now) { deadline=now+(uint64_t)rem; }
        }
        if (deadline-now>slice) { deadline=now+slice; }
        vcpu->hvip|=__atomic_exchange_n(&vcpu->pending_vip,0,__ATOMIC_ACQ_REL);
        (void)rv_sbi(RV_SBI_EID_TIME,0,deadline,0,0);
        if (lane->is_worker) { vcpu->exit_kind=1; }
        rv_hv_vcpu_enter(vcpu);
        (void)rv_sbi(RV_SBI_EID_TIME,0,UINT64_MAX,0,0);
        uint64_t cause=vcpu->scause;
        if (cause==(RV_CAUSE_IRQ|RV_IRQ_TIMER) || cause==(RV_CAUSE_IRQ|RV_IRQ_SOFT)) {
            continue;
        }
        if (cause==RV_CAUSE_ECALL_VS) {
            handle_sbi(vm,vcpu,lane->is_worker,&lane->reason,&lane->started_secondary);
            if (lane->started_secondary) { break; }
            continue;
        }
        if (cause==RV_CAUSE_VIRTUAL_INST) {
            vcpu->sepc+=4;
            lane->reason=HV_EXIT_WAIT;
            break;
        }
        uint64_t gpa=(cause==RV_CAUSE_INST_GUEST_PF || cause==RV_CAUSE_LOAD_GUEST_PF ||
                      cause==RV_CAUSE_STORE_GUEST_PF) ? ((vcpu->htval<<2)|(vcpu->stval&3)) : vcpu->stval;
        vm_lock(vm);
        vm->halted=true;
        __atomic_store_n(&vm->stop_workers,true,__ATOMIC_RELEASE);
        record_event_locked(vm,HV_EXIT_FAULT,vcpu->sepc,cause,gpa,vcpu->htinst);
        vm_unlock(vm);
        rv_smp_worker_kick();
        lane->reason=HV_EXIT_FAULT;
        break;
    }
    if (!lane->reason) { lane->reason=HV_EXIT_BUDGET; }
}

static void worker_lane_entry(void *ctx)
{
    run_vcpu_lane((struct rv_hv_lane *)ctx);
}

static unsigned run_vm(struct rv_hv_vm *vm,unsigned usec)
{
    if (vm->halted || (!vm->started && !valid_entry(vm,vm->vcpu[0].sepc))) { return 0; }
    uint64_t budget=(timer_frequency()*usec+999999)/1000000;
    uint64_t end=rv_time()+budget;
    vm->running=vm->started=true;
    unsigned reason=0;
    for (unsigned round=0;round<16 && !reason;++round) {
        if ((int64_t)(rv_time()-end)>=0) { reason=HV_EXIT_BUDGET;break; }
        bool smp=vm->vcpu[1].online && rv_smp_ensure_worker(rv_hart());
        if (smp) {
            __atomic_store_n(&vm->stop_workers,false,__ATOMIC_RELEASE);
            struct rv_hv_lane b={.vm=vm,.vcpu=&vm->vcpu[0],.end=end,.is_worker=false};
            struct rv_hv_lane w={.vm=vm,.vcpu=&vm->vcpu[1],.end=end,.is_worker=true};
            if (rv_smp_worker_start(worker_lane_entry,&w)) {
                run_vcpu_lane(&b);
                __atomic_store_n(&vm->stop_workers,true,__ATOMIC_RELEASE);
                rv_smp_worker_kick();
                rv_smp_worker_join();
                ++vm->smp_rounds;++vm->concurrent_pairs;++vm->worker_slices;
                ++total_worker_slices;
                if (vm->halted || b.reason==HV_EXIT_FAULT || w.reason==HV_EXIT_FAULT) {
                    reason=vm->halted ? (w.reason==HV_EXIT_FAULT || b.reason==HV_EXIT_FAULT ? HV_EXIT_FAULT : HV_EXIT_HALT) : HV_EXIT_FAULT;
                } else if (b.reason!=HV_EXIT_BUDGET && b.reason!=0) {
                    reason=b.reason;
                }
            } else {
                struct rv_hv_lane b0={.vm=vm,.vcpu=&vm->vcpu[0],.end=end};
                run_vcpu_lane(&b0);
                reason=b0.reason;
            }
        } else {
            struct rv_hv_lane b={.vm=vm,.vcpu=&vm->vcpu[0],.end=end};
            run_vcpu_lane(&b);
            if (b.started_secondary && !b.reason) { continue; }
            if (b.started_secondary && b.reason==HV_EXIT_BUDGET) { continue; }
            reason=b.reason;
        }
    }
    vm->running=false;
    return reason ? reason : HV_EXIT_BUDGET;
}

static void regs_from_vcpu(const struct rv_hv_vcpu *vcpu,struct uos_hv_regs *out)
{
    for (unsigned i=0;i<31;++i) { out->x[i]=vcpu->x[i+1]; }
    out->pc=vcpu->sepc;
    out->pstate=vcpu->sstatus;
    out->sp0=vcpu->vsatp;
    out->sp1=vcpu->vsstatus;
}

static void regs_to_vcpu(struct rv_hv_vcpu *vcpu,const struct uos_hv_regs *in)
{
    for (unsigned i=0;i<31;++i) { vcpu->x[i+1]=in->x[i]; }
    vcpu->sepc=in->pc;
    vcpu->sstatus=RV_SSTATUS_SPIE|((in->pstate&RV_SSTATUS_SPP) ? RV_SSTATUS_SPP : 0);
}

void rv_hv_owner_close(uintptr_t owner)
{
    for (unsigned i=0;i<RV_HV_VMS;++i) {
        if (vms[i].token && vms[i].owner==owner && !vms[i].running) { destroy_vm(&vms[i]); }
    }
}

unsigned rv_hv_active_vms(void)
{
    unsigned live=0;
    for (unsigned i=0;i<RV_HV_VMS;++i) { if (vms[i].token) { ++live; } }
    return live;
}

int64_t rv_hv_ioctl(uintptr_t owner,unsigned request,void *data,size_t bytes)
{
    if (!rv_hv_available()) { return UOS_ERROR; }
    if (request!=UOS_IOCTL_HV || !data || bytes!=sizeof(struct uos_hv_call)) { return UOS_ERROR; }
    struct uos_hv_call *io=data;
    if (io->op==HV_CREATE) {
        struct rv_hv_vm *vm=create_vm(owner);
        if (!vm) { return UOS_ENOSPC; }
        io->handle=vm->token;return 0;
    }
    if (io->op==HV_ROUND) {
        if (!io->a || io->a>5000) { return UOS_ERROR; }
        struct rv_hv_vm *batch[RV_HV_VMS];
        unsigned count=0;
        for (unsigned i=0;i<RV_HV_VMS;++i) {
            struct rv_hv_vm *vm=&vms[i];
            if (vm->token && vm->owner==owner && !vm->running && !vm->halted &&
                (vm->started || valid_entry(vm,vm->vcpu[0].sepc))) {
                batch[count++]=vm;
            }
        }
        io->b=0;
        if (!count) { return 0; }
        if (count==2 && rv_smp_ensure_worker(rv_hart())) {
            uint64_t end=rv_time()+(timer_frequency()*io->a+999999)/1000000;
            batch[0]->running=batch[0]->started=true;
            batch[1]->running=batch[1]->started=true;
            __atomic_store_n(&batch[0]->stop_workers,false,__ATOMIC_RELEASE);
            __atomic_store_n(&batch[1]->stop_workers,false,__ATOMIC_RELEASE);
            struct rv_hv_lane l0={.vm=batch[0],.vcpu=&batch[0]->vcpu[0],.end=end,.is_worker=false};
            struct rv_hv_lane l1={.vm=batch[1],.vcpu=&batch[1]->vcpu[0],.end=end,.is_worker=true};
            if (rv_smp_worker_start(worker_lane_entry,&l1)) {
                run_vcpu_lane(&l0);
                rv_smp_worker_join();
                ++batch[0]->smp_rounds;++batch[1]->smp_rounds;++batch[1]->worker_slices;
                ++total_worker_slices;
                batch[0]->running=batch[1]->running=false;
                io->b=2;
                return 0;
            }
            batch[0]->running=batch[1]->running=false;
        }
        for (unsigned i=0;i<count;++i) {
            if (run_vm(batch[i],(unsigned)io->a)) { ++io->b; }
        }
        return 0;
    }
    struct rv_hv_vm *vm=lookup_vm(owner,io->handle);
    if (!vm) { return UOS_EBADF; }
    switch (io->op) {
    case HV_DESTROY:destroy_vm(vm);return 0;
    case HV_MAP:return map_span(vm,io->a,(unsigned)io->b,(unsigned)io->c) ? 0 : UOS_ERROR;
    case HV_READ:case HV_WRITE:
        return io->b<=UOS_HV_TRANSFER &&
            guest_copy(vm,io->a,io->data.raw,(size_t)io->b,io->op==HV_WRITE,true) ? 0 : UOS_ERROR;
    case HV_GET_REGS:
        if (io->a==2) {
            io->a=vm->concurrent_pairs;
            io->b=vm->worker_slices;
            io->c=total_worker_slices;
            return 0;
        }
        if (io->a>=RV_HV_HARTS) { return UOS_ERROR; }
        regs_from_vcpu(&vm->vcpu[io->a],&io->data.regs);
        return 0;
    case HV_SET_REGS:
        if ((io->data.regs.pc&3) || (!vm->started && !valid_entry(vm,io->data.regs.pc))) { return UOS_ERROR; }
        regs_to_vcpu(&vm->vcpu[0],&io->data.regs);
        return 0;
    case HV_RUN:
        if (!io->a || io->a>5000) { return UOS_ERROR; }
        io->b=run_vm(vm,(unsigned)io->a);
        return io->b ? 0 : UOS_ERROR;
    case HV_EVENT:
        vm_lock(vm);
        if (!vm->event_count) { vm_unlock(vm);return UOS_EAGAIN; }
        io->data.event=vm->events[vm->event_at];
        io->a=vm->lost;
        vm->event_at=(vm->event_at+1)%RV_HV_EVENTS;
        --vm->event_count;
        vm_unlock(vm);
        return 0;
    case HV_CONSOLE_IN: {
        if (!io->b || io->b>UOS_HV_TRANSFER) { return UOS_ERROR; }
        vm_lock(vm);
        size_t n=0;
        while (n<io->b && vm->in_count<RV_HV_CONSOLE_CAP) {
            unsigned tail=(vm->in_head+vm->in_count++)%RV_HV_CONSOLE_CAP;
            vm->console_in[tail]=io->data.raw[n++];
        }
        vm_unlock(vm);
        io->b=n;
        return n ? 0 : UOS_EAGAIN;
    }
    case HV_CONSOLE_OUT: {
        if (!io->b || io->b>UOS_HV_TRANSFER) { return UOS_ERROR; }
        vm_lock(vm);
        size_t n=0;
        while (n<io->b && vm->out_count) {
            io->data.raw[n++]=vm->console_out[vm->out_head];
            vm->out_head=(vm->out_head+1)%RV_HV_CONSOLE_CAP;
            --vm->out_count;
        }
        vm_unlock(vm);
        if (!n) { return UOS_EAGAIN; }
        io->b=n;
        return 0;
    }
    default:return UOS_ERROR;
    }
}
