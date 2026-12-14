.section .text.start,"ax"
.balign 16
.global _start
.type _start,%function
_start:
    /* The kernel resolves the eager relocations and passes the program entry. */
    br x0
.size _start, .-_start
.section .note.GNU-stack,"",%progbits

#include "sdk-note.inc"
