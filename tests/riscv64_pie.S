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

.section .data,"aw"
.p2align 3
message_address:
#ifdef OUROS_BAD_PIE
    .quad message+0x200000
#else
    .quad message
#endif
