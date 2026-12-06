.file 1 "aarch64_watchpoint.S"
.text
.global _start
.type _start,%function
_start:
    .loc 1 5 0
    adrp x9, watched
    add x9,x9,:lo12:watched
    mov x10,#42
    str x10,[x9]
    mov x8,#0
    mov x0,#0
    svc #0
.size _start,.-_start
.data
.balign 8
watched: .quad 0
