#include "arch_x86_64.h"
.section .boot.headers,"a"
.balign 4
/* QEMU's -kernel multiboot entry also supports a flat image. */
.Lmb1:
.long 0x1badb002, 0x10000, -(0x1badb002+0x10000)
.long .Lmb1, 0x100000, x86_file_end, x86_memory_end, x86_boot
.balign 8
.Lmb2:
.long 0xe85250d6, 0, .Lmb2_end-.Lmb2
.long -(0xe85250d6 + (.Lmb2_end-.Lmb2))
.short 2,0
.long 24
.long .Lmb2,0x100000,x86_file_end,x86_memory_end
.short 3,0
.long 12
.long x86_boot
.balign 8
.short 0,0
.long 8
.Lmb2_end:

.section .boot.text,"ax"
.global x86_boot
.code32
x86_boot:
    cli
    cld
    mov %eax,%ebp
    lgdt x86_gdtr
    mov $0x10,%ax
    mov %ax,%ds
    mov %ax,%es
    mov %ax,%ss
    mov $x86_stack_top,%esp
    mov $x86_pd,%edi
    xor %ecx,%ecx
.Lmap:
    mov %ecx,%eax
    shl $21,%eax
    or $0x83,%eax
    cmp $1536,%ecx
    jb 1f
    or $0x10,%eax
1:  mov %eax,(%edi,%ecx,8)
    inc %ecx
    cmp $2048,%ecx
    jne .Lmap
    mov $x86_pdpt,%edi
    mov $(x86_pd+3),%eax
    xor %ecx,%ecx
.Lparent:
    mov %eax,(%edi,%ecx,8)
    add $4096,%eax
    inc %ecx
    cmp $4,%ecx
    jne .Lparent
    movl $(x86_pdpt+7),x86_pml4
    mov $x86_pml4,%eax
    mov %eax,%cr3
    mov %cr4,%eax
    or $(1<<5),%eax
    mov %eax,%cr4
    mov $0xc0000080,%ecx
    rdmsr
    or $0x901,%eax
    wrmsr
    mov %cr0,%eax
    or $0x80010000,%eax
    mov %eax,%cr0
    ljmp $0x08,$.Llong

.code64
.Llong:
    mov %ebp,%edi
    mov %ebx,%esi
    call x86_main
.Lhalt:
    cli
    hlt
    jmp .Lhalt

.global x86_efi_entry
x86_efi_entry:
    cli
    cld
    mov %rcx,%rsi
    lea x86_pd(%rip),%rdi
    xor %ecx,%ecx
.Lefi_map:
    mov %ecx,%eax
    shl $21,%eax
    or $0x83,%eax
    cmp $1536,%ecx
    jb 2f
    or $0x10,%eax
2:  mov %rax,(%rdi,%rcx,8)
    inc %ecx
    cmp $2048,%ecx
    jne .Lefi_map
    lea x86_pdpt(%rip),%rdi
    lea x86_pd+3(%rip),%rax
    xor %ecx,%ecx
.Lefi_parent:
    mov %rax,(%rdi,%rcx,8)
    add $4096,%rax
    inc %ecx
    cmp $4,%ecx
    jne .Lefi_parent
    lea x86_pdpt+7(%rip),%rax
    mov %rax,x86_pml4(%rip)
    mov %cr4,%rax
    and $~0x20080,%rax
    mov %rax,%cr4
    lea x86_pml4(%rip),%rax
    mov %rax,%cr3
    lea x86_stack_top(%rip),%rsp
    lgdt .Lefi_gdtr(%rip)
    pushq $8
    lea .Lefi_cs(%rip),%rax
    pushq %rax
    lretq
.Lefi_cs:
    mov $0x10,%ax
    mov %ax,%ss
    mov %ax,%ds
    mov %ax,%es
    mov $0xc0000080,%ecx
    rdmsr
    or $0x901,%eax
    wrmsr
    mov %cr0,%rax
    or $0x10000,%rax
    mov %rax,%cr0
    mov $0x46494558,%edi
    call x86_main
    jmp .Lhalt
.balign 8
.Lefi_gdtr:
    .word 55
    .quad x86_gdt

