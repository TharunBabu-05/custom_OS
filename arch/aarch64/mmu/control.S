/* Original single-core EL1 activation; table writes and translations are
 * synchronized before M=1. Identity mappings cover this code and its stack.
 * Table walks remain non-cacheable. x3 carries the selected I/D-cache bits. */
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
    ubfiz x0, x0, #48, #16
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

/* Branch protection (task 564). void arch_pac_enable(key_lo, key_hi) loads
 * instruction key A and sets SCTLR_EL1.EnIA. It is assembly so that it signs
 * nothing itself; its caller must never return, since its own return address
 * was not signed. PAC and BTI instructions are HINTs, which older CPUs skip. */
.global arch_pac_enable
.type arch_pac_enable, %function
arch_pac_enable:
    hint #34                   /* BTI C */
    msr s3_0_c2_c1_0, x0       /* APIAKeyLo_EL1 */
    msr s3_0_c2_c1_1, x1       /* APIAKeyHi_EL1 */
    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 31)     /* EnIA */
    msr sctlr_el1, x2
    isb
    ret
.size arch_pac_enable, . - arch_pac_enable

/* hardentest: sign the return address, corrupt one PAC bit and return. With
 * FEAT_FPAC, AUTIASP faults at mmu_probe_pac_fault; without it, RET branches
 * to the poisoned address. Either fault resumes at mmu_probe_pac_resume. */
.global mmu_probe_pac, mmu_probe_pac_fault, mmu_probe_pac_resume
.type mmu_probe_pac, %function
mmu_probe_pac:
    hint #34
    mov x9, x30
    hint #25                   /* PACIASP */
    eor x30, x30, #(1 << 50)
mmu_probe_pac_fault:
    hint #29                   /* AUTIASP */
    ret
mmu_probe_pac_resume:
    mov x30, x9
    mov w0, #1
    ret
.size mmu_probe_pac, . - mmu_probe_pac

/* hardentest: BLR to an instruction that is not a landing pad. On a guarded
 * page that is a branch-target fault at mmu_probe_bti_target. */
.global mmu_probe_bti, mmu_probe_bti_target, mmu_probe_bti_resume
.type mmu_probe_bti, %function
mmu_probe_bti:
    hint #34
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    adr x0, mmu_probe_bti_target
    blr x0
    mov w0, #0
    ldp x29, x30, [sp], #16
    ret
mmu_probe_bti_resume:
    mov w0, #1
    ldp x29, x30, [sp], #16
    ret
mmu_probe_bti_target:          /* Deliberately not a landing pad. */
    nop
    ret
.size mmu_probe_bti, . - mmu_probe_bti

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
