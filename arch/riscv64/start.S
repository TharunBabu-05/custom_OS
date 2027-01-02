#include "arch_riscv64.h"
.section .text.boot,"ax"
.macro kernel_gp
    .option push
    .option norelax
    la gp,__global_pointer$
    .option pop
.endm

.globl _start
_start:
    kernel_gp
    mv tp,a0
    la sp,stack_top
    la t0,__bss_start
    la t1,__bss_end
1:  bgeu t0,t1,2f
    sd zero,0(t0)
    addi t0,t0,8
    j 1b
2:  call rv_boot
3:  wfi
    j 3b

.globl rv_secondary_start
rv_secondary_start:
    kernel_gp
    mv tp,a0
    la sp,secondary_stacks
    addi t0,a0,1
    slli t0,t0,13
    add sp,sp,t0
    call rv_secondary
    j 3b

.balign 4
.globl rv_vector
rv_vector:
    /* S mode keeps sscratch zero. U mode keeps the supervisor stack there. */
    csrrw sp,sscratch,sp
    bnez sp,1f
    csrrw sp,sscratch,sp
1:  addi sp,sp,-RV_FRAME_BYTES
    sd zero,0(sp)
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
    csrr t0,sstatus
    sd t0,RV_FRAME_STATUS(sp)
    csrr t1,sepc
    sd t1,RV_FRAME_PC(sp)
    csrr t1,scause
    sd t1,RV_FRAME_CAUSE(sp)
    csrr t1,stval
    sd t1,RV_FRAME_VALUE(sp)
    sd zero,RV_FRAME_PTE(sp)
    sd zero,RV_FRAME_LEVEL(sp)
    andi s0,t0,0x100 /* Preserve the entry mode across the C handler. */
    bnez s0,2f
    csrr t1,sscratch
    csrw sscratch,zero
    sd t1,16(sp)
    ld gp,RV_FRAME_BYTES+8(sp)
    ld tp,RV_FRAME_BYTES+16(sp)
    j 4f
2:  addi t1,sp,RV_FRAME_BYTES
    sd t1,16(sp)
4:  mv a0,sp
    call rv_trap
    bnez a0,rv_return_to_supervisor
    ld t0,RV_FRAME_PC(sp)
    ld t1,RV_FRAME_STATUS(sp)
    bnez s0,6f
    andi t2,t1,0x100
    beqz t2,6f
    la t2,process_arch_return
    beq t0,t2,rv_return_to_supervisor
6:
    csrw sepc,t0
    andi t0,t1,0x100
    bnez t0,.Lwrite_status
    /* Only the kernel FP owner chooses whether U-mode FP is enabled. */
    li t2,RV_SSTATUS_FS_MASK
    csrr t3,sstatus
    and t3,t3,t2
    not t2,t2
    and t1,t1,t2
    or t1,t1,t3
.Lwrite_status:
    csrw sstatus,t1
    andi t0,t1,0x100
    bnez t0,5f
    addi t0,sp,RV_FRAME_BYTES
    csrw sscratch,t0
5:
.Lrestore_regs:
    ld ra,8(sp)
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

rv_return_to_supervisor:
    ld sp,RV_FRAME_BYTES(sp)
    j process_arch_return

.globl arch_enter_user
arch_enter_user:
    csrrci t0,sstatus,2
    addi sp,sp,-128
    sd ra,0(sp)
    sd gp,8(sp)
    sd tp,16(sp)
    sd s0,24(sp)
    sd s1,32(sp)
    sd s2,40(sp)
    sd s3,48(sp)
    sd s4,56(sp)
    sd s5,64(sp)
    sd s6,72(sp)
    sd s7,80(sp)
    sd s8,88(sp)
    sd s9,96(sp)
    sd s10,104(sp)
    sd s11,112(sp)
    sd t0,120(sp)
    /* The link survives every trap on either choice of kernel stack. */
    mv t0,sp
    beqz a3,.Lkernel_stack_ready
    mv sp,a3
.Lkernel_stack_ready:
    addi sp,sp,-32
    sd t0,0(sp)
    sd gp,8(sp)
    sd tp,16(sp)
    csrw sscratch,sp
    ld t0,RV_FRAME_PC(a0)
    csrw sepc,t0
    li t0,0x40100 /* Clear SUM and SPP before entering user mode. */
    csrc sstatus,t0
    li t0,0x20           /* SPIE; keep the FP access selected by the caller. */
    csrs sstatus,t0
    addi sp,sp,-RV_FRAME_BYTES
    mv t0,sp
    li t1,32
.Lcopy_regs:
    ld t2,0(a0)
    sd t2,0(t0)
    addi a0,a0,8
    addi t0,t0,8
    addi t1,t1,-1
    bnez t1,.Lcopy_regs
    sd a1,16(sp)
    sd a2,32(sp)
    j .Lrestore_regs

