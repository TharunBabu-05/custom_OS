/* EL0 single-step and store watchpoint for the debugger (arch.h). The boot
 * CPU programs MDSCR_EL1 and watchpoint 0 before each return to a process. */
#include "arch.h"

static bool stepping;

static uint64_t step_debug_control, active_watch;

bool arch_debug_watch_available(void)
{
    uint64_t features;
    __asm__ volatile("mrs %0,id_aa64dfr0_el1" : "=r"(features));
    unsigned version = (unsigned)features & 15u;
    return version >= 6 && version != 15;
}

void arch_debug_program(bool step, uint64_t watch)
{
    if (step == stepping && watch == active_watch) { return; }
    if (!stepping && !active_watch) { __asm__ volatile("mrs %0,mdscr_el1" : "=r"(step_debug_control)); }
    if (watch != active_watch) {
        __asm__ volatile("msr dbgwcr0_el1,xzr; isb" ::: "memory");
        if (watch) {
            /* Match all bytes of one aligned word, store only, from EL0. */
            uint64_t control = (0xffu << 5) | (2u << 3) | (2u << 1) | 1u;
            __asm__ volatile("msr dbgwvr0_el1,%0; msr dbgwcr0_el1,%1" ::"r"(watch), "r"(control) : "memory");
        }
    }
    uint64_t control =
        step || watch ? (step_debug_control & ~((1ULL << 13) | 1u)) | (1ULL << 15) | step : step_debug_control;
    __asm__ volatile("msr mdscr_el1,%0; isb" ::"r"(control) : "memory");
    stepping = step;
    active_watch = watch;
}
