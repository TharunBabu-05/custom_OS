#include "../arch/riscv64/virt.h"
#include "user_abi.h"

static const char hello[] __attribute__((section(".user.rodata"))) = "RV64 user ecall write\n";

static inline __attribute__((always_inline)) int64_t call(unsigned id, uintptr_t first, size_t length)
{
    register uintptr_t a0 __asm__("a0") = first;
    register size_t a1 __asm__("a1") = length;
    register unsigned a7 __asm__("a7") = id;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    return (int64_t)a0;
}

void __attribute__((section(".user.text"))) rv_user_fixture(unsigned slot)
{
    if (slot == 6) {
        uint64_t value, control;
        const uint64_t sample = UINT64_C(0x3ff0000000000000);
        __asm__ volatile("fmv.x.d %0,ft0; frcsr %1" : "=r"(value), "=r"(control));
        bool ok = !value && !control;
        __asm__ volatile("fmv.d.x ft0,%0; csrwi fcsr,1" ::"r"(sample) : "ft0");
        ok = ok && call(UOS_SYS_WRITE, RV_KERNEL, 1) == UOS_EFAULT;
        __asm__ volatile("fmv.x.d %0,ft0; frcsr %1" : "=r"(value), "=r"(control));
        (void)call(UOS_SYS_EXIT, ok && value == sample && control == 1 ? 48 : 1, 0);
        for (;;) {}
    }
    if (slot == 7) { __asm__ volatile(".2byte 0"); }
    if (slot >= 2) {
        if (slot == 2) {
            (void)*(volatile unsigned char *)(uintptr_t)RV_KERNEL;
        } else if (slot == 3) {
            *(volatile unsigned char *)(uintptr_t)RV_USER_CODE = 0;
        } else if (slot == 4) {
            (void)*(volatile unsigned char *)(uintptr_t)(RV_USER_STACK + RV_PAGE);
        } else {
            (void)*(volatile unsigned char *)(uintptr_t)RV_ARENA;
        }
        (void)call(UOS_SYS_EXIT, 1, 0);
        for (;;) {}
    }
    volatile unsigned char *stack = (void *)(uintptr_t)RV_USER_STACK;
    stack[0] = (unsigned char)('0' + slot);
    stack[1] = '\n';
    bool ok = rv_hart() == RV_FIXTURE_TLS + slot && call(UOS_SYS_WRITE, RV_KERNEL, 1) == UOS_EFAULT &&
        rv_hart() == RV_FIXTURE_TLS_RETURN && call(UOS_SYS_WRITE, RV_USER_STACK + RV_PAGE - 1, 2) == UOS_EFAULT &&
        call(UOS_SYS_WRITE, (uintptr_t)hello, sizeof(hello) - 1) == sizeof(hello) - 1 &&
        call(UOS_SYS_WRITE, RV_USER_STACK, 2) == 2 && call(UOS_SYS_STDIN, RV_USER_CODE, 9) == UOS_EFAULT &&
        call(UOS_SYS_STDIN, RV_USER_STACK + 16, 9) == 9;
    for (unsigned i = 0; i < 8; ++i) { ok &= stack[16 + i] == '1' + i; }
    ok &= stack[24] == 0;
    (void)call(UOS_SYS_EXIT, ok ? 42 + slot : 1, 0);
    for (;;) {}
}
