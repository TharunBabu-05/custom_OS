OUTPUT_ARCH(riscv)
ENTRY(_start)
PHDRS { rx PT_LOAD FLAGS(5); ro PT_LOAD FLAGS(4); rw PT_LOAD FLAGS(6); }
SECTIONS {
    . = 0x40000000;
    .text : { *(.text.start) *(.text .text.*) } :rx
    .rodata ALIGN(4096) : { *(.rodata .rodata.* .srodata .srodata.*) } :ro
    .note.ouros.sdk ALIGN(4) : { KEEP(*(.note.ouros.sdk)) } :ro
    . = ALIGN(4096);
    .data ALIGN(4096) : { *(.data .data.* .sdata .sdata.*) } :rw
    .bss (NOLOAD) : { *(.bss .bss.* .sbss .sbss.* COMMON) } :rw
    /DISCARD/ : { *(.comment .eh_frame .riscv.attributes) }
    ASSERT(. <= 0x400c0000, "RV64 application exceeds its mapped image region")
}
