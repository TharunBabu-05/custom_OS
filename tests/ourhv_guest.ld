ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { KEEP(*(.text.start)) *(.text .text.*) *(.rodata .rodata.*) }
    . = 0x10000;
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) }
    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) }
    ASSERT(SIZEOF(.text)<0x10000,"guest text exceeds its slot")
    ASSERT(.<0x16000,"guest BSS overlaps the secondary stack")
}
