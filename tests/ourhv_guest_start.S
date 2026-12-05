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
    mov x1,#0x10000
    add x1,x1,#7,lsl #12
    mov sp,x1
    adr x1,guest_vectors
    msr vbar_el1,x1
    isb
    b guest_secondary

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

.section .note.GNU-stack,"",%progbits
