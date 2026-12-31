.section .text.start,"ax"
.global _start
_start:
    adr x1,guest_vectors
    msr vbar_el1,x1
    isb
    bl guest_main
    hvc #0x82
1:  wfi
    b 1b

.global guest_secondary_start
guest_secondary_start:
    mrs x2,mpidr_el1
    and x2,x2,#0xff
    mov x1,#0x10000
    add x1,x1,#7,lsl #12
    cmp x2,#1
    b.eq 3f
    add x1,x1,x2,lsl #12
3:
    mov sp,x1
    adr x1,guest_vectors
    msr vbar_el1,x1
    isb
    b guest_secondary

.section .vectors,"ax"
.balign 2048
guest_vectors:
.rept 5
    b error
    .balign 128
.endr
    b irq
    .balign 128
.rept 10
    b error
    .balign 128
.endr

.section .text,"ax"
error:
    mrs x0,esr_el1
    hvc #0x82
2:  b 2b

irq:
    sub sp,sp,#160
    stp x0,x1,[sp]
    stp x2,x3,[sp,#16]
    stp x4,x5,[sp,#32]
    stp x6,x7,[sp,#48]
    stp x8,x9,[sp,#64]
    stp x10,x11,[sp,#80]
    stp x12,x13,[sp,#96]
    stp x14,x15,[sp,#112]
    stp x16,x17,[sp,#128]
    stp x18,x30,[sp,#144]
    bl guest_irq
    ldp x0,x1,[sp]
    ldp x2,x3,[sp,#16]
    ldp x4,x5,[sp,#32]
    ldp x6,x7,[sp,#48]
    ldp x8,x9,[sp,#64]
    ldp x10,x11,[sp,#80]
    ldp x12,x13,[sp,#96]
    ldp x14,x15,[sp,#112]
    ldp x16,x17,[sp,#128]
    ldp x18,x30,[sp,#144]
    add sp,sp,#160
    eret

.global guest_fp_checkpoint
guest_fp_checkpoint:
    /* Keep results live across the HVC, including the high halves. */
    mrs x7,cpacr_el1
    orr x8,x7,#(3 << 20)
    msr cpacr_el1,x8
    isb
    mrs x5,fpcr
    mrs x6,fpsr
    mov x1,#0x400000
    mov x2,#0x8000000
    msr fpcr,x1
    msr fpsr,x2
    movi v0.16b,#0x5a
    movi v31.16b,#0xa5
    mov x0,#0x4350
    hvc #0x81
    mrs x3,fpcr
    mrs x4,fpsr
    msr fpcr,x5
    msr fpsr,x6
    cmp x3,x1
    ccmp x4,x2,#0,eq
    mov x1,#0x5a5a
    movk x1,#0x5a5a,lsl #16
    movk x1,#0x5a5a,lsl #32
    movk x1,#0x5a5a,lsl #48
    mvn x2,x1
    umov x3,v0.d[0]
    umov x4,v0.d[1]
    ccmp x3,x1,#0,eq
    ccmp x4,x1,#0,eq
    umov x3,v31.d[0]
    umov x4,v31.d[1]
    ccmp x3,x2,#0,eq
    ccmp x4,x2,#0,eq
    cset w0,eq
    msr cpacr_el1,x7
    isb
    ret

.section .note.GNU-stack,"",%progbits
