.section .text.entry, "ax"
b efi_main

.section .text, "ax"
.global efi_enter_kernel
efi_enter_kernel:
    /* x0 is the FDT, x1 the physical entry. Firmware uses identity addresses. */
    dsb sy
    msr daifset, #15
    mrs x2, CurrentEL
    cmp x2, #8
    b.eq 1f
    mrs x2, sctlr_el1
    bic x2, x2, #1
    bic x2, x2, #4
    bic x2, x2, #0x1000
    msr sctlr_el1, x2
    b 2f
1:  mrs x2, sctlr_el2
    bic x2, x2, #1
    bic x2, x2, #4
    bic x2, x2, #0x1000
    msr sctlr_el2, x2
2:  isb
    ic iallu
    dsb sy
    isb
    br x1

.section .rodata.kernel, "a"
.balign 8
.global efi_kernel
efi_kernel:
.incbin "build/handoff-test/kernel.bin"
.global efi_kernel_end
efi_kernel_end:
