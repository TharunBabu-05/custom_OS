.section .text.start,"ax"
.balign 16
.global _start
.type _start,%function
_start:
    mov x29, xzr
    mov x30, xzr
    bl app_main
    stp x0, xzr, [sp, #-16]!
    bl uos_malloc_report
    ldp x0, xzr, [sp], #16
    mov x8, #0
    svc #0
1:  b 1b
.size _start, .-_start

#ifndef OUROS_DYNAMIC_START
.section .text.malloc_report,"ax"
.weak uos_malloc_report
.type uos_malloc_report, %function
uos_malloc_report:
    ret
.size uos_malloc_report, .-uos_malloc_report
#endif

.section .text.thread_return,"ax"
.balign 4
.global uos_thread_return
.type uos_thread_return,%function
uos_thread_return:
    mov x8, #0
    svc #0
1:  b 1b
.size uos_thread_return, .-uos_thread_return
.section .note.GNU-stack,"",%progbits

#include "sdk-note.inc"
