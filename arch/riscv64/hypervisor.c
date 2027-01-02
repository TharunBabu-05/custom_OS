#include "rv_hv.h"
#include "virt.h"
#include "cpu.h"
#include "memory.h"
#include "ourhv_abi.h"
#include "user_abi.h"
#include "runtime_internal.h"
#include "sha256.h"
#include "hv_devices.h"
#include <string.h>
#ifdef OUROS_RV64_SHARED_CORE
#include "kfile.h"
#include "ourhv.h"
#include "process.h"
#include "vfs.h"
#endif

_Static_assert(offsetof(struct rv_hv_vcpu, sepc) == 256, "sepc offset");
_Static_assert(offsetof(struct rv_hv_vcpu, sstatus) == 264, "sstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu, hstatus) == 272, "hstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu, scause) == 280, "scause offset");
_Static_assert(offsetof(struct rv_hv_vcpu, stval) == 288, "stval offset");
_Static_assert(offsetof(struct rv_hv_vcpu, htval) == 296, "htval offset");
_Static_assert(offsetof(struct rv_hv_vcpu, htinst) == 304, "htinst offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vsstatus) == 312, "vsstatus offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vsie) == 320, "vsie offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vstvec) == 328, "vstvec offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vsscratch) == 336, "vsscratch offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vsepc) == 344, "vsepc offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vscause) == 352, "vscause offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vstval) == 360, "vstval offset");
_Static_assert(offsetof(struct rv_hv_vcpu, vsatp) == 368, "vsatp offset");
_Static_assert(offsetof(struct rv_hv_vcpu, hvip) == 376, "hvip offset");
_Static_assert(offsetof(struct rv_hv_vcpu, hedeleg) == 384, "hedeleg offset");
_Static_assert(offsetof(struct rv_hv_vcpu, hideleg) == 392, "hideleg offset");
_Static_assert(offsetof(struct rv_hv_vcpu, hgatp) == 400, "hgatp offset");
_Static_assert(offsetof(struct rv_hv_vcpu, htimedelta) == 408, "htimedelta offset");
_Static_assert(offsetof(struct rv_hv_vcpu, timer_deadline) == 416, "timer_deadline offset");
_Static_assert(offsetof(struct rv_hv_vcpu, sie) == 424, "sie offset");

extern const unsigned char rv_hv_guest[], rv_hv_guest_end[];

enum {
    ST_CODE = 0x1000,
    ST_DATA = 0x2000,
    ST_HOLE = 0x3000,
    ST_VS_L2 = 0x4000,
    ST_VS_L1 = 0x5000,
    ST_VS_L0 = 0x6000,
    ST_VU_PAGE = 0x7000
};

static _Alignas(4 * RV_PAGE) uint64_t boot_stage2[2048];
static _Alignas(RV_PAGE) uint64_t boot_middle[512], boot_leaves[512];
static _Alignas(RV_PAGE) unsigned char boot_code[RV_PAGE], boot_vs[3 * RV_PAGE], boot_vu[RV_PAGE];
static _Alignas(RV_PAGE) uint64_t boot_data[RV_PAGE / sizeof(uint64_t)];

static volatile bool boot_smp_failed;

bool rv_hv_available(void)
{
    static int cached = -1;
    if (cached < 0) { cached = rv_hv_probe() ? 1 : 0; }
    return cached > 0;
}

static uint64_t stage2_pte(uint64_t address, unsigned rights)
{
    uint64_t bits = RV_HV_PTE_STAGE2;
    if (rights & HV_RAM_READ) { bits |= RV_PTE_READ; }
    if (rights & HV_RAM_WRITE) { bits |= RV_PTE_WRITE | RV_PTE_DIRTY; }
    if (rights & HV_RAM_EXEC) { bits |= RV_PTE_EXEC; }
    return ((address >> 12) << 10) | bits;
}

static void
init_vcpu_state(struct rv_hv_vcpu *vcpu, unsigned id, uint64_t entry, uint64_t opaque, uint64_t hgatp, uint64_t delta)
{
    memset(vcpu, 0, sizeof(*vcpu));
    vcpu->id = id;
    vcpu->x[10] = id;
    vcpu->x[11] = opaque;
    vcpu->sepc = entry;
    vcpu->sstatus = RV_SSTATUS_SPP | RV_SSTATUS_SPIE;
    vcpu->hstatus = RV_HSTATUS_SPV | RV_HSTATUS_VTW;
    vcpu->hedeleg = RV_HEDELEG_GUEST;
    vcpu->hideleg = RV_HIDELEG_GUEST;
    vcpu->hgatp = hgatp;
    vcpu->htimedelta = delta;
    vcpu->timer_deadline = UINT64_MAX;
    vcpu->sie = RV_SIP_SOFT | RV_SIP_TIMER;
    vcpu->online = 1;
}

static uint64_t make_hgatp(uint64_t root_phys, unsigned vmid)
{ return (UINT64_C(8) << 60) | (((uint64_t)(vmid & 0x3fffU)) << 44) | (root_phys >> 12); }

static uint64_t boot_root_hgatp(void)
{
    memset(boot_stage2, 0, sizeof(boot_stage2));
    memset(boot_middle, 0, sizeof(boot_middle));
    memset(boot_leaves, 0, sizeof(boot_leaves));
    size_t bytes = (uintptr_t)rv_hv_guest_end - (uintptr_t)rv_hv_guest;
    if (!bytes || bytes > sizeof(boot_code)) { return 0; }
    memcpy(boot_code, rv_hv_guest, bytes);
    memset(boot_data, 0, sizeof(boot_data));
    memset(boot_vs, 0, sizeof(boot_vs));
    memset(boot_vu, 0, sizeof(boot_vu));
    boot_data[0] = 17;
    boot_stage2[0] = ((uintptr_t)boot_middle >> 12) << 10 | RV_PTE_VALID;
    boot_middle[0] = ((uintptr_t)boot_leaves >> 12) << 10 | RV_PTE_VALID;
    boot_leaves[ST_CODE / RV_PAGE] = stage2_pte((uintptr_t)boot_code, HV_RAM_READ | HV_RAM_EXEC);
    boot_leaves[ST_DATA / RV_PAGE] = stage2_pte((uintptr_t)boot_data, HV_RAM_READ | HV_RAM_WRITE);
    boot_leaves[ST_VS_L2 / RV_PAGE] = stage2_pte((uintptr_t)boot_vs, HV_RAM_READ | HV_RAM_WRITE);
    boot_leaves[ST_VS_L1 / RV_PAGE] = stage2_pte((uintptr_t)(boot_vs + RV_PAGE), HV_RAM_READ | HV_RAM_WRITE);
    boot_leaves[ST_VS_L0 / RV_PAGE] = stage2_pte((uintptr_t)(boot_vs + 2 * RV_PAGE), HV_RAM_READ | HV_RAM_WRITE);
    boot_leaves[ST_VU_PAGE / RV_PAGE] = stage2_pte((uintptr_t)boot_vu, HV_RAM_READ | HV_RAM_WRITE | HV_RAM_EXEC);
    return make_hgatp((uintptr_t)boot_stage2, 1);
}

