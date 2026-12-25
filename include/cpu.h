#ifndef OS_CPU_H
#define OS_CPU_H
#include <stdbool.h>
#include <stdint.h>
static inline unsigned long cpu_el(void)
{
#if defined(__riscv) || defined(OUROS_ARCH_X86_64)
    return 1; /* supervisor mode (RV64) or ring 0 (x86-64): the kernel level */
#elif defined(OUROS_ARCH_STUB)
    return 1;
#else
    unsigned long value;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(value));
    return value >> 2;
#endif
}
static inline void cpu_halt(void)
{
#if defined(OUROS_ARCH_STUB)
    for (;;) {}
#elif defined(OUROS_ARCH_X86_64)
    for (;;) { __asm__ volatile("hlt"); }
#else
    for (;;) { __asm__ volatile("wfi"); } /* AArch64 and RV64 */
#endif
}
uint64_t timer_ticks(void);
uint64_t timer_frequency(void);
void timer_local_deadline(uint64_t ticks);
void timer_local_select_virtual(bool enabled);
void timer_local_control(uint64_t control);
uint64_t timer_local_status(void);
uint64_t cpu_uptime_ticks(void);
#endif