/* The BSP copies this stackless trampoline to the SIPI vector at 0x8000. */
.balign 16
.global x86_ap_boot,x86_ap_end
.set AP_ADDRESS,0x8000
.code16
x86_ap_boot:
    cli
    cld
    xor %ax,%ax
    mov %ax,%ds
    lgdtl AP_ADDRESS+(.Lap_gdtr-x86_ap_boot)
    mov %cr4,%eax
    or $0x20,%eax
    mov %eax,%cr4
    movl $x86_pml4,%eax
    mov %eax,%cr3
    movl $0xc0000080,%ecx
    rdmsr
    orl $0x901,%eax
    wrmsr
    mov %cr0,%eax
    orl $0x80010001,%eax
    mov %eax,%cr0
    ljmpl $0x08,$.Lap_high
.Lap_gdtr:
    .word 7*8-1
    .long x86_gdt
x86_ap_end:

.code64
.Lap_high:
    mov $0x10,%ax
    mov %ax,%ds
    mov %ax,%es
    mov %ax,%ss
    mov $0xfee00020,%eax
    mov (%rax),%edi
    shr $24,%edi
    cmp $16,%edi
    jae .Lhalt
    mov %edi,%eax
    inc %eax
    shl $13,%rax
    lea x86_ap_stacks(%rip),%rsp
    add %rax,%rsp
    call x86_ap_main
    jmp .Lhalt

.macro SAVE_FRAME
    pushq $0               /* ret_address is already on the user stack */
    push %rax
    mov %cr2,%rax
    xchg %rax,(%rsp)       /* capture CR2 without losing the interrupted RAX */
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %rbp
    push %rbx
    push %rcx
    push %rax
    push %r9
    push %r8
    push %r10
    push %rdx
    push %rsi
    push %rdi
.endm

.global x86_syscall_entry
x86_syscall_entry:
    swapgs
    mov %rsp,%gs:0
    mov %gs:8,%rsp
    pushq $0x1b
    pushq %gs:0
    orq $0x202,%r11
    pushq %r11
    pushq $0x23
    pushq %rcx
    pushq $0
    pushq $0x80
    SAVE_FRAME
    cld
    mov %rsp,%rdi
    call x86_dispatch

.global x86_trap_return
x86_trap_return:
    cli
    cmpq $0,%gs:X86_CPU_USER_RETURN_SP
    je .Lrestore_trap
    testb $3,X86_TRAP_CS(%rsp)
    jnz .Lrestore_trap
    lea process_arch_return(%rip),%rax
    cmp %rax,X86_TRAP_IP(%rsp)
    je process_arch_return
.Lrestore_trap:
    pop %rdi
    pop %rsi
    pop %rdx
    pop %r10
    pop %r8
    pop %r9
    pop %rax
    pop %rcx
    pop %rbx
    pop %rbp
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    add $32,%rsp          /* cr2, ret_address, vector, error */
    testb $3,8(%rsp)
    jz 1f
    swapgs
1:
    iretq

.global x86_switch_to_frame
x86_switch_to_frame:
    mov %rdi,%rsp
    jmp x86_trap_return

/* A shared-core user slice returns to its original kernel caller. */
.global x86_call_user_frame,process_arch_return
x86_call_user_frame:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp,%gs:X86_CPU_USER_RETURN_SP
    mov %rdi,%rsp
    jmp x86_trap_return

process_arch_return:
    mov %gs:X86_CPU_USER_RETURN_SP,%rsp
    movq $0,%gs:X86_CPU_USER_RETURN_SP
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret

/* A position-independent CPL3 probe. Read the TLS and stack sentinels and trap. */
.global x86_user_entry_test,x86_user_entry_test_end
x86_user_entry_test:
    movq %fs:0,%rdi
    mov (%rsp),%rsi
    mov $0x935,%eax
    syscall
    ud2
x86_user_entry_test_end:

.global x86_enter_idle
x86_enter_idle:
    and $-16,%rdi
    mov %rdi,%rsp
    call x86_cpu_idle
    jmp .Lhalt

.global task_context_switch
.type task_context_switch,@function
task_context_switch:
    mov %rbx,X86_CONTEXT_RBX(%rdi)
    mov %rbp,X86_CONTEXT_RBP(%rdi)
    mov %r12,X86_CONTEXT_R12(%rdi)
    mov %r13,X86_CONTEXT_R13(%rdi)
    mov %r14,X86_CONTEXT_R14(%rdi)
    mov %r15,X86_CONTEXT_R15(%rdi)
    lea 8(%rsp),%rax      /* Save the aligned caller stack pointer. */
    mov %rax,X86_CONTEXT_SP(%rdi)
    movq $0,X86_CONTEXT_ENTRY(%rdi)
    mov X86_CONTEXT_RBX(%rsi),%rbx
    mov X86_CONTEXT_RBP(%rsi),%rbp
    mov X86_CONTEXT_R12(%rsi),%r12
    mov X86_CONTEXT_R13(%rsi),%r13
    mov X86_CONTEXT_R14(%rsi),%r14
    mov X86_CONTEXT_R15(%rsi),%r15
    mov X86_CONTEXT_SP(%rsi),%rsp
    mov X86_CONTEXT_ENTRY(%rsi),%rax
    test %rax,%rax
    jnz .Ltask_entry
    sub $8,%rsp          /* Restore the call site's saved return address. */
    ret
