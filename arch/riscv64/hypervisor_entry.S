.section .text,"ax"
.balign 4
.global rv_hv_probe
rv_hv_probe:
    csrrci t2,sstatus,2
    csrr t1,stvec
    la t0,.Lprobe_trap
    csrw stvec,t0
    li a0,1
    csrr t0,0x600
.Lprobe_done:
    csrw stvec,t1
    andi t2,t2,2
    csrs sstatus,t2
    ret
.balign 4
.Lprobe_trap:
    li a0,0
    j .Lprobe_done

/* Enter a virtual hart described by struct rv_hv_vcpu * in a0. */
.balign 4
.global rv_hv_vcpu_enter
rv_hv_vcpu_enter:
    csrrci t0,sstatus,2
    addi sp,sp,-224
    sd a0,0(sp)
    sd ra,8(sp)
    sd gp,16(sp)
    sd tp,24(sp)
    sd s0,32(sp)
    sd s1,40(sp)
    sd s2,48(sp)
    sd s3,56(sp)
    sd s4,64(sp)
    sd s5,72(sp)
    sd s6,80(sp)
    sd s7,88(sp)
    sd s8,96(sp)
    sd s9,104(sp)
    sd s10,112(sp)
    sd s11,120(sp)
    sd t0,128(sp)
    csrr t0,stvec
    sd t0,136(sp)
    csrr t0,0x680
    sd t0,144(sp)
    csrr t0,sie
    sd t0,152(sp)
    csrr t0,0x600
    sd t0,160(sp)
    csrr t0,0x602
    sd t0,168(sp)
    csrr t0,0x603
    sd t0,176(sp)
    csrr t0,0x606
    sd t0,184(sp)
    csrr t0,0x106
    sd t0,192(sp)
    csrr t0,0x605
    sd t0,200(sp)

    ld t0,400(a0)
    csrw 0x680,t0
    ld t0,384(a0)
    csrw 0x602,t0
    ld t0,392(a0)
    csrw 0x603,t0
    ld t0,408(a0)
    csrw 0x605,t0
    li t0,-1
    csrw 0x606,t0
    csrw 0x106,t0
    ld t0,312(a0)
    csrw 0x200,t0
    ld t0,320(a0)
    csrw 0x204,t0
    ld t0,328(a0)
    csrw 0x205,t0
    ld t0,336(a0)
    csrw 0x240,t0
    ld t0,344(a0)
    csrw 0x241,t0
    ld t0,352(a0)
    csrw 0x242,t0
    ld t0,360(a0)
    csrw 0x243,t0
    ld t0,368(a0)
    csrw 0x280,t0
    ld t0,376(a0)
    csrw 0x645,t0
    ld t0,272(a0)
    csrw 0x600,t0
    ld t0,264(a0)
    csrw sstatus,t0
    ld t0,256(a0)
    csrw sepc,t0
    ld t0,424(a0)
    csrw sie,t0
    .option push
    .option arch,+h
    hfence.gvma
    hfence.vvma
    fence.i
    .option pop

    la t0,.Lhv_guest_exit
    csrw stvec,t0
    csrw sscratch,sp

    ld ra,8(a0)
    ld sp,16(a0)
    ld gp,24(a0)
    ld tp,32(a0)
    ld t0,40(a0)
    ld t1,48(a0)
    ld t2,56(a0)
    ld s0,64(a0)
    ld s1,72(a0)
    ld a1,88(a0)
    ld a2,96(a0)
    ld a3,104(a0)
    ld a4,112(a0)
    ld a5,120(a0)
    ld a6,128(a0)
    ld a7,136(a0)
    ld s2,144(a0)
    ld s3,152(a0)
    ld s4,160(a0)
    ld s5,168(a0)
    ld s6,176(a0)
    ld s7,184(a0)
    ld s8,192(a0)
    ld s9,200(a0)
    ld s10,208(a0)
    ld s11,216(a0)
    ld t3,224(a0)
    ld t4,232(a0)
    ld t5,240(a0)
    ld t6,248(a0)
    ld a0,80(a0)
    sret

