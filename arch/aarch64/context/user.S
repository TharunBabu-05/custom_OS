.section .text, "ax"
.global process_arch_enter,process_arch_return
.type process_arch_enter, %function
/* x0=frame, x1=user SP, x2=thread pointer, x3=kernel stack top or 0 for
 * the caller's stack, x4=where to record the kernel loop's SP; IRQs masked.
 * Exceptions from EL0 then land on the kernel stack; process_arch_return
 * resumes the caller with SP at the recorded value. */
process_arch_enter:
    stp x19, x20, [sp, #-96]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mov x5, sp
    str x5, [x4]
    cbz x3, 1f
    mov sp, x3
1:  mov x30, x0                 /* complete saved integer frame */
    msr sp_el0, x1
    msr tpidr_el0, x2
    ldp x2, x3, [x30, #248]
    msr elr_el1, x2
    msr spsr_el1, x3
    ldp x0, x1, [x30, #0]
    ldp x2, x3, [x30, #16]
    ldp x4, x5, [x30, #32]
    ldp x6, x7, [x30, #48]
    ldp x8, x9, [x30, #64]
    ldp x10, x11, [x30, #80]
    ldp x12, x13, [x30, #96]
    ldp x14, x15, [x30, #112]
    ldp x16, x17, [x30, #128]
    ldp x18, x19, [x30, #144]
    ldp x20, x21, [x30, #160]
    ldp x22, x23, [x30, #176]
    ldp x24, x25, [x30, #192]
    ldp x26, x27, [x30, #208]
    ldp x28, x29, [x30, #224]
    ldr x30, [x30, #240]
    eret
process_arch_return:
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #96
    ret
.size process_arch_enter, .-process_arch_enter

/* void process_arch_park(struct task_context *save, uint64_t resume_sp):
 * save the callee-saved registers, LR and SP of a kernel path that waits,
 * then return to the kernel loop exactly as process_arch_return does. */
.global process_arch_park
.type process_arch_park, %function
process_arch_park:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x2, sp
    str x2, [x0, #96]
    mov sp, x1
    b process_arch_return
.size process_arch_park, .-process_arch_park

/* void process_arch_resume(const struct task_context *context, uint64_t *resume):
 * from the kernel loop, save its callee-saved registers like
 * process_arch_enter, record its SP and continue the parked path, which
 * returns from process_arch_park. */
.global process_arch_resume
.type process_arch_resume, %function
process_arch_resume:
    stp x19, x20, [sp, #-96]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mov x2, sp
    str x2, [x1]
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x2, [x0, #96]
    mov sp, x2
    ret
.size process_arch_resume, .-process_arch_resume

/* uint64_t arch_call_on_stack(top, fn, argument): self-test helper that
 * runs fn(argument) on a kernel stack and returns its result. */
.global arch_call_on_stack
.type arch_call_on_stack, %function
arch_call_on_stack:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    mov x3, sp
    mov sp, x0
    str x3, [sp, #-16]!
    mov x0, x2
    blr x1
    ldr x3, [sp], #16
    mov sp, x3
    ldp x29, x30, [sp], #16
    ret
.size arch_call_on_stack, .-arch_call_on_stack
.section .note.GNU-stack, "", %progbits
