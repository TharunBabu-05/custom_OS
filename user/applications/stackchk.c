#include "user.h"
#include "user_mmu.h"

static struct app_args self_args(char mode)
{
    struct app_args args = {
        .count = 2,
        .used = sizeof("/boot/STACKCHK.ELF\0f"),
        .offset = {0, sizeof("/boot/STACKCHK.ELF")},
        .bytes = "/boot/STACKCHK.ELF\0f"};
    args.bytes[args.offset[1]] = mode;
    return args;
}

static int64_t pread_on_stack(uint64_t handle, uint64_t address)
{
    register uint64_t result __asm__("x0") = handle;
    register uint64_t buffer __asm__("x1") = address;
    register uint64_t bytes __asm__("x2") = 4;
    register uint64_t offset __asm__("x3") = 0;
    register uint64_t call __asm__("x8") = UOS_SYS_PREAD;
    uint64_t old_sp;
    __asm__ volatile("mov %0, sp\n mov sp, x1\n svc #0\n mov sp, %0"
                     : "=&r"(old_sp), "+r"(result)
                     : "r"(buffer), "r"(bytes), "r"(offset), "r"(call)
                     : "memory", "cc");
    return (int64_t)result;
}

static uint64_t load_on_stack(uint64_t address)
{
    uint64_t value, old_sp;
    __asm__ volatile("mov %0, sp\n mov sp, %2\n ldr %1, [sp]\n mov sp, %0"
                     : "=&r"(old_sp), "=&r"(value)
                     : "r"(address)
                     : "memory");
    return value;
}

static bool push_at_boundary(void)
{
    uint64_t saved, value;
    const uint64_t marker = 0x456789ab;
    __asm__ volatile("mov %0, sp\n mov sp, %2\n stp %3, xzr, [sp, #-16]!\n ldp %1, xzr, [sp], #16\n mov sp, %0"
                     : "=&r"(saved), "=&r"(value)
                     : "r"(USER_STACK_BASE), "r"(marker)
                     : "memory");
    return value == marker;
}

static bool file_growth(bool fresh)
{
    const uint64_t address = USER_STACK_BASE - 2 * PAGE_SIZE;
    int64_t h = uos_open("/boot/LARGE.BIN", UOS_READ);
    if (h <= 0) { return false; }
    uint64_t handle = (uint64_t)h;
    bool ok = uos_pread(handle, (void *)(uintptr_t)address, 4, 0) == UOS_EFAULT;
    if (ok && !fresh) {
        ok = pread_on_stack(handle, address) == 4 && *(volatile uint32_t *)(uintptr_t)address == 0x5e412407 &&
            load_on_stack(USER_STACK_LIMIT) == 0;
    }
    return uos_close(handle) == 0 && ok;
}

static bool fault_check(char mode, unsigned exception, unsigned status, uint64_t address)
{
    struct app_args args = self_args(mode);
    int64_t child = uos_spawn(&args, 3);
    if (child <= 0) { return false; }
    uint64_t pid = (uint64_t)child;
    struct uos_child_info state;
    do {
        if (uos_child_poll(pid, &state)) { return false; }
        if (!state.finished) { (void)uos_sleep_ms(10); }
    } while (!state.finished);
    struct uos_fault_info fault;
    bool captured = uos_child_fault(pid, &fault) == 0;
    int64_t code = uos_wait(pid);
    return captured && code == 125 && fault.reason == UOS_STOP_FAULT && (fault.flags & UOS_FAULT_FAR_VALID) &&
        fault.far == address && (fault.esr >> 26) == exception && (fault.esr & 63) == status;
}

static int child_mode(char mode)
{
    if (mode == 'f') { return file_growth(true) ? 0 : 1; }
    if (mode == 'e') {
        struct app_args args = self_args('f');
        if (file_growth(false)) { (void)uos_exec(&args); }
    } else if (mode == 'g') {
        (void)load_on_stack(USER_STACK_LIMIT - 16);
    } else if (mode == 's') {
        (void)*(volatile uint64_t *)(uintptr_t)USER_STACK_LIMIT;
    } else if (mode == 'x') {
        if (!file_growth(false)) { return 2; }
        volatile uint32_t *entry = (void *)(uintptr_t)USER_STACK_LIMIT;
        *entry = 0xd65f03c0u;
        __asm__ volatile("blr %0" ::"r"(entry) : "x30", "memory");
    }
    return 2;
}

int app_main(void)
{
    if (uos_argc() == 2) {
        char mode[2];
        return uos_arg(1, mode, sizeof(mode)) == 1 ? child_mode(mode[0]) : 2;
    }
    if (uos_argc() != 1 || !push_at_boundary() || !file_growth(false)) {
        uos_puts("FAIL: stack push, syscall growth or zero fill.\n");
        return 1;
    }
    struct app_args args = self_args('e');
    int64_t child = uos_spawn(&args, 3);
    if (child <= 0 || uos_wait((uint64_t)child) != 0 || !fault_check('g', 0x24, 7, USER_STACK_LIMIT - 16) ||
        !fault_check('s', 0x24, 7, USER_STACK_LIMIT) || !fault_check('x', 0x20, 15, USER_STACK_LIMIT)) {
        uos_puts("FAIL: stack guard, SP bound, NX or exec reset.\n");
        return 1;
    }
    uos_puts("PASS: guarded stack growth, syscall buffers, NX and exec reset.\n");
    return 0;
}
