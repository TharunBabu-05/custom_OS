/* Minimal RV32 supervisor port for the QEMU virt reference machine.
 * OpenSBI owns machine mode. The user ELF is loaded by the test fixture. */
.section .text
.globl _start
_start:
    la sp, stack_top
    la t0, trap
    csrw stvec, t0
    la a0, console_ok
    call print

    /* Identity-map the UART, supervisor region and separate user region.
       Sv32 level-one leaves cover 4 MiB. */
    la t0, root
    li t1, 0xc7
    sw t1, 0(t0)
    li t1, 0x040000c7
    sw t1, 256(t0)
    li t1, 0x200000cf
    li t2, 2048
    add t2, t0, t2
    sw t1, 0(t2)
    li t1, 0x201000db
    sw t1, 4(t2)
    srli t0, t0, 12
    li t1, 0x80000000
    or t0, t0, t1
    csrw satp, t0
    sfence.vma
    la a0, paging_ok
    call print

    /* Illegal instruction must enter the supervisor trap handler. */
illegal_probe:
    .word 0xffffffff
    la a0, exception_ok
    call print

    /* SBI TIME extension uses a 64-bit absolute deadline on RV32. */
1:  rdtimeh a1
    rdtime a0
    rdtimeh t0
    bne a1,t0,1b
    li t0, 100000
    add a0,a0,t0
    sltu t1,a0,t0
    add a1,a1,t1
    li a6,0
    li a7,0x54494d45
    ecall
    bnez a0, failure
    li t0,32
    csrs sie,t0
    csrsi sstatus,2
2:  la t0,timer_seen
    lw t1,0(t0)
    beqz t1,2b
    la a0,timer_ok
    call print
    /* U-mode cannot access supervisor code through the identity mapping. */
    csrw sscratch,sp
    li t0,0x80400000
    csrw sepc,t0
    li t0,0x100
    csrc sstatus,t0
    li sp,0x807ff000
    sret

.balign 4
trap:
    csrr t0,scause
    li t1,2
    beq t0,t1,illegal
    li t1,0x80000005
    beq t0,t1,timer
    li t1,13
    beq t0,t1,user_fault
    li t1,8
    bne t0,t1,failure
    csrr sp,sscratch
    li t0,42
    bne a0,t0,failure
    la t0,user_fault_seen
    lw t1,0(t0)
    beqz t1,failure
    la a0,user_ok
    call print
    li t0,0x100000
    li t1,0x5555
    sw t1,0(t0)
    j failure
illegal:
    csrr t0,sepc
    la t1,illegal_probe
    bne t0,t1,failure
    addi t0,t0,4
    csrw sepc,t0
    sret
user_fault:
    csrr t0,sstatus
    andi t0,t0,0x100
    bnez t0,failure
    csrr t0,stval
    li t1,0x80200000
    bne t0,t1,failure
    la t0,user_fault_seen
    li t1,1
    sw t1,0(t0)
    la a0,user_fault_ok
    /* The trap resumes an independent user fixture, but printing in S mode
       uses no user stack or untrusted user pointer. */
    call print
    csrr t0,sepc
    addi t0,t0,4
    csrw sepc,t0
    sret
timer:
    li t0,32
    csrc sie,t0
    la t0,timer_seen
    li t1,1
    sw t1,0(t0)
    sret
failure:
    la a0,failed
    call print
1:  wfi
    j 1b

print:
    li t1,0x10000000
1:  lbu t2,0(a0)
    beqz t2,3f
2:  lbu t3,5(t1)
    andi t3,t3,32
    beqz t3,2b
    sb t2,0(t1)
    addi a0,a0,1
    j 1b
3:  ret

.section .rodata
console_ok: .asciz "RV32 PASS console\n"
paging_ok: .asciz "RV32 PASS Sv32 paging\n"
exception_ok: .asciz "RV32 PASS illegal instruction trap\n"
timer_ok: .asciz "RV32 PASS supervisor timer\n"
user_fault_ok: .asciz "RV32 PASS user access fault\n"
user_ok: .asciz "RV32 PASS user ELF ecall\n"
failed: .asciz "RV32 FAIL\n"
.section .data
.balign 4096
root: .zero 4096
timer_seen: .word 0
user_fault_seen: .word 0
.balign 16
.space 4096
stack_top:
