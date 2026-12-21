OUTPUT_ARCH(riscv)
ENTRY(_start)
PHDRS { image PT_LOAD FLAGS(7); }
SECTIONS {
    . = IMAGE_BASE;
    .text : { *(.text*) } :image
    .rodata : { *(.rodata*) } :image
    .data : { *(.data*) } :image
    .bss : { *(.bss*) *(COMMON) } :image
}
