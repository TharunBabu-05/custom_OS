#include "ourhv_context.h"
/* EL2 runs with untranslated host addresses. Guest state is copied only
 * through the host-selected context pointer, never through a guest register. */
.section .text.ourhv,"ax"
.balign 4
.global ourhv_install
ourhv_install:
    cmp x0,#HV_HOST_CPUS
    b.hs hv_park
    msr spsel,#1
    add x1,x0,#1
    lsl x1,x1,#12
    adrp x2,hv_stacks
    add x2,x2,:lo12:hv_stacks
    add sp,x2,x1
    mov x1,#HV_CPU_SIZE
    mul x1,x0,x1
    adrp x2,hv_cpu_states
    add x2,x2,:lo12:hv_cpu_states
    add x1,x2,x1
    str xzr,[x1,#HV_CPU_V2_CONTEXT]
    msr tpidr_el2,x1
    adr x1,hv_vectors
    msr vbar_el2,x1
    isb
    ret

.global ourhv_run
ourhv_run:
    hvc #0x70
    ret

.global ourhv_enter
ourhv_enter:
    hvc #0x73
    ret

.balign 2048
hv_vectors:
.rept 8
    b hv_park
    .balign 128
.endr
    b hv_lower_sync
    .balign 128
    b hv_lower_irq
    .balign 128
.rept 6
    b hv_lower_unsupported
    .balign 128
.endr

hv_lower_sync:
    stp x16,x17,[sp,#-16]!
    mrs x16,tpidr_el2
    cbz x16,1f
    ldr x16,[x16,#HV_CPU_V2_CONTEXT]
    cbnz x16,hv_v2_sync
1:  ldp x16,x17,[sp],#16
    adrp x15,hv_active
    add x15,x15,:lo12:hv_active
    ldr x16,[x15]
    cbnz x16,hv_guest_trap
    mrs x16,esr_el2
    ldr x17,=0x5a000073
    cmp x16,x17
    b.eq hv_v2_enter
    ldr x17,=0x5a000070
    cmp x16,x17
    b.ne hv_unknown
    mrs x16,spsr_el2
    and x16,x16,#15
    cmp x16,#5
    b.ne hv_unknown

    /* Host EL1 state touched by guest entry. No calls or live FP state. */
    sub sp,sp,#64
    mrs x1,elr_el2
    mrs x2,spsr_el2
    stp x1,x2,[sp]
    mrs x1,sp_el1
    mrs x2,sctlr_el1
    stp x1,x2,[sp,#16]
    mrs x1,hcr_el2
    mrs x2,vtcr_el2
    stp x1,x2,[sp,#32]
    mrs x1,vttbr_el2
    stp x1,xzr,[sp,#48]

    adrp x1,hv_l1
    add x1,x1,:lo12:hv_l1
    mov x2,#10240
1:  stp xzr,xzr,[x1],#16
    subs x2,x2,#8
    b.ne 1b
    adrp x1,hv_l1
    add x1,x1,:lo12:hv_l1
    add x2,x1,#1,lsl #12
    orr x3,x2,#3
    str x3,[x1]
    add x3,x2,#1,lsl #12
    orr x4,x3,#3
    str x4,[x2]
    add x5,x3,#1,lsl #12
    add x6,x5,#0x77f           /* Page, Normal WB, S2 RO, inner-shareable, AF. */
    str x6,[x3]
    add x6,x5,#1,lsl #12
    add x6,x6,#0x7ff           /* Read/write data page. */
    orr x6,x6,#(1 << 54)       /* Execute never. */
    str x6,[x3,#8]

    adr x6,ourhv_guest_start
    adr x7,ourhv_guest_end
2:  ldrb w8,[x6],#1
    strb w8,[x5],#1
    cmp x6,x7
    b.lo 2b
    dsb sy
    ic iallu
    dsb sy
    isb
    ldr x2,=0x80023559       /* 39-bit IPA, L1 start, 4 KiB, 40-bit PA. */
    msr vtcr_el2,x2
    orr x1,x1,#(1 << 48)     /* VMID 1 is reserved for this guest. */
    msr vttbr_el2,x1
    isb
    tlbi vmalls12e1is
    dsb ish
    isb
    ldr x1,=0x30d00800
    msr sctlr_el1,x1
    mov x1,#0x2000
    msr sp_el1,x1
    msr elr_el2,xzr
    mov x1,#0x3c5
    msr spsr_el2,x1
    mov x1,#0x80000000       /* AArch64 EL1 with stage 2 enabled. */
    orr x1,x1,#1
    msr hcr_el2,x1
    mov x1,#1
    str x1,[x15]
    isb
    eret

hv_guest_trap:
    mrs x17,esr_el2
    lsr x18,x17,#26
    cmp x18,#0x16
    b.eq hv_guest_call
    cmp x18,#0x24
    b.ne hv_guest_failure
    mrs x18,far_el2
    mrs x16,hpfar_el2
    cmp x18,#0x200,lsl #12
    b.ne hv_guard
    cmp x16,#0x2000
    b.ne hv_guest_failure
    lsr x16,x17,#16
    and x16,x16,#0x1ff
    cmp x16,#0x181           /* Valid syndrome, 32-bit read into W1. */
    b.ne hv_guest_failure
    tbnz x17,#6,hv_guest_failure
    mov x1,#0x4f53
    ldr x16,[x15]
    orr x16,x16,#4
    str x16,[x15]
    mrs x16,elr_el2
    add x16,x16,#4
    msr elr_el2,x16
    eret
hv_guard:
    cmp x18,#0x400,lsl #12
    b.ne hv_guest_failure
    cmp x16,#0x4000
    b.ne hv_guest_failure
    ldr x16,[x15]
    cmp x16,#15              /* Guest must finish its RAM and MMIO checks first. */
    b.ne hv_guest_failure
    mov x0,#1
    b hv_restore

hv_guest_call:
    and x17,x17,#0xffff
    cmp x17,#0x71
    b.eq hv_guest_boot
    cmp x17,#0x72
    b.ne hv_guest_failure
    mov x18,#0x4f53
    cmp x0,x18
    b.ne hv_guest_failure
    ldr x16,[x15]
    orr x16,x16,#8
    str x16,[x15]
    eret
hv_guest_boot:
    ldr x16,[x15]
    orr x16,x16,#2
    str x16,[x15]
    eret

hv_guest_failure:
    mov x0,xzr
hv_restore:
    str xzr,[x15]
    dsb sy
    tlbi vmalls12e1is
    dsb ish
    ldp x1,x2,[sp,#32]
    msr hcr_el2,x1
    msr vtcr_el2,x2
    ldr x1,[sp,#48]
    msr vttbr_el2,x1
    ldp x1,x2,[sp,#16]
    msr sp_el1,x1
    msr sctlr_el1,x2
    ldp x1,x2,[sp],#64
    msr elr_el2,x1
    msr spsr_el2,x2
    isb
    eret
hv_unknown:
    mov x0,#-1
    eret
hv_park:
    wfi
    b hv_park

#include "ourhv_switch.inc"

/* This guest boots at IPA 0, initializes its own stack, and uses an
 * emulated board-ID register. The final unmapped access exits the VM. */
ourhv_guest_start:
    mrs x0,CurrentEL
    cmp x0,#4
    b.ne 3f
    hvc #0x71
    mov x2,#0x200000
    ldr w1,[x2]
    str x1,[sp,#-16]!
    ldr x0,[sp],#16
    hvc #0x72
    mov x2,#0x400000
    ldr w1,[x2]
3:  hvc #0x7f
ourhv_guest_end:
.ltorg

.section .bss.ourhv,"aw",%nobits
.balign 4096
hv_l1: .skip 4096
hv_l2: .skip 4096
hv_l3: .skip 4096
hv_guest_code: .skip 4096
hv_guest_data: .skip 4096
hv_active: .skip 8
.balign 16
hv_cpu_states: .skip HV_CPU_SIZE * HV_HOST_CPUS
.balign 16
hv_stacks: .skip 4096 * HV_HOST_CPUS
.section .note.GNU-stack,"",%progbits