static void boot_smp_vcpu1_worker(void *context)
{
    struct rv_hv_vcpu *vcpu = context;
    for (unsigned step = 0; step < 65536; ++step) {
        vcpu->hvip |= __atomic_exchange_n(&vcpu->pending_vip, 0, __ATOMIC_ACQ_REL);
        rv_hv_vcpu_enter(vcpu);
        if (vcpu->scause == (RV_CAUSE_IRQ | RV_IRQ_SOFT) || vcpu->scause == (RV_CAUSE_IRQ | RV_IRQ_TIMER)) { continue; }
        if (vcpu->scause == RV_CAUSE_VIRTUAL_INST) {
            vcpu->sepc += 4;
            continue;
        }
        if (vcpu->scause == RV_CAUSE_ECALL_VS && vcpu->x[17] == RV_SBI_EID_HSM && vcpu->x[16] == 1) {
            vcpu->x[10] = RV_SBI_OK;
            vcpu->online = 0;
            vcpu->halted = 1;
            return;
        }
        boot_smp_failed = true;
        vcpu->online = 0;
        return;
    }
    boot_smp_failed = true;
    vcpu->online = 0;
}

bool rv_hv_check(void)
{
    if (!rv_hv_available()) { return false; }
    uint64_t hgatp = boot_root_hgatp();
    if (!hgatp) { return false; }
    struct rv_hv_vcpu run, read, store, vu;
    init_vcpu_state(&run, 0, ST_CODE, 0, hgatp, 0);
    run.x[10] = 0;
    rv_hv_vcpu_enter(&run);

    init_vcpu_state(&read, 0, ST_CODE, 0, hgatp, 0);
    read.x[10] = 1;
    rv_hv_vcpu_enter(&read);

    init_vcpu_state(&store, 0, ST_CODE, 0, hgatp, 0);
    store.x[10] = 2;
    rv_hv_vcpu_enter(&store);

    init_vcpu_state(&vu, 0, ST_CODE, 0, hgatp, 0);
    vu.x[10] = 3;
    rv_hv_vcpu_enter(&vu);

    return run.scause == RV_CAUSE_ECALL_VS && run.x[10] == 42 && boot_data[0] == 42 &&
        read.scause == RV_CAUSE_LOAD_GUEST_PF && (read.htval << 2) == ST_HOLE &&
        store.scause == RV_CAUSE_STORE_GUEST_PF && (store.htval << 2) == ST_CODE && vu.scause == RV_CAUSE_ECALL_VS &&
        vu.x[10] == 77 && boot_data[4] == 1;
}

bool rv_hv_smp_check(void)
{
    if (!rv_hv_available() || !rv_smp_ensure_worker(rv_hart())) { return false; }
    uint64_t hgatp = boot_root_hgatp();
    if (!hgatp) { return false; }
    static struct rv_hv_vcpu pair[2];
    boot_smp_failed = false;
    init_vcpu_state(&pair[0], 0, ST_CODE, 0, hgatp, 0);
    pair[0].x[10] = 4;
    bool worker_started = false;
    for (unsigned step = 0; step < 128; ++step) {
        rv_hv_vcpu_enter(&pair[0]);
        if (pair[0].scause == (RV_CAUSE_IRQ | RV_IRQ_SOFT)) { continue; }
        if (pair[0].scause != RV_CAUSE_ECALL_VS) { break; }
        uint64_t eid = pair[0].x[17], fid = pair[0].x[16];
        if (eid == RV_SBI_EID_HSM && fid == 0 && pair[0].x[10] == 1 && !worker_started) {
            init_vcpu_state(&pair[1], 1, pair[0].x[11], pair[0].x[12], hgatp, 0);
            worker_started = rv_smp_worker_start(boot_smp_vcpu1_worker, &pair[1]);
            pair[0].x[10] = worker_started ? (uint64_t)RV_SBI_OK : (uint64_t)RV_SBI_ERR_FAILED;
            pair[0].sepc += 4;
            continue;
        }
        if (eid == RV_SBI_EID_IPI && fid == 0 && (pair[0].x[10] & 2)) {
            __atomic_or_fetch(&pair[1].pending_vip, RV_HVIP_VSSIP, __ATOMIC_RELEASE);
            rv_smp_worker_kick();
            pair[0].x[10] = RV_SBI_OK;
            pair[0].sepc += 4;
            continue;
        }
        break;
    }
    if (worker_started) { rv_smp_worker_join(); }
    return worker_started && !boot_smp_failed && pair[0].scause == RV_CAUSE_ECALL_VS && pair[0].x[10] == 100 &&
        boot_data[3] == 100 && boot_data[5] == 1 && pair[1].halted;
}

/* Dynamic PMM-backed multi-hart & EL0 hypervisor for /dev/ourhv */
struct rv_hv_page {
    uint64_t gpa, hpa;
    unsigned rights;
};

struct rv_hv_vm {
    uint64_t token;
    uintptr_t owner;
    volatile uint32_t lock;
    bool running, started, halted, stop_workers;
    uint64_t root_phys;
    uint64_t time_offset;
    uint64_t table_pages[RV_HV_MAX_PAGES];
    unsigned table_count;
    struct rv_hv_page pages[RV_HV_MAX_PAGES];
    unsigned page_count, hart_count;
    struct rv_hv_vcpu vcpu[RV_HV_HARTS];
    uint8_t console_out[RV_HV_CONSOLE_CAP], console_in[RV_HV_CONSOLE_CAP];
    unsigned out_head, out_count, in_head, in_count;
    struct uos_hv_event events[RV_HV_EVENTS];
    unsigned event_at, event_count;
    uint64_t lost, smp_rounds, concurrent_pairs, worker_slices;
    struct rv_hv_devices devices;
};

static struct rv_hv_vm vms[RV_HV_VMS];
static uint64_t vm_serial, total_worker_slices;

static void vm_lock(struct rv_hv_vm *vm)
{
    while (__atomic_exchange_n(&vm->lock, 1, __ATOMIC_ACQUIRE)) {}
}

static void vm_unlock(struct rv_hv_vm *vm) { __atomic_store_n(&vm->lock, 0, __ATOMIC_RELEASE); }

static struct rv_hv_page *find_page(struct rv_hv_vm *vm, uint64_t gpa)
{
    uint64_t base = gpa & ~(uint64_t)(RV_PAGE - 1);
    for (unsigned i = 0; i < vm->page_count; ++i) {
        if (vm->pages[i].gpa == base) { return &vm->pages[i]; }
    }
    return NULL;
}

static bool valid_entry(struct rv_hv_vm *vm, uint64_t pc)
{
    const struct rv_hv_page *page = (pc & 3) ? NULL : find_page(vm, pc);
    return page && (page->rights & HV_RAM_EXEC);
}

static bool alloc_table_page(struct rv_hv_vm *vm, uint64_t *phys)
{
    if (vm->table_count >= RV_HV_MAX_PAGES || !page_alloc(phys)) { return false; }
    memset((void *)(uintptr_t)*phys, 0, RV_PAGE);
    vm->table_pages[vm->table_count++] = *phys;
    return true;
}

