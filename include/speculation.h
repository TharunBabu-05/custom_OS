#ifndef OS_SPECULATION_H
#define OS_SPECULATION_H
#include <stdint.h>

/* Branch-history clearing loop count for exceptions taken from EL0, read by
 * arch/aarch64/interrupts/vectors.S. Zero means the loop is skipped. */
extern uint32_t exception_bhb_loops;

/* Run once on the boot CPU before EL0 code or secondary CPUs start:
 * select the Spectre-BHB loop for this core, keep speculative store bypass
 * disabled in the kernel (Spectre v4), and record what the CPU reports. */
void speculation_init(void);
/* Monitor command "speculation": one line describing the active state. */
void speculation_report(void);
#endif
