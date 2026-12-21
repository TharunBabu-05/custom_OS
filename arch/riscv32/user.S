.section .text
.globl _start
_start:
    /* An inaccessible supervisor address must fault before the ecall. */
    li t0,0x80200000
    .option push
    .option norvc
    lw t1,0(t0)
    .option pop
    li a0, 42
    ecall
1:  j 1b
