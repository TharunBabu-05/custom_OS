/* QEMU virt ELF boot contract: one CPU, EL1 or EL2, MMU and caches initially off.
 * This entry is not yet a Raspberry Pi firmware entry implementation. */
#include "el2.inc"
.section .text.boot, "ax"
.global _start
.type _start, %function
_start:
    msr daifset, #15
    mrs x1, mpidr_el1
    and x1, x1, #0xffffff
    cbnz x1, .Lpark
    mrs x21,CurrentEL
    lsr x21,x21,#2
    cmp x21,#2
    b.eq .Lel2
    cmp x21,#1
    b.ne .Lpark
.Lel1:
    msr spsel, #1
    ldr x1, =__stack_top
    mov sp, x1
    ldr x1, =__bss_start
    ldr x2, =__bss_end
.Lzero:
    cmp x1, x2
    b.hs .Lbss_done
    str xzr, [x1], #8
    b .Lzero
.Lbss_done:
    msr tpidr_el1, xzr
    msr tpidrro_el0, xzr
    ldr x1, =exception_vectors
    msr vbar_el1, x1
    isb
#ifdef OUROS_DEBUG_MEMORY
    adrp x1, boot_stack_guard
    add x1, x1, :lo12:boot_stack_guard
    msr tpidrro_el0, x1
    isb
#endif
    ldr x0, =0x40000000
    bl hardening_bootstrap
    ldr x0, =0x40000000
    mov x1,x21
    bl kernel_main
.Lpark:
    wfi
    b .Lpark
.Lel2:
    mrs x1,sctlr_el2
    tbnz x1,#0,.Lpark
    tbnz x1,#2,.Lpark
    mov x0,xzr
    bl ourhv_install
    prepare_el1 x1
    adr x1,.Lel1
    msr elr_el2,x1
    mov x1,#0x3c5
    msr spsr_el2,x1
    isb
    eret
.size _start, . - _start
.section .note.GNU-stack, "", %progbits
