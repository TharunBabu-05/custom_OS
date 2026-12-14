.section .text.start,"ax"
.globl _start
_start:
    lla a0,message_address
    ld a0,0(a0)
    lla t0,message
    bne a0,t0,1f
    lla a1,message_end
    sub a1,a1,a0
    li a7,1  /* UOS_SYS_WRITE */
    ecall
    blez a0,1f
    addi sp,sp,-16
    lla t0,_start
    srli t0,t0,12
    slli t0,t0,12
    lla t1,hex
    li t2,28
    mv t3,sp
4:  srl t4,t0,t2
    andi t4,t4,15
    add t4,t1,t4
    lbu t4,0(t4)
    sb t4,0(t3)
    addi t3,t3,1
    addi t2,t2,-4
    bgez t2,4b
    li t4,10
    sb t4,0(t3)
    mv a0,sp
    li a1,9
    li a7,1
    ecall
    addi sp,sp,16
    blez a0,1f
    li a0,0
    j 2f
1:  li a0,1
2:  li a7,0  /* UOS_SYS_EXIT */
    ecall
3:  j 3b

.section .rodata,"a"
message:
    .ascii "PASS: RV64 static PIE applied a relative relocation.\n"
message_end:
hex: .ascii "0123456789abcdef"

.section .data,"aw"
.p2align 3
message_address:
#ifdef OUROS_BAD_PIE
    .quad message+0x200000
#else
    .quad message
#endif

#include "../user/runtime/sdk-note.inc"
