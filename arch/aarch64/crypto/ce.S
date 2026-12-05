/* Armv8 cryptographic instructions with the caller's vector state preserved.
 * The kernel path masks IRQs across its temporary vector register use. */
.arch armv8-a+crypto
.section .text, "ax"

.macro crypto_enter
#ifdef OUROS_KERNEL_CRYPTO
    mrs x11, daif
    msr daifset, #2
    mrs x12, cpacr_el1
    orr x13, x12, #(1<<20)
    msr cpacr_el1, x13
    isb
#endif
    stp q0, q1, [sp, #-128]!
    stp q2, q3, [sp, #32]
    stp q4, q5, [sp, #64]
    stp q6, q7, [sp, #96]
.endm
.macro crypto_exit
    ldp q6, q7, [sp, #96]
    ldp q4, q5, [sp, #64]
    ldp q2, q3, [sp, #32]
    ldp q0, q1, [sp], #128
#ifdef OUROS_KERNEL_CRYPTO
    msr cpacr_el1, x12
    isb
    msr daif, x11
#endif
    ret
.endm

.global crypto_sha256_ce
.type crypto_sha256_ce, %function
crypto_sha256_ce:
    crypto_enter
    ld1 {v0.4s, v1.4s}, [x0]
    mov v6.16b, v0.16b
    mov v7.16b, v1.16b
    mov w3, #16
1:  ld1 {v3.4s}, [x1], #16
    ld1 {v4.4s}, [x2], #16
    add v4.4s, v4.4s, v3.4s
    mov v2.16b, v0.16b
    sha256h q0, q1, v4.4s
    sha256h2 q1, q2, v4.4s
    subs w3, w3, #1
    b.ne 1b
    add v0.4s, v0.4s, v6.4s
    add v1.4s, v1.4s, v7.4s
    st1 {v0.4s, v1.4s}, [x0]
    crypto_exit
.size crypto_sha256_ce, . - crypto_sha256_ce

.global crypto_aes_ce
.type crypto_aes_ce, %function
crypto_aes_ce:
    crypto_enter
    ld1 {v0.16b}, [x3]
    cbnz w2, 2f
    sub w1, w1, #1
1:  ld1 {v1.16b}, [x0], #16
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    subs w1, w1, #1
    b.ne 1b
    ld1 {v1.16b, v2.16b}, [x0]
    aese v0.16b, v1.16b
    b 4f
2:  add x5, x0, x1, lsl #4
    ld1 {v1.16b}, [x5]
    aesd v0.16b, v1.16b
    aesimc v0.16b, v0.16b
    sub w1, w1, #2
3:  sub x5, x5, #16
    ld1 {v1.16b}, [x5]
    aesimc v1.16b, v1.16b
    aesd v0.16b, v1.16b
    aesimc v0.16b, v0.16b
    subs w1, w1, #1
    b.ne 3b
    add x5, x0, #16
    ld1 {v1.16b}, [x5]
    aesimc v1.16b, v1.16b
    aesd v0.16b, v1.16b
    ld1 {v2.16b}, [x0]
4:  eor v0.16b, v0.16b, v2.16b
    st1 {v0.16b}, [x4]
    crypto_exit
.size crypto_aes_ce, . - crypto_aes_ce

.global crypto_pmull_ce
.type crypto_pmull_ce, %function
crypto_pmull_ce:
    crypto_enter
    ld1 {v0.16b}, [x0]
    ld1 {v1.16b}, [x1]
    rbit v0.16b, v0.16b
    rbit v1.16b, v1.16b
    pmull v2.1q, v0.1d, v1.1d
    pmull2 v3.1q, v0.2d, v1.2d
    ext v4.16b, v0.16b, v0.16b, #8
    ext v5.16b, v1.16b, v1.16b, #8
    eor v4.16b, v4.16b, v0.16b
    eor v5.16b, v5.16b, v1.16b
    pmull v4.1q, v4.1d, v5.1d
    eor v4.16b, v4.16b, v2.16b
    eor v4.16b, v4.16b, v3.16b
    movi v5.16b, #0
    ext v6.16b, v5.16b, v4.16b, #8
    ext v7.16b, v4.16b, v5.16b, #8
    eor v2.16b, v2.16b, v6.16b
    eor v3.16b, v3.16b, v7.16b
    st1 {v2.16b, v3.16b}, [x2]
    crypto_exit
.size crypto_pmull_ce, . - crypto_pmull_ce
.section .note.GNU-stack, "", %progbits
