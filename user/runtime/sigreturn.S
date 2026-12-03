.section .text.sigreturn,"ax"
.balign 4
.global uos_signal_restorer
.type uos_signal_restorer,%function
uos_signal_restorer:
    mov x0, sp
    mov x8, #123
    svc #0
    brk #0
.size uos_signal_restorer, .-uos_signal_restorer
.section .note.GNU-stack,"",%progbits
