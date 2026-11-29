/* EL0 leaves caller-saved vector registers available for bulk memory ops.
 * The C dispatcher checks for FP/SIMD and passes aligned multiples of 64. */
.section .text.uos_neon_copy,"ax"
.global uos_neon_copy
.type uos_neon_copy,%function
uos_neon_copy:
1:
    ldp q0, q1, [x1], #32
    ldp q2, q3, [x1], #32
    stp q0, q1, [x0], #32
    stp q2, q3, [x0], #32
    subs x2, x2, #64
    b.ne 1b
    ret
.size uos_neon_copy,.-uos_neon_copy

.section .text.uos_neon_fill,"ax"
.global uos_neon_fill
.type uos_neon_fill,%function
uos_neon_fill:
    dup v0.16b, w1
1:
    stp q0, q0, [x0], #32
    stp q0, q0, [x0], #32
    subs x2, x2, #64
    b.ne 1b
    ret
.size uos_neon_fill,.-uos_neon_fill
