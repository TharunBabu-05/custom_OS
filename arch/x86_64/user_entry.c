#include "x86_platform.h"
#include "user_mmu.h"
#include <string.h>

enum { X86_MSR_FS_BASE = 0xc0000100 };

static uint64_t read_fs_base(void)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(X86_MSR_FS_BASE));
    return (uint64_t)high << 32 | low;
}

static void set_trap_stack(struct cpu_local *cpu, uint64_t top)
{
    cpu->kernel_rsp = top; /* SYSCALL stack. */
    memcpy(cpu->tss + 4, &top, sizeof(top)); /* RSP0 for interrupts and exceptions. */
}

bool x86_user_exception(struct exception_frame *frame)
{
    struct cpu_local *cpu = x86_this_cpu();
    if (!cpu->user_return_sp || !cpu->user_exception || !arch_frame_to_user(frame)) { return false; }
    cpu->user_exception(frame);
    return true;
}

void arch_enter_user(
    const struct exception_frame *frame, uint64_t stack, uint64_t thread_pointer, uint64_t kernel_stack)
{
    uint64_t flags = x86_irq_save();
    struct cpu_local *cpu = x86_this_cpu();
    if (cpu->user_return_sp) { x86_fault_msg("FAIL: nested x86 user slice\n"); }
    uint64_t initial_stack = cpu->kernel_rsp, initial_fs = read_fs_base();
    if (kernel_stack) { set_trap_stack(cpu, kernel_stack); }
    x86_wrmsr(X86_MSR_FS_BASE, thread_pointer);
    struct exception_frame launch = *frame;
    launch.rsp = stack;
    x86_call_user_frame(&launch);
    x86_wrmsr(X86_MSR_FS_BASE, initial_fs);
    if (kernel_stack) { set_trap_stack(cpu, initial_stack); }
    x86_irq_restore(flags);
}

extern const unsigned char x86_user_entry_test[], x86_user_entry_test_end[];
static struct exception_frame probe_frame;
static uintptr_t probe_trap_address;
static _Alignas(16) unsigned char probe_trap_stack[2 * X86_PAGE];

static void capture_probe(struct exception_frame *frame)
{
    probe_trap_address = (uintptr_t)frame;
    probe_frame = *frame;
    arch_frame_return_to_kernel(frame, (uintptr_t)process_arch_return);
}

bool x86_user_entry_probe(uint64_t code, uint64_t stack)
{
    size_t code_bytes = (uintptr_t)x86_user_entry_test_end - (uintptr_t)x86_user_entry_test;
    if (code_bytes > X86_PAGE) { return false; }
    memcpy((void *)(uintptr_t)code, x86_user_entry_test, code_bytes);
    uint64_t *probe_data = (uint64_t *)(uintptr_t)stack;
    const uint64_t tls = USER_STACK_TOP - X86_PAGE, rsp = tls + sizeof(*probe_data);
    const uint64_t stacks[] = {0, (uintptr_t)probe_trap_stack + sizeof(probe_trap_stack)};
    probe_data[1] = UINT64_C(0x1234abcd55667788);
    struct cpu_local *cpu = x86_this_cpu();
    const uint64_t initial_stack = cpu->kernel_rsp, initial_fs = read_fs_base();
    struct exception_frame entry;
    arch_frame_init_user(&entry, USER_VA_BASE);
    for (unsigned i = 0; i < sizeof(stacks) / sizeof(*stacks); ++i) {
        probe_frame = (struct exception_frame){0};
        cpu->user_exception = capture_probe;
        arch_enter_user(&entry, rsp, tls, stacks[i]);
        cpu->user_exception = NULL;
        if (probe_frame.vector != X86_SYSCALL || probe_frame.rax != 0x935 || probe_frame.rdi != probe_data[0] ||
            probe_frame.rsi != probe_data[1] || probe_frame.rsp != rsp ||
            probe_frame.rip != USER_VA_BASE + code_bytes - 2 || cpu->kernel_rsp != initial_stack ||
            read_fs_base() != initial_fs || cpu->user_return_sp) {
            return false;
        }
    }
    /* A CPU-generated fault uses TSS.RSP0, independently of the SYSCALL stack. */
    entry.rip = USER_VA_BASE + code_bytes - 2; /* UD2 */
    cpu->user_exception = capture_probe;
    arch_enter_user(&entry, rsp, tls, stacks[1]);
    cpu->user_exception = NULL;
    return probe_frame.vector == 6 && probe_frame.rip == entry.rip && probe_frame.rsp == rsp &&
        probe_trap_address >= (uintptr_t)probe_trap_stack && probe_trap_address <= stacks[1] - sizeof(probe_frame) &&
        cpu->kernel_rsp == initial_stack && read_fs_base() == initial_fs && !cpu->user_return_sp;
}
