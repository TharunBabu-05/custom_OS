#include "virt.h"
#include "cpu.h"
#include "fpsimd.h"
#include "irq.h"
#include "user_abi.h"
#include "user_vm.h"

extern char __user_start[], __user_end[];
extern void rv_user_fixture(unsigned);

struct task {
    _Alignas(RV_PAGE) uint64_t table_pages[3][512];
    _Alignas(RV_PAGE) unsigned char stack[RV_PAGE];
    _Alignas(16) unsigned char kernel_stack[8192];
    struct user_tables tables;
    struct arch_fault fault;
    uint64_t thread_pointer;
    int64_t status;
    unsigned hart, used_tables, fp_traps;
    bool exited;
};
static struct task tasks[RV_HARTS];
static struct task *current[RV_HARTS];
static struct task *building;

static bool fixture_table_alloc(struct user_table_page *page)
{
    for (unsigned i = 0; i < sizeof(building->table_pages) / sizeof(building->table_pages[0]); ++i) {
        if (building->used_tables & (1u << i)) { continue; }
        uint64_t *entries = building->table_pages[i];
        building->used_tables |= 1u << i;
        *page = (struct user_table_page){(uintptr_t)entries, entries};
        return true;
    }
    return false;
}

static bool fixture_table_free(uint64_t physical)
{
    for (unsigned i = 0; i < sizeof(building->table_pages) / sizeof(building->table_pages[0]); ++i) {
        if ((uintptr_t)building->table_pages[i] != physical || !(building->used_tables & (1u << i))) { continue; }
        building->used_tables &= ~(1u << i);
        return true;
    }
    return false;
}

void rv_user_init(const uint64_t *kernel_root)
{
    uint64_t kernel_context = arch_address_space_current();
    if (kernel_root[USER_MMAP_BASE >> 30]) { rv_fail("RV64 kernel occupies user mmap slot"); }
    for (unsigned slot = 0; slot < RV_HARTS; ++slot) {
        struct task *p = &tasks[slot];
        const struct user_mapping maps[] = {
            {RV_USER_CODE, (uintptr_t)__user_start, USER_PAGE_RX}, {RV_USER_STACK, (uintptr_t)p->stack, USER_PAGE_RW}};
        const struct user_table_ops ops = {fixture_table_alloc, fixture_table_free};
        building = p;
        if (user_mmu_build(&p->tables, kernel_root, maps, 2, (struct memory_range){0}, &ops) != USER_MMU_OK) {
            rv_fail("RV64 private user page tables");
        }
        building = NULL;
        struct user_translation mapped;
        struct user_mmu_audit audit;
        if (!user_mmu_lookup(&p->tables, RV_USER_CODE, &mapped) || mapped.physical != (uintptr_t)__user_start ||
            mapped.kind != USER_PAGE_RX || !user_mmu_lookup(&p->tables, RV_USER_STACK, &mapped) ||
            mapped.physical != (uintptr_t)p->stack || mapped.kind != USER_PAGE_RW ||
            user_mmu_lookup(&p->tables, RV_KERNEL, &mapped)) {
            rv_fail("RV64 user page-table lookup");
        }
        user_mmu_audit(p->tables.root.physical, RV_USER_CODE, RV_USER_STACK + RV_PAGE, &audit);
        if (audit.el0_pages != 2 || audit.el0_outside || audit.el0_wx || !audit.kernel_pages) {
            rv_fail("RV64 user page-table audit");
        }
        uint64_t context = mmu_tagged_root(p->tables.root.physical, 0);
        mmu_switch_context(context);
        bool switched = arch_address_space_current() == context && arch_user_page_accessible(RV_USER_STACK, true) &&
            !arch_user_page_accessible(RV_USER_CODE, true);
        mmu_switch_context(kernel_context);
        if (!switched || arch_address_space_current() != kernel_context) { rv_fail("RV64 address-space switch"); }
    }
    rv_print("PASS: RV64 private Sv39 tables have checked RX code, RW stack and supervisor mappings\n");
}

static void enter(unsigned slot, unsigned argument)
{
    struct task *p = &tasks[slot];
    p->hart = rv_hart();
    p->exited = false;
    p->fp_traps = 0;
    p->thread_pointer = RV_FIXTURE_TLS + argument;
    p->fault = (struct arch_fault){0};
    current[p->hart] = p;
    uintptr_t entry = RV_USER_CODE + ((uintptr_t)rv_user_fixture - (uintptr_t)__user_start);
    struct exception_frame frame;
    arch_frame_init_user(&frame, entry);
    ARCH_CALL_ARG(&frame, 0) = argument;
    uint64_t irq = irq_save();
    mmu_switch_context(mmu_tagged_root(p->tables.root.physical, 0));
    fp_access(false);
    arch_enter_user(
        &frame, RV_USER_STACK + RV_PAGE, p->thread_pointer,
        slot == 0 ? (uintptr_t)(p->kernel_stack + sizeof(p->kernel_stack)) : 0);
    fp_access(false);
    irq_restore(irq);
    current[p->hart] = NULL;
}

