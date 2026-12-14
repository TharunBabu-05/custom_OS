.section .text.start,"ax"
.globl _start
_start:
    call app_main
.globl uos_thread_return
uos_thread_return:
    mv a1,a0
    li a0,0
    call uos_call
1:  j 1b

#include "sdk-note.inc"