.globl process_arch_return
process_arch_return:
    csrci sstatus,2
    ld ra,0(sp)
    ld gp,8(sp)
    ld tp,16(sp)
    ld s0,24(sp)
    ld s1,32(sp)
    ld s2,40(sp)
    ld s3,48(sp)
    ld s4,56(sp)
    ld s5,64(sp)
    ld s6,72(sp)
    ld s7,80(sp)
    ld s8,88(sp)
    ld s9,96(sp)
    ld s10,104(sp)
    ld s11,112(sp)
    ld t0,120(sp)
    addi sp,sp,128
    andi t0,t0,2
    csrs sstatus,t0
    ret

/* RV64 procedure-call context. tp remains the current hart's identity. */
.globl task_context_switch
.type task_context_switch,@function
task_context_switch:
    sd ra,0(a0)
    sd sp,8(a0)
    sd s0,16(a0)
    sd s1,24(a0)
    sd s2,32(a0)
    sd s3,40(a0)
    sd s4,48(a0)
    sd s5,56(a0)
    sd s6,64(a0)
    sd s7,72(a0)
    sd s8,80(a0)
    sd s9,88(a0)
    sd s10,96(a0)
    sd s11,104(a0)
    ld ra,0(a1)
    ld sp,8(a1)
    ld s0,16(a1)
    ld s1,24(a1)
    ld s2,32(a1)
    ld s3,40(a1)
    ld s4,48(a1)
    ld s5,56(a1)
    ld s6,64(a1)
    ld s7,72(a1)
    ld s8,80(a1)
    ld s9,88(a1)
    ld s10,96(a1)
    ld s11,104(a1)
    ret
.size task_context_switch, .-task_context_switch

.globl fp_save,fp_load
fp_save:
    li t0,RV_SSTATUS_FS_INITIAL
    csrrs t1,sstatus,t0
    frcsr t0
    sw t0,RV_FP_FCSR(a0)
    fsd f0,0(a0); fsd f1,8(a0); fsd f2,16(a0); fsd f3,24(a0)
    fsd f4,32(a0); fsd f5,40(a0); fsd f6,48(a0); fsd f7,56(a0)
    fsd f8,64(a0); fsd f9,72(a0); fsd f10,80(a0); fsd f11,88(a0)
    fsd f12,96(a0); fsd f13,104(a0); fsd f14,112(a0); fsd f15,120(a0)
    fsd f16,128(a0); fsd f17,136(a0); fsd f18,144(a0); fsd f19,152(a0)
    fsd f20,160(a0); fsd f21,168(a0); fsd f22,176(a0); fsd f23,184(a0)
    fsd f24,192(a0); fsd f25,200(a0); fsd f26,208(a0); fsd f27,216(a0)
    fsd f28,224(a0); fsd f29,232(a0); fsd f30,240(a0); fsd f31,248(a0)
    /* Empty the state slots that have no RV64 representation. */
    addi t2,a0,256
    addi t3,a0,RV_FP_FCSR
.Lfp_padding:
    sd zero,0(t2)
    addi t2,t2,8
    bltu t2,t3,.Lfp_padding
    sw zero,RV_FP_FCSR+4(a0)
    sd zero,RV_FP_FCSR+8(a0)
    li t0,RV_SSTATUS_FS_MASK
    and t1,t1,t0
    csrc sstatus,t0
    csrs sstatus,t1
    ret

fp_load:
    li t0,RV_SSTATUS_FS_INITIAL
    csrs sstatus,t0
    fld f0,0(a0); fld f1,8(a0); fld f2,16(a0); fld f3,24(a0)
    fld f4,32(a0); fld f5,40(a0); fld f6,48(a0); fld f7,56(a0)
    fld f8,64(a0); fld f9,72(a0); fld f10,80(a0); fld f11,88(a0)
    fld f12,96(a0); fld f13,104(a0); fld f14,112(a0); fld f15,120(a0)
    fld f16,128(a0); fld f17,136(a0); fld f18,144(a0); fld f19,152(a0)
    fld f20,160(a0); fld f21,168(a0); fld f22,176(a0); fld f23,184(a0)
    fld f24,192(a0); fld f25,200(a0); fld f26,208(a0); fld f27,216(a0)
    fld f28,224(a0); fld f29,232(a0); fld f30,240(a0); fld f31,248(a0)
    lwu t0,RV_FP_FCSR(a0)
    andi t0,t0,0xff
    fscsr t0
    ret

.section .bss.stack,"aw",@nobits
.balign 16
.space 65536
stack_top:
secondary_stacks:
.space 32768
