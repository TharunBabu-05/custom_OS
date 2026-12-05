.text

.macro syscall name, number
.global \name
.type \name,%function
\name:
    mov x8, #\number
    svc #0
    ret
.size \name,.-\name
.endm

syscall uos_exit, 0
syscall uos_write, 1
syscall uos_time_ms, 3
syscall uos_read, 5
syscall uos_write_file, 6
syscall uos_close, 8
syscall uos_sleep_ms, 15
syscall uos_getpid, 16

.global uos_open
.type uos_open,%function
uos_open:
    mov w2, w1
    mov x1, #0
1:  ldrb w9, [x0, x1]
    cbz w9, 2f
    add x1, x1, #1
    b 1b
2:  mov x8, #4
    svc #0
    ret
.size uos_open,.-uos_open

.global uos_puts
.type uos_puts,%function
uos_puts:
    mov x2, x0
    mov x3, #0
1:  ldrb w9, [x2, x3]
    cbz w9, 2f
    add x3, x3, #1
    b 1b
2:  mov x4, #0
3:  cbz x3, 4f
    mov x0, x2
    mov x1, #512
    cmp x3, x1
    csel x1, x3, x1, lo
    mov x8, #1
    svc #0
    cmp x0, #0
    b.le 5f
    add x2, x2, x0
    add x4, x4, x0
    sub x3, x3, x0
    b 3b
4:  mov x0, x4
5:  ret
.size uos_puts,.-uos_puts

.global strlen
.type strlen,%function
strlen:
    mov x1, x0
    mov x0, #0
1:  ldrb w2, [x1, x0]
    cbz w2, 2f
    add x0, x0, #1
    b 1b
2:  ret
.size strlen,.-strlen

.global strcmp
.type strcmp,%function
strcmp:
1:  ldrb w2, [x0], #1
    ldrb w3, [x1], #1
    cmp w2, w3
    b.ne 2f
    cbnz w2, 1b
2:  sub w0, w2, w3
    ret
.size strcmp,.-strcmp

.global memset
.type memset,%function
memset:
    mov x3, x0
1:  cbz x2, 2f
    strb w1, [x3], #1
    sub x2, x2, #1
    b 1b
2:  ret
.size memset,.-memset

.global memcpy
.type memcpy,%function
memcpy:
    mov x3, x0
1:  cbz x2, 2f
    ldrb w4, [x1], #1
    strb w4, [x3], #1
    sub x2, x2, #1
    b 1b
2:  ret
.size memcpy,.-memcpy