void rv_user_run(unsigned slot) { enter(slot, slot); }

static unsigned finish(struct task *p, struct exception_frame *frame)
{
    rv_satp(rv_kernel_satp);
    p->exited = true;
    arch_frame_return_to_kernel(frame, (uintptr_t)process_arch_return);
    return 0;
}

unsigned rv_user_trap(struct exception_frame *frame)
{
    uint64_t *regs = frame->regs, cause = arch_frame_syndrome(frame);
    struct task *p = current[rv_hart()];
    if (!p) { rv_fail("user trap without a task"); }
    if (arch_frame_trap(frame) == ARCH_TRAP_FP) {
        if (p->fp_traps++) { rv_fail("repeated RV64 first-use FP trap"); }
        fp_zero();
        return 0;
    }
    if (cause != RV_CAUSE_USER_ECALL) {
        p->fault = arch_frame_fault(frame);
        return finish(p, frame);
    }
    uint64_t sp, tp;
    arch_user_registers_save(&sp, &tp);
    uintptr_t kernel_base = (uintptr_t)p->kernel_stack;
    bool private_stack = (uintptr_t)frame >= kernel_base && (uintptr_t)frame - kernel_base < sizeof(p->kernel_stack);
    if (private_stack != (p == &tasks[0]) || sp < RV_USER_STACK || sp > RV_USER_STACK + RV_PAGE ||
        (tp != p->thread_pointer && tp != RV_FIXTURE_TLS_RETURN)) {
        rv_fail("RV64 user entry stack or thread pointer");
    }
    arch_user_registers_restore(sp, RV_FIXTURE_TLS_RETURN);
    if (regs[RV_A7] == UOS_SYS_EXIT) {
        p->status = (int64_t)regs[RV_A0];
        return finish(p, frame);
    }
    if (regs[RV_A7] == UOS_SYS_WRITE) {
        uint64_t address = regs[RV_A0], length = regs[RV_A1];
        uint64_t code_size = (uintptr_t)__user_end - (uintptr_t)__user_start;
        char data[128];
        bool code = address >= RV_USER_CODE && address - RV_USER_CODE < code_size &&
            length <= code_size - (address - RV_USER_CODE);
        bool stack = address >= RV_USER_STACK && address - RV_USER_STACK < RV_PAGE &&
            length <= RV_PAGE - (address - RV_USER_STACK);
        bool valid = length <= sizeof(data) && (code || stack) && arch_user_page_accessible(address, false);
        if (valid) {
            for (size_t i = 0; i < length; ++i) { data[i] = (char)arch_user_load8(address + i); }
            rv_write(data, (size_t)length);
        }
        regs[RV_A0] = valid ? length : (uint64_t)UOS_EFAULT;
    } else if (regs[RV_A7] == UOS_SYS_STDIN) {
        uint64_t address = regs[RV_A0], length = regs[RV_A1];
        bool valid = length == 9 && !(address & 7) && address >= RV_USER_CODE && address < RV_USER_STACK + RV_PAGE &&
            (address & (RV_PAGE - 1)) <= RV_PAGE - length && arch_user_page_accessible(address, true);
        if (valid) {
            arch_user_store64(address, UINT64_C(0x3837363534333231));
            arch_user_store8(address + 8, 0);
            valid = arch_user_load64(address) == UINT64_C(0x3837363534333231) && !arch_user_load8(address + 8);
        }
        regs[RV_A0] = valid ? length : (uint64_t)UOS_EFAULT;
    } else {
        regs[RV_A0] = (uint64_t)UOS_ERROR;
    }
    uint64_t status;
    __asm__ volatile("csrr %0,sstatus" : "=r"(status));
    if (!ARCH_IRQ_MASKED(status) || (status & (1ULL << 18)) || arch_user_page_accessible(RV_KERNEL, false)) {
        rv_fail("RV64 user-copy status or supervisor permissions");
    }
    arch_frame_set_pc(frame, arch_frame_pc(frame) + 4);
    return 0;
}