static bool map_stage2_page(struct rv_hv_vm *vm, uint64_t gpa, uint64_t hpa, unsigned rights)
{
    uint64_t l2 = (gpa >> 30) & 2047u, l1 = (gpa >> 21) & 511u, l0 = (gpa >> 12) & 511u;
    uint64_t *root = (uint64_t *)(uintptr_t)vm->root_phys;
    if (!(root[l2] & RV_PTE_VALID)) {
        uint64_t mid = 0;
        if (!alloc_table_page(vm, &mid)) { return false; }
        root[l2] = ((mid >> 12) << 10) | RV_PTE_VALID;
    }
    uint64_t *middle = (uint64_t *)(uintptr_t)(((root[l2] >> 10) << 12));
    if (!(middle[l1] & RV_PTE_VALID)) {
        uint64_t leaf = 0;
        if (!alloc_table_page(vm, &leaf)) { return false; }
        middle[l1] = ((leaf >> 12) << 10) | RV_PTE_VALID;
    }
    uint64_t *leaves = (uint64_t *)(uintptr_t)(((middle[l1] >> 10) << 12));
    if (leaves[l0] & RV_PTE_VALID) { return false; }
    leaves[l0] = stage2_pte(hpa, rights);
    return true;
}

static void unmap_stage2_page(struct rv_hv_vm *vm, uint64_t gpa)
{
    uint64_t l2 = (gpa >> 30) & 2047u, l1 = (gpa >> 21) & 511u, l0 = (gpa >> 12) & 511u;
    uint64_t *root = (uint64_t *)(uintptr_t)vm->root_phys;
    if (!(root[l2] & RV_PTE_VALID)) { return; }
    uint64_t *middle = (uint64_t *)(uintptr_t)(((root[l2] >> 10) << 12));
    if (!(middle[l1] & RV_PTE_VALID)) { return; }
    uint64_t *leaves = (uint64_t *)(uintptr_t)(((middle[l1] >> 10) << 12));
    leaves[l0] = 0;
}

static bool map_span(struct rv_hv_vm *vm, uint64_t gpa, unsigned pages, unsigned rights)
{
    if (vm->started || (gpa & (RV_PAGE - 1)) || gpa >= (1ULL << 39) || !pages ||
        !(rights & (HV_RAM_READ | HV_RAM_EXEC)) || (rights & HV_RAM_WRITE && !(rights & HV_RAM_READ)) ||
        (rights & ~(HV_RAM_READ | HV_RAM_WRITE | HV_RAM_EXEC | HV_RAM_GUEST_MMU)) ||
        pages > RV_HV_MAX_PAGES - vm->page_count || ((uint64_t)pages * RV_PAGE) > ((1ULL << 39) - gpa) ||
        (gpa < HV_BLK + RV_PAGE && gpa + (uint64_t)pages * RV_PAGE > HV_BLK)) {
        return false;
    }
    unsigned base_pages = vm->page_count;
    for (unsigned i = 0; i < pages; ++i) {
        uint64_t at = gpa + (uint64_t)i * RV_PAGE, hpa = 0;
        if (find_page(vm, at) || !page_alloc(&hpa)) {
            vm->page_count = base_pages;
            if (hpa) { (void)page_free(hpa); }
            for (unsigned j = 0; j < i; ++j) {
                unmap_stage2_page(vm, vm->pages[base_pages + j].gpa);
                (void)page_free(vm->pages[base_pages + j].hpa);
            }
            return false;
        }
        memset((void *)(uintptr_t)hpa, 0, RV_PAGE);
        if (!map_stage2_page(vm, at, hpa, rights)) {
            (void)page_free(hpa);
            for (unsigned j = 0; j < i; ++j) {
                unmap_stage2_page(vm, vm->pages[base_pages + j].gpa);
                (void)page_free(vm->pages[base_pages + j].hpa);
            }
            vm->page_count = base_pages;
            return false;
        }
        vm->pages[vm->page_count++] = (struct rv_hv_page){at, hpa, rights};
    }
    return true;
}

static bool guest_copy(struct rv_hv_vm *vm, uint64_t gpa, void *buf, size_t bytes, bool to_guest, bool allow_ro)
{
    if (gpa > UINT64_MAX - bytes) { return false; }
    if (!bytes) { return true; }
    uint8_t *raw = buf;
    for (size_t off = 0; off < bytes;) {
        uint64_t at = gpa + off;
        const struct rv_hv_page *page = find_page(vm, at);
        if (!page) { return false; }
        if (to_guest && !allow_ro && !(page->rights & HV_RAM_WRITE)) { return false; }
        if (!to_guest && !(page->rights & HV_RAM_READ)) { return false; }
        size_t in_page = (size_t)(at & (RV_PAGE - 1)), chunk = RV_PAGE - in_page;
        if (chunk > bytes - off) { chunk = bytes - off; }
        uint8_t *host = (uint8_t *)(uintptr_t)(page->hpa + in_page);
        if (to_guest) {
            memcpy(host, raw + off, chunk);
        } else {
            memcpy(raw + off, host, chunk);
        }
        off += chunk;
    }
    if (to_guest) { __asm__ volatile("fence rw,rw; fence.i" ::: "memory"); }
    return true;
}

static void
record_event_locked(struct rv_hv_vm *vm, uint64_t reason, uint64_t pc, uint64_t cause, uint64_t gpa, uint64_t val)
{
    if (vm->event_count == RV_HV_EVENTS) {
        vm->event_at = (vm->event_at + 1) % RV_HV_EVENTS;
        --vm->event_count;
        ++vm->lost;
    }
    unsigned at = (vm->event_at + vm->event_count++) % RV_HV_EVENTS;
    vm->events[at] = (struct uos_hv_event){reason, pc, cause, gpa, val};
}

static void console_push_out_locked(struct rv_hv_vm *vm, uint8_t ch)
{
    if (vm->out_count == RV_HV_CONSOLE_CAP) {
        vm->out_head = (vm->out_head + 1) % RV_HV_CONSOLE_CAP;
        --vm->out_count;
    }
    unsigned tail = (vm->out_head + vm->out_count++) % RV_HV_CONSOLE_CAP;
    vm->console_out[tail] = ch;
}

static int console_pop_in_locked(struct rv_hv_vm *vm)
{
    if (!vm->in_count) { return -1; }
    uint8_t ch = vm->console_in[vm->in_head];
    vm->in_head = (vm->in_head + 1) % RV_HV_CONSOLE_CAP;
    --vm->in_count;
    return ch;
}

static bool device_range(void *context, uint64_t gpa, size_t bytes, bool write)
{
    struct rv_hv_vm *vm = context;
    if (gpa > UINT64_MAX - bytes) { return false; }
    for (size_t off = 0; off < bytes;) {
        const struct rv_hv_page *p = find_page(vm, gpa + off);
        if (!p || !(p->rights & (write ? HV_RAM_WRITE : HV_RAM_READ))) { return false; }
        size_t chunk = RV_PAGE - (size_t)((gpa + off) & (RV_PAGE - 1));
        off += chunk < bytes - off ? chunk : bytes - off;
    }
    return true;
}
static bool device_copy(void *context, uint64_t gpa, void *buf, size_t bytes, bool write)
{ return guest_copy(context, gpa, buf, bytes, write, false); }
static int device_receive(void *context) { return console_pop_in_locked(context); }
static void device_send(void *context, uint8_t byte) { console_push_out_locked(context, byte); }
static unsigned device_available(void *context) { return ((struct rv_hv_vm *)context)->in_count; }
static struct rv_hv_device_io device_io(struct rv_hv_vm *vm)
{ return (struct rv_hv_device_io){vm, device_range, device_copy, device_receive, device_send, device_available}; }

