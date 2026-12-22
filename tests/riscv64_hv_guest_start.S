.section .text.start,"ax"
.macro guest_gp
    .option push
    .option norelax
    la gp,__global_pointer$
    .option pop
.endm

.globl _start
_start:
    guest_gp
    li sp,0x8000c000
    la t0,__bss_start
    la t1,__bss_end
1:  bgeu t0,t1,2f
    sd zero,0(t0)
    addi t0,t0,8
    j 1b
2:  call guest_main
    li a7,0x53525354
    li a6,0
    li a0,0
    li a1,0
    ecall
3:  wfi
    j 3b

.balign 4
.globl rv_guest_sec_entry
rv_guest_sec_entry:
    guest_gp
    li sp,0x80020000
    slli t0,a0,13
    add sp,sp,t0
    call guest_secondary_main
1:  wfi
    j 1b

.balign 4
.globl rv_guest_trap
rv_guest_trap:
    csrrw sp,sscratch,sp
    bnez sp,1f
    csrrw sp,sscratch,sp
1:  addi sp,sp,-272
    sd ra,8(sp)
    sd gp,24(sp)
    sd tp,32(sp)
    sd t0,40(sp)
    sd t1,48(sp)
    sd t2,56(sp)
    sd s0,64(sp)
    sd s1,72(sp)
    sd a0,80(sp)
    sd a1,88(sp)
    sd a2,96(sp)
    sd a3,104(sp)
    sd a4,112(sp)
    sd a5,120(sp)
    sd a6,128(sp)
    sd a7,136(sp)
    sd s2,144(sp)
    sd s3,152(sp)
    sd s4,160(sp)
    sd s5,168(sp)
    sd s6,176(sp)
    sd s7,184(sp)
    sd s8,192(sp)
    sd s9,200(sp)
    sd s10,208(sp)
    sd s11,216(sp)
    sd t3,224(sp)
    sd t4,232(sp)
    sd t5,240(sp)
    sd t6,248(sp)
    csrr t0,sepc
    sd t0,256(sp)
    csrr t0,sstatus
    sd t0,264(sp)
    andi t0,t0,0x100
    bnez t0,2f
    csrr t1,sscratch
    csrw sscratch,zero
    sd t1,16(sp)
    j 3f
2:  addi t1,sp,272
    sd t1,16(sp)
3:  mv a0,sp
    csrr a1,scause
    csrr a2,stval
    call guest_trap_handler
    bnez a0,.Lexit_vu_to_vs
    ld t0,256(sp)
    csrw sepc,t0
    ld t0,264(sp)
    csrw sstatus,t0
    andi t0,t0,0x100
    bnez t0,4f
    addi t0,sp,272
    csrw sscratch,t0
4:  ld ra,8(sp)
    ld gp,24(sp)
    ld tp,32(sp)
    ld t0,40(sp)
    ld t1,48(sp)
    ld t2,56(sp)
    ld s0,64(sp)
    ld s1,72(sp)
    ld a0,80(sp)
    ld a1,88(sp)
    ld a2,96(sp)
    ld a3,104(sp)
    ld a4,112(sp)
    ld a5,120(sp)
    ld a6,128(sp)
    ld a7,136(sp)
    ld s2,144(sp)
    ld s3,152(sp)
    ld s4,160(sp)
    ld s5,168(sp)
    ld s6,176(sp)
    ld s7,184(sp)
    ld s8,192(sp)
    ld s9,200(sp)
    ld s10,208(sp)
    ld s11,216(sp)
    ld t3,224(sp)
    ld t4,232(sp)
    ld t5,240(sp)
    ld t6,248(sp)
    ld sp,16(sp)
    sret

.Lexit_vu_to_vs:
    addi sp,sp,272
    csrw sscratch,zero
    /* Return directly to VS caller saved on guest kernel stack. */
    ld ra,0(sp)
    ld s0,8(sp)
    ld s1,16(sp)
    ld t0,24(sp)
    csrw sstatus,t0
    addi sp,sp,32
    ret

/* Enter VU-mode user task: a0=entry, a1=vu_sp, a2=mode_arg, a3=buf_len */
.balign 4
.globl rv_guest_enter_vu
rv_guest_enter_vu:
    addi sp,sp,-32
    sd ra,0(sp)
    sd s0,8(sp)
    sd s1,16(sp)
    csrr t0,sstatus
    sd t0,24(sp)
    csrw sscratch,sp
    li t0,0x100
    csrc sstatus,t0
    li t0,0x20
    csrs sstatus,t0
    csrw sepc,a0
    mv sp,a1
    mv a0,a2
    mv a1,a3
    sret

/* Position-independent VU-mode EL0 payload copied to VU_CODE (0x40000000).
 * a0 == 0: probe forbidden VS-only load at 0x80000000, write msg at 0x40001000, exit(77).
 * a0 == 1: uppercase a1 bytes at 0x40001000, write 0x40001000, exit(0). */
.balign 8
.globl rv_vu_payload,rv_vu_payload_end
rv_vu_payload:
    bnez a0,.Lvu_upper
    /* Trap to VS-mode via stage-1 page fault on non-U address 0x80000000. */
    li t0,0x80000000
    .option push
    .option norvc
    ld t1,0(t0)
    .option pop
    li a0,0x40001000
    li a7,1
    ecall
    li a0,77
    li a7,0
    ecall
1:  j 1b

.Lvu_upper:
    li t0,0x40001000
    mv t1,t0
    add t2,t0,a1
    li t3,'a'
    li t4,'z'+1
2:  bgeu t1,t2,3f
    lbu t5,0(t1)
    bltu t5,t3,4f
    bgeu t5,t4,4f
    addi t5,t5,-32
    sb t5,0(t1)
4:  addi t1,t1,1
    j 2b
3:  mv a0,t0
    li a7,1
    ecall
    li a0,0
    li a7,0
    ecall
5:  j 5b
rv_vu_payload_end:
