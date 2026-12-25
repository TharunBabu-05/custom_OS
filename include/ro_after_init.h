#ifndef OUROS_RO_AFTER_INIT_H
#define OUROS_RO_AFTER_INIT_H
/* Data written only while the kernel boots (task 564). QEMU builds place it
 * in its own page-aligned section, and mmu_seal_ro_after_init() maps that
 * read-only when boot finishes, so a later stray or hostile store faults.
 * Pi builds keep it ordinary data until a Pi 5 capture exists. */
#ifdef OUROS_RO_AFTER_INIT
#define __ro_after_init __attribute__((section(".data..ro_after_init")))
#else
#define __ro_after_init
#endif
#endif