.balign 4
.Lhv_guest_exit:
    csrrw sp,sscratch,sp
    sd t0,208(sp)
    ld t0,0(sp)
    sd ra,8(t0)
    sd gp,24(t0)
    sd tp,32(t0)
    sd t1,48(t0)
    sd t2,56(t0)
    sd s0,64(t0)
    sd s1,72(t0)
    sd a0,80(t0)
    sd a1,88(t0)
    sd a2,96(t0)
    sd a3,104(t0)
    sd a4,112(t0)
    sd a5,120(t0)
    sd a6,128(t0)
    sd a7,136(t0)
    sd s2,144(t0)
    sd s3,152(t0)
    sd s4,160(t0)
    sd s5,168(t0)
    sd s6,176(t0)
    sd s7,184(t0)
    sd s8,192(t0)
    sd s9,200(t0)
    sd s10,208(t0)
    sd s11,216(t0)
    sd t3,224(t0)
    sd t4,232(t0)
    sd t5,240(t0)
    sd t6,248(t0)
    ld t1,208(sp)
    sd t1,40(t0)
    csrrw t1,sscratch,zero
    sd t1,16(t0)

    csrr t1,sepc
    sd t1,256(t0)
    csrr t1,sstatus
    sd t1,264(t0)
    csrr t1,0x600
    sd t1,272(t0)
    csrr t1,scause
    sd t1,280(t0)
    csrr t1,stval
    sd t1,288(t0)
    csrr t1,0x643
    sd t1,296(t0)
    csrr t1,0x64a
    sd t1,304(t0)

    csrr t1,0x200
    sd t1,312(t0)
    csrr t1,0x204
    sd t1,320(t0)
    csrr t1,0x205
    sd t1,328(t0)
    csrr t1,0x240
    sd t1,336(t0)
    csrr t1,0x241
    sd t1,344(t0)
    csrr t1,0x242
    sd t1,352(t0)
    csrr t1,0x243
    sd t1,360(t0)
    csrr t1,0x280
    sd t1,368(t0)
    csrr t1,0x645
    sd t1,376(t0)

    ld t1,280(t0)
    li t2,1
    slli t2,t2,63
    ori t3,t2,5
    beq t1,t3,.Lhv_clear_timer
    ori t3,t2,1
    bne t1,t3,.Lhv_after_irq_ack
    csrci sip,2
    j .Lhv_after_irq_ack
.Lhv_clear_timer:
    li a7,0x54494d45
    li a6,0
    li a0,-1
    ecall
.Lhv_after_irq_ack:
    csrw 0x645,zero
    csrw 0x280,zero
    ld t0,152(sp)
    csrw sie,t0
    ld t0,136(sp)
    csrw stvec,t0
    ld t0,144(sp)
    csrw 0x680,t0
    ld t0,160(sp)
    csrw 0x600,t0
    ld t0,168(sp)
    csrw 0x602,t0
    ld t0,176(sp)
    csrw 0x603,t0
    ld t0,184(sp)
    csrw 0x606,t0
    ld t0,192(sp)
    csrw 0x106,t0
    ld t0,200(sp)
    csrw 0x605,t0
    .option push
    .option arch,+h
    hfence.gvma
    hfence.vvma
    .option pop

    ld ra,8(sp)
    ld gp,16(sp)
    ld tp,24(sp)
    ld s0,32(sp)
    ld s1,40(sp)
    ld s2,48(sp)
    ld s3,56(sp)
    ld s4,64(sp)
    ld s5,72(sp)
    ld s6,80(sp)
    ld s7,88(sp)
    ld s8,96(sp)
    ld s9,104(sp)
    ld s10,112(sp)
    ld s11,120(sp)
    ld t0,128(sp)
    addi sp,sp,224
    andi t0,t0,2
    csrs sstatus,t0
    ret

.balign 8
.global rv_hv_guest,rv_hv_guest_end
rv_hv_guest:
    beqz a0,.Lguest_rw
    li t0,1
    beq a0,t0,.Lguest_hole
    li t0,2
    beq a0,t0,.Lguest_ro
    j .Lguest_vu_setup
.Lguest_ro:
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

/* Boot selftest VS + VU + 2-hart guest at GPA 0x1000.
 * Memory map (0x1000..0x8000):
 *   0x1000: code page (RX)
 *   0x2000: data page (RW) -> d[0]=val, d[1]=hart1_ready, d[2]=turn, d[3]=count, d[4]=vu_status
 *   0x4000: vsatp L2 root (RW)
 *   0x5000: vsatp L1 mid  (RW)
 *   0x6000: vsatp L0 leaf (RW)
 *   0x7000: VU user code+stack page (U+RWX in stage-1, RWX in stage-2)
 */
.Lguest_vu_setup:
    li t0,3
    beq a0,t0,.Lguest_vu_entry
    j .Lguest_smp_test
