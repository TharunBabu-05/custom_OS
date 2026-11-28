/* Original single-core EL1 activation; table writes and translations are
 * synchronized before M=1. Identity mappings cover this code and its stack.
 * Table walks remain non-cacheable; only the selected D-cache bit can be set. */
.section .text, "ax"
.global mmu_arch_enable
.type mmu_arch_enable, %function
mmu_arch_enable:                 /* x0=root PA, x1=TCR, x2=MAIR, x3=cache mask */
    dsb sy
    msr mair_el1, x2
    msr tcr_el1, x1
    msr ttbr0_el1, x0
    msr ttbr1_el1, xzr
    isb
    tlbi vmalle1
    dsb sy
    isb
    mrs x4, sctlr_el1
    bic x4, x4, #4
    bic x4, x4, #0x1000
    orr x4, x4, x3
    orr x4, x4, #0x80000        /* WXN: writable mappings cannot execute. */
    orr x4, x4, #1
    msr sctlr_el1, x4
    isb
    ret
.size mmu_arch_enable, . - mmu_arch_enable

.global mmu_switch_root
.type mmu_switch_root, %function
mmu_switch_root:
    dsb sy
    msr ttbr0_el1, x0
    isb
    tlbi vmalle1
    dsb sy
    isb
    ret
.size mmu_switch_root, . - mmu_switch_root

.global mmu_switch_context
.type mmu_switch_context, %function
mmu_switch_context:
    dsb sy
    msr ttbr0_el1, x0
    isb
    ret
.size mmu_switch_context, . - mmu_switch_context

.global mmu_invalidate_asid
.type mmu_invalidate_asid, %function
mmu_invalidate_asid:
    ubfiz x0, x0, #48, #8
    dsb ishst
    tlbi aside1is, x0
    dsb ish
    isb
    ret
.size mmu_invalidate_asid, . - mmu_invalidate_asid

.global mmu_tlb_sync
.type mmu_tlb_sync, %function
mmu_tlb_sync:
    dsb ishst
    tlbi vmalle1is
    dsb ish
    isb
    ret
.size mmu_tlb_sync, . - mmu_tlb_sync

.global mmu_probe_read, mmu_probe_read_fault, mmu_probe_read_resume
.type mmu_probe_read, %function
mmu_probe_read:
mmu_probe_read_fault:
    ldr x2, [x0]
    mov w0, #0
    ret
mmu_probe_read_resume:
    mov w0, #1
    ret
.size mmu_probe_read, . - mmu_probe_read

.global mmu_probe_write, mmu_probe_write_fault, mmu_probe_write_resume
.type mmu_probe_write, %function
mmu_probe_write:
mmu_probe_write_fault:
    str xzr, [x0]
    mov w0, #0
    ret
mmu_probe_write_resume:
    mov w0, #1
    ret
.size mmu_probe_write, . - mmu_probe_write

.global mmu_probe_exec, mmu_probe_exec_resume
.type mmu_probe_exec, %function
mmu_probe_exec:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    blr x0                     /* Instruction fault's ELR is target, not BLR. */
    mov w0, #0
    ldp x29, x30, [sp], #16
    ret
mmu_probe_exec_resume:
    mov w0, #1
    ldp x29, x30, [sp], #16
    ret
.size mmu_probe_exec, . - mmu_probe_exec

.balign 8
.global mmu_text_marker
mmu_text_marker:
    nop
    nop
.section .rodata, "a"
.balign 8
.global mmu_rodata_marker
mmu_rodata_marker:
    .quad 0x6f75726f736d6d75
.section .note.GNU-stack, "", %progbits