static bool device_fault(struct rv_hv_vm *vm, struct rv_hv_vcpu *v, uint64_t gpa, bool write)
{
    if (gpa < HV_BLK || gpa >= HV_CONSOLE + 0x200) { return false; }
    uint32_t instruction = (uint32_t)v->htinst;
    /* QEMU may report zero htinst. Decode a bare VS instruction using the
     * guest's mapped RAM. Translated instructions carry their own opcode. */
    if (!instruction) {
        if (v->vsatp || !guest_copy(vm, v->sepc, &instruction, sizeof(instruction), false, false)) { return false; }
    } else if ((instruction & 3) != 1 && (instruction & 3) != 3) {
        return false;
    }
    unsigned length = instruction & 2 ? 4 : 2;
    if (!v->htinst && (instruction & 3) != 3) { return false; }
    if (v->htinst) { instruction |= 3; }
    unsigned reg = write ? (instruction >> 20) & 31 : (instruction >> 7) & 31;
    unsigned op = instruction & 0x7f, kind = (instruction >> 12) & 7;
    if (write ? op != 0x23 || kind != 2 : op != 3 || (kind != 2 && kind != 6)) { return false; }
    uint32_t value = (uint32_t)v->x[reg];
    struct rv_hv_device_io io = device_io(vm);
    vm_lock(vm);
    bool ok = rv_devices_mmio(&vm->devices, &io, gpa, write, &value);
    vm_unlock(vm);
    if (!ok) { return false; }
    if (!write && reg) { v->x[reg] = kind == 2 ? (uint64_t)(int64_t)(int32_t)value : value; }
    v->sepc += length;
    return true;
}

static void destroy_vm(struct rv_hv_vm *vm)
{
    for (unsigned i = 0; i < vm->page_count; ++i) { (void)page_free(vm->pages[i].hpa); }
    for (unsigned i = 0; i < vm->table_count; ++i) { (void)page_free(vm->table_pages[i]); }
    if (vm->root_phys) { (void)page_free_run(vm->root_phys, 4); }
    memset(vm, 0, sizeof(*vm));
}

static struct rv_hv_vm *create_vm(uintptr_t owner)
{
    for (unsigned i = 0; i < RV_HV_VMS; ++i) {
        struct rv_hv_vm *vm = &vms[i];
        if (vm->token) { continue; }
        uint64_t root = 0;
        if (!page_alloc_aligned(4, 4, &root)) { return NULL; }
        memset((void *)(uintptr_t)root, 0, 4 * RV_PAGE);
        vm->root_phys = root;
        vm->token = (++vm_serial << 8) | (i + 1);
        vm->owner = owner;
        vm->time_offset = 0ULL - rv_time();
        uint64_t hgatp = make_hgatp(root, i + 2);
        vm->hart_count = 2;
        for (unsigned cpu = 0; cpu < RV_HV_HARTS; ++cpu) {
            init_vcpu_state(&vm->vcpu[cpu], cpu, 0, 0, hgatp, vm->time_offset);
            vm->vcpu[cpu].online = cpu == 0;
        }
        return vm;
    }
    return NULL;
}

static struct rv_hv_vm *lookup_vm(uintptr_t owner, uint64_t token)
{
    unsigned idx = (unsigned)(token & 255u);
    if (!idx || idx > RV_HV_VMS) { return NULL; }
    struct rv_hv_vm *vm = &vms[idx - 1];
    return vm->token == token && vm->owner == owner && !vm->running ? vm : NULL;
}

/* Versioned RV64 checkpoint. Only guest-visible state is persisted. Stage-2
 * roots, host CSR configuration, VM handles and owner IDs are reconstructed. */
struct rv_checkpoint_cpu {
    uint64_t x[32], pc, supervisor, vsstatus, vsie, vstvec, vsscratch, vsepc, vscause, vstval, vsatp;
    uint64_t interrupts, timer;
    uint32_t online, halted;
};

struct rv_checkpoint {
    unsigned char magic[8], digest[32];
    uint32_t version, pages, started, halted, hart_count;
    uint64_t clock, lost;
    struct rv_checkpoint_cpu cpu[RV_HV_HARTS];
    uint32_t in_count, out_count, event_count, reserved;
    uint8_t input[RV_HV_CONSOLE_CAP], output[RV_HV_CONSOLE_CAP];
    struct uos_hv_event events[RV_HV_EVENTS];
    struct rv_hv_devices devices;
};

struct rv_checkpoint_page {
    uint64_t gpa, rights;
    uint8_t bytes[RV_PAGE];
};

static const unsigned char checkpoint_magic[8] = {'O', 'U', 'R', 'R', 'V', 'H', 'V', 0};
static const uint64_t guest_interrupts = RV_HVIP_VSSIP | RV_HVIP_VSTIP | RV_HVIP_VSEIP;

static bool checkpoint_path(const struct uos_hv_call *io, char path[RAMFS_PATH_MAX], bool create)
{
    const char *raw = (const char *)io->data.raw;
    size_t length = 0;
    while (length < sizeof(io->data.raw) && raw[length]) { ++length; }
    if (length <= 6 || length >= RAMFS_PATH_MAX || !crypto_equal(raw, "/data/", 6)) { return false; }
#ifdef OUROS_RV64_SHARED_CORE
    bool directory = false;
    enum fs_result r = create ? vfs_prepare_write("/", raw, path) : vfs_resolve("/", raw, path, &directory);
    if (r != FS_OK || directory) { return false; }
    for (size_t i = 0; i < 6; ++i) {
        if (path[i] != "/data/"[i]) { return false; }
    }
    return path[6] != 0;
#else
    (void)create;
    return rv_data_path(NULL, raw, path) && path[1];
#endif
}

#ifdef OUROS_RV64_SHARED_CORE
static bool hv_storage_busy(const char *path, bool writing)
{
    (void)writing;
    return kfile_path_busy(path, false);
}

static enum fs_result hv_storage_stat(const char *path, bool *dir, uint64_t *bytes)
{
    struct fs_metadata info;
    enum fs_result r = vfs_metadata(path, &info);
    if (r == FS_OK) {
        *dir = (info.mode & FS_MODE_TYPE) == FS_MODE_DIR;
        *bytes = info.bytes;
    }
    return r;
}

static int64_t hv_storage_error(enum fs_result r)
{
    switch (r) {
        case FS_OK: return 0;
        case FS_NOT_FOUND: return UOS_ENOENT;
        case FS_BUSY: return UOS_EBUSY;
        case FS_NO_SPACE: return UOS_ENOSPC;
        case FS_NO_MEMORY: return UOS_ENOMEM;
        case FS_ACCESS:
        case FS_READ_ONLY: return UOS_EACCES;
        default: return UOS_ERROR;
    }
}
#define hv_storage_read vfs_read
#define hv_storage_replace vfs_replace_open
#define hv_storage_sync vfs_data_sync
#else
static bool hv_storage_busy(const char *path, bool writing) { return rv_v7_path_busy(path, writing, false); }
#define hv_storage_stat rv_data_stat
#define hv_storage_error rv_data_error
#define hv_storage_read rv_data_read
#define hv_storage_replace rv_data_replace
#define hv_storage_sync rv_data_sync
#endif

static void checkpoint_hash(struct rv_checkpoint *header, size_t bytes, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, header->magic, sizeof(header->magic));
    sha256_update(&hash, &header->version, bytes - offsetof(struct rv_checkpoint, version));
    sha256_final(&hash, digest);
}

