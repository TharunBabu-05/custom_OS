.section .text.start,"ax"
.globl _start
_start:
    call app_main
.globl uos_thread_return
uos_thread_return:
    li a7,0
    ecall
1:  j 1b

.section .text.uos_call,"ax"
.globl uos_call
.type uos_call,@function
uos_call:
    mv a7,a0
    mv a0,a1
    mv a1,a2
    mv a2,a3
    mv a3,a4
    mv a4,a5
    mv a5,a6
    ecall
    ret
.size uos_call, .-uos_call