bool rv_user_check(void)
{
    if (!tasks[0].exited || !tasks[1].exited || tasks[0].hart == tasks[1].hart || tasks[0].status != 42 ||
        tasks[1].status != 43) {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (tasks[i].stack[0] != '0' + i) { return false; }
    }
    const struct arch_fault expected[] = {
        {.address = RV_KERNEL, .kind = ARCH_FAULT_PERMISSION, .level = 3},
        {.address = RV_USER_CODE, .kind = ARCH_FAULT_PERMISSION, .level = 3, .write = true},
        {.address = RV_USER_STACK + RV_PAGE, .kind = ARCH_FAULT_TRANSLATION, .level = 3},
        {.address = RV_ARENA, .kind = ARCH_FAULT_PERMISSION, .level = 2}};
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        enter(0, 2 + i);
        struct arch_fault fault = tasks[0].fault;
        if (!fault.address_valid || fault.external || fault.address != expected[i].address ||
            fault.kind != expected[i].kind || fault.level != expected[i].level || fault.write != expected[i].write) {
            return false;
        }
    }
    enter(0, 6);
    if (!tasks[0].exited || tasks[0].status != 48 || tasks[0].fp_traps != 1) { return false; }
    enter(0, 7);
    if (!tasks[0].exited || tasks[0].fp_traps || tasks[0].fault.address_valid) { return false; }
    rv_print("PASS: RV64 U-mode write and exit on separate Sv39 roots, invalid buffers and supervisor access denied\n");
    rv_print("PASS: RV64 checked byte and word user copies, read-only pages and SUM restoration\n");
    rv_print("PASS: RV64 user entry preserved stack and restored thread pointer on both kernel stack paths\n");
    rv_print("PASS: RV64 Sv39 traps distinguished missing pages from denied reads and writes\n");
    rv_print("PASS: RV64 first FP use cleared registers and FCSR, and illegal instructions remained faults\n");
    return true;
}

struct tlb_probe {
    uint64_t root;
    unsigned phase;
    unsigned char first, second;
};

#define TLB_PROBE_ADDRESS (RV_USER_STACK + 32)

static void wait_for_phase(const struct tlb_probe *check, unsigned phase)
{
    uint64_t deadline = rv_time() + timer_frequency();
    while (__atomic_load_n(&check->phase, __ATOMIC_ACQUIRE) != phase) {
        if (rv_time() >= deadline) { rv_fail("RV64 remote translation probe timed out"); }
    }
}

static void observe_remote(void *arg)
{
    struct tlb_probe *check = arg;
    uint64_t previous = arch_address_space_current();
    mmu_switch_context(check->root);
    check->first = arch_user_load8(TLB_PROBE_ADDRESS);
    __atomic_store_n(&check->phase, 1, __ATOMIC_RELEASE);
    wait_for_phase(check, 2);
    check->second = arch_user_load8(TLB_PROBE_ADDRESS);
    mmu_switch_context(previous);
}

void rv_user_tlb_check(unsigned boot)
{
    struct user_tables *tables = &tasks[0].tables;
    struct tlb_probe check = {.root = mmu_tagged_root(tables->root.physical, 0)};
    unsigned secondary = boot ^ 1;
    if (tables->count != 1 || !rv_smp_ensure_hart(boot, secondary)) { rv_fail("RV64 translation probe setup"); }
    const unsigned offset = TLB_PROBE_ADDRESS - RV_USER_STACK;
    tasks[0].stack[offset] = 0x13;
    tasks[1].stack[offset] = 0x57;
    uint64_t previous = arch_address_space_current();
    mmu_switch_context(check.root);
    unsigned char first = arch_user_load8(TLB_PROBE_ADDRESS);
    if (!rv_smp_start_hart(secondary, observe_remote, &check)) { rv_fail("RV64 translation probe dispatch"); }
    wait_for_phase(&check, 1);
    uint64_t *entry = &tables->leaves[0].page.entries[(RV_USER_STACK >> 12) & 511];
    uint64_t original = *entry;
    *entry = arch_user_pte_relocate(original, (uintptr_t)tasks[1].stack);
    mmu_invalidate_asid(0);
    unsigned char second = arch_user_load8(TLB_PROBE_ADDRESS);
    __atomic_store_n(&check.phase, 2, __ATOMIC_RELEASE);
    rv_smp_join_hart(secondary);
    *entry = original;
    mmu_tlb_sync();
    mmu_switch_context(previous);
    mmu_publish_user_code();
    if (first != 0x13 || second != 0x57 || check.first != first || check.second != second) {
        rv_fail("RV64 local and remote translation mismatch");
    }
    rv_print("PASS: RV64 local and SBI remote fences updated a live mapping on both harts\n");
}