static int64_t save_checkpoint(struct rv_hv_vm *vm, const struct uos_hv_call *io)
{
    char path[RAMFS_PATH_MAX];
    if (!checkpoint_path(io, path, true) || !vm->page_count) { return UOS_ERROR; }
#ifdef OUROS_RV64_SHARED_CORE
    if (!vfs_on_v7(path)) { return UOS_EACCES; }
#else
    if (!rv_v7_writable()) { return UOS_EACCES; }
#endif
    if (hv_storage_busy(path, true)) { return UOS_EBUSY; }
    size_t bytes = sizeof(struct rv_checkpoint) + vm->page_count * sizeof(struct rv_checkpoint_page);
    struct rv_checkpoint *header = kmalloc(bytes);
    if (!header) { return UOS_ENOMEM; }
    memset(header, 0, bytes);
    memcpy(header->magic, checkpoint_magic, sizeof(checkpoint_magic));
    header->version = 1;
    header->pages = vm->page_count;
    header->started = vm->started;
    header->halted = vm->halted;
    header->hart_count = vm->hart_count;
    header->clock = rv_time() + vm->time_offset;
    header->lost = vm->lost;
    for (unsigned i = 0; i < RV_HV_HARTS; ++i) {
        const struct rv_hv_vcpu *v = &vm->vcpu[i];
        struct rv_checkpoint_cpu *c = &header->cpu[i];
        memcpy(c->x, v->x, sizeof(c->x));
        c->pc = v->sepc;
        c->supervisor = (v->sstatus & RV_SSTATUS_SPP) != 0;
        c->vsstatus = v->vsstatus;
        c->vsie = v->vsie;
        c->vstvec = v->vstvec;
        c->vsscratch = v->vsscratch;
        c->vsepc = v->vsepc;
        c->vscause = v->vscause;
        c->vstval = v->vstval;
        c->vsatp = v->vsatp;
        c->interrupts = (v->hvip | v->pending_vip) & guest_interrupts;
        c->timer = v->timer_deadline;
        c->online = v->online;
        c->halted = v->halted;
    }
    header->in_count = vm->in_count;
    header->out_count = vm->out_count;
    header->event_count = vm->event_count;
    header->devices = vm->devices;
    for (unsigned i = 0; i < vm->in_count; ++i) {
        header->input[i] = vm->console_in[(vm->in_head + i) % RV_HV_CONSOLE_CAP];
    }
    for (unsigned i = 0; i < vm->out_count; ++i) {
        header->output[i] = vm->console_out[(vm->out_head + i) % RV_HV_CONSOLE_CAP];
    }
    for (unsigned i = 0; i < vm->event_count; ++i) {
        header->events[i] = vm->events[(vm->event_at + i) % RV_HV_EVENTS];
    }
    struct rv_checkpoint_page *pages = (void *)(header + 1);
    for (unsigned i = 0; i < vm->page_count; ++i) {
        pages[i].gpa = vm->pages[i].gpa;
        pages[i].rights = vm->pages[i].rights;
        memcpy(pages[i].bytes, (const void *)(uintptr_t)vm->pages[i].hpa, RV_PAGE);
    }
    checkpoint_hash(header, bytes, header->digest);
    enum fs_result result = hv_storage_replace(path, header, bytes);
    if (result == FS_OK) { result = hv_storage_sync(); }
    (void)kfree(header);
    return hv_storage_error(result);
}

static int64_t load_checkpoint(uintptr_t owner, struct uos_hv_call *io)
{
    char path[RAMFS_PATH_MAX];
    if (!checkpoint_path(io, path, false)) { return UOS_ERROR; }
    if (hv_storage_busy(path, false)) { return UOS_EBUSY; }
    bool directory = false;
    uint64_t bytes = 0;
    enum fs_result result = hv_storage_stat(path, &directory, &bytes);
    if (result != FS_OK) { return hv_storage_error(result); }
    if (directory || bytes < sizeof(struct rv_checkpoint) ||
        bytes > sizeof(struct rv_checkpoint) + RV_HV_MAX_PAGES * sizeof(struct rv_checkpoint_page)) {
        return UOS_ERROR;
    }
    struct rv_checkpoint *h = kmalloc((size_t)bytes);
    if (!h) { return UOS_ENOMEM; }
    size_t got = 0;
    result = hv_storage_read(path, 0, h, (size_t)bytes, &got);
    int64_t status = UOS_ERROR;
    struct rv_hv_vm *vm = NULL;
    if (result != FS_OK || got != bytes) { goto done; }
    unsigned char digest[32];
    checkpoint_hash(h, (size_t)bytes, digest);
    if (!crypto_equal(h->magic, checkpoint_magic, sizeof(checkpoint_magic)) ||
        !crypto_equal(h->digest, digest, sizeof(digest)) || h->version != 1 || !h->pages ||
        h->pages > RV_HV_MAX_PAGES || (h->hart_count != 2 && h->hart_count != 4) ||
        bytes != sizeof(*h) + h->pages * sizeof(struct rv_checkpoint_page) || h->reserved || h->started > 1 ||
        h->halted > 1 || h->in_count > RV_HV_CONSOLE_CAP || h->out_count > RV_HV_CONSOLE_CAP ||
        h->event_count > RV_HV_EVENTS) {
        goto done;
    }
    for (unsigned i = 0; i < RV_HV_HARTS; ++i) {
        struct rv_checkpoint_cpu *c = &h->cpu[i];
        if (c->supervisor > 1 || c->online > 1 || c->halted > 1 || (c->online && (c->halted || i >= h->hart_count)) ||
            (c->pc & 1) || (c->interrupts & ~guest_interrupts) || ((c->vsatp >> 60) != 0 && (c->vsatp >> 60) != 8)) {
            goto done;
        }
    }
    if (h->hart_count == 4) {
        unsigned boot = rv_hart();
        for (unsigned i = 1; i < 4; ++i) {
            if (!rv_smp_ensure_hart(boot, boot ^ i)) {
                status = UOS_EBUSY;
                goto done;
            }
        }
    }
    vm = create_vm(owner);
    if (!vm) {
        status = UOS_ENOSPC;
        goto done;
    }
    struct rv_checkpoint_page *pages = (void *)(h + 1);
    for (unsigned i = 0; i < h->pages; ++i) {
        uint64_t rights = pages[i].rights;
        if (rights > UINT32_MAX || !map_span(vm, pages[i].gpa, 1, (unsigned)rights)) { goto done; }
        memcpy((void *)(uintptr_t)vm->pages[i].hpa, pages[i].bytes, RV_PAGE);
    }
    if (!h->started && !valid_entry(vm, h->cpu[0].pc)) { goto done; }
    struct rv_hv_device_io device_context = device_io(vm);
    if (!rv_devices_valid(&h->devices, &device_context)) { goto done; }
    vm->devices = h->devices;
    vm->time_offset = h->clock - rv_time();
    for (unsigned i = 0; i < RV_HV_HARTS; ++i) {
        struct rv_checkpoint_cpu *c = &h->cpu[i];
        struct rv_hv_vcpu *v = &vm->vcpu[i];
        memcpy(v->x, c->x, sizeof(v->x));
        v->x[0] = 0;
        v->sepc = c->pc;
        v->sstatus = RV_SSTATUS_SPIE | (c->supervisor ? RV_SSTATUS_SPP : 0);
        v->hstatus = RV_HSTATUS_SPV | RV_HSTATUS_VTW | (c->supervisor ? RV_HSTATUS_SPVP : 0);
        v->vsstatus = c->vsstatus;
        v->vsie = c->vsie;
        v->vstvec = c->vstvec;
        v->vsscratch = c->vsscratch;
        v->vsepc = c->vsepc;
        v->vscause = c->vscause;
        v->vstval = c->vstval;
        v->vsatp = c->vsatp;
        v->hvip = c->interrupts;
        v->timer_deadline = c->timer;
        v->htimedelta = vm->time_offset;
        v->online = (uint8_t)c->online;
        v->halted = (uint8_t)c->halted;
    }
    vm->started = h->started;
    vm->halted = h->halted;
    vm->lost = h->lost;
    vm->hart_count = h->hart_count;
    vm->in_count = h->in_count;
    vm->out_count = h->out_count;
    vm->event_count = h->event_count;
    memcpy(vm->console_in, h->input, h->in_count);
    memcpy(vm->console_out, h->output, h->out_count);
    memcpy(vm->events, h->events, h->event_count * sizeof(h->events[0]));
    io->handle = vm->token;
    vm = NULL;
    status = 0;
done:
    if (vm) { destroy_vm(vm); }
    (void)kfree(h);
    return status;
}