.Lguest_vu_entry:
    /* Build Sv39 stage-1 tables for 0x00001000..0x00007000. */
    li t0,0x4000
    li t1,0x5000
    srli t1,t1,12
    slli t1,t1,10
    ori t1,t1,1
    sd t1,0(t0)
    li t0,0x5000
    li t1,0x6000
    srli t1,t1,12
    slli t1,t1,10
    ori t1,t1,1
    sd t1,0(t0)
    li t0,0x6000
    /* slot 1 (0x1000): VS kernel RX (no U bit) -> 0x1000>>12<<10 | D|A|X|R|V = 0xcb */
    li t1,(0x1000>>12)<<10 | 0xcb
    sd t1,8(t0)
    /* slot 2 (0x2000): VS data RW (no U bit) -> 0xc7 */
    li t1,(0x2000>>12)<<10 | 0xc7
    sd t1,16(t0)
    /* slot 7 (0x7000): VU user RWXU -> 0xdf */
    li t1,(0x7000>>12)<<10 | 0xdf
    sd t1,56(t0)

    la t0,.Lvs_trap
    csrw stvec,t0
    li t0,0x7000
    la t1,.Lvu_code
    la t2,.Lvu_code_end
1:  ld t3,0(t1)
    sd t3,0(t0)
    addi t0,t0,8
    addi t1,t1,8
    bltu t1,t2,1b

    li t0,8
    slli t0,t0,60
    li t1,0x4000>>12
    or t0,t0,t1
    csrw satp,t0
    sfence.vma
    fence.i

    li t0,0x100
    csrc sstatus,t0
    li t0,0x7000
    csrw sepc,t0
    li sp,0x7ff0
    sret

.balign 4
.Lvs_trap:
    csrr t0,scause
    li t1,13
    beq t0,t1,.Lvs_vu_fault
    li t1,8
    beq t0,t1,.Lvs_vu_ecall
    li a0,99
    ecall
.Lvs_vu_fault:
    /* Confirm load PF from VS kernel 0x2000; record and advance sepc past 4B ld. */
    li t0,0x2000
    li t1,1
    sd t1,32(t0)
    csrr t0,sepc
    addi t0,t0,4
    csrw sepc,t0
    sret
.Lvs_vu_ecall:
    li t1,77
    beq a0,t1,.Lvs_vu_exit
    li a0,98
    ecall
.Lvs_vu_exit:
    csrw satp,zero
    sfence.vma
    mv a0,t1
    ecall

.balign 8
.Lvu_code:
    /* Attempt forbidden read of VS-only address 0x2000 (traps to VS, not HS). */
    li t0,0x2000
    .option push
    .option norvc
    ld t1,0(t0)
    .option pop
    li a0,77
    ecall
.Lvu_code_end:
    .space 8

.Lguest_smp_test:
    li t0,1
    beq a0,t0,.Lguest_hart1
    /* Hart 0: start hart 1 via SBI HSM (eid=0x48534d, fid=0). */
    li a7,0x48534d
    li a6,0
    li a0,1
    li a1,0x1000
    add a1,a1,zero
    la t0,.Lguest_smp_test
    la t1,rv_hv_guest
    sub t0,t0,t1
    add a1,a1,t0
    li a2,1
    ecall
    bnez a0,.Lsmp_fail
    li t0,0x2000
1:  ld t1,8(t0)
    fence r,r
    beqz t1,1b
    /* 100 concurrent atomic ping-pongs across harts 0 and 1. */
    li t2,100
    li t3,1
    li t4,2
2:  fence rw,w
    sd t3,16(t0)
3:  ld t1,16(t0)
    fence r,rw
    bne t1,t4,3b
    addi t2,t2,-1
    bnez t2,2b
    /* Send SBI IPI to hart 1 and wait for ack in data[4] (offset 40). */
    li a7,0x735049
    li a6,0
    li a0,2
    li a1,0
    ecall
4:  ld t1,40(t0)
    fence r,r
    beqz t1,4b
    ld a0,24(t0)
    ecall
.Lsmp_fail:
    li a0,-1
    ecall

.Lguest_hart1:
    la t0,.Lhart1_ipi
    csrw stvec,t0
    li t0,2
    csrs sie,t0
    csrsi sstatus,2
    li t0,0x2000
    li t1,1
    fence rw,w
    sd t1,8(t0)
    li t2,100
    li t3,1
    li t4,2
1:  ld t1,16(t0)
    fence r,rw
    bne t1,t3,1b
    ld t5,24(t0)
    addi t5,t5,1
    sd t5,24(t0)
    fence rw,w
    sd t4,16(t0)
    addi t2,t2,-1
    bnez t2,1b
2:  wfi
    j 2b
.balign 4
.Lhart1_ipi:
    csrci sip,2
    li t0,0x2000
    li t1,1
    fence rw,w
    sd t1,40(t0)
    li a7,0x48534d
    li a6,1
    ecall
    j 2b
rv_hv_guest_end:
