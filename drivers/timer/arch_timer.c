#include "cpu.h"
uint64_t timer_ticks(void)
{
    uint64_t value;
    __asm__ volatile ("isb; mrs %0, cntpct_el0" : "=r"(value));
    return value;
}
uint64_t timer_frequency(void)
{
    uint64_t value;
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

void timer_local_deadline(uint64_t ticks)
{
    __asm__ volatile("msr cntp_cval_el0, %0; isb" :: "r"(ticks) : "memory");
}

void timer_local_control(uint64_t control)
{
    __asm__ volatile("msr cntp_ctl_el0, %0; isb" :: "r"(control) : "memory");
}

uint64_t timer_local_status(void)
{
    uint64_t control;
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(control));
    return control;
}
