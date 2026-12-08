.section .text,"ax"
.balign 4
.global rv_hv_enter
/* Run a trusted test guest. a2 points to the HS exit record. */
rv_hv_enter:
    addi sp,sp,-48
    sd a2,0(sp)
    csrr t0,stvec
    sd t0,8(sp)
    csrr t0,0x600
    sd t0,16(sp)
    csrr t0,sstatus
    sd t0,24(sp)
    csrr t0,sepc
    sd t0,32(sp)
    csrrw t0,sscratch,sp
    sd t0,40(sp)
    la t0,.Lguest_exit
    csrw stvec,t0
    csrw sepc,a1
    /* SPV returns to a virtual hart and SPP selects VS mode. */
    li t0,0x80
    csrs 0x600,t0
    li t0,0x100
    csrs sstatus,t0
    sret

.balign 4
.Lguest_exit:
    csrrw sp,sscratch,sp
    ld t0,0(sp)
    csrr t1,scause
    sd t1,0(t0)
    csrr t1,0x643
    sd t1,8(t0)
    sd a0,16(t0)
    ld t0,8(sp)
    csrw stvec,t0
    ld t0,16(sp)
    csrw 0x600,t0
    ld t0,32(sp)
    csrw sepc,t0
    ld t0,40(sp)
    csrw sscratch,t0
    ld t0,24(sp)
    csrw sstatus,t0
    addi sp,sp,48
    ret

.balign 4
.global rv_hv_guest,rv_hv_guest_end
rv_hv_guest:
    beqz a0,.Lguest_rw
    li t0,1
    beq a0,t0,.Lguest_hole
    li t0,0x1000
    sd zero,0(t0)
    ecall
.Lguest_hole:
    li t0,0x3000
    ld a0,0(t0)
    ecall
.Lguest_rw:
    li t0,0x2000
    ld a0,0(t0)
    addi a0,a0,25
    sd a0,0(t0)
    ecall
rv_hv_guest_end:
