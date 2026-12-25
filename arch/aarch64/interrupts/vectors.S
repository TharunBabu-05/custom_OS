/* Common non-nesting EL1 exception/IRQ frame; offsets match arch_aarch64.h.
 * Exceptions from EL0 clear branch history first (see speculation.c).
 * exception_dispatch returns the frame to restore: the same one, or a copy
 * at the top of the next thread's kernel stack (context/kernel_stack.c). */
#include "smp.h"
.section .text.vectors, "ax"
.balign 2048
.global exception_vectors
exception_vectors:
.macro slot number
    .balign 128
    sub sp, sp, #288
    stp x0, x1, [sp, #0]
    mov x0, #\number
    b .Lentry
.endm
    slot 0
    slot 1
    slot 2
    slot 3
    /* Synchronous exception at EL1 on SP_EL1. A kernel stack overflow
     * faults with SP in the unmapped lower half of its 32 KiB slot. Before
     * any store, test the SP that would hold the frame: kernel stacks lie
     * above 256 GiB (bit 38) and their valid addresses have bit 16
     * (ARCH_KSTACK_SHIFT) set. SP and x0 swap places so no register is
     * borrowed: sp = sp' + x0, x0 = sp'. */
    .balign 128
    sub sp, sp, #288
    add sp, sp, x0
    sub x0, sp, x0
    tbz x0, #38, 1f
    tbz x0, #16, .Lstack_overflow
1:  sub x0, sp, x0
    sub sp, sp, x0
    stp x0, x1, [sp, #0]
    mov x0, #4
    b .Lentry
    slot 5
    slot 6
    slot 7
    slot 8
    slot 9
    slot 10
    slot 11
    slot 12
    slot 13
    slot 14
    slot 15
.balign 128
.Lentry:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    str x0, [sp, #280]
    /* Spectre-BHB: for exceptions from EL0 (slots 8-15) on affected cores,
     * overwrite the branch history before any indirect branch with Arm's
     * loop sequence. speculation_init() sets the count; 0 skips it.
     * x0 and x1 are saved above and reloaded below. */
    cmp x0, #8
    b.lo .Lbhb_done
    adrp x1, exception_bhb_loops
    ldr w1, [x1, :lo12:exception_bhb_loops]
    cbz w1, .Lbhb_done
.Lbhb_loop:
    b . + 4
    subs w1, w1, #1
    b.ne .Lbhb_loop
    dsb nsh
    isb
.Lbhb_done:
    mrs x0, elr_el1
    mrs x1, spsr_el1
    stp x0, x1, [sp, #248]
    mrs x0, esr_el1
    mrs x1, far_el1
    stp x0, x1, [sp, #264]
    mov x0, sp
    bl exception_dispatch
    mov sp, x0
    ldp x0, x1, [sp, #248]
    msr elr_el1, x0
    msr spsr_el1, x1
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    add sp, sp, #288
    eret

/* Kernel stack overflow (x0 = the overflowed SP). Move to this CPU's
 * emergency stack, indexed by MPIDR Aff0 (QEMU) or Aff1 (Pi 5), and
 * report; arch_stack_overflow halts. x1 and x2 are lost. */
.Lstack_overflow:
    mov x1, x0
    mrs x0, mpidr_el1
    eor x0, x0, x0, lsr #8
    and x0, x0, #SMP_WORKER_LIMIT
    add x0, x0, #1
    lsl x0, x0, #12
    adrp x2, arch_emergency_stacks
    add x2, x2, :lo12:arch_emergency_stacks
    add x0, x0, x2
    mov sp, x0
    mov x0, x1
    bl arch_stack_overflow
    b .

.section .text, "ax"
.global exception_mmio_read32, exception_mmio_load, exception_mmio_resume
.type exception_mmio_read32, %function
exception_mmio_read32:
exception_mmio_load:
    ldr w2, [x0]
    dmb sy
    str w2, [x1]
    mov w0, #1
    ret
exception_mmio_resume:
    mov w0, #0
    ret
.size exception_mmio_read32, . - exception_mmio_read32

.global exception_mmio_write32, exception_mmio_store
.type exception_mmio_write32, %function
exception_mmio_write32:
exception_mmio_store:
    str w1, [x0]
    dsb sy
    mov w0, #1
    ret
.size exception_mmio_write32, . - exception_mmio_write32

.section .note.GNU-stack, "", %progbits
