#ifndef OUROS_SHARED_RUNTIME
.section .text.start,"ax"
.global _start
_start:
    call app_main
    mov %eax,%edi
    xor %eax,%eax
    syscall
    ud2
#endif

.section .text.uos_thread_return,"ax"
.global uos_thread_return
uos_thread_return:
    mov %eax,%edi
    xor %eax,%eax
    syscall
    ud2

.section .text.uos_call,"ax"
.global uos_call
uos_call:
    mov %edi,%eax
    mov %rsi,%rdi
    mov %rdx,%rsi
    mov %rcx,%rdx
    mov %r8,%r10
    mov %r9,%r8
    mov 8(%rsp),%r9
    syscall
    ret

#include "sdk-note.inc"
