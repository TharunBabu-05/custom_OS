OUTPUT_ARCH(riscv)
ENTRY(_start)
SECTIONS {
    . = 0x80000000;
    .text : { KEEP(*(.text.start)) *(.text .text.*) *(.rodata .rodata.*) }
    . = ALIGN(16);
    .data : { PROVIDE(__global_pointer$ = . + 0x800); *(.data .data.* .sdata .sdata.*) }
    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(8);
        __bss_end = .;
    }
    /DISCARD/ : { *(.comment .eh_frame .riscv.attributes) }
    ASSERT(. <= 0x80008000, "RV64 HV guest exceeds 32 KiB limit")
}
