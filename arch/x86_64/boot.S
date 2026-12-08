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
    xor %esi,%esi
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
    orl $0x900,%eax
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
    cmp $64,%edi
    jae .Lhalt
    mov %edi,%eax
    inc %eax
    shl $13,%rax
    lea x86_ap_stacks(%rip),%rsp
    add %rax,%rsp
    call x86_ap_main
    jmp .Lhalt

.global x86_user
x86_user:
    pushq $0x1b
    push %rsi
    pushq $2
    pushq $0x23
    push %rdi
    iretq

.global x86_syscall_entry
x86_syscall_entry:
    mov %rsp,x86_saved_rsp(%rip)
    lea x86_syscall_top(%rip),%rsp
    pushq x86_saved_rsp(%rip)
    push %r11
    push %rcx
    push %rax
    push %rdi
    push %rsi
    push %rdx
    push %r10
    push %r8
    push %r9
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp,%rdi
    call x86_dispatch
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    pop %r9
    pop %r8
    pop %r10
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rax
    pop %rcx
    pop %r11
    pop %rsp
    sysretq

.global x86_page_fault_entry
x86_page_fault_entry:
    push %rax
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    mov 80(%rsp),%rdi
    mov %rsp,%r12
    and $-16,%rsp
    call x86_page_fault
    mov %r12,%rsp
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rax
    add $8,%rsp
    iretq

.global x86_timer_entry
x86_timer_entry:
    push %rax
    incl x86_ticks(%rip)
    mov $0xfee000b0,%eax
    movl $0,(%rax)
    pop %rax
    iretq

.global x86_uart_entry
x86_uart_entry:
    push %rax
    push %rdx
    mov $0x3f9,%dx
    xor %eax,%eax
    outb %al,%dx
    incl x86_uart_irqs(%rip)
    mov $0xfee000b0,%eax
    movl $0,(%rax)
    pop %rdx
    pop %rax
    iretq

.global x86_spurious_entry
x86_spurious_entry:
    iretq

.global x86_worker_ipi
x86_worker_ipi:
    push %rax
    mov $0xfee000b0,%eax
    movl $0,(%rax)
    pop %rax
    iretq

.global x86_fault_entry
x86_fault_entry:
    lea x86_syscall_top(%rip),%rsp
    call x86_fault
    jmp .Lhalt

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
.global x86_pml4,x86_pdpt
x86_pml4: .skip 4096
x86_pdpt: .skip 4096
x86_pd: .skip 4*4096
x86_stack: .skip 8192
x86_stack_top:
x86_syscall_stack: .skip 8192
.global x86_syscall_top
x86_syscall_top:
x86_saved_rsp: .skip 8
.balign 16
x86_ap_stacks: .skip 64*8192