static void
handle_sbi(struct rv_hv_vm *vm, struct rv_hv_vcpu *vcpu, bool is_worker, unsigned *reason, bool *started_sec)
{
    uint64_t eid = vcpu->x[17], fid = vcpu->x[16];
    int64_t err = RV_SBI_OK, val = 0;
    bool advance = true;
    switch (eid) {
        case RV_SBI_EID_BASE:
            switch (fid) {
                case 0: val = 0x03000000L; break;
                case 1: val = 0x4f5552; break;
                case 2: val = 1; break;
                case 3:
                    val = (vcpu->x[10] == RV_SBI_EID_BASE || vcpu->x[10] == RV_SBI_EID_TIME ||
                           vcpu->x[10] == RV_SBI_EID_IPI || vcpu->x[10] == RV_SBI_EID_HSM ||
                           vcpu->x[10] == RV_SBI_EID_SRST || vcpu->x[10] == RV_SBI_EID_DBCN ||
                           vcpu->x[10] == RV_SBI_EID_PUTCHAR || vcpu->x[10] == RV_SBI_EID_GETCHAR)
                        ? 1
                        : 0;
                    break;
                default: err = RV_SBI_ERR_NOT_SUPPORTED; break;
            }
            break;
        case RV_SBI_EID_PUTCHAR:
            vm_lock(vm);
            console_push_out_locked(vm, (uint8_t)vcpu->x[10]);
            vm_unlock(vm);
            err = (int64_t)vcpu->x[10];
            vcpu->x[10] = (uint64_t)err;
            vcpu->sepc += 4;
            return;
        case RV_SBI_EID_GETCHAR:
            vm_lock(vm);
            err = console_pop_in_locked(vm);
            vm_unlock(vm);
            vcpu->x[10] = (uint64_t)err;
            vcpu->sepc += 4;
            return;
        case RV_SBI_EID_DBCN:
            if (fid == 0 && vcpu->x[10] <= 512) {
                uint8_t buf[512];
                uint64_t count = vcpu->x[10], lo = vcpu->x[11], hi = vcpu->x[12];
                if (hi || !guest_copy(vm, lo, buf, (size_t)count, false, true)) {
                    err = RV_SBI_ERR_INVALID_ADDRESS;
                } else {
                    vm_lock(vm);
                    for (uint64_t i = 0; i < count; ++i) { console_push_out_locked(vm, buf[i]); }
                    vm_unlock(vm);
                    val = (int64_t)count;
                }
            } else if (fid == 2) {
                vm_lock(vm);
                console_push_out_locked(vm, (uint8_t)vcpu->x[10]);
                vm_unlock(vm);
                val = 1;
            } else {
                err = RV_SBI_ERR_NOT_SUPPORTED;
            }
            break;
        case RV_SBI_EID_TIME:
            if (!fid) {
                vcpu->timer_deadline = vcpu->x[10];
                vcpu->hvip &= ~RV_HVIP_VSTIP;
            } else {
                err = RV_SBI_ERR_NOT_SUPPORTED;
            }
            break;
        case RV_SBI_EID_IPI:
            if (!fid) {
                uint64_t mask = vcpu->x[10], base = vcpu->x[11];
                vm_lock(vm);
                for (unsigned t = 0; t < vm->hart_count; ++t) {
                    if (t < base || t - base >= 64 || !(mask & (1ULL << (t - base)))) { continue; }
                    if (vm->vcpu[t].online) {
                        if (t == vcpu->id) {
                            vcpu->hvip |= RV_HVIP_VSSIP;
                        } else {
                            __atomic_or_fetch(&vm->vcpu[t].pending_vip, RV_HVIP_VSSIP, __ATOMIC_RELEASE);
                            rv_smp_worker_kick();
                        }
                    }
                }
                vm_unlock(vm);
            } else {
                err = RV_SBI_ERR_NOT_SUPPORTED;
            }
            break;
        case RV_SBI_EID_HSM:
            if (fid == 0) {
                uint64_t hart = vcpu->x[10], addr = vcpu->x[11], opaque = vcpu->x[12];
                if (hart >= vm->hart_count) {
                    err = RV_SBI_ERR_INVALID_PARAM;
                } else if (!valid_entry(vm, addr)) {
                    err = RV_SBI_ERR_INVALID_ADDRESS;
                } else {
                    vm_lock(vm);
                    if (vm->vcpu[hart].online) {
                        err = RV_SBI_ERR_ALREADY_AVAILABLE;
                    } else {
                        init_vcpu_state(
                            &vm->vcpu[hart], (unsigned)hart, addr, opaque, vm->vcpu[0].hgatp, vm->time_offset);
                        if (!is_worker && started_sec) { *started_sec = true; }
                    }
                    vm_unlock(vm);
                }
            } else if (fid == 1) {
                vm_lock(vm);
                vcpu->online = 0;
                vcpu->halted = 1;
                vm_unlock(vm);
                *reason = HV_EXIT_WAIT;
                advance = false;
            } else if (fid == 2) {
                uint64_t hart = vcpu->x[10];
                if (hart >= vm->hart_count) {
                    err = RV_SBI_ERR_INVALID_PARAM;
                } else {
                    vm_lock(vm);
                    val = vm->vcpu[hart].online ? 0 : 1;
                    vm_unlock(vm);
                }
            } else {
                err = RV_SBI_ERR_NOT_SUPPORTED;
            }
            break;
        case RV_SBI_EID_SRST:
            vm_lock(vm);
            __atomic_store_n(&vm->halted, true, __ATOMIC_RELEASE);
            __atomic_store_n(&vm->stop_workers, true, __ATOMIC_RELEASE);
            record_event_locked(vm, HV_EXIT_HALT, vcpu->sepc, vcpu->scause, 0, vcpu->x[11]);
            vm_unlock(vm);
            rv_smp_worker_kick();
            *reason = HV_EXIT_HALT;
            advance = false;
            break;
        default: err = RV_SBI_ERR_NOT_SUPPORTED; break;
    }
    if (advance) {
        vcpu->x[10] = (uint64_t)err;
        vcpu->x[11] = (uint64_t)val;
        vcpu->sepc += 4;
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
    struct rv_hv_vm *vm = lane->vm;
    struct rv_hv_vcpu *vcpu = lane->vcpu;
    uint64_t hz = timer_frequency();
    uint64_t slice = hz / 2000 + 1;
    for (unsigned step = 0; step < 256 && !lane->reason; ++step) {
        bool halted = __atomic_load_n(&vm->halted, __ATOMIC_ACQUIRE);
        if (halted || (lane->is_worker && __atomic_load_n(&vm->stop_workers, __ATOMIC_ACQUIRE))) {
            lane->reason = halted ? HV_EXIT_HALT : HV_EXIT_BUDGET;
            break;
        }
        uint64_t now = rv_time();
        if ((int64_t)(now - lane->end) >= 0) {
            lane->reason = HV_EXIT_BUDGET;
            break;
        }
        if (vcpu->timer_deadline != UINT64_MAX) {
            uint64_t gnow = now + vm->time_offset;
            if ((int64_t)(gnow - vcpu->timer_deadline) >= 0) {
                vcpu->hvip |= RV_HVIP_VSTIP;
                vcpu->timer_deadline = UINT64_MAX;
            }
        }
        uint64_t deadline = lane->end;
        if (vcpu->timer_deadline != UINT64_MAX) {
            uint64_t gnow = now + vm->time_offset;
            int64_t rem = (int64_t)(vcpu->timer_deadline - gnow);
            if (rem > 0 && (uint64_t)rem < deadline - now) { deadline = now + (uint64_t)rem; }
        }
        if (deadline - now > slice) { deadline = now + slice; }
        vcpu->hvip |= __atomic_exchange_n(&vcpu->pending_vip, 0, __ATOMIC_ACQ_REL);
        (void)rv_sbi(RV_SBI_EID_TIME, 0, deadline, 0, 0);
        if (lane->is_worker) { vcpu->exit_kind = 1; }
        rv_hv_vcpu_enter(vcpu);
        (void)rv_sbi(RV_SBI_EID_TIME, 0, UINT64_MAX, 0, 0);
        uint64_t cause = vcpu->scause;
        if (cause == (RV_CAUSE_IRQ | RV_IRQ_TIMER) || cause == (RV_CAUSE_IRQ | RV_IRQ_SOFT)) { continue; }
        if (cause == RV_CAUSE_ECALL_VS) {
            handle_sbi(vm, vcpu, lane->is_worker, &lane->reason, &lane->started_secondary);
            if (lane->started_secondary) { break; }
            continue;
        }
        if (cause == RV_CAUSE_VIRTUAL_INST) {
            vcpu->sepc += 4;
            lane->reason = HV_EXIT_WAIT;
            break;
        }
        uint64_t gpa =
            (cause == RV_CAUSE_INST_GUEST_PF || cause == RV_CAUSE_LOAD_GUEST_PF || cause == RV_CAUSE_STORE_GUEST_PF)
            ? ((vcpu->htval << 2) | (vcpu->stval & 3))
            : vcpu->stval;
        if ((cause == RV_CAUSE_LOAD_GUEST_PF || cause == RV_CAUSE_STORE_GUEST_PF) &&
            device_fault(vm, vcpu, gpa, cause == RV_CAUSE_STORE_GUEST_PF)) {
            continue;
        }
        vm_lock(vm);
        __atomic_store_n(&vm->halted, true, __ATOMIC_RELEASE);
        __atomic_store_n(&vm->stop_workers, true, __ATOMIC_RELEASE);
        record_event_locked(vm, HV_EXIT_FAULT, vcpu->sepc, cause, gpa, vcpu->htinst);
        vm_unlock(vm);
        rv_smp_worker_kick();
        lane->reason = HV_EXIT_FAULT;
        break;
    }
    if (!lane->reason) { lane->reason = HV_EXIT_BUDGET; }
}

static void worker_lane_entry(void *ctx) { run_vcpu_lane((struct rv_hv_lane *)ctx); }

static unsigned run_vm(struct rv_hv_vm *vm, unsigned usec)
{
    if (vm->halted || (!vm->started && !valid_entry(vm, vm->vcpu[0].sepc))) { return 0; }
    uint64_t budget = (timer_frequency() * usec + 999999) / 1000000;
    uint64_t end = rv_time() + budget;
    vm->running = vm->started = true;
    unsigned reason = 0;
    for (unsigned round = 0; round < 16 && !reason; ++round) {
        if ((int64_t)(rv_time() - end) >= 0) {
            reason = HV_EXIT_BUDGET;
            break;
        }
        struct rv_hv_lane lanes[RV_HV_HARTS] = {0};
        unsigned boot = rv_hart(), workers = 0;
        unsigned primary = 0;
        while (primary < vm->hart_count && !vm->vcpu[primary].online) { ++primary; }
        if (primary == vm->hart_count) {
            reason = HV_EXIT_WAIT;
            break;
        }
        __atomic_store_n(&vm->stop_workers, false, __ATOMIC_RELEASE);
        for (unsigned i = 1; i < vm->hart_count; ++i) {
            if (i == primary || !vm->vcpu[i].online || !rv_smp_ensure_hart(boot, boot ^ i)) { continue; }
            lanes[i] = (struct rv_hv_lane){.vm = vm, .vcpu = &vm->vcpu[i], .end = end, .is_worker = true};
            if (rv_smp_start_hart(boot ^ i, worker_lane_entry, &lanes[i])) { workers |= 1u << i; }
        }
        lanes[primary] = (struct rv_hv_lane){.vm = vm, .vcpu = &vm->vcpu[primary], .end = end};
        run_vcpu_lane(&lanes[primary]);
        __atomic_store_n(&vm->stop_workers, true, __ATOMIC_RELEASE);
        if (workers) { rv_smp_worker_kick(); }
        for (unsigned i = 1; i < vm->hart_count; ++i) {
            if (!(workers & (1u << i))) { continue; }
            rv_smp_join_hart(boot ^ i);
            ++vm->worker_slices;
            ++total_worker_slices;
        }
        if (workers) {
            ++vm->smp_rounds;
            ++vm->concurrent_pairs;
        }
        if (vm->halted) {
            reason = HV_EXIT_HALT;
            for (unsigned i = 0; i < vm->hart_count; ++i) {
                if (lanes[i].reason == HV_EXIT_FAULT) { reason = HV_EXIT_FAULT; }
            }
        } else if (!lanes[primary].started_secondary && lanes[primary].reason != HV_EXIT_BUDGET) {
            reason = lanes[primary].reason;
        }
    }
    vm->running = false;
    return reason ? reason : HV_EXIT_BUDGET;
}

static void regs_from_vcpu(const struct rv_hv_vcpu *vcpu, struct uos_hv_regs *out)
{
    for (unsigned i = 0; i < 31; ++i) { out->x[i] = vcpu->x[i + 1]; }
    out->pc = vcpu->sepc;
    out->pstate = vcpu->sstatus;
    out->sp0 = vcpu->vsatp;
    out->sp1 = vcpu->vsstatus;
}

static void regs_to_vcpu(struct rv_hv_vcpu *vcpu, const struct uos_hv_regs *in)
{
    for (unsigned i = 0; i < 31; ++i) { vcpu->x[i + 1] = in->x[i]; }
    vcpu->sepc = in->pc;
    vcpu->sstatus = RV_SSTATUS_SPIE | ((in->pstate & RV_SSTATUS_SPP) ? RV_SSTATUS_SPP : 0);
}

void rv_hv_owner_close(uintptr_t owner)
{
    for (unsigned i = 0; i < RV_HV_VMS; ++i) {
        if (vms[i].token && vms[i].owner == owner && !vms[i].running) { destroy_vm(&vms[i]); }
    }
}

unsigned rv_hv_active_vms(void)
{
    unsigned live = 0;
    for (unsigned i = 0; i < RV_HV_VMS; ++i) {
        if (vms[i].token) { ++live; }
    }
    return live;
}

int64_t rv_hv_ioctl(uintptr_t owner, unsigned request, void *data, size_t bytes)
{
    if (!rv_hv_available()) { return UOS_ERROR; }
    if (request != UOS_IOCTL_HV || !data || bytes != sizeof(struct uos_hv_call)) { return UOS_ERROR; }
    struct uos_hv_call *io = data;
    if (io->op == HV_CREATE) {
        if (io->a && io->a != 2 && io->a != 4) { return UOS_ERROR; }
        if (io->a == 4) {
            unsigned boot = rv_hart();
            for (unsigned i = 1; i < 4; ++i) {
                if (!rv_smp_ensure_hart(boot, boot ^ i)) { return UOS_EBUSY; }
            }
        }
        struct rv_hv_vm *vm = create_vm(owner);
        if (!vm) { return UOS_ENOSPC; }
        if (io->a == 4) { vm->hart_count = 4; }
        io->handle = vm->token;
        return 0;
    }
    if (io->op == HV_LOAD) { return load_checkpoint(owner, io); }
    if (io->op == HV_ROUND) {
        if (!io->a || io->a > 5000) { return UOS_ERROR; }
        struct rv_hv_vm *batch[RV_HV_VMS];
        unsigned count = 0;
        for (unsigned i = 0; i < RV_HV_VMS; ++i) {
            struct rv_hv_vm *vm = &vms[i];
            if (vm->token && vm->owner == owner && !vm->running && !vm->halted &&
                (vm->started || valid_entry(vm, vm->vcpu[0].sepc))) {
                batch[count++] = vm;
            }
        }
        io->b = 0;
        if (!count) { return 0; }
        if (count == 2 && batch[0]->hart_count == 2 && batch[1]->hart_count == 2 && !batch[0]->vcpu[1].online &&
            !batch[1]->vcpu[1].online && rv_smp_ensure_worker(rv_hart())) {
            uint64_t end = rv_time() + (timer_frequency() * io->a + 999999) / 1000000;
            batch[0]->running = batch[0]->started = true;
            batch[1]->running = batch[1]->started = true;
            __atomic_store_n(&batch[0]->stop_workers, false, __ATOMIC_RELEASE);
            __atomic_store_n(&batch[1]->stop_workers, false, __ATOMIC_RELEASE);
            struct rv_hv_lane l0 = {.vm = batch[0], .vcpu = &batch[0]->vcpu[0], .end = end, .is_worker = false};
            struct rv_hv_lane l1 = {.vm = batch[1], .vcpu = &batch[1]->vcpu[0], .end = end, .is_worker = true};
            if (rv_smp_worker_start(worker_lane_entry, &l1)) {
                run_vcpu_lane(&l0);
                rv_smp_worker_join();
                ++batch[0]->smp_rounds;
                ++batch[1]->smp_rounds;
                ++batch[1]->worker_slices;
                ++total_worker_slices;
                batch[0]->running = batch[1]->running = false;
                io->b = 2;
                return 0;
            }
            batch[0]->running = batch[1]->running = false;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (run_vm(batch[i], (unsigned)io->a)) { ++io->b; }
        }
        return 0;
    }
    struct rv_hv_vm *vm = lookup_vm(owner, io->handle);
    if (!vm) { return UOS_EBADF; }
    switch (io->op) {
        case HV_DISK: {
            char path[RAMFS_PATH_MAX];
            if (vm->started || vm->devices.disk_bytes || !checkpoint_path(io, path, false)) { return UOS_ERROR; }
            bool dir = false;
            uint64_t size = 0;
            size_t got = 0;
            enum fs_result r = hv_storage_stat(path, &dir, &size);
            if (r != FS_OK) { return hv_storage_error(r); }
            if (dir || !size || size > RV_VIRTUAL_DISK_BYTES || size % 512 || hv_storage_busy(path, false)) {
                return UOS_ERROR;
            }
            r = hv_storage_read(path, 0, vm->devices.disk, (size_t)size, &got);
            if (r != FS_OK || got != size) { return UOS_ERROR; }
            vm->devices.disk_bytes = (uint32_t)size;
            return 0;
        }
        case HV_SAVE: return save_checkpoint(vm, io);
        case HV_DESTROY: destroy_vm(vm); return 0;
        case HV_MAP:
            return io->b <= RV_HV_MAX_PAGES && io->c <= UINT32_MAX &&
                    map_span(vm, io->a, (unsigned)io->b, (unsigned)io->c)
                ? 0
                : UOS_ERROR;
        case HV_READ:
        case HV_WRITE:
            return io->b <= UOS_HV_TRANSFER &&
                    guest_copy(vm, io->a, io->data.raw, (size_t)io->b, io->op == HV_WRITE, true)
                ? 0
                : UOS_ERROR;
        case HV_GET_REGS:
            if (io->a == vm->hart_count) {
                io->a = vm->concurrent_pairs;
                io->b = vm->worker_slices;
                io->c = total_worker_slices;
                return 0;
            }
            if (io->a >= vm->hart_count) { return UOS_ERROR; }
            regs_from_vcpu(&vm->vcpu[io->a], &io->data.regs);
            return 0;
        case HV_SET_REGS:
            if ((io->data.regs.pc & 3) || (!vm->started && !valid_entry(vm, io->data.regs.pc))) { return UOS_ERROR; }
            regs_to_vcpu(&vm->vcpu[0], &io->data.regs);
            return 0;
        case HV_RUN:
            if (!io->a || io->a > 5000) { return UOS_ERROR; }
            io->b = run_vm(vm, (unsigned)io->a);
            return io->b ? 0 : UOS_ERROR;
        case HV_EVENT:
            vm_lock(vm);
            if (!vm->event_count) {
                vm_unlock(vm);
                return UOS_EAGAIN;
            }
            io->data.event = vm->events[vm->event_at];
            io->a = vm->lost;
            vm->event_at = (vm->event_at + 1) % RV_HV_EVENTS;
            --vm->event_count;
            vm_unlock(vm);
            return 0;
        case HV_CONSOLE_IN: {
            if (!io->b || io->b > UOS_HV_TRANSFER) { return UOS_ERROR; }
            vm_lock(vm);
            size_t n = 0;
            while (n < io->b && vm->in_count < RV_HV_CONSOLE_CAP) {
                unsigned tail = (vm->in_head + vm->in_count++) % RV_HV_CONSOLE_CAP;
                vm->console_in[tail] = io->data.raw[n++];
            }
            struct rv_hv_device_io context = device_io(vm);
            rv_devices_poll(&vm->devices, &context);
            vm_unlock(vm);
            io->b = n;
            return n ? 0 : UOS_EAGAIN;
        }
        case HV_CONSOLE_OUT: {
            if (!io->b || io->b > UOS_HV_TRANSFER) { return UOS_ERROR; }
            vm_lock(vm);
            size_t n = 0;
            while (n < io->b && vm->out_count) {
                io->data.raw[n++] = vm->console_out[vm->out_head];
                vm->out_head = (vm->out_head + 1) % RV_HV_CONSOLE_CAP;
                --vm->out_count;
            }
            vm_unlock(vm);
            if (!n) { return UOS_EAGAIN; }
            io->b = n;
            return 0;
        }
        default: return UOS_ERROR;
    }
}
