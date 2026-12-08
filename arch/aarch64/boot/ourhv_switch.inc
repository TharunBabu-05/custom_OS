.macro hv_save field,reg
    mrs x17,\reg
    str x17,[x16,#\field]
.endm
.macro hv_load field,reg
    ldr x17,[x16,#\field]
    msr \reg,x17
.endm
.macro hv_save_el1
    hv_save HV_PC,elr_el2
    hv_save HV_PSTATE,spsr_el2
    hv_save HV_SP0,sp_el0
    hv_save HV_SP1,sp_el1
    hv_save HV_SCTLR,sctlr_el1
    hv_save HV_TTBR0,ttbr0_el1
    hv_save HV_TTBR1,ttbr1_el1
    hv_save HV_TCR,tcr_el1
    hv_save HV_MAIR,mair_el1
    hv_save HV_AMAIR,amair_el1
    hv_save HV_VBAR,vbar_el1
    hv_save HV_ELR1,elr_el1
    hv_save HV_SPSR1,spsr_el1
    hv_save HV_ESR1,esr_el1
    hv_save HV_FAR1,far_el1
    hv_save HV_CPACR,cpacr_el1
    hv_save HV_CONTEXTID,contextidr_el1
    hv_save HV_TPIDR0,tpidr_el0
    hv_save HV_TPIDRRO,tpidrro_el0
    hv_save HV_TPIDR1,tpidr_el1
    hv_save HV_CNTKCTL,cntkctl_el1
    hv_save HV_CNTV_CVAL,cntv_cval_el0
    hv_save HV_CNTV_CTL,cntv_ctl_el0
    hv_save HV_CNT_OFFSET,cntvoff_el2
.endm
.macro hv_load_el1
    hv_load HV_PC,elr_el2
    hv_load HV_PSTATE,spsr_el2
    hv_load HV_SP0,sp_el0
    hv_load HV_SP1,sp_el1
    hv_load HV_TTBR0,ttbr0_el1
    hv_load HV_TTBR1,ttbr1_el1
    hv_load HV_TCR,tcr_el1
    hv_load HV_MAIR,mair_el1
    hv_load HV_AMAIR,amair_el1
    hv_load HV_VBAR,vbar_el1
    hv_load HV_ELR1,elr_el1
    hv_load HV_SPSR1,spsr_el1
    hv_load HV_ESR1,esr_el1
    hv_load HV_FAR1,far_el1
    hv_load HV_CPACR,cpacr_el1
    hv_load HV_CONTEXTID,contextidr_el1
    hv_load HV_TPIDR0,tpidr_el0
    hv_load HV_TPIDRRO,tpidrro_el0
    hv_load HV_TPIDR1,tpidr_el1
    hv_load HV_CNTKCTL,cntkctl_el1
    hv_load HV_CNT_OFFSET,cntvoff_el2
    hv_load HV_CNTV_CVAL,cntv_cval_el0
    hv_load HV_CNTV_CTL,cntv_ctl_el0
    hv_load HV_SCTLR,sctlr_el1
.endm

/* x0=context, x1=physical deadline, x2=virtual IRQ, x3=tagged root, x4=affinity,
 * x5=guest FP state or NULL to trap on first use.
 * EL2 owns the boot CPU's PPI 26 only while a guest slice is active.
 * Other physical IRQs are returned to the host without acknowledging them. */
hv_v2_enter:
    mrs x16,spsr_el2
    and x16,x16,#15
    cmp x16,#5
    b.ne hv_unknown
    stp x19,x20,[sp,#-96]!
    stp x21,x22,[sp,#16]
    stp x23,x24,[sp,#32]
    stp x25,x26,[sp,#48]
    stp x27,x28,[sp,#64]
    stp x29,x30,[sp,#80]
    mrs x18,tpidr_el2
    cbz x18,hv_v2_abort
    str x0,[x18,#HV_CPU_V2_CONTEXT]
    add x16,x18,#HV_CPU_HOST_CONTEXT
    hv_save_el1
    add x16,x18,#HV_CPU_HOST_CONTROLS
    hv_save 0,hcr_el2
    hv_save 8,vtcr_el2
    hv_save 16,vttbr_el2
    hv_save 24,cptr_el2
    hv_save 32,cnthctl_el2
    hv_save 40,vmpidr_el2
    hv_save 48,cnthp_ctl_el2
    hv_save 56,cnthp_cval_el2
    hv_save 72,mdcr_el2
    str x5,[x16,#80]
    orr x4,x4,#0x80000000
    msr vmpidr_el2,x4

    mov x4,#0x08000000
    ldr w5,[x4,#0x100]
    str x5,[x16,#64]
    mov w5,#(1<<26)
    str w5,[x4,#0x100]
    dsb sy
    msr cnthp_cval_el2,x1
    mov x4,#1
    msr cnthp_ctl_el2,x4
    msr cnthctl_el2,xzr
    mov x4,#0x37ff
    ldr x5,[x16,#80]
    cbz x5,3f
    bic x4,x4,#0x400
3:
    msr cptr_el2,x4
    /* The guest profile leaves PMU and hardware debug owned by the host. */
    mov x4,#0x0f60
    msr mdcr_el2,x4
    ldr x4,=0x80023559
    msr vtcr_el2,x4
    msr vttbr_el2,x3
    ldr x4,=0x80786039
    cbz x2,1f
    orr x4,x4,#(1<<7)
1:  msr hcr_el2,x4
    isb
    dsb ishst
    tlbi vmalls12e1is
    dsb ish
    ic iallu
    dsb ish
    isb
    mrs x18,tpidr_el2
    ldr x19,[x18,#HV_CPU_HOST_CONTROLS+80]
    cbz x19,4f
    add x0,x18,#HV_CPU_HOST_FP
    bl fp_save
    mov x0,x19
    bl fp_load
4:
    mrs x16,tpidr_el2
    ldr x16,[x16,#HV_CPU_V2_CONTEXT]
    hv_load_el1
    isb
    ldp x0,x1,[x16]
    ldp x2,x3,[x16,#16]
    ldp x4,x5,[x16,#32]
    ldp x6,x7,[x16,#48]
    ldp x8,x9,[x16,#64]
    ldp x10,x11,[x16,#80]
    ldp x12,x13,[x16,#96]
    ldp x14,x15,[x16,#112]
    ldp x18,x19,[x16,#144]
    ldp x20,x21,[x16,#160]
    ldp x22,x23,[x16,#176]
    ldp x24,x25,[x16,#192]
    ldp x26,x27,[x16,#208]
    ldp x28,x29,[x16,#224]
    ldr x30,[x16,#240]
    ldp x16,x17,[x16,#128]
    eret

hv_v2_abort:
    ldp x21,x22,[sp,#16]
    ldp x23,x24,[sp,#32]
    ldp x25,x26,[sp,#48]
    ldp x27,x28,[sp,#64]
    ldp x29,x30,[sp,#80]
    ldp x19,x20,[sp],#96
    mov x0,#-1
    eret

hv_lower_irq:
    stp x16,x17,[sp,#-16]!
    mrs x16,tpidr_el2
    cbz x16,hv_park
    ldr x16,[x16,#HV_CPU_V2_CONTEXT]
    cbz x16,hv_park
    mov x17,#2
    b hv_v2_exit
hv_lower_unsupported:
    stp x16,x17,[sp,#-16]!
    mrs x16,tpidr_el2
    cbz x16,hv_park
    ldr x16,[x16,#HV_CPU_V2_CONTEXT]
    cbz x16,hv_park
    mov x17,#3
    b hv_v2_exit
hv_v2_sync:
    mov x17,#1
hv_v2_exit:
    str x17,[x16,#HV_EXIT_KIND]
    stp x0,x1,[x16]
    stp x2,x3,[x16,#16]
    stp x4,x5,[x16,#32]
    stp x6,x7,[x16,#48]
    stp x8,x9,[x16,#64]
    stp x10,x11,[x16,#80]
    stp x12,x13,[x16,#96]
    stp x14,x15,[x16,#112]
    ldp x0,x1,[sp],#16
    stp x0,x1,[x16,#128]
    stp x18,x19,[x16,#144]
    stp x20,x21,[x16,#160]
    stp x22,x23,[x16,#176]
    stp x24,x25,[x16,#192]
    stp x26,x27,[x16,#208]
    stp x28,x29,[x16,#224]
    str x30,[x16,#240]
    hv_save HV_ESR,esr_el2
    hv_save HV_FAR,far_el2
    hv_save HV_HPFAR,hpfar_el2
    hv_save_el1

    mrs x18,tpidr_el2
    ldr x0,[x18,#HV_CPU_HOST_CONTROLS+80]
    cbz x0,5f
    bl fp_save
    mrs x18,tpidr_el2
    add x0,x18,#HV_CPU_HOST_FP
    bl fp_load
    mrs x18,tpidr_el2
5:
    msr cnthp_ctl_el2,xzr
    dsb ish
    tlbi vmalls12e1is
    dsb ish
    add x16,x18,#HV_CPU_HOST_CONTROLS
    ldr x4,[x16,#64]
    tbnz x4,#26,2f
    mov x4,#0x08000000
    mov w5,#(1<<26)
    str w5,[x4,#0x180]
    str w5,[x4,#0x280]
2:  dsb sy
    hv_load 0,hcr_el2
    hv_load 8,vtcr_el2
    hv_load 16,vttbr_el2
    hv_load 24,cptr_el2
    hv_load 32,cnthctl_el2
    hv_load 40,vmpidr_el2
    hv_load 56,cnthp_cval_el2
    hv_load 48,cnthp_ctl_el2
    hv_load 72,mdcr_el2
    isb
    add x16,x18,#HV_CPU_HOST_CONTEXT
    hv_load_el1
    str xzr,[x18,#HV_CPU_V2_CONTEXT]
    ldp x21,x22,[sp,#16]
    ldp x23,x24,[sp,#32]
    ldp x25,x26,[sp,#48]
    ldp x27,x28,[sp,#64]
    ldp x29,x30,[sp,#80]
    ldp x19,x20,[sp],#96
    mov x0,#0
    isb
    eret
