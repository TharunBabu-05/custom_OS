ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { KEEP(*(.text.start)) *(.text .text.*) *(.rodata .rodata.*) . = ALIGN(2048); KEEP(*(.vectors)) }
    . = 0x10000;
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) }
    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) }
    ASSERT(SIZEOF(.text)<=0x3000,"guest text exceeds 3 checkpoint pages")
    ASSERT(.<=0x11000,"guest BSS exceeds 1 checkpoint page")
}