.Ltask_entry:
    call *%rax           /* A fresh context starts at an aligned stack top. */
    ud2
.size task_context_switch,.-task_context_switch

.balign 16
x86_common_trap:
    testb $3,24(%rsp)
    jz 1f
    swapgs
1:
    SAVE_FRAME
    cld
    mov %rsp,%rdi
    call x86_interrupt
    jmp x86_trap_return

.macro EXC_NOERR vec
.Lexc_\vec:
    pushq $0
    pushq $\vec
    jmp x86_common_trap
.endm

.macro EXC_ERR vec
.Lexc_\vec:
    pushq $\vec
    jmp x86_common_trap
.endm

EXC_NOERR 0
EXC_NOERR 1
EXC_NOERR 2
EXC_NOERR 3
EXC_NOERR 4
EXC_NOERR 5
EXC_NOERR 6
EXC_NOERR 7
EXC_ERR 8
EXC_NOERR 9
EXC_ERR 10
EXC_ERR 11
EXC_ERR 12
EXC_ERR 13
EXC_ERR 14
EXC_NOERR 15
EXC_NOERR 16
EXC_ERR 17
EXC_NOERR 18
EXC_NOERR 19
EXC_NOERR 20
EXC_ERR 21
EXC_NOERR 22
EXC_NOERR 23
EXC_NOERR 24
EXC_NOERR 25
EXC_NOERR 26
EXC_NOERR 27
EXC_NOERR 28
EXC_ERR 29
EXC_ERR 30
EXC_NOERR 31

.global x86_timer_entry,x86_uart_entry,x86_worker_ipi,x86_tlb_ipi,x86_resched_ipi,x86_spurious_entry
x86_timer_entry:
    pushq $0
    pushq $0x40
    jmp x86_common_trap

x86_uart_entry:
    pushq $0
    pushq $0x41
    jmp x86_common_trap

x86_worker_ipi:
    pushq $0
    pushq $0x42
    jmp x86_common_trap

x86_tlb_ipi:
    pushq $0
    pushq $0x43
    jmp x86_common_trap

x86_resched_ipi:
    pushq $0
    pushq $0x44
    jmp x86_common_trap

x86_spurious_entry:
    iretq

.section .rodata,"a"
.balign 8
.global x86_exc_stubs
x86_exc_stubs:
    .quad .Lexc_0,.Lexc_1,.Lexc_2,.Lexc_3,.Lexc_4,.Lexc_5,.Lexc_6,.Lexc_7
    .quad .Lexc_8,.Lexc_9,.Lexc_10,.Lexc_11,.Lexc_12,.Lexc_13,.Lexc_14,.Lexc_15
    .quad .Lexc_16,.Lexc_17,.Lexc_18,.Lexc_19,.Lexc_20,.Lexc_21,.Lexc_22,.Lexc_23
    .quad .Lexc_24,.Lexc_25,.Lexc_26,.Lexc_27,.Lexc_28,.Lexc_29,.Lexc_30,.Lexc_31

.section .data,"aw"
.balign 16
.global x86_gdt
x86_gdt:
.quad 0,0x00af9a000000ffff,0x00cf92000000ffff
.quad 0x00cff2000000ffff,0x00affa000000ffff,0,0
x86_gdtr:
.word 7*8-1
.quad x86_gdt

.section .bss,"aw",@nobits
.balign 4096
.global x86_pml4,x86_pdpt,x86_pd
x86_pml4: .skip 4096
x86_pdpt: .skip 4096
x86_pd: .skip 4*4096
x86_stack: .skip 32768
.global x86_stack_top
x86_stack_top:
.balign 16
.global x86_ap_stacks,x86_trap_stacks
x86_ap_stacks: .skip 16*8192
x86_trap_stacks: .skip 16*16384
