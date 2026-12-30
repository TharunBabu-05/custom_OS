#include "virt.h"
#include "user_abi.h"

extern char __user_start[], __user_end[];
extern void rv_user_fixture(unsigned);

struct task {
    _Alignas(RV_PAGE) uint64_t root[512], level1[512], level0[512];
    _Alignas(RV_PAGE) unsigned char stack[RV_PAGE];
    int64_t status;
    unsigned hart;
    bool fault_test, faulted, exited;
};
static struct task tasks[RV_HARTS];
static struct task *current[RV_HARTS];

static uint64_t table(const void *ptr) { return ((uintptr_t)ptr >> 12) << 10 | 1; }

void rv_user_init(const uint64_t *kernel_root)
{
    for (unsigned slot = 0; slot < RV_HARTS; ++slot) {
        struct task *p = &tasks[slot];
        for (unsigned i = 0; i < 512; ++i) { p->root[i] = kernel_root[i]; }
        p->root[RV_USER_CODE >> 30] = table(p->level1);
        p->level1[0] = table(p->level0);
        p->level0[0] = table(__user_start) | 0x5a; /* U, RX, accessed */
        p->level0[1] = table(p->stack) | 0xd6; /* U, RW, accessed and dirty */
    }
}

static void enter(unsigned slot, unsigned argument)
{
    struct task *p = &tasks[slot];
    p->hart = rv_hart();
    p->exited = false;
    current[p->hart] = p;
    uintptr_t entry = RV_USER_CODE + ((uintptr_t)rv_user_fixture - (uintptr_t)__user_start);
    rv_enter(entry, RV_USER_STACK + RV_PAGE, UINT64_C(8) << 60 | ((uintptr_t)p->root >> 12), argument, NULL);
    current[p->hart] = NULL;
}

void rv_user_run(unsigned slot) { enter(slot, slot); }

static unsigned finish(struct task *p)
{
    rv_satp(rv_kernel_satp);
    p->exited = true;
    return 1;
}

unsigned rv_user_trap(struct exception_frame *frame)
{
    uint64_t *regs = frame->regs, cause = arch_frame_syndrome(frame);
    struct task *p = current[rv_hart()];
    if (!p) { rv_fail("user trap without a task"); }
    if (cause != 8) {
        uint64_t address = arch_frame_fault_address(frame);
        if (p->fault_test && cause == 13 && address == RV_KERNEL) { p->faulted = true; }
        return finish(p);
    }
    if (regs[RV_A7] == UOS_SYS_EXIT) {
        p->status = (int64_t)regs[RV_A0];
        return finish(p);
    }
    if (regs[RV_A7] == UOS_SYS_WRITE) {
        const char *data = NULL;
        uint64_t address = regs[RV_A0], length = regs[RV_A1];
        uint64_t code_size = (uintptr_t)__user_end - (uintptr_t)__user_start;
        if (length <= 128 && address >= RV_USER_CODE && address - RV_USER_CODE < code_size &&
            length <= code_size - (address - RV_USER_CODE)) {
            data = __user_start + (address - RV_USER_CODE);
        } else if (length <= 128 && address >= RV_USER_STACK && address - RV_USER_STACK < RV_PAGE &&
                   length <= RV_PAGE - (address - RV_USER_STACK)) {
            data = (const char *)p->stack + (address - RV_USER_STACK);
        }
        if (data) { rv_write(data, (size_t)length); }
        regs[RV_A0] = data ? length : (uint64_t)UOS_EFAULT;
    } else {
        regs[RV_A0] = (uint64_t)UOS_ERROR;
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
    return true;
}
