#include "virt.h"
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
    int64_t status;
    unsigned hart, used_tables;
    bool fault_test, faulted, exited;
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
    current[p->hart] = p;
    uintptr_t entry = RV_USER_CODE + ((uintptr_t)rv_user_fixture - (uintptr_t)__user_start);
    struct exception_frame frame;
    arch_frame_init_user(&frame, entry);
    ARCH_CALL_ARG(&frame, 0) = argument;
    uint64_t irq = irq_save();
    mmu_switch_context(mmu_tagged_root(p->tables.root.physical, 0));
    arch_enter_user(
        &frame, RV_USER_STACK + RV_PAGE, RV_FIXTURE_TLS + argument,
        slot == 0 ? (uintptr_t)(p->kernel_stack + sizeof(p->kernel_stack)) : 0);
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
    if (cause != 8) {
        uint64_t address = arch_frame_fault_address(frame);
        if (p->fault_test && cause == 13 && address == RV_KERNEL) { p->faulted = true; }
        return finish(p, frame);
    }
    uint64_t sp, tp;
    arch_user_registers_save(&sp, &tp);
    uintptr_t kernel_base = (uintptr_t)p->kernel_stack;
    bool private_stack = (uintptr_t)frame >= kernel_base && (uintptr_t)frame - kernel_base < sizeof(p->kernel_stack);
    if (private_stack != (p == &tasks[0]) || sp < RV_USER_STACK || sp > RV_USER_STACK + RV_PAGE ||
        (tp != RV_FIXTURE_TLS + (p == &tasks[1]) && tp != RV_FIXTURE_TLS_RETURN)) {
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
    tasks[0].fault_test = true;
    enter(0, 2);
    if (!tasks[0].faulted) { return false; }
    rv_print("PASS: RV64 U-mode write and exit on separate Sv39 roots, invalid buffers and supervisor access denied\n");
    rv_print("PASS: RV64 checked byte and word user copies, read-only pages and SUM restoration\n");
    rv_print("PASS: RV64 user entry preserved stack and restored thread pointer on both kernel stack paths\n");
    return true;
}
